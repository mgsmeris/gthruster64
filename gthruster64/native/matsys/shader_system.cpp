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
        if (!_stricmp(name, "env_cubemap")) return;   // the map's local cubemap, bound by the shader at draw time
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

void ShaderSystem::initialiseMaterial(Material& material) {
    EntryLock lock(entryLock_);
    constexpr int kMaxFallbackDepth = 4;
    IShader* shader = material.shader();
    for (int depth = 0; shader; ++depth) {
        IMaterialVar** params = material.GetShaderParams();
        shader->InitShaderParams(params, material.GetName());
        const char* fallback = depth < kMaxFallbackDepth ? shader->GetFallbackShader(params) : nullptr;
        const ShaderDef* fallbackDef = fallback && *fallback ? catalog_.find(fallback) : nullptr;
        if (!fallbackDef || fallbackDef->shader == shader || !material.useFallbackShader(fallbackDef->name)) break;
        shader = material.shader();
    }

    auto state = std::make_unique<ShaderRenderState>();
    material.setRenderState(std::move(state));
    if (!shader) return;
    shader->InitShaderInstance(material.GetShaderParams(), initFace_.get(), material.GetName(), material.GetTextureGroupName());
    buildGroup(material, 0, material.GetShaderParams());
    ShaderRenderState& built = *material.renderState();
    const SnapshotGroup& base = built.groups[0];
    IMaterialVar** params = material.GetShaderParams();
    for (int pass = 0; pass < base.passCount; ++pass)
        if (api_.IsTranslucent(base.snapshots[pass])) built.flags |= kStateTranslucent;
    if (shader->NeedsFullFrameBufferTexture(params, false)) built.flags |= kStateNeedsFullFrameBuffer;
    if (shader->NeedsPowerOfTwoFrameBufferTexture(params, false)) built.flags |= kStateNeedsPowerOfTwoFrameBuffer;
    if (base.passCount > 0) {
        StateSnapshot_t ids[kMaxPassesPerGroup];
        for (int pass = 0; pass < base.passCount; ++pass) ids[pass] = base.snapshots[pass];
        built.vertexFormat = api_.ComputeVertexFormat(base.passCount, ids);
    }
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

void ShaderSystem::buildGroup(Material& material, int modulation, IMaterialVar** params) {
    SnapshotGroup& group = material.renderState()->groups[modulation];
    group = SnapshotGroup{};
    group.built = true;
    ActiveGroup saved = *active_;
    *active_ = {&group, 0, true};
    shadow_.SetDefaultState();
    material.shader()->DrawElements(params, modulation, &shadow_, nullptr, 0, &group.contextData);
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
    if (!state->groups[modulation].built) buildGroup(material, modulation, params);
    SnapshotGroup& group = state->groups[modulation];
    if (group.passCount == 0) return;

    *active_ = {&group, 0, false};
    api_.SetDefaultState();
    api_.BeginPass(group.snapshots[0]);
    shader->DrawElements(params, modulation, nullptr, &api_, vertexCompression, &group.contextData);
    *active_ = {};
}

}   // namespace g64ms
