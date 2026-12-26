#include "shader_system.h"

#include <cstring>
#include <cstdio>
#include <mutex>
#include <utility>

#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "shaderapi/ishaderapi.h"
#include "shaderapi/ishadershadow.h"

#include "diag.h"
#include "material_var.h"
#include "shader_util.h"

extern "C" bool Sa12StockVertexTextures(bool on);

namespace g64ms {

namespace {

constexpr const char* kShaderSystemInterface = "ShaderSystem002";
constexpr const char* kHardwareConfigInterface = "MaterialSystemHardwareConfig012";
constexpr const char* kSystemConfigInterface = "VMaterialSystemConfig002";
constexpr int kNoSampler = -1;
constexpr const char* kLocalCubemapName = "env_cubemap";   // the map's local cubemap, bound by the shader at draw time
constexpr const char* kEnvmapParam = "$envmap";            // declared as a texture, loaded by the shaders with LoadCubeMap
constexpr const char* kHdrSuffix = ".hdr";
constexpr const char* kDefaultCubemap = "engine/defaultcubemap";
constexpr int kFlagsParam = 0;                             // $flags
constexpr int kFlags2Param = 2;                            // $flags2; the shaders' standard parameter order (shaderlib BaseShader.h)

// The standard parameters every CBaseShader declares first (ShaderMaterialVars_t).
constexpr size_t kColorParam = 4;
constexpr size_t kAlphaParam = 5;
// The modulation combination bits a shader is drawn with (IShader::ComputeModulationFlags).
constexpr int kModulationColor = 1;
constexpr int kModulationAlpha = 2;
constexpr int kModulationFlashlight = 4;
constexpr int kModulationBakedLighting = 8;
constexpr int kModulationEditor = 16;
constexpr int kCombinationFlags2 = MATERIAL_VAR2_USE_FLASHLIGHT | MATERIAL_VAR2_USE_FIXED_FUNCTION_BAKED_LIGHTING | MATERIAL_VAR2_USE_EDITOR;

constexpr VMatrix kIdentityMatrix = {{{1.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f}}};

// What stock CShaderSystem::InitShaderParameters does after the shader's InitShaderParams (RVA 0x49430): $color and
// $alpha default to opaque white, and every parameter still undefined gets the plain value of its type. Textures and
// strings stay undefined, so a shader loads only what the material names.
void applyParamDefaults(const ShaderDef& def, IMaterialVar** params) {
    if (!params[kColorParam]->IsDefined()) params[kColorParam]->SetVecValue3(1.0f, 1.0f, 1.0f);
    if (!params[kAlphaParam]->IsDefined()) params[kAlphaParam]->SetFloatValue(1.0f);
    for (size_t index = def.params.size(); index-- > 0;) {
        IMaterialVar* var = params[index];
        if (var->IsDefined()) continue;
        switch (def.params[index].type) {
        case ShaderParamType::Integer:
        case ShaderParamType::Bool: var->SetIntValue(0); break;
        case ShaderParamType::Color: var->SetVecValue3(1.0f, 1.0f, 1.0f); break;
        case ShaderParamType::Vec2: var->SetVecValue2(0.0f, 0.0f); break;
        case ShaderParamType::Vec3: var->SetVecValue3(0.0f, 0.0f, 0.0f); break;
        case ShaderParamType::Vec4: var->SetVecValue4(0.0f, 0.0f, 0.0f, 0.0f); break;
        case ShaderParamType::Float: var->SetFloatValue(0.0f); break;
        case ShaderParamType::FourCC: var->SetFourCCValue(0, nullptr); break;
        case ShaderParamType::Matrix:
        case ShaderParamType::Matrix4x2: var->SetMatrixValue(kIdentityMatrix); break;
        case ShaderParamType::Material: var->SetMaterialValue(nullptr); break;
        case ShaderParamType::Texture:
        case ShaderParamType::EnvMap:
        case ShaderParamType::String: break;
        }
    }
}

struct EntryLock {
    explicit EntryLock(SRWLOCK& lock) : lock_(lock) { AcquireSRWLockExclusive(&lock_); }
    ~EntryLock() { ReleaseSRWLockExclusive(&lock_); }
    EntryLock(const EntryLock&) = delete;
    EntryLock& operator=(const EntryLock&) = delete;

private:
    SRWLOCK& lock_;
};

// Where this thread's draw collects the textures its shader takes handles of, while it builds its per-material cache. The cache
// keeps the handles (a command buffer built once), so the draws after it bind them without asking: ShaderSystem marks them bound
// for the streaming itself, the same on every thread, whether this thread's cache is new or not.
thread_local std::vector<ITexture*>* t_boundTextures = nullptr;

struct BoundTextureCapture {
    explicit BoundTextureCapture(std::vector<ITexture*>* into) {
        if (into) into->clear();
        t_boundTextures = into;
    }
    ~BoundTextureCapture() { t_boundTextures = nullptr; }
    BoundTextureCapture(const BoundTextureCapture&) = delete;
    BoundTextureCapture& operator=(const BoundTextureCapture&) = delete;
};

// The shaders flex on the graphics card (HasFastVertexTextures), which stock's never do as its renderer answers no on every card
// (shaderapidx9.dll 0x41B0). What they write into a material's variables and its vertex format under that answer is seen by the game, so both
// are made with stock's.
class StockCaps {
public:
    StockCaps() : before_(Sa12StockVertexTextures(true)) {}
    ~StockCaps() { Sa12StockVertexTextures(before_); }
    StockCaps(const StockCaps&) = delete;
    StockCaps& operator=(const StockCaps&) = delete;

private:
    const bool before_;
};

// The third texture coordinate, of three components: only the shaders of decals ask for it, and only with fast vertex textures.
const VertexFormat_t kFlexedDecalCoord = VERTEX_TEXCOORD_SIZE(2, 3), kThirdCoord = VERTEX_TEXCOORD_SIZE(2, 7);

// The one shader that asks for the bones ($flags2) only with fast vertex textures (stdshader_dx9.dll 0x20060). Its flexed passes need them,
// though the material says it does not skin.
constexpr char kSkinsWhenFlexed[] = "DecalModulate";

bool rebuildsContext(const CBasePerMaterialContextData* context) { return !context || context->m_bMaterialVarsChanged; }

// The factory has no user pointer, so the system that serves it is found here.
struct FactoryTarget {
    void* shaderSystem = nullptr;
    void* hardwareConfig = nullptr;
    void* systemConfig = nullptr;
    CreateInterfaceFn parent = nullptr;
};
FactoryTarget g_factoryTarget;

void* serveOwnInterface(const char* name) {
    if (!_stricmp(name, kShaderSystemInterface)) return g_factoryTarget.shaderSystem;
    if (!_stricmp(name, kHardwareConfigInterface)) return g_factoryTarget.hardwareConfig;
    if (!_stricmp(name, kSystemConfigInterface)) return g_factoryTarget.systemConfig;
    return nullptr;
}

void* serveInterface(const char* name, int* returnCode) {
    void* const found = serveOwnInterface(name);
    if (!found && g_factoryTarget.parent) return g_factoryTarget.parent(name, returnCode);
    if (returnCode) *returnCode = found ? 0 : 1;
    return found;
}

// The factories of the draw slots' DLL copies: the same, but ShaderSystem002 is the slot's own face.
void* g_slotFaces[kDrawSlots] = {};

template <int Slot>
void* serveSlotInterface(const char* name, int* returnCode) {
    if (!_stricmp(name, kShaderSystemInterface)) {
        if (returnCode) *returnCode = 0;
        return g_slotFaces[Slot];
    }
    return serveInterface(name, returnCode);
}

template <int... Slots>
constexpr std::array<CreateInterfaceFn, sizeof...(Slots)> slotFactories(std::integer_sequence<int, Slots...>) {
    return {&serveSlotInterface<Slots>...};
}
constexpr std::array<CreateInterfaceFn, kDrawSlots> kSlotFactories = slotFactories(std::make_integer_sequence<int, kDrawSlots>{});

std::wstring fileStem(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    const size_t dot = name.find_last_of(L'.');
    return dot == std::wstring::npos ? name : name.substr(0, dot);
}

// A copy of `source` at `target`, written again when the file there differs in size (a game update).
bool copyModule(const std::wstring& source, const std::wstring& target) {
    WIN32_FILE_ATTRIBUTE_DATA from{}, to{};
    if (!GetFileAttributesExW(source.c_str(), GetFileExInfoStandard, &from)) return false;
    if (GetFileAttributesExW(target.c_str(), GetFileExInfoStandard, &to) && to.nFileSizeLow == from.nFileSizeLow &&
        to.nFileSizeHigh == from.nFileSizeHigh && CompareFileTime(&to.ftLastWriteTime, &from.ftLastWriteTime) == 0)
        return true;
    return CopyFileW(source.c_str(), target.c_str(), FALSE) != 0;
}

}   // namespace

// What a shader is doing right now: snapshotting a group (shadow pass) or drawing one (dynamic pass).
struct ShaderSystem::ActiveGroup {
    SnapshotGroup* group = nullptr;
    int pass = 0;
    bool snapshotting = false;
};

// A worker's draw slot: its copies of the shader DLLs, the API they draw through and what its shaders are drawing.
struct ShaderSystem::DrawSlot {
    IShaderAPI* api = nullptr;
    const ShaderUtil* localCubemapSource = nullptr;
    std::unique_ptr<SystemFace> face;
    std::vector<std::unique_ptr<ShaderDll>> dlls;
    std::unordered_map<const IShader*, IShader*> shaders;   // the original DLLs' shader to the copy's
    ActiveGroup active;
    std::atomic<uint64_t> passes{0};
    // The slot's own shader caches (CBasePerMaterialContextData) by group: a shader writes into its cache when it draws (it builds it
    // again while m_bMaterialVarsChanged is set), so a worker never shares one. The lock is for releaseMaterial, on another thread.
    struct Context {
        CBasePerMaterialContextData* data = nullptr;
        uint32_t changeId = 0;   // the material's change id the cache was last drawn with
        std::vector<ITexture*> textures;   // what the draw that built it bound (SnapshotGroup::contextTextures)
    };
    std::vector<ITexture*> boundTextures;   // the worker's draw in progress collects into this
    std::mutex contextsLock;
    std::unordered_map<const SnapshotGroup*, Context> contexts;
    // The shaders whose copy has run InitShaderParams: GMod's shaders fill the vars layout their draws read (the indices of their
    // parameters) in a static there, not in each draw. Written by prepareDrawSlots between runs, read by the worker in a run.
    std::unordered_set<const IShader*> prepared;

    // The caches go through the copy that made them, which is still loaded here.
    ~DrawSlot() {
        for (const auto& entry : contexts) delete entry.second.data;
    }
};

class ShaderSystem::SystemFace final : public IShaderSystem {
public:
    SystemFace(ShaderSystem& owner, int slot) : owner_(owner), slot_(slot) {}

    ShaderApiTextureHandle GetShaderAPITextureBindHandle(ITexture* texture, int frame, int channel) override {
        return owner_.textureHandle(slot_, texture, frame, channel);
    }
    void BindTextureTwoSamplers(int sampler1, int sampler2, ITexture* texture, int frame) override {
        if (!texture) return;
        IShaderAPI& api = owner_.slotApi(slot_);
        api.BindTexture(static_cast<Sampler_t>(sampler1), owner_.textureHandle(slot_, texture, frame, 0));
        if (sampler2 != kNoSampler)
            api.BindTexture(static_cast<Sampler_t>(sampler2), owner_.textureHandle(slot_, texture, frame, 1));
    }
    void BindTexture(int sampler, ITexture* texture, int frame) override {
        BindTextureTwoSamplers(sampler, kNoSampler, texture, frame);
    }
    void TakeSnapshot() override {
        if (slot_ == 0) owner_.takeSnapshot();
        else if (inDrawRun()) drawRunHazard("a snapshot taken while drawing");
    }
    void DrawSnapshot(bool makeActualDrawCall) override { owner_.drawSnapshot(slot_, makeActualDrawCall); }
    bool IsUsingGraphics() const override { return true; }
    bool CanUseEditorMaterials() const override { return false; }

private:
    ShaderSystem& owner_;
    const int slot_;
};

class ShaderSystem::InitFace final : public IShaderInit {
public:
    explicit InitFace(ShaderSystem& owner) : owner_(owner) {}

    void LoadTexture(IMaterialVar* textureVar, const char* textureGroup, int additionalCreationFlags) override {
        if (!textureVar || !textureVar->IsDefined() || textureVar->type() == MATERIAL_VAR_TYPE_TEXTURE) return;
        textureVar->SetTextureValue(owner_.textures_->load(textureVar->GetStringValue(), textureGroup, additionalCreationFlags));
    }
    void LoadBumpMap(IMaterialVar* textureVar, const char* textureGroup) override {
        LoadTexture(textureVar, textureGroup, kNormalMapFlag);
    }
    void LoadCubeMap(IMaterialVar** params, IMaterialVar* textureVar, int additionalCreationFlags) override {
        if (!textureVar || !textureVar->IsDefined() || textureVar->type() == MATERIAL_VAR_TYPE_TEXTURE) return;
        const char* name = textureVar->GetStringValue();
        if (!_stricmp(name, kLocalCubemapName)) {
            // Stock (materialsystem.dll 0x49FE0): the marker texture, bound as the context's local cubemap, and the flag the
            // engine reads to know the material wants one.
            textureVar->SetTextureValue(kLocalCubemapTexture);
            if (IMaterialVar* flags2 = params ? params[kFlags2Param] : nullptr) flags2->SetIntValue(flags2->GetIntValueInternal() | MATERIAL_VAR2_USES_ENV_CUBEMAP);
            return;
        }
        ITexture* cubemap = owner_.textures_->loadCubeMap(owner_.cubemapFile(name).c_str(), additionalCreationFlags);
        if (!owner_.textures_->awaitHeader(cubemap)) {
            owner_.textures_->release(cubemap);
            cubemap = owner_.textures_->loadCubeMap(owner_.cubemapFile(kDefaultCubemap).c_str(), additionalCreationFlags);
        }
        textureVar->SetTextureValue(cubemap);
    }

private:
    static constexpr int kNormalMapFlag = 0x80;   // TEXTUREFLAGS_NORMAL, the only creation flag a bump map adds
    ShaderSystem& owner_;
};

// For the copies' InitShaderInstance: the vars are not a material's, so nothing is loaded for them.
class ShaderSystem::NoLoads final : public IShaderInit {
public:
    void LoadTexture(IMaterialVar*, const char*, int) override {}
    void LoadBumpMap(IMaterialVar*, const char*) override {}
    void LoadCubeMap(IMaterialVar**, IMaterialVar*, int) override {}
};

ShaderSystem::ShaderSystem(IShaderAPI& api, IShaderShadow& shadow, TextureServices* textures, void* hardwareConfig,
                           void* systemConfig, CreateInterfaceFn parentFactory)
    : api_(api),
      shadow_(shadow),
      textures_(textures),
      hardwareConfig_(hardwareConfig),
      systemConfig_(systemConfig),
      parentFactory_(parentFactory),
      systemFace_(std::make_unique<SystemFace>(*this, 0)),
      initFace_(std::make_unique<InitFace>(*this)),
      active_(std::make_unique<ActiveGroup>()) {
    g_factoryTarget = {systemFace_.get(), hardwareConfig_, systemConfig_, parentFactory_};
    if (systemConfig_) supportFlashlight_.store(static_cast<const MaterialSystem_Config_t*>(systemConfig_)->m_bSupportFlashlight);
}

ShaderSystem::~ShaderSystem() {
    for (auto& slot : drawSlots_) slot.reset();
    dlls_.clear();
    g_factoryTarget = {};
    for (void*& face : g_slotFaces) face = nullptr;
}

CreateInterfaceFn ShaderSystem::factory() const { return &serveInterface; }
void* ShaderSystem::ownInterface(const char* name) const { return serveOwnInterface(name); }

bool ShaderSystem::loadShaderDll(const std::wstring& path, std::string& error) {
    std::unique_ptr<ShaderDll> dll = ShaderDll::load(path, factory(), error);
    if (!dll) return false;
    catalog_.add(*dll);
    dlls_.push_back(std::move(dll));
    dllPaths_.push_back(path);
    return true;
}

bool ShaderSystem::addDrawSlot(int index, IShaderAPI& api, const ShaderUtil& util, const std::wstring& folder, std::string& error) {
    if (index <= 0 || index >= kDrawSlots) {
        error = "no such draw slot";
        return false;
    }
    std::unique_ptr<DrawSlot>& slot = drawSlots_[static_cast<size_t>(index)];
    if (!slot) {
        auto made = std::make_unique<DrawSlot>();
        made->face = std::make_unique<SystemFace>(*this, index);
        g_slotFaces[index] = made->face.get();
        CreateDirectoryW(folder.c_str(), nullptr);
        for (size_t d = 0; d < dllPaths_.size(); ++d) {
            const std::wstring copy = folder + L"\\" + fileStem(dllPaths_[d]) + L"." + std::to_wstring(index) + L".dll";
            if (!copyModule(dllPaths_[d], copy)) {
                error = "cannot copy a shader DLL, error " + std::to_string(GetLastError());
                g_slotFaces[index] = nullptr;
                return false;
            }
            std::unique_ptr<ShaderDll> dll = ShaderDll::load(copy, kSlotFactories[static_cast<size_t>(index)], error, dlls_[d].get());
            if (!dll) {
                g_slotFaces[index] = nullptr;
                return false;
            }
            // The copy must be the same module: the same shaders in the same order, with the same parameters.
            const ShaderDll& original = *dlls_[d];
            bool same = dll->shaderCount() == original.shaderCount();
            for (int i = 0; same && i < original.shaderCount(); ++i) {
                const IShader* a = original.shader(i);
                const IShader* b = dll->shader(i);
                same = b && !strcmp(a->GetName(), b->GetName()) && a->GetNumParams() == b->GetNumParams() && a->GetFlags() == b->GetFlags();
                if (same) made->shaders[a] = dll->shader(i);
            }
            if (!same) {
                error = "a shader DLL copy registers other shaders than the original";
                g_slotFaces[index] = nullptr;
                return false;
            }
            made->dlls.push_back(std::move(dll));
        }
        slot = std::move(made);
    }
    slot->api = &api;
    slot->localCubemapSource = &util;
    slotsNeedPreparing_.store(true, std::memory_order_release);
    return true;
}

// The copies' InitShaderParams and InitShaderInstance run with vars of their own, at their types' defaults, never with a material's: what the
// draws need of them is what the shader keeps in its statics (color_projection's InitShaderInstance looks up the console variable its
// draw reads). They also set the draw statics of CBaseShader, so this runs only between runs.
void ShaderSystem::prepareDrawSlots() {
    if (!slotsNeedPreparing_.exchange(false, std::memory_order_acq_rel)) return;
    EntryLock lock(entryLock_);
    for (const auto& slot : drawSlots_) {
        if (!slot) continue;
        for (const IShader* original : usedShaders_) {
            if (slot->prepared.count(original)) continue;
            const auto mapped = slot->shaders.find(original);
            const ShaderDef* def = catalog_.find(original->GetName());
            if (mapped == slot->shaders.end() || !def) continue;
            std::vector<std::unique_ptr<MaterialVar>> vars;
            std::vector<IMaterialVar*> params;
            vars.reserve(def->params.size());
            for (const ShaderParamDef& param : def->params) {
                vars.push_back(std::make_unique<MaterialVar>(param.name, static_cast<uint16_t>(0), nullptr));
                params.push_back(vars.back().get());
            }
            if (params.empty()) continue;
            applyParamDefaults(*def, params.data());   // first: a shader warns on the console of a variable it needs and does not find
            mapped->second->InitShaderParams(params.data(), "");
            NoLoads noLoads;
            mapped->second->InitShaderInstance(params.data(), &noLoads, "", "");
            slot->prepared.insert(original);
        }
    }
}

IShaderAPI& ShaderSystem::slotApi(int slot) const { return slot == 0 ? api_ : *drawSlots_[static_cast<size_t>(slot)]->api; }

uint64_t ShaderSystem::passesDrawn() const {
    uint64_t passes = passesDrawn_;
    for (const auto& slot : drawSlots_)
        if (slot) passes += slot->passes.load(std::memory_order_relaxed);
    return passes;
}

ShaderApiTextureHandle ShaderSystem::textureHandle(int slot, ITexture* texture, int frame, int channel) {
    if (texture == kLocalCubemapTexture) {
        const ShaderUtil* source = slot == 0 ? localCubemapSource_ : drawSlots_[static_cast<size_t>(slot)]->localCubemapSource;
        if (const intptr_t bound = source ? source->localCubemap() : 0) return bound;
        texture = MaterialVar::StartingCubemap();   // nothing bound yet
    }
    if (!texture) return 0;
    if (t_boundTextures) t_boundTextures->push_back(texture);
    return textures_->apiHandle(texture, frame, channel);
}

// Three holds of the entry lock with the texture headers read between them, so that a draw on the render thread waits
// at most for one shader call of another thread's material, never for its file reads. The render state is handed to the
// material complete, in the last hold: a draw never sees one half built.
void ShaderSystem::initialiseMaterial(Material& material) {
    const ShaderDef* def = initialiseParams(material);
    if (!def) {
        material.setRenderState(std::make_unique<ShaderRenderState>());
        return;
    }
    IShader* shader = def->shader;
    IMaterialVar** params = material.GetShaderParams();

    const std::vector<ITexture*> headersRead = readTextureHeaders(*def, material);
    {
        EntryLock lock(entryLock_);
        shader->InitShaderInstance(params, initFace_.get(), material.GetName(), material.GetTextureGroupName());
    }
    for (ITexture* texture : headersRead) textures_->release(texture);   // the shader's own loads hold the ones it uses
    recomputeState(material);
}

// Stock 0x49290.
void ShaderSystem::recomputeState(Material& material) {
    const ShaderDef* def = material.shaderDef() ? catalog_.find(material.shaderDef()->name) : nullptr;
    if (!def) return;
    // Its caches go with the last reference, the material's or a recorded draw's.
    const std::shared_ptr<ShaderRenderState> state(new ShaderRenderState, [this](ShaderRenderState* gone) {
        releaseContexts(*gone);
        delete gone;
    });
    takeState(*def->shader, *state, material.GetShaderParams());
    material.setRenderState(state);   // outside the entry lock: the state it replaces may go here, and takes the lock for that
}

void ShaderSystem::takeState(IShader& shader, ShaderRenderState& taken, IMaterialVar** params) {
    EntryLock lock(entryLock_);
    const auto* hardware = static_cast<const IMaterialSystemHardwareConfig*>(hardwareConfig_);
    taken.skins = hardware && hardware->HasFastVertexTextures() && !_stricmp(shader.GetName(), kSkinsWhenFlexed);
    buildGroup(shader, taken, 0, params);
    const SnapshotGroup& base = taken.groups[0];
    // As stock (0x492F1): the first pass tells what the material is, one of the two at most.
    if (base.passCount > 0) {
        if (api_.IsTranslucent(base.snapshots[0])) taken.flags |= kStateTranslucent;
        else if (api_.IsAlphaTested(base.snapshots[0])) taken.flags |= kStateAlphaTested;
    }
    if (shader.NeedsFullFrameBufferTexture(params, false)) taken.flags |= kStateNeedsFullFrameBuffer;
    if (shader.NeedsPowerOfTwoFrameBufferTexture(params, false)) taken.flags |= kStateNeedsPowerOfTwoFrameBuffer;
    // As stock (0x48370): the vertex format covers the plain combination and the flashlight one, whose pass needs the normal
    // and tangents. With the plain one alone a bumped world material had neither, so the world's meshes came in more formats
    // than stock's and the flashlight pass read vertices without them.
    buildGroup(shader, taken, kModulationFlashlight, params);
    const auto formatOf = [&](const ShaderRenderState& of) -> VertexFormat_t {
        StateSnapshot_t ids[2 * kMaxPassesPerGroup];
        int count = 0;
        for (const int modulation : {0, kModulationFlashlight})
            for (int pass = 0; pass < of.groups[modulation].passCount; ++pass) ids[count++] = of.groups[modulation].snapshots[pass];
        return count > 0 ? api_.ComputeVertexFormat(count, ids) : 0;
    };
    taken.vertexFormat = formatOf(taken);
    if ((taken.vertexFormat & kThirdCoord) == kFlexedDecalCoord) {
        const StockCaps stock;
        ShaderRenderState asStock;
        for (const int modulation : {0, kModulationFlashlight}) buildGroup(shader, asStock, modulation, params);
        taken.vertexFormat = formatOf(asStock);
        for (const SnapshotGroup& group : asStock.groups) delete group.contextData;
    }
}

// InitShaderParams, the stock defaults and the fallback chain, in one hold of the entry lock. The shader the chain ends
// at, or null for a material without one.
const ShaderDef* ShaderSystem::initialiseParams(Material& material) {
    constexpr int kMaxFallbackDepth = 4;
    EntryLock lock(entryLock_);
    // By the shader the vars were built for, not shaderName(): SetShader renames without laying the vars out again.
    const ShaderDef* def = material.shaderDef() ? catalog_.find(material.shaderDef()->name) : nullptr;
    if (material.shaderParamsInitialised()) return def;   // a refresh that kept the vars: the chain ended here before
    for (int depth = 0; def; ++depth) {
        IMaterialVar** params = material.GetShaderParams();
        const StockCaps stock;
        def->shader->InitShaderParams(params, material.GetName());
        if (usedShaders_.insert(def->shader).second) slotsNeedPreparing_.store(true, std::memory_order_release);
        applyParamDefaults(*def, params);
        material.setShaderParamsInitialised();
        const char* fallback = depth < kMaxFallbackDepth ? def->shader->GetFallbackShader(params) : nullptr;
        const ShaderDef* fallbackDef = fallback && *fallback ? catalog_.find(fallback) : nullptr;
        if (!fallbackDef || fallbackDef == def || !material.useFallbackShader(fallbackDef->name)) break;
        def = fallbackDef;
    }
    return def;
}

// The file stock's LoadCubeMap reads (materialsystem.dll 0x4A0A9): with HDR on, the map's cubemaps have a second file with the
// light above white, and the shaders scale what they read by the HDR type, not by the file's.
std::string ShaderSystem::cubemapFile(const char* name) const {
    const auto* hardware = static_cast<const IMaterialSystemHardwareConfig*>(hardwareConfig_);
    std::string file = name;
    if (hardware && hardware->GetHDRType() != HDR_TYPE_NONE) file += kHdrSuffix;
    return file;
}

// Starts every texture the material names for a texture parameter and waits for the headers, without the entry lock.
// InitShaderInstance then finds them read (the library keys textures by name) and the shadow pass's questions about them
// (translucency, format) do not wait. The references taken are the caller's to give back.
std::vector<ITexture*> ShaderSystem::readTextureHeaders(const ShaderDef& def, Material& material) {
    std::vector<ITexture*> textures;
    IMaterialVar** params = material.GetShaderParams();
    for (size_t index = 0; index < def.params.size(); ++index) {
        const IMaterialVar* var = params[index];
        if (def.params[index].type != ShaderParamType::Texture || var->type() != MATERIAL_VAR_TYPE_STRING) continue;
        const char* name = var->GetStringValue();
        if (!_stricmp(name, kLocalCubemapName)) continue;
        const bool cubemap = !_stricmp(def.params[index].name.c_str(), kEnvmapParam);
        textures.push_back(textures_->readAhead(cubemap ? cubemapFile(name).c_str() : name, material.GetTextureGroupName(), cubemap));
    }
    for (ITexture* texture : textures) textures_->awaitHeader(texture);   // every read is started before the first wait
    return textures;
}

void ShaderSystem::releaseMaterial(Material& material) {
    if (ShaderRenderState* state = material.renderState()) releaseContexts(*state);
}

void ShaderSystem::releaseContexts(ShaderRenderState& state) {
    EntryLock lock(entryLock_);
    for (SnapshotGroup& group : state.groups) {
        for (const auto& slot : drawSlots_) {
            if (!slot) continue;
            std::lock_guard<std::mutex> contextsLock(slot->contextsLock);
            const auto own = slot->contexts.find(&group);
            if (own == slot->contexts.end()) continue;
            delete own->second.data;
            slot->contexts.erase(own);
        }
        if (!group.contextData) continue;
        delete group.contextData;
        group.contextData = nullptr;
        ++contextsReleased_;
    }
}

void ShaderSystem::buildGroup(IShader& shader, ShaderRenderState& state, int modulation, IMaterialVar** params) {
    SnapshotGroup& group = state.groups[modulation];
    group = SnapshotGroup{};
    group.built = true;
    // A flashlight combination has no passes while mat_supportflashlight is 0 (stock 0x49790).
    if ((modulation & kModulationFlashlight) && !supportFlashlight_.load(std::memory_order_relaxed)) return;

    // The shader reads the combination off the material while it snapshots, so it is set there first, as stock does
    // (0x49790 to 0x49866): $color and $alpha at 0.5 for colour and alpha modulation, else 1, and the flashlight,
    // baked-lighting and editor bits of $flags2. Afterwards $color and $alpha go back, and of $flags2 only those bits:
    // what the shader itself sets there stays. On the normal path nobody sees the values in between: at initialisation `params`
    // are the material's own variables, inside its load job, and every game-thread access to the material (FindVar,
    // GetShaderParams, the flag reads, a bind and its proxies) waits for that job first; a group built late in drawMesh uses the
    // render thread's copy. Not covered: Material::DrawMesh initialising a material that lost its state while frames were in
    // flight (a Refresh), which runs on the render thread outside a load job.
    IMaterialVar* color = params[kColorParam];
    IMaterialVar* alpha = params[kAlphaParam];
    IMaterialVar* flags2 = params[kFlags2Param];
    float savedColor[3];
    color->GetVecValueInternalCopy(savedColor, 3);
    const float savedAlpha = alpha->GetFloatValueInternal();
    const int savedFlags2 = flags2->GetIntValueInternal();
    const float colorValue = (modulation & kModulationColor) ? 0.5f : 1.0f;
    color->SetVecValue3(colorValue, colorValue, colorValue);
    alpha->SetFloatValue((modulation & kModulationAlpha) ? 0.5f : 1.0f);
    int combination = savedFlags2 & ~kCombinationFlags2;
    if (modulation & kModulationFlashlight) combination |= MATERIAL_VAR2_USE_FLASHLIGHT;
    if (modulation & kModulationBakedLighting) combination |= MATERIAL_VAR2_USE_FIXED_FUNCTION_BAKED_LIGHTING;
    if (modulation & kModulationEditor) combination |= MATERIAL_VAR2_USE_EDITOR;
    flags2->SetIntValue(combination);

    ActiveGroup saved = *active_;
    *active_ = {&group, 0, true};
    shadow_.SetDefaultState();
    shader.DrawElements(params, modulation, &shadow_, nullptr, 0, &group.contextData);
    group.passCount = static_cast<uint8_t>(active_->pass);
    *active_ = saved;

    color->SetVecValue(savedColor, 3);
    alpha->SetFloatValue(savedAlpha);
    // A shader also notes there that it reads the vertex id, for hardware with fast vertex textures. The game's cards report none, so nobody
    // has ever seen the bit; ours reports them for the flexes, which are ours alone.
    constexpr int kOurs = kCombinationFlags2 | MATERIAL_VAR2_USES_VERTEXID;
    flags2->SetIntValue((flags2->GetIntValueInternal() & ~kOurs) | (savedFlags2 & kOurs));
}

void ShaderSystem::takeSnapshot() {
    if (!active_->group || !active_->snapshotting) {
        Warn("ShaderSystem: TakeSnapshot outside a shadow pass\n");
        return;
    }
    if (active_->pass >= kMaxPassesPerGroup) {
        Warn("CShaderSystem::TakeSnapshot tried to access OOB render pass %i...\n", active_->pass);
        return;
    }
    active_->group->snapshots[active_->pass++] = api_.TakeSnapshot();
    ++snapshotsTaken_;
}

void ShaderSystem::drawSnapshot(int slot, bool makeActualDrawCall) {
    ActiveGroup& active = slot == 0 ? *active_ : drawSlots_[static_cast<size_t>(slot)]->active;
    IShaderAPI& api = slotApi(slot);
    SnapshotGroup* group = active.group;
    if (!group || active.snapshotting) {
        Warn("ShaderSystem: DrawSnapshot outside a dynamic pass\n");
        return;
    }
    if (makeActualDrawCall) api.RenderPass(active.pass, group->passCount);
    api.InvalidateDelayedShaderConstants();
    if (slot == 0) ++passesDrawn_;
    else drawSlots_[static_cast<size_t>(slot)]->passes.fetch_add(1, std::memory_order_relaxed);
    if (++active.pass < group->passCount) {
        api.SetDefaultState();
        api.BeginPass(group->snapshots[active.pass]);
    }
}

void ShaderSystem::drawMesh(Material& material, int vertexCompression) {
    if (const int slot = drawSlot(); slot != 0) {
        DrawSlot* own = drawSlots_[static_cast<size_t>(slot)].get();
        if (own && own->api) drawMeshInRun(*own, material, vertexCompression);
        else drawRunHazard("a draw slot without shaders");
        return;
    }
    if (inDrawRun()) {
        drawRunHazard("a draw on the replaying thread");
        return;
    }
    EntryLock lock(entryLock_);
    ShaderRenderState* state = material.drawState();
    IShader* shader = material.shader();
    if (!state || !shader) return;
    IMaterialVar** params = material.drawParams();
    const int modulation = shader->ComputeModulationFlags(params, &api_) & (kModulationGroupCount - 1);
    if (!state->groups[modulation].built) buildGroup(*shader, *state, modulation, params);
    SnapshotGroup& group = state->groups[modulation];
    if (group.passCount == 0) return;

    // Stock CShaderSystem::DrawElements (0x180048660): the bone matrices go to the vertex shader here and nowhere else, for a model
    // material, or for one that skins in hardware while bones are set.
    if ((params[kFlagsParam]->GetIntValueInternal() & MATERIAL_VAR_MODEL) ||
        ((state->skins || (params[kFlags2Param]->GetIntValueInternal() & MATERIAL_VAR2_SUPPORTS_HW_SKINNING)) && api_.GetCurrentNumBones() > 0)) {
        api_.SetSkinningMatrices();
    }

    // Stock's ReportVarChanged flags every cache of the material; the change id carries the same news to the draw.
    const uint32_t changeId = material.drawChangeId();
    if (group.contextData && group.contextChangeId != changeId) group.contextData->m_bMaterialVarsChanged = true;
    group.contextChangeId = changeId;
    const bool rebuilds = rebuildsContext(group.contextData);
    *active_ = {&group, 0, false};
    api_.SetDefaultState();
    api_.BeginPass(group.snapshots[0]);
    {
        const BoundTextureCapture capture(rebuilds ? &group.contextTextures : nullptr);
        shader->DrawElements(params, modulation, nullptr, &api_, vertexCompression, &group.contextData);
    }
    *active_ = {};
    if (!rebuilds)
        for (ITexture* texture : group.contextTextures) textures_->markBound(texture);
}

// The shaders of the slot's copies keep their draw in statics of their own module and their per-material caches in the slot; what
// they share with the other threads is read only: the material's render state and its params. A group not built yet stops the run.
void ShaderSystem::drawMeshInRun(DrawSlot& slot, Material& material, int vertexCompression) {
    if (drawRunStopped()) return;
    ShaderRenderState* state = material.drawState();
    const IShader* original = material.shader();
    if (!state || !original) return;
    const auto mapped = slot.shaders.find(original);
    if (mapped == slot.shaders.end()) {
        drawRunHazard("a shader without a copy");
        return;
    }
    if (!slot.prepared.count(original)) {
        drawRunHazard("a shader copy not set up yet");
        return;
    }
    IShader* shader = mapped->second;
    IShaderAPI& api = *slot.api;
    IMaterialVar** params = material.drawParams();
    const int modulation = shader->ComputeModulationFlags(params, &api) & (kModulationGroupCount - 1);
    SnapshotGroup& group = state->groups[modulation];
    if (!group.built || drawRunForced(DrawRunSite::ShaderState)) {
        drawRunHazard("a shader state not made yet");
        return;
    }
    if (group.passCount == 0) return;
    if ((params[kFlagsParam]->GetIntValueInternal() & MATERIAL_VAR_MODEL) ||
        ((state->skins || (params[kFlags2Param]->GetIntValueInternal() & MATERIAL_VAR2_SUPPORTS_HW_SKINNING)) && api.GetCurrentNumBones() > 0)) {
        api.SetSkinningMatrices();
    }

    const uint32_t changeId = material.drawChangeId();
    CBasePerMaterialContextData* context = nullptr;
    // Only this worker adds to its slot's map, and a material is not released while a run draws it (its cache, used below, would
    // go with it): the entry stays where it is.
    DrawSlot::Context* own = nullptr;
    {
        std::lock_guard<std::mutex> contextsLock(slot.contextsLock);
        const auto found = slot.contexts.find(&group);
        if (found != slot.contexts.end()) {
            own = &found->second;
            context = own->data;
            if (context && own->changeId != changeId) context->m_bMaterialVarsChanged = true;
            own->changeId = changeId;
        }
    }
    CBasePerMaterialContextData* const before = context;
    const bool rebuilds = rebuildsContext(context);
    slot.active = {&group, 0, false};
    api.SetDefaultState();
    api.BeginPass(group.snapshots[0]);
    {
        const BoundTextureCapture capture(rebuilds ? &slot.boundTextures : nullptr);
        shader->DrawElements(params, modulation, nullptr, &api, vertexCompression, &context);
    }
    slot.active = {};
    // A hazard in the draw may have handed the shader what it could not make (a texture handle of 0, a sampler left unset), and a
    // cache built from that would keep it in the slot's later runs: a new one is thrown away, a rebuilt one is built again next time.
    if (drawRunStopped()) {
        if (context && context != before) delete context;
        else if (context) context->m_bMaterialVarsChanged = true;
        return;
    }
    if (!rebuilds) {
        for (ITexture* texture : own->textures) textures_->markBound(texture);
        return;
    }
    if (!context) return;
    std::lock_guard<std::mutex> contextsLock(slot.contextsLock);
    DrawSlot::Context& kept = own ? *own : slot.contexts[&group];
    kept.data = context;
    kept.changeId = changeId;
    kept.textures.swap(slot.boundTextures);
}

}   // namespace g64ms
