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
#include "queued_context.h"
#include "render_context.h"
#include "render_queue.h"
#include "shader_system.h"
#include "shader_util.h"
#include "texture_stack.h"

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
    CreateInterfaceFn appFactory;
    RenderMode mode;
    std::vector<std::wstring> shaderDlls;   // loaded before the first material is made: the error material needs its shader
};

// Drops the shader state of a material only when no queued frame can still draw with it.
class SynchronisedRuntime final : public MaterialShaderRuntime {
public:
    SynchronisedRuntime(MaterialShaderRuntime& inner, RenderQueue& queue) : inner_(inner), queue_(queue) {}
    void initialiseMaterial(Material& material) override { inner_.initialiseMaterial(material); }
    void releaseMaterial(Material& material) override;
    void drawMesh(Material& material, int vertexCompression) override { inner_.drawMesh(material, vertexCompression); }

private:
    MaterialShaderRuntime& inner_;
    RenderQueue& queue_;
};

class RenderBackend {
public:
    // Null when the texture library could not start on the device.
    static std::unique_ptr<RenderBackend> create(const RenderBackendParts& parts);
    ~RenderBackend();
    RenderBackend(const RenderBackend&) = delete;
    RenderBackend& operator=(const RenderBackend&) = delete;

    RenderMode mode() const { return mode_; }
    IMatRenderContext& context() { return mode_ == RenderMode::Immediate ? static_cast<IMatRenderContext&>(*render_) : *queued_; }

    void beginFrame();
    void endFrame();
    void swapBuffers();
    void flush();
    void drain();   // everything recorded so far has run

    const RenderBackendParts& parts() const { return parts_; }
    TextureStack& textures() { return *stack_; }
    ShaderSystem& shaders() { return *shaders_; }
    MaterialDict& materials() { return *dict_; }
    LightmapSystem& lightmapSystem() { return *lightmapSystem_; }
    IColorCorrectionSystem& colorCorrection() { return colorCorrection_->front(); }
    RenderContext& immediateContext() { return *render_; }
    QueuedRenderContext* queuedContext() { return queued_.get(); }
    RenderQueue* queue() { return queue_.get(); }
    MorphManager& morphs() { return *morphs_; }
    MorphRenderer& morphRenderer() { return *morphRenderer_; }

private:
    explicit RenderBackend(const RenderBackendParts& parts);

    RenderBackendParts parts_;
    RenderMode mode_;
    std::unique_ptr<TextureStack> stack_;
    std::unique_ptr<ShaderSystem> shaders_;
    std::unique_ptr<MaterialDict> dict_;
    std::unique_ptr<ImmediateContext> immediate_;
    std::unique_ptr<RenderContext> render_;
    std::unique_ptr<ClearBufferQuad> clearQuad_;
    std::unique_ptr<LightmapSystem> lightmapSystem_;
    std::unique_ptr<ColorCorrectionService> colorCorrection_;
    std::unique_ptr<RenderQueue> queue_;
    std::unique_ptr<QueuedRenderContext> queued_;
    std::unique_ptr<SynchronisedRuntime> runtime_;
    // Last: they release their materials and render targets through the pieces above.
    std::unique_ptr<MorphRenderer> morphRenderer_;
    std::unique_ptr<MorphManager> morphs_;
};

}   // namespace g64ms
