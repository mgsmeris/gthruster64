#include "shader_system.h"

#include <cstring>
#include <cstdio>

#include "shaderapi/ishaderapi.h"
#include "shaderapi/ishadershadow.h"

#include "diag.h"
#include "shader_util.h"

namespace g64ms {

namespace {

constexpr const char* kShaderSystemInterface = "ShaderSystem002";
constexpr const char* kHardwareConfigInterface = "MaterialSystemHardwareConfig012";
constexpr const char* kSystemConfigInterface = "VMaterialSystemConfig002";
constexpr int kNoSampler = -1;
constexpr const char* kLocalCubemapName = "env_cubemap";   // the map's local cubemap, bound by the shader at draw time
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

}   // namespace

// What a shader is doing right now: snapshotting a group (shadow pass) or drawing one (dynamic pass).
struct ShaderSystem::ActiveGroup {
    SnapshotGroup* group = nullptr;
    int pass = 0;
    bool snapshotting = false;
};

class ShaderSystem::SystemFace final : public IShaderSystem {
public:
    explicit SystemFace(ShaderSystem& owner) : owner_(owner) {}

    ShaderApiTextureHandle GetShaderAPITextureBindHandle(ITexture* texture, int frame, int channel) override {
        return owner_.textureHandle(texture, frame, channel);
    }
    void BindTextureTwoSamplers(int sampler1, int sampler2, ITexture* texture, int frame) override {
        if (!texture) return;
        owner_.api_.BindTexture(static_cast<Sampler_t>(sampler1), owner_.textureHandle(texture, frame, 0));
        if (sampler2 != kNoSampler)
            owner_.api_.BindTexture(static_cast<Sampler_t>(sampler2), owner_.textureHandle(texture, frame, 1));
    }
    void BindTexture(int sampler, ITexture* texture, int frame) override {
        BindTextureTwoSamplers(sampler, kNoSampler, texture, frame);
    }
    void TakeSnapshot() override { owner_.takeSnapshot(); }
    void DrawSnapshot(bool makeActualDrawCall) override { owner_.drawSnapshot(makeActualDrawCall); }
    bool IsUsingGraphics() const override { return true; }
    bool CanUseEditorMaterials() const override { return false; }

private:
    ShaderSystem& owner_;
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
        textureVar->SetTextureValue(owner_.textures_->loadCubeMap(name, additionalCreationFlags));
    }

private:
    static constexpr int kNormalMapFlag = 0x80;   // TEXTUREFLAGS_NORMAL, the only creation flag a bump map adds
    ShaderSystem& owner_;
};

ShaderSystem::ShaderSystem(IShaderAPI& api, IShaderShadow& shadow, TextureServices* textures, void* hardwareConfig,
                           void* systemConfig, CreateInterfaceFn parentFactory)
    : api_(api),
      shadow_(shadow),
      textures_(textures),
      hardwareConfig_(hardwareConfig),
      systemConfig_(systemConfig),
      parentFactory_(parentFactory),
      systemFace_(std::make_unique<SystemFace>(*this)),
      initFace_(std::make_unique<InitFace>(*this)),
      active_(std::make_unique<ActiveGroup>()) {
    g_factoryTarget = {systemFace_.get(), hardwareConfig_, systemConfig_, parentFactory_};
    if (systemConfig_) supportFlashlight_.store(static_cast<const MaterialSystem_Config_t*>(systemConfig_)->m_bSupportFlashlight);
}

ShaderSystem::~ShaderSystem() {
    dlls_.clear();
    g_factoryTarget = {};
}

CreateInterfaceFn ShaderSystem::factory() const { return &serveInterface; }
void* ShaderSystem::ownInterface(const char* name) const { return serveOwnInterface(name); }

bool ShaderSystem::loadShaderDll(const std::wstring& path, std::string& error) {
    std::unique_ptr<ShaderDll> dll = ShaderDll::load(path, factory(), error);
    if (!dll) return false;
    catalog_.add(*dll);
    dlls_.push_back(std::move(dll));
    return true;
}

ShaderApiTextureHandle ShaderSystem::textureHandle(ITexture* texture, int frame, int channel) {
    if (texture == kLocalCubemapTexture) return localCubemapSource_ ? localCubemapSource_->localCubemap() : 0;
    return texture ? textures_->apiHandle(texture, frame, channel) : 0;
}

// Three holds of the entry lock with the texture headers read between them, so that a draw on the render thread waits
// at most for one shader call of another thread's material, never for its file reads. The render state is handed to the
// material complete, in the last hold: a draw never sees one half built.
void ShaderSystem::initialiseMaterial(Material& material) {
    auto state = std::make_unique<ShaderRenderState>();
    const ShaderDef* def = initialiseParams(material);
    if (!def) {
        material.setRenderState(std::move(state));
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

    EntryLock lock(entryLock_);
    buildGroup(*shader, *state, 0, params);
    const SnapshotGroup& base = state->groups[0];
    for (int pass = 0; pass < base.passCount; ++pass)
        if (api_.IsTranslucent(base.snapshots[pass])) state->flags |= kStateTranslucent;
    if (shader->NeedsFullFrameBufferTexture(params, false)) state->flags |= kStateNeedsFullFrameBuffer;
    if (shader->NeedsPowerOfTwoFrameBufferTexture(params, false)) state->flags |= kStateNeedsPowerOfTwoFrameBuffer;
    // As stock (0x48370): the vertex format covers the plain combination and the flashlight one, whose pass needs the normal
    // and tangents. With the plain one alone a bumped world material had neither, so the world's meshes came in more formats
    // than stock's and the flashlight pass read vertices without them.
    buildGroup(*shader, *state, kModulationFlashlight, params);
    StateSnapshot_t ids[2 * kMaxPassesPerGroup];
    int count = 0;
    for (const SnapshotGroup* group : {&base, static_cast<const SnapshotGroup*>(&state->groups[kModulationFlashlight])})
        for (int pass = 0; pass < group->passCount; ++pass) ids[count++] = group->snapshots[pass];
    if (count > 0) state->vertexFormat = api_.ComputeVertexFormat(count, ids);
    material.setRenderState(std::move(state));
}

// InitShaderParams, the stock defaults and the fallback chain, in one hold of the entry lock. The shader the chain ends
// at, or null for a material without one.
const ShaderDef* ShaderSystem::initialiseParams(Material& material) {
    constexpr int kMaxFallbackDepth = 4;
    EntryLock lock(entryLock_);
    // By the shader the vars were built for, not shaderName(): SetShader renames without laying the vars out again.
    const ShaderDef* def = material.shaderDef() ? catalog_.find(material.shaderDef()->name) : nullptr;
    for (int depth = 0; def; ++depth) {
        IMaterialVar** params = material.GetShaderParams();
        def->shader->InitShaderParams(params, material.GetName());
        applyParamDefaults(*def, params);
        const char* fallback = depth < kMaxFallbackDepth ? def->shader->GetFallbackShader(params) : nullptr;
        const ShaderDef* fallbackDef = fallback && *fallback ? catalog_.find(fallback) : nullptr;
        if (!fallbackDef || fallbackDef == def || !material.useFallbackShader(fallbackDef->name)) break;
        def = fallbackDef;
    }
    return def;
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
        if (_stricmp(name, kLocalCubemapName)) textures.push_back(textures_->load(name, material.GetTextureGroupName(), 0));
    }
    for (ITexture* texture : textures) textures_->awaitHeader(texture);   // every read is started before the first wait
    return textures;
}

void ShaderSystem::releaseMaterial(Material& material) {
    ShaderRenderState* state = material.renderState();
    if (!state) return;
    EntryLock lock(entryLock_);
    for (SnapshotGroup& group : state->groups) {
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
    flags2->SetIntValue((flags2->GetIntValueInternal() & ~kCombinationFlags2) | (savedFlags2 & kCombinationFlags2));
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

void ShaderSystem::drawSnapshot(bool makeActualDrawCall) {
    SnapshotGroup* group = active_->group;
    if (!group || active_->snapshotting) {
        Warn("ShaderSystem: DrawSnapshot outside a dynamic pass\n");
        return;
    }
    if (makeActualDrawCall) api_.RenderPass(active_->pass, group->passCount);
    api_.InvalidateDelayedShaderConstants();
    ++passesDrawn_;
    if (++active_->pass < group->passCount) {
        api_.SetDefaultState();
        api_.BeginPass(group->snapshots[active_->pass]);
    }
}

void ShaderSystem::drawMesh(Material& material, int vertexCompression) {
    EntryLock lock(entryLock_);
    ShaderRenderState* state = material.renderState();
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
        ((params[kFlags2Param]->GetIntValueInternal() & MATERIAL_VAR2_SUPPORTS_HW_SKINNING) && api_.GetCurrentNumBones() > 0)) {
        api_.SetSkinningMatrices();
    }

    *active_ = {&group, 0, false};
    api_.SetDefaultState();
    api_.BeginPass(group.snapshots[0]);
    shader->DrawElements(params, modulation, nullptr, &api_, vertexCompression, &group.contextData);
    *active_ = {};
}

}   // namespace g64ms
