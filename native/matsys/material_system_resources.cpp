// The resource slots of the material system: materials, textures, render targets, lightmaps, the GMod-only tail and the
// internal slots. Each forwards to the piece that owns the thing.
#include "material_system.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#include "ifilelist.h"

#include "console.h"
#include "diag.h"
#include "draw_run.h"
#include "key_values_bridge.h"
#include "render/textures/gmod_texture.h"
#include "render_context.h"

namespace g64ms {

namespace {

constexpr unsigned kClampFlags = TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT;
constexpr const char* kRenderTargetGroup = "RenderTargets";
constexpr const char* kProceduralGroup = "Procedural textures";

constexpr const char* kShaderFlagNames[] = {
    "$debug", "$no_fullbright", "$no_draw", "$use_in_fillrate_mode", "$vertexcolor", "$vertexalpha", "$selfillum", "$additive",
    "$alphatest", "$multipass", "$znearer", "$model", "$flat", "$nocull", "$nofog", "$ignorez", "$decal", "$envmapsphere",
    "$noalphamod", "$envmapcameraspace", "$basealphaenvmapmask", "$translucent", "$normalmapalphaenvmapmask", "$softwareskin",
    "$opaquetexture", "$envmapmode", "$nodecal", "$halflambert", "$wireframe", "$allowalphatocoverage"};


}   // namespace

// The console variables and commands of the material system need the system's resources to act on.
class SystemConsole final : private ConsoleHost {
public:
    explicit SystemConsole(MaterialSystem& system) : system_(system), console_(*this) {}
    MaterialConsole& console() { return console_; }

private:
    void message(const char* text) override { Warn("%s", text); }
    void releaseResources() override { system_.ReleaseResources(); }
    void reacquireResources() override { system_.ReacquireResources(); }
    void proxyModeDisabled() override {}
    void printUsedMaterials(const char* substring, bool verbose) override { system_.DebugPrintUsedMaterials(substring, verbose); }
    void printUsedTextures() override { system_.DebugPrintUsedTextures(); }
    void reloadMaterials(const char* substring) override { system_.ReloadMaterials(substring); }
    void reloadTextures() override { system_.ReloadTextures(); }
    void reloadTexture(const char* substring) override { system_.reloadTexturesNamed(substring); }
    void dumpMaterials(bool) override { system_.DebugPrintUsedMaterials(nullptr, true); }
    void dumpTextures() override { system_.DebugPrintUsedTextures(); }
    bool hdrEnabled() override { return system_.hardware_ && system_.hardware_->GetHDREnabled(); }
    int hwMorphMemoryBytes() override { return system_.live() ? system_.live()->morphs().hardwareMemoryBytes() : 0; }

    MaterialSystem& system_;
    MaterialConsole console_;
};

// Stock 0x180025700: every "ConVar.<name>" entry the device manager recommends for the dx level goes into that console variable. A
// value given on the command line stays unless `forceAll`.
void MaterialSystem::applyRecommendedSettings(bool forceAll) {
    if (!console_ || !deviceMgr_) return;
    KeyValues* tree = NewKeyValues("config");
    if (GetRecommendedConfigurationInfo(config_.dxSupportLevel, tree)) {
        const std::vector<KeyValueText> values = TextValues(*tree);
        std::vector<DxSupportEntry> entries;
        entries.reserve(values.size());
        for (const KeyValueText& value : values) entries.push_back({value.key, value.value});
        console_->console().applyDxSupport(entries, forceAll);
        Note("ModInit: %zu recommended settings for dx level %d read", entries.size(), config_.dxSupportLevel);
    }
    DeleteKeyValues(tree);
}

int MaterialSystem::consoleInt(const char* name, int fallback) const {
    const ConVar* var = console_ ? console_->console().find(name) : nullptr;
    return var ? var->getInt() : fallback;
}

float MaterialSystem::consoleFloat(const char* name, float fallback) const {
    const ConVar* var = console_ ? console_->console().find(name) : nullptr;
    return var ? var->getFloat() : fallback;
}

ToneMapSettings MaterialSystem::toneMapSettings() const {
    const ToneMapSettings defaults;
    return {consoleFloat("mat_hdr_manual_tonemap_rate", defaults.rate), consoleInt("mat_tonemap_algorithm", defaults.algorithm),
            consoleFloat("mat_accelerate_adjust_exposure_down", defaults.accelerateDown)};
}

void MaterialSystem::setConsole(const char* name, int value) {
    if (ConVar* var = console_ ? console_->console().find(name) : nullptr) var->SetValue(value);
}

void MaterialSystem::setConsole(const char* name, float value) {
    if (ConVar* var = console_ ? console_->console().find(name) : nullptr) var->SetValue(value);
}

MaterialSystem::MaterialSystem() = default;
// Here, where SystemConsole is complete. The backend goes first: the frames its queue still holds release their model-draw slots
// into studio_, which is declared after it and so would be destroyed before it.
MaterialSystem::~MaterialSystem() {
    // A process that ends without Disconnect (exit, an error box) has lost its render thread before this runs: to wait for the frames it had
    // left would last for ever. Windows takes everything back.
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto ending = ntdll ? reinterpret_cast<BOOLEAN(NTAPI*)()>(GetProcAddress(ntdll, "RtlDllShutdownInProgress")) : nullptr;
    if (ending && ending()) {
        static_cast<void>(backend_.release());
        return;
    }
    destroyBackend();
}

void MaterialSystem::registerConsole() {
    if (!cvar_) return;
    if (!console_) {
        ConVar::setCvar(cvar_);
        console_ = std::make_unique<SystemConsole>(*this);
    }
    console_->console().registerAll(cvar_);   // again after a Disconnect took them out
}

// As stock, whose console variables leave with Disconnect: a DLL unloaded after this one walks the console's list.
void MaterialSystem::unregisterConsole() {
    if (console_) console_->console().unregisterAll();
}

void MaterialSystem::forEachMaterial(void (*action)(Material&, void*), void* context) {
    if (!backend_) return;
    MaterialDict& dict = backend_->materials();
    for (MaterialHandle handle = dict.first(); handle != kInvalidMaterial; handle = dict.next(handle))
        if (Material* material = dict.at(handle)) action(*material, context);
}

// ---- shaders

int MaterialSystem::ShaderCount() const { return backend_ ? static_cast<int>(backend_->shaders().catalog().size()) : 0; }

int MaterialSystem::GetShaders(int firstShader, int maxCount, IShader** shaderList) const {
    if (!backend_) return 0;
    const LoadedShaderCatalog& catalog = backend_->shaders().catalog();
    int written = 0;
    for (int i = firstShader; i < static_cast<int>(catalog.size()) && written < maxCount; ++i) shaderList[written++] = catalog.shaderAt(static_cast<size_t>(i));
    return written;
}

int MaterialSystem::ShaderFlagCount() const { return static_cast<int>(std::size(kShaderFlagNames)); }

const char* MaterialSystem::ShaderFlagName(int index) const {
    return index >= 0 && index < ShaderFlagCount() ? kShaderFlagNames[index] : "";
}

void MaterialSystem::GetShaderFallback(const char* shaderName, char* fallbackShader, int fallbackLength) {
    constexpr const char* kFallback = "wireframe";
    const bool known = backend_ && backend_->shaders().catalog().find(shaderName);
    std::snprintf(fallbackShader, static_cast<size_t>(fallbackLength), "%s", known ? shaderName : kFallback);
}

IMaterialProxyFactory* MaterialSystem::GetMaterialProxyFactory() { return tail_ ? tail_->getProxyFactory() : pendingProxyFactory_; }

void MaterialSystem::SetMaterialProxyFactory(IMaterialProxyFactory* factory) {
    pendingProxyFactory_ = factory;
    if (tail_) tail_->setProxyFactory(factory);
}

void MaterialSystem::EnableEditorMaterials() { editorMaterials_ = true; }
void MaterialSystem::SetInStubMode(bool inStubMode) { inStubMode_ = inStubMode; }

// ---- diagnostics

void MaterialSystem::DebugPrintUsedMaterials(const char* searchSubString, bool verbose) {
    if (!backend_) return;
    MaterialDict& dict = backend_->materials();
    for (MaterialHandle handle = dict.first(); handle != kInvalidMaterial; handle = dict.next(handle)) {
        Material* material = dict.at(handle);
        if (!material || (searchSubString && !std::strstr(material->GetName(), searchSubString))) continue;
        if (verbose) Warn("%s (%s)\n", material->GetName(), material->GetShaderName());
        else Warn("%s\n", material->GetName());
    }
}

void MaterialSystem::DebugPrintUsedTextures() {
    if (live()) Warn("%zu textures\n", live()->textures().textureCount());
}

void MaterialSystem::ToggleSuppressMaterial(char const*) { G64_UNIMPLEMENTED(); }
void MaterialSystem::ToggleDebugMaterial(char const*) { G64_UNIMPLEMENTED(); }
bool MaterialSystem::UsingFastClipping() { return hardware_ && hardware_->UseFastClipping(); }
int MaterialSystem::StencilBufferBits() { return hardware_ ? hardware_->StencilBufferBits() : 0; }

// ---- materials
// The calls that uncache, precache or reload materials in bulk first wait for the render queue, as stock Lock() does in queued
// mode: the render thread reads a material's vars and shader state while it draws the frames in flight.

void MaterialSystem::UncacheAllMaterials() {
    waitForRenderQueue();
    endMaterialRebuild();
    forEachMaterial(
        [](Material& material, void*) {
            material.cancelLoad();
            material.Uncache(false);
        },
        nullptr);
    removeUnusedTextures();
}

// Stock 0x24B40. The argument is no word on the variables: every material nobody holds loses them.
void MaterialSystem::UncacheUnusedMaterials(bool recomputeStateSnapshots) {
    waitForRenderQueue();
    bool uncached = false;
    forEachMaterial(
        [](Material& material, void* context) {
            if (material.GetReferenceCount() > 0) return;
            material.cancelLoad();   // a prefetch nobody used is taken back, not run here only to be dropped
            material.Uncache(false);
            *static_cast<bool*>(context) = true;
        },
        &uncached);
    // Stock then makes the shader state of every material in use again, from its variables as they are now (0x24BD0). One whose
    // load job still runs gets its state from that job.
    if (recomputeStateSnapshots && uncached) {
        forEachMaterial(
            [](Material& material, void*) {
                if (material.GetReferenceCount() > 0 && !material.loadPending()) material.RecomputeStateSnapshots();
            },
            nullptr);
    }
    removeUnusedTextures();
}

// Stock ends both calls by destroying every texture nobody holds (0x57100). The caller has waited for the render queue: no recorded
// draw is left that names a texture, the references the frames held are given back, and the handles can go with the render thread idle.
void MaterialSystem::removeUnusedTextures() {
    if (live()) live()->textures().removeUnused();
}

// Every material in use is complete when this returns. The load jobs are queued for all of them first, so that they run side by side
// on the workers, and then each is waited for.
void MaterialSystem::CacheUsedMaterials() {
    waitForRenderQueue();
    forEachMaterial([](Material& material, void*) { if (material.GetReferenceCount() > 0) material.requestLoad(G64_LOAD); }, nullptr);
    // Each Precache can wait for its load job: the loading screen is drawn between two of them (SetLoadPoint). From the first such
    // frame on, frames are in flight for the rest of the loop; queued draws bind only loaded materials, which Precache leaves alone.
    forEachMaterial(
        [](Material& material, void* context) {
            if (material.GetReferenceCount() <= 0) return;
            material.Precache();
            static_cast<const PrefetchService*>(context)->reachLoadPoint();
        },
        &prefetch_);
}

// Stock reads every texture's file again in the call (0x56FA0). Here the files are read in the background while each texture draws
// what it holds, and take their place at a later frame, as for a new picmip.
void MaterialSystem::ReloadTextures() {
    if (live()) live()->textures().reread([](const std::string&) { return true; });
}

// mat_reloadtexture: every texture whose name contains the argument, whatever its case (stock 0x569F0).
void MaterialSystem::reloadTexturesNamed(const char* substring) {
    if (!live() || !substring) return;
    // As the texture library spells its names: lower case, forward slashes.
    std::string wanted = substring;
    for (char& c : wanted) c = c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    live()->textures().reread([&](const std::string& name) { return name.find(wanted) != std::string::npos; });
}

void MaterialSystem::ReloadMaterials(const char* subString) {
    waitForRenderQueue();
    forEachMaterial(
        [](Material& material, void* context) {
            const char* filter = static_cast<const char*>(context);
            if (!filter || std::strstr(material.GetName(), filter)) material.Refresh();
        },
        const_cast<char*>(subString));
}

void MaterialSystem::ReloadFilesInList(IFileList* filesToReload) {
    if (!backend_ || !filesToReload) return;
    waitForRenderQueue();
    forEachMaterial(
        [](Material& material, void* context) {
            const std::string path = std::string("materials/") + material.GetName() + ".vmt";
            if (static_cast<::IFileList*>(context)->IsFileInList(path.c_str())) material.Refresh();
        },
        filesToReload);
    // The textures of the list too, as stock (0x57010).
    ::IFileList* const list = reinterpret_cast<::IFileList*>(filesToReload);
    if (live())
        live()->textures().reread([&](const std::string& name) { return list->IsFileInList(("materials/" + name + ".vtf").c_str()); });
}

// Both calls take the tree over, as the stock ones do: the material keeps it (here: reads it into its own document and frees it), and
// FindProceduralMaterial frees it when the material is already there. A second CreateMaterial of a name makes a second material, as stock.
IMaterial* MaterialSystem::CreateMaterial(const char* materialName, KeyValues* vmtKeyValues) {
    if (!backend_ || !vmtKeyValues) {
        DeleteKeyValues(vmtKeyValues);
        return backend_ ? backend_->materials().errorMaterial() : nullptr;
    }
    std::unique_ptr<VmtDoc> source = VmtFromKeyValues(*vmtKeyValues);
    DeleteKeyValues(vmtKeyValues);
    Material* material = backend_->materials().create(materialName, std::move(source));
    if (!material) return backend_->materials().errorMaterial();
    material->IncrementReferenceCount();
    return material->GetQueueFriendlyVersion();
}

// Stock: a material of this name among the manual ones is returned as it is (its reference count is not raised); otherwise a new one is
// made from the tree, also without a count.
IMaterial* MaterialSystem::FindProceduralMaterial(const char* materialName, const char*, KeyValues* vmtKeyValues) {
    if (!backend_) {
        DeleteKeyValues(vmtKeyValues);
        return nullptr;
    }
    if (Material* existing = backend_->materials().findManual(materialName)) {
        DeleteKeyValues(vmtKeyValues);
        return existing->GetQueueFriendlyVersion();
    }
    if (!vmtKeyValues) return backend_->materials().errorMaterial();
    std::unique_ptr<VmtDoc> source = VmtFromKeyValues(*vmtKeyValues);
    DeleteKeyValues(vmtKeyValues);
    Material* material = backend_->materials().create(materialName, std::move(source));
    return material ? material->GetQueueFriendlyVersion() : backend_->materials().errorMaterial();
}

IMaterial* MaterialSystem::FindMaterial(char const* materialName, const char* textureGroupName, bool complain, const char*) {
    return backend_ ? backend_->materials().find(materialName, textureGroupName ? textureGroupName : "", complain) : nullptr;
}

IMaterial* MaterialSystem::FindMaterialEx(char const* materialName, const char* textureGroupName, int context, bool complain, const char*) {
    constexpr int kOnAModel = 1;
    return backend_ ? backend_->materials().find(materialName, textureGroupName ? textureGroupName : "", complain, G64_LOAD, context == kOnAModel) : nullptr;
}

bool MaterialSystem::IsMaterialLoaded(char const* materialName) { return backend_ && backend_->materials().isLoaded(materialName); }
MaterialHandle_t MaterialSystem::FirstMaterial() const { return backend_ ? backend_->materials().first() : kInvalidMaterial; }
MaterialHandle_t MaterialSystem::NextMaterial(MaterialHandle_t handle) const { return backend_ ? backend_->materials().next(static_cast<MaterialHandle>(handle)) : kInvalidMaterial; }
MaterialHandle_t MaterialSystem::InvalidMaterial() const { return kInvalidMaterial; }
IMaterial* MaterialSystem::GetMaterial(MaterialHandle_t handle) const { return backend_ ? backend_->materials().at(static_cast<MaterialHandle>(handle)) : nullptr; }
int MaterialSystem::GetNumMaterials() const { return backend_ ? static_cast<int>(backend_->materials().count()) : 0; }

// ---- textures

void MaterialSystem::SetAsyncTextureLoadCache(void*) {}

ITexture* MaterialSystem::FindTexture(char const* textureName, const char* textureGroupName, bool, int additionalCreationFlags) {
    if (!live()) {
        Warn("Texture %s asked for before the device exists\n", textureName ? textureName : "");
        return nullptr;
    }
    return live()->textures().services().find(textureName, textureGroupName ? textureGroupName : "", additionalCreationFlags);
}

bool MaterialSystem::IsTextureLoaded(char const* textureName) const { return live() && live()->textures().isLoaded(textureName); }
bool MaterialSystem::TextureExistsByName(const char* name) { return tail_ && tail_->textureExistsByName(name); }

ITexture* MaterialSystem::CreateProceduralTexture(const char* textureName, const char* textureGroupName, int width, int height, ImageFormat format,
                                                  int flags) {
    ITexture* texture = live() ? live()->textures().createProcedural(textureName, textureGroupName ? textureGroupName : kProceduralGroup, width,
                                                                     height, format, static_cast<uint32_t>(flags))
                               : nullptr;
    if (!texture)
        Warn("Procedural texture %s (%dx%d, format %d) not made%s\n", textureName ? textureName : "", width, height, static_cast<int>(format),
             live() ? "" : ": no device yet");
    return texture;
}

ITexture* MaterialSystem::CreateTextureFromBits(int width, int height, int mips, ImageFormat format, int srcBufferSize, byte* srcBits) {
    return CreateNamedTextureFromBitsEx("", kProceduralGroup, width, height, mips, format, srcBufferSize, srcBits, 0);
}

ITexture* MaterialSystem::CreateNamedTextureFromBitsEx(const char* name, const char* textureGroupName, int width, int height, int mips, ImageFormat format,
                                                       int srcBufferSize, byte* srcBits, int flags) {
    return live() ? live()->textures().createFromBits(name, textureGroupName ? textureGroupName : kProceduralGroup, width, height, mips, format,
                                                          srcBits, static_cast<size_t>(srcBufferSize), static_cast<uint32_t>(flags))
                    : nullptr;
}

void MaterialSystem::BeginRenderTargetAllocation() {}
void MaterialSystem::EndRenderTargetAllocation() {}

ITexture* MaterialSystem::CreateRenderTargetTexture(int width, int height, RenderTargetSizeMode_t sizeMode, ImageFormat format, MaterialRenderTargetDepth_t depth) {
    static std::atomic<int> counter{0};
    const std::string name = "_rt_anonymous_" + std::to_string(counter.fetch_add(1));
    return CreateNamedRenderTargetTextureEx(name.c_str(), width, height, sizeMode, format, depth, kClampFlags, 0);
}

ITexture* MaterialSystem::CreateNamedRenderTargetTextureEx(const char* name, int width, int height, RenderTargetSizeMode_t sizeMode, ImageFormat format,
                                                           MaterialRenderTargetDepth_t depth, unsigned int textureFlags, unsigned int renderTargetFlags) {
    if (!live()) return nullptr;
    // Stock's name for a target without one, and its lookup: the name first, then what the name is an alias of (0x4D5B0).
    static int unnamed = 0;
    std::string known = name ? name : "__render_target_" + std::to_string(unnamed++);
    if (name && live()->textures().isLoaded(name)) known = live()->textures().realName(name);
    RenderTargetRequest request;
    request.width = width;
    request.height = height;
    request.sizeMode = sizeMode;
    // 0x3E816: with float HDR a target for HDR has a float format, whatever was asked for.
    const bool floatHdr = (renderTargetFlags & CREATERENDERTARGETFLAGS_HDR) != 0 && hardware_ && hardware_->GetHDRType() == HDR_TYPE_FLOAT;
    request.format = floatHdr ? IMAGE_FORMAT_RGBA16161616F : format;
    request.depthMode = depth;
    request.textureFlags = textureFlags;
    request.renderTargetFlags = renderTargetFlags;
    return live()->createRenderTarget(known.c_str(), kRenderTargetGroup, request);
}

ITexture* MaterialSystem::CreateNamedRenderTargetTexture(const char* name, int width, int height, RenderTargetSizeMode_t sizeMode, ImageFormat format,
                                                         MaterialRenderTargetDepth_t depth, bool clampTexCoords, bool autoMipMap) {
    const unsigned flags = clampTexCoords ? kClampFlags : 0;
    const unsigned renderTargetFlags = autoMipMap ? CREATERENDERTARGETFLAGS_AUTOMIPMAP : 0;
    return CreateNamedRenderTargetTextureEx(name, width, height, sizeMode, format, depth, flags, renderTargetFlags);
}

ITexture* MaterialSystem::CreateNamedRenderTargetTextureEx2(const char* name, int width, int height, RenderTargetSizeMode_t sizeMode, ImageFormat format,
                                                            MaterialRenderTargetDepth_t depth, unsigned int textureFlags, unsigned int renderTargetFlags) {
    return CreateNamedRenderTargetTextureEx(name, width, height, sizeMode, format, depth, textureFlags, renderTargetFlags);
}

void MaterialSystem::AddTextureAlias(const char* alias, const char* realName) { textureNames_.setAlias(g64tex::TextureSystem::normalizeName(alias), realName); }
void MaterialSystem::RemoveTextureAlias(const char* alias) { textureNames_.removeAlias(g64tex::TextureSystem::normalizeName(alias)); }
void MaterialSystem::SetExcludedTextures(const char*) { G64_UNIMPLEMENTED(); }
void MaterialSystem::UpdateExcludedTextures() { G64_UNIMPLEMENTED(); }
bool MaterialSystem::SupportsShadowDepthTextures() { return api_ && api_->SupportsShadowDepthTextures(); }
ImageFormat MaterialSystem::GetShadowDepthTextureFormat() { return api_ ? api_->GetShadowDepthTextureFormat() : IMAGE_FORMAT_UNKNOWN; }
bool MaterialSystem::SupportsFetch4() { return hardware_ && hardware_->SupportsFetch4(); }
bool MaterialSystem::SupportsCSAAMode(int numSamples, int qualityLevel) { return api_ && api_->SupportsCSAAMode(numSamples, qualityLevel); }
ImageFormat MaterialSystem::GetNullTextureFormat() { return api_ ? api_->GetNullTextureFormat() : IMAGE_FORMAT_UNKNOWN; }

// ---- lightmaps

// As stock (0x29080): after the pages and the layout start over, every material's lightmap page range and white-lightmap mark are
// reset (0x2e5e0) and every material is numbered in dictionary order (0x2d140). The engine sorts the world's surfaces by that
// number before it allocates, so the surfaces of one material come together. With every material at 0 the sort kept them
// apart and each change of material started a sort id of its own: 25067 on rp_paralake_city_v6 against stock's 2943.
void MaterialSystem::BeginLightmapAllocation() {
    if (!backend_) return;
    textureNames_.setLightmapPages(0);
    backend_->lightmapSystem().beginAllocation();
    constexpr int kNoPageYet = 9999;
    int enumerationId = 0;
    forEachMaterial([](Material& material, void* context) {
        material.SetMinLightmapPageID(kNoPageYet);
        material.SetMaxLightmapPageID(-kNoPageYet);
        material.SetNeedsWhiteLightmap(false);
        material.SetEnumerationID((*static_cast<int*>(context))++);
    }, &enumerationId);
}
void MaterialSystem::EndLightmapAllocation() {
    if (!backend_) return;
    backend_->lightmapSystem().endAllocation();
    textureNames_.setLightmapPages(backend_->lightmapSystem().pageCount());
}

int MaterialSystem::AllocateLightmap(int width, int height, int offsetIntoLightmapPage[2], IMaterial* material) {
    return backend_ ? backend_->lightmapSystem().allocate(width, height, offsetIntoLightmapPage, material) : -1;
}

int MaterialSystem::AllocateWhiteLightmap(IMaterial* material) { return backend_ ? backend_->lightmapSystem().allocateWhite(material) : -1; }

void MaterialSystem::UpdateLightmap(int lightmapPageId, int lightmapSize[2], int offsetIntoLightmapPage[2], float* floatImage, float* floatImageBump1,
                                    float* floatImageBump2, float* floatImageBump3) {
    if (backend_) backend_->lightmapSystem().update(lightmapPageId, lightmapSize, offsetIntoLightmapPage, floatImage, floatImageBump1, floatImageBump2, floatImageBump3);
}

int MaterialSystem::GetNumSortIDs() { return backend_ ? backend_->lightmapSystem().sortIdCount() : 0; }
void MaterialSystem::GetSortInfo(MaterialSystem_SortInfo_t* sortInfoArray) { if (backend_) backend_->lightmapSystem().sortInfo(sortInfoArray); }

void MaterialSystem::GetLightmapPageSize(int lightmap, int* width, int* height) const {
    *width = *height = 0;
    if (backend_) backend_->lightmapSystem().pageSize(lightmap, *width, *height);
}

void MaterialSystem::ResetMaterialLightmapPageInfo() {
    constexpr int kNoPageMin = 9999;
    constexpr int kNoPageMax = -9999;
    forEachMaterial(
        [](Material& material, void*) {
            material.SetMinLightmapPageID(kNoPageMin);
            material.SetMaxLightmapPageID(kNoPageMax);
            material.SetNeedsWhiteLightmap(false);
        },
        nullptr);
}

void MaterialSystem::BeginUpdateLightmaps() { if (backend_) backend_->lightmapSystem().beginUpdate(); }
void MaterialSystem::EndUpdateLightmaps() { if (backend_) backend_->lightmapSystem().endUpdate(); }

int MaterialSystem::AllocateDynamicLightmap(int lightmapSize[2], int* outOffsetIntoPage, int frameId) {
    return backend_ ? backend_->lightmapSystem().allocateDynamic(lightmapSize, outOffsetIntoPage, frameId) : -1;
}

// ---- the GMod-only slots

void MaterialSystem::FlushIfRenderQueueTooLarge() { if (tail_) tail_->flushIfRenderQueueTooLarge(); }
bool MaterialSystem::IsMissing(const char* name) { return tail_ && tail_->isMissing(name); }
IMaterial* MaterialSystem::GetErrorMaterialRealTimeVersion() { return tail_ ? tail_->errorMaterialRealTimeVersion() : nullptr; }
void MaterialSystem::NoteMissing(const char* name) { if (tail_) tail_->noteMissing(name); }
// The game calls this when it has mounted or unmounted content: a texture nobody holds that was read before may be another file's now.
void MaterialSystem::ClearMissing(bool unloadUnreferenced) {
    if (live()) live()->textures().noteMount();
    if (tail_) tail_->clearMissing(unloadUnreferenced);
}
void MaterialSystem::SetFlag(bool value) { if (tail_) tail_->setFlag(value); }

// ---- IMaterialSystemInternal

// Stock: the current thread's render context answers. On the executor that is the immediate context; anywhere else, in a queued mode,
// it is the queued context's shadow of what the recorded commands will have set.
IMaterial* MaterialSystem::GetCurrentMaterial() {
    if (!live()) return nullptr;
    if (t_drawRun && t_drawRun->context) return t_drawRun->context->GetCurrentMaterial();
    if (live()->mode() == RenderMode::Immediate || (live()->queue() && live()->queue()->onExecutor())) return live()->immediateContext().GetCurrentMaterial();
    QueuedRenderContext* queued = live()->queuedContext();
    return queued ? queued->GetCurrentMaterial() : live()->immediateContext().GetCurrentMaterial();
}

int MaterialSystem::GetLightmapPage() { return lightmaps_ ? lightmaps_->currentPage() : LightmapPages::kInvalidPage; }

int MaterialSystem::GetLightmapWidth(int lightmap) const {
    int width = 0, height = 0;
    if (lightmaps_) lightmaps_->pageSize(lightmap, width, height);
    return width;
}

int MaterialSystem::GetLightmapHeight(int lightmap) const {
    int width = 0, height = 0;
    if (lightmaps_) lightmaps_->pageSize(lightmap, width, height);
    return height;
}

const char* MaterialSystem::textureName(ITexture* texture) { return reinterpret_cast<g64tex::gmod::ITexture*>(texture)->GetName(); }

void MaterialSystem::reflectivity(ITexture* texture, float& r, float& g, float& b) {
    const auto* front = g64tex::TextureFront::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture));
    if (front) front->reflectivity(r, g, b);
}

ITexture* MaterialSystem::defaultCubemap() { return defaultCubemaps_[hardware_ && hardware_->GetHDRType() != HDR_TYPE_NONE ? 1 : 0]; }

ITexture* MaterialSystem::GetLocalCubemap() {
    if (!live()) return nullptr;
    // A draw worker's shaders resolve env_cubemap against the state its slice set.
    if (t_drawRun && t_drawRun->context) return t_drawRun->context->GetLocalCubemap();
    if (live()->mode() == RenderMode::Immediate || (live()->queue() && live()->queue()->onExecutor())) return live()->immediateContext().GetLocalCubemap();
    QueuedRenderContext* queued = live()->queuedContext();
    return queued ? queued->GetLocalCubemap() : live()->immediateContext().GetLocalCubemap();
}
void MaterialSystem::ForceDepthFuncEquals(bool enable) { if (api_) api_->ForceDepthFuncEquals(enable); }
MaterialHeightClipMode_t MaterialSystem::GetHeightClipMode() { return heightClip_; }
void MaterialSystem::AddMaterialToMaterialList(IMaterialInternal*) {}
void MaterialSystem::RemoveMaterial(IMaterialInternal*) {}
void MaterialSystem::RemoveMaterialSubRect(IMaterialInternal*) {}
bool MaterialSystem::InFlashlightMode() const { return util_ && util_->InFlashlightMode(); }
bool MaterialSystem::CanUseEditorMaterials() const { return editorMaterials_; }
const char* MaterialSystem::GetForcedTextureLoadPathID() { return nullptr; }
ICallQueue* MaterialSystem::GetRenderCallQueue() { return nullptr; }
void MaterialSystem::UnbindMaterial(IMaterial*) { G64_UNIMPLEMENTED(); }
unsigned long MaterialSystem::GetRenderThreadId() const { return live() && live()->queue() ? live()->queue()->nativeThreadId() : 0; }
bool MaterialSystem::DetermineProxyReplacements(IMaterialInternal*, KeyValues*, KeyValues*) { G64_UNIMPLEMENTED(); return false; }

}   // namespace g64ms
