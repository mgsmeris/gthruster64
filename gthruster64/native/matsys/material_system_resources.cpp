// The resource slots of the material system: materials, textures, render targets, lightmaps, the GMod-only tail and the
// internal slots. Each forwards to the piece that owns the thing.
#include "material_system.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

#include "ifilelist.h"

#include "console.h"
#include "diag.h"
#include "key_values_bridge.h"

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

std::string lowered(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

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
    void reloadTexture(const char*) override { system_.ReloadTextures(); }
    void dumpMaterials(bool) override { system_.DebugPrintUsedMaterials(nullptr, true); }
    void dumpTextures() override { system_.DebugPrintUsedTextures(); }
    bool hdrEnabled() override { return false; }
    int hwMorphMemoryBytes() override { return system_.backend() ? system_.backend()->morphs().hardwareMemoryBytes() : 0; }
    void resetTextureLodOverrides() override {}
    void saveTextureLodOverrides() override {}

    MaterialSystem& system_;
    MaterialConsole console_;
};

int MaterialSystem::consoleInt(const char* name, int fallback) const {
    const ConVar* var = console_ ? console_->console().find(name) : nullptr;
    return var ? var->getInt() : fallback;
}

float MaterialSystem::consoleFloat(const char* name, float fallback) const {
    const ConVar* var = console_ ? console_->console().find(name) : nullptr;
    return var ? var->getFloat() : fallback;
}

MaterialSystem::MaterialSystem() = default;
MaterialSystem::~MaterialSystem() = default;   // here, where SystemConsole is complete

void MaterialSystem::registerConsole() {
    if (!cvar_ || console_) return;
    ConVar::setCvar(cvar_);
    console_ = std::make_unique<SystemConsole>(*this);
    console_->console().registerAll(cvar_);
}

std::string MaterialSystem::resolveAlias(const char* name) const {
    const auto found = textureAliases_.find(lowered(name));
    return found == textureAliases_.end() ? std::string(name) : found->second;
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
    if (backend_) Warn("%zu textures\n", backend_->textures().textureCount());
}

void MaterialSystem::ToggleSuppressMaterial(char const*) {}
void MaterialSystem::ToggleDebugMaterial(char const*) {}
bool MaterialSystem::UsingFastClipping() { return hardware_ && hardware_->UseFastClipping(); }
int MaterialSystem::StencilBufferBits() { return hardware_ ? hardware_->StencilBufferBits() : 0; }

// ---- materials
// The calls that uncache, precache or reload materials in bulk first wait for the render queue, as stock Lock() does in queued
// mode: the render thread reads a material's vars and shader state while it draws the frames in flight.

void MaterialSystem::UncacheAllMaterials() {
    waitForRenderQueue();
    forEachMaterial(
        [](Material& material, void*) {
            material.cancelLoad();
            material.Uncache(false);
        },
        nullptr);
}

void MaterialSystem::UncacheUnusedMaterials(bool recomputeStateSnapshots) {
    struct Request {
        bool recompute;
    } request{recomputeStateSnapshots};
    waitForRenderQueue();
    forEachMaterial(
        [](Material& material, void* context) {
            if (material.GetReferenceCount() > 0) return;
            material.cancelLoad();   // a prefetch nobody used is taken back, not run here only to be dropped
            material.Uncache(static_cast<Request*>(context)->recompute);
        },
        &request);
}

// Every material in use is complete when this returns. The load jobs are queued for all of them first, so that they run side by side
// on the workers, and then each is waited for.
void MaterialSystem::CacheUsedMaterials() {
    waitForRenderQueue();
    forEachMaterial([](Material& material, void*) { if (material.GetReferenceCount() > 0) material.requestLoad(G64_LOAD); }, nullptr);
    forEachMaterial([](Material& material, void*) { if (material.GetReferenceCount() > 0) material.Precache(); }, nullptr);
}

void MaterialSystem::ReloadTextures() {
    if (backend_) backend_->textures().releaseUnusedHandles();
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

IMaterial* MaterialSystem::FindMaterialEx(char const* materialName, const char* textureGroupName, int, bool complain, const char* complainPrefix) {
    return FindMaterial(materialName, textureGroupName, complain, complainPrefix);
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
    if (!backend_) return nullptr;
    return backend_->textures().services().load(resolveAlias(textureName).c_str(), textureGroupName ? textureGroupName : "",
                                                additionalCreationFlags);
}

bool MaterialSystem::IsTextureLoaded(char const* textureName) const { return backend_ && backend_->textures().isLoaded(resolveAlias(textureName).c_str()); }
bool MaterialSystem::TextureExistsByName(const char* name) { return tail_ && tail_->textureExistsByName(name); }

ITexture* MaterialSystem::CreateProceduralTexture(const char* textureName, const char* textureGroupName, int width, int height, ImageFormat format,
                                                  int flags) {
    return backend_ ? backend_->textures().createProcedural(textureName, textureGroupName ? textureGroupName : kProceduralGroup, width, height,
                                                                  format, static_cast<uint32_t>(flags))
                    : nullptr;
}

ITexture* MaterialSystem::CreateTextureFromBits(int width, int height, int mips, ImageFormat format, int srcBufferSize, byte* srcBits) {
    return CreateNamedTextureFromBitsEx("", kProceduralGroup, width, height, mips, format, srcBufferSize, srcBits, 0);
}

ITexture* MaterialSystem::CreateNamedTextureFromBitsEx(const char* name, const char* textureGroupName, int width, int height, int mips, ImageFormat format,
                                                       int srcBufferSize, byte* srcBits, int flags) {
    return backend_ ? backend_->textures().createFromBits(name, textureGroupName ? textureGroupName : kProceduralGroup, width, height, mips, format,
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
    if (!backend_) return nullptr;
    RenderTargetRequest request;
    request.width = width;
    request.height = height;
    request.sizeMode = sizeMode;
    request.format = format;
    request.depthMode = depth;
    request.textureFlags = textureFlags;
    request.renderTargetFlags = renderTargetFlags;
    return backend_->textures().createRenderTarget(name, kRenderTargetGroup, request);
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

void MaterialSystem::AddTextureAlias(const char* alias, const char* realName) { textureAliases_[lowered(alias)] = realName; }
void MaterialSystem::RemoveTextureAlias(const char* alias) { textureAliases_.erase(lowered(alias)); }
void MaterialSystem::SetExcludedTextures(const char*) {}
void MaterialSystem::UpdateExcludedTextures() {}
bool MaterialSystem::SupportsShadowDepthTextures() { return api_ && api_->SupportsShadowDepthTextures(); }
ImageFormat MaterialSystem::GetShadowDepthTextureFormat() { return api_ ? api_->GetShadowDepthTextureFormat() : IMAGE_FORMAT_UNKNOWN; }
bool MaterialSystem::SupportsFetch4() { return hardware_ && hardware_->SupportsFetch4(); }
bool MaterialSystem::SupportsCSAAMode(int, int) { return false; }
ImageFormat MaterialSystem::GetNullTextureFormat() { return api_ ? api_->GetNullTextureFormat() : IMAGE_FORMAT_UNKNOWN; }

// ---- lightmaps

void MaterialSystem::BeginLightmapAllocation() { if (backend_) backend_->lightmapSystem().beginAllocation(); }
void MaterialSystem::EndLightmapAllocation() { if (backend_) backend_->lightmapSystem().endAllocation(); }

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

void MaterialSystem::BeginUpdateLightmaps() {}
void MaterialSystem::EndUpdateLightmaps() {}

int MaterialSystem::AllocateDynamicLightmap(int lightmapSize[2], int* outOffsetIntoPage, int frameId) {
    return backend_ ? backend_->lightmapSystem().allocateDynamic(lightmapSize, outOffsetIntoPage, frameId) : -1;
}

// ---- the GMod-only slots

void MaterialSystem::FlushIfRenderQueueTooLarge() { if (tail_) tail_->flushIfRenderQueueTooLarge(); }
bool MaterialSystem::IsMissing(const char* name) { return tail_ && tail_->isMissing(name); }
IMaterial* MaterialSystem::GetErrorMaterialRealTimeVersion() { return tail_ ? tail_->errorMaterialRealTimeVersion() : nullptr; }
void MaterialSystem::NoteMissing(const char* name) { if (tail_) tail_->noteMissing(name); }
void MaterialSystem::ClearMissing(bool unloadUnreferenced) { if (tail_) tail_->clearMissing(unloadUnreferenced); }
void MaterialSystem::SetFlag(bool value) { if (tail_) tail_->setFlag(value); }

// ---- IMaterialSystemInternal

// Stock: the current thread's render context answers. On the executor that is the immediate context; anywhere else, in a queued mode,
// it is the queued context's shadow of what the recorded commands will have set.
IMaterial* MaterialSystem::GetCurrentMaterial() {
    if (!backend_) return nullptr;
    if (backend_->mode() == RenderMode::Immediate || (backend_->queue() && backend_->queue()->onExecutor())) return backend_->immediateContext().GetCurrentMaterial();
    QueuedRenderContext* queued = backend_->queuedContext();
    return queued ? queued->GetCurrentMaterial() : backend_->immediateContext().GetCurrentMaterial();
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

ITexture* MaterialSystem::GetLocalCubemap() {
    if (!backend_) return nullptr;
    if (backend_->mode() == RenderMode::Immediate || (backend_->queue() && backend_->queue()->onExecutor())) return backend_->immediateContext().GetLocalCubemap();
    QueuedRenderContext* queued = backend_->queuedContext();
    return queued ? queued->GetLocalCubemap() : backend_->immediateContext().GetLocalCubemap();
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
void MaterialSystem::UnbindMaterial(IMaterial*) {}
unsigned long MaterialSystem::GetRenderThreadId() const { return backend_ && backend_->queue() ? backend_->queue()->nativeThreadId() : 0; }
bool MaterialSystem::DetermineProxyReplacements(IMaterialInternal*, KeyValues*, KeyValues*) { return false; }

}   // namespace g64ms
