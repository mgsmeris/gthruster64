#include "shader_system.h"

#include <cstring>
#include <cstdio>

#include "shaderapi/ishaderapi.h"
#include "shaderapi/ishadershadow.h"

#include "diag.h"

namespace g64ms {

namespace {

constexpr const char* kShaderSystemInterface = "ShaderSystem002";
constexpr const char* kHardwareConfigInterface = "MaterialSystemHardwareConfig012";
constexpr const char* kSystemConfigInterface = "VMaterialSystemConfig002";
constexpr int kNoSampler = -1;
constexpr const char* kLocalCubemapName = "env_cubemap";   // the map's local cubemap, bound by the shader at draw time

// The standard parameters every CBaseShader declares first (ShaderMaterialVars_t).
constexpr size_t kColorParam = 4;
constexpr size_t kAlphaParam = 5;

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

void* serveInterface(const char* name, int* returnCode) {
    void* found = nullptr;
    if (!_stricmp(name, kShaderSystemInterface)) found = g_factoryTarget.shaderSystem;
    else if (!_stricmp(name, kHardwareConfigInterface)) found = g_factoryTarget.hardwareConfig;
    else if (!_stricmp(name, kSystemConfigInterface)) found = g_factoryTarget.systemConfig;
    else if (g_factoryTarget.parent) return g_factoryTarget.parent(name, returnCode);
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
        textureVar->SetTextureValue(owner_.textures_.load(textureVar->GetStringValue(), textureGroup, additionalCreationFlags));
    }
    void LoadBumpMap(IMaterialVar* textureVar, const char* textureGroup) override {
        LoadTexture(textureVar, textureGroup, kNormalMapFlag);
    }
    void LoadCubeMap(IMaterialVar**, IMaterialVar* textureVar, int additionalCreationFlags) override {
        if (!textureVar || !textureVar->IsDefined() || textureVar->type() == MATERIAL_VAR_TYPE_TEXTURE) return;
        const char* name = textureVar->GetStringValue();
        if (!_stricmp(name, kLocalCubemapName)) return;
        textureVar->SetTextureValue(owner_.textures_.loadCubeMap(name, additionalCreationFlags));
    }

private:
    static constexpr int kNormalMapFlag = 0x80;   // TEXTUREFLAGS_NORMAL, the only creation flag a bump map adds
    ShaderSystem& owner_;
};

ShaderSystem::ShaderSystem(IShaderAPI& api, IShaderShadow& shadow, TextureServices& textures, void* hardwareConfig,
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
}

ShaderSystem::~ShaderSystem() {
    dlls_.clear();
    g_factoryTarget = {};
}

CreateInterfaceFn ShaderSystem::factory() const { return &serveInterface; }

bool ShaderSystem::loadShaderDll(const std::wstring& path, std::string& error) {
    std::unique_ptr<ShaderDll> dll = ShaderDll::load(path, factory(), error);
    if (!dll) return false;
    catalog_.add(*dll);
    dlls_.push_back(std::move(dll));
    return true;
}

ShaderApiTextureHandle ShaderSystem::textureHandle(ITexture* texture, int frame, int channel) {
    return texture ? textures_.apiHandle(texture, frame, channel) : 0;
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
    for (ITexture* texture : headersRead) textures_.release(texture);   // the shader's own loads hold the ones it uses

    EntryLock lock(entryLock_);
    buildGroup(*shader, *state, 0, params);
    const SnapshotGroup& base = state->groups[0];
    for (int pass = 0; pass < base.passCount; ++pass)
        if (api_.IsTranslucent(base.snapshots[pass])) state->flags |= kStateTranslucent;
    if (shader->NeedsFullFrameBufferTexture(params, false)) state->flags |= kStateNeedsFullFrameBuffer;
    if (shader->NeedsPowerOfTwoFrameBufferTexture(params, false)) state->flags |= kStateNeedsPowerOfTwoFrameBuffer;
    if (base.passCount > 0) {
        StateSnapshot_t ids[kMaxPassesPerGroup];
        for (int pass = 0; pass < base.passCount; ++pass) ids[pass] = base.snapshots[pass];
        state->vertexFormat = api_.ComputeVertexFormat(base.passCount, ids);
    }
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
        if (_stricmp(name, kLocalCubemapName)) textures.push_back(textures_.load(name, material.GetTextureGroupName(), 0));
    }
    for (ITexture* texture : textures) textures_.awaitHeader(texture);   // every read is started before the first wait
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
    ActiveGroup saved = *active_;
    *active_ = {&group, 0, true};
    shadow_.SetDefaultState();
    shader.DrawElements(params, modulation, &shadow_, nullptr, 0, &group.contextData);
    group.passCount = static_cast<uint8_t>(active_->pass);
    *active_ = saved;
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

    *active_ = {&group, 0, false};
    api_.SetDefaultState();
    api_.BeginPass(group.snapshots[0]);
    shader->DrawElements(params, modulation, nullptr, &api_, vertexCompression, &group.contextData);
    *active_ = {};
}

}   // namespace g64ms
