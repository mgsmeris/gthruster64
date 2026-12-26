// The part of the material system that needs the D3D12 device: everything MaterialSystem::SetMode creates once the device exists.
// MaterialSystem is the thin front object the engine calls; this is the composition root behind it.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "materialsystem/materialsystem_config.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "shaderapi/ishaderapi.h"
#include "shaderapi/ishaderdevice.h"

#include "clear_buffer_quad.h"
#include "color_correction_host.h"
#include "game_files.h"
#include "immediate_context.h"
#include "lightmap_system.h"
#include "material_dict.h"
#include "morph.h"
#include "morph_renderer.h"
#include "occlusion_queries.h"
#include "parallel_draws.h"
#include "queued_context.h"
#include "render_context.h"
#include "render_queue.h"
#include "shader_system.h"
#include "shader_util.h"
#include "texture_stack.h"
#include "tone_mapping.h"

namespace g64ms {

// How the game thread reaches the GPU. Immediate: every call runs on the calling thread. Queued: calls are recorded and run
// on the thread of the render queue, inline at publication when `threaded` is false.
enum class RenderMode { Immediate, QueuedInline, QueuedThreaded };

struct RenderBackendParts {
    IShaderAPI& api;
    IShaderDevice& device;
    IShaderShadow& shadow;
    IMaterialSystemHardwareConfig& hardware;
    MaterialSystem_Config_t& config;
    ShaderUtil& util;
    LightmapPages& lightmaps;
    GameFiles& files;
    TextureNames& textureNames;
    CreateInterfaceFn appFactory;
    RenderMode mode;
    std::vector<std::wstring> shaderDlls;   // loaded before the first material is made: the error material needs its shader
    const ToneMapSettingsSource* toneMapSettings = nullptr;   // null: the console variables' defaults
};

// Drops the shader caches of a material only when no queued frame can still draw with them.
class SynchronisedRuntime final : public MaterialShaderRuntime {
public:
    SynchronisedRuntime(MaterialShaderRuntime& inner, RenderQueue& queue) : inner_(inner), queue_(queue) {}
    void initialiseMaterial(Material& material) override { inner_.initialiseMaterial(material); }
    void recomputeState(Material& material) override { inner_.recomputeState(material); }
    void releaseMaterial(Material& material) override;
    void drawMesh(Material& material, int vertexCompression) override { inner_.drawMesh(material, vertexCompression); }

private:
    MaterialShaderRuntime& inner_;
    RenderQueue& queue_;
};

class RenderBackend {
public:
    // Without the device: shader DLLs, materials and lightmaps. attachDevice adds the rest once the device exists; it is false
    // when the texture library could not start on the device. The accessors marked "device" need hasDevice().
    static std::unique_ptr<RenderBackend> create(const RenderBackendParts& parts);
    bool attachDevice();
    bool hasDevice() const { return runtime_ != nullptr; }
    ~RenderBackend();
    RenderBackend(const RenderBackend&) = delete;
    RenderBackend& operator=(const RenderBackend&) = delete;

    RenderMode mode() const { return mode_; }
    IMatRenderContext& context() { return mode_ == RenderMode::Immediate ? static_cast<IMatRenderContext&>(*render_) : *queued_; }

    // CMaterialSystem::BeginFrame: `frameTime` is the frame's length in seconds, which paces the tone mapping.
    void beginFrame(float frameTime);
    void endFrame();
    void swapBuffers();
    void flush();
    void drain();   // everything recorded so far has run
    // TextureStack::createRenderTarget, with the render thread and the load jobs stopped when it changes a texture that is in use.
    ITexture* createRenderTarget(const char* name, const char* group, const RenderTargetRequest& request);   // device
    // The device's back buffer has a new size: the render targets sized by it are made again, and both contexts answer with it
    // and start from it. Between frames; what is recorded is drawn first.
    void backBufferResized(int width, int height);   // device

    const RenderBackendParts& parts() const { return parts_; }
    TextureStack& textures() { return *stack_; }   // device
    ShaderSystem& shaders() { return *shaders_; }
    MaterialDict& materials() { return *dict_; }
    LightmapSystem& lightmapSystem() { return *lightmapSystem_; }
    RenderContext& immediateContext() { return *render_; }   // device
    QueuedRenderContext* queuedContext() { return queued_.get(); }
    RenderQueue* queue() { return queue_.get(); }
    MorphManager& morphs() { return *morphs_; }   // device
    MorphRenderer& morphRenderer() { return *morphRenderer_; }   // device

private:
    explicit RenderBackend(const RenderBackendParts& parts);

    RenderBackendParts parts_;
    RenderMode mode_;
    std::unique_ptr<TextureStack> stack_;
    std::unique_ptr<ShaderSystem> shaders_;
    std::unique_ptr<MaterialDict> dict_;
    std::unique_ptr<ImmediateContext> immediate_;
    // Before the contexts and the queue, which use them up to their last recorded command.
    std::unique_ptr<OcclusionQueries> queries_;
    std::unique_ptr<ToneMapping> toneMapping_;
    std::unique_ptr<RenderContext> render_;
    std::unique_ptr<ClearBufferQuad> clearQuad_;
    std::unique_ptr<LightmapSystem> lightmapSystem_;
    std::unique_ptr<RenderQueue> queue_;
    std::unique_ptr<ParallelDraws> parallel_;   // the queue's buffer executor; null runs every command on the render thread
    std::unique_ptr<QueuedRenderContext> queued_;
    std::unique_ptr<SynchronisedRuntime> runtime_;
    // Last: they release their materials and render targets through the pieces above.
    std::unique_ptr<MorphRenderer> morphRenderer_;
    std::unique_ptr<MorphManager> morphs_;
};

}   // namespace g64ms
