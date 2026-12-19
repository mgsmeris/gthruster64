#include "render_backend.h"

#include <thread>

#include "diag.h"
#include "key_values_bridge.h"

extern "C" const G64Core* G64CoreGet();

namespace g64ms {

namespace {
constexpr int kQueueLead = 2;
}

void SynchronisedRuntime::releaseMaterial(Material& material) {
    // A queued frame holds raw pointers to the materials it draws: wait for them before the shader state goes away. The render
    // thread itself never waits for its own queue.
    if (queue_.threaded() && std::this_thread::get_id() != queue_.executorThread()) queue_.drain();
    inner_.releaseMaterial(material);
}

RenderBackend::RenderBackend(const RenderBackendParts& parts) : parts_(parts), mode_(parts.mode) {}

RenderBackend::~RenderBackend() {
    if (queue_) queue_->shutdown();
    parts_.util.setBoundMorphFormat(0);
    if (dict_) {
        dict_->cancelLoads();   // a running load job holds the synchronised runtime, which goes before the dictionary
        dict_->setShaderRuntime(shaders_.get());   // materials die with the dictionary, after the synchronised runtime
    }
    parts_.util.setColorCorrection(nullptr);
    parts_.util.setTextures(nullptr);
    parts_.util.setRenderTargetSource(nullptr);
    parts_.util.setClearBufferQuad(nullptr, nullptr);
}

std::unique_ptr<RenderBackend> RenderBackend::create(const RenderBackendParts& parts) {
    std::unique_ptr<RenderBackend> backend(new RenderBackend(parts));
    backend->stack_ = TextureStack::create(parts.files);
    if (!backend->stack_) return nullptr;

    backend->shaders_ = std::make_unique<ShaderSystem>(parts.api, parts.shadow, backend->stack_->services(), &parts.hardware, &parts.config,
                                                       parts.appFactory);
    for (const std::wstring& path : parts.shaderDlls) {
        std::string error;
        if (!backend->shaders_->loadShaderDll(path, error)) Warn("Could not load a shader DLL: %s\n", error.c_str());
    }
    backend->dict_ = std::make_unique<MaterialDict>(parts.files, backend->shaders_->catalog());
    // The immediate mode is the reference: it loads on the calling thread. The queued modes stream.
    if (parts.mode != RenderMode::Immediate) backend->dict_->enableStreaming(G64CoreGet());
    static KeyValuesProxyBridge proxyBridge;   // stateless: builds each proxy's tree on demand
    backend->dict_->proxyHost().setBridge(&proxyBridge);
    backend->immediate_ = std::make_unique<ImmediateContext>(parts.api, parts.device);
    backend->render_ = std::make_unique<RenderContext>(
        RenderContextParts{parts.api, parts.device, *backend->immediate_, parts.lightmaps, parts.util, backend->stack_->services(),
                           &backend->dict_->hiddenMaterial()});
    backend->clearQuad_ = std::make_unique<ClearBufferQuad>(*backend->dict_);
    backend->lightmapSystem_ = std::make_unique<LightmapSystem>(parts.lightmaps, parts.hardware);

    backend->colorCorrection_ = std::make_unique<ColorCorrectionService>(parts.api, parts.files);
    parts.util.setColorCorrection(&backend->colorCorrection_->front());
    parts.util.setTextures(&backend->stack_->services());

    parts.lightmaps.setMonitorGamma(parts.config.m_fMonitorGamma);
    parts.util.setShaderApi(&parts.api);
    parts.util.setClearBufferQuad(backend->clearQuad_.get(), backend->immediate_.get());
    parts.util.setRenderTargetSource(backend->render_.get());

    RenderQueueConfig queueConfig;
    queueConfig.executor = backend->render_.get();
    queueConfig.maxLead = kQueueLead;
    queueConfig.threaded = backend->mode_ == RenderMode::QueuedThreaded;
    backend->queue_ = std::make_unique<RenderQueue>(queueConfig);

    int width = 0, height = 0;
    parts.device.GetBackBufferDimensions(width, height);
    backend->queued_ = std::make_unique<QueuedRenderContext>(
        QueuedContextParts{*backend->queue_, *backend->render_, backend->stack_->services(), width, height});

    backend->runtime_ = std::make_unique<SynchronisedRuntime>(*backend->shaders_, *backend->queue_);
    backend->dict_->setShaderRuntime(backend->runtime_.get());

    backend->morphRenderer_ = std::make_unique<MorphRenderer>(*backend->render_, *backend->stack_, *backend->dict_);
    backend->morphs_ = std::make_unique<MorphManager>(*backend->morphRenderer_);
    backend->morphs_->AllocateTargets();
    backend->morphs_->AllocateMaterials();
    backend->render_->setMorphs(backend->morphs_.get());
    backend->queued_->setMorphs(backend->morphs_.get());
    return backend;
}

void RenderBackend::beginFrame() {
    stack_->beginFrame();
    if (mode_ == RenderMode::Immediate) render_->beginFrame();
    else queued_->recordBeginFrame();
}

void RenderBackend::endFrame() {
    if (mode_ == RenderMode::Immediate) render_->endFrame();
    else queued_->recordEndFrame();
}

void RenderBackend::swapBuffers() {
    if (mode_ == RenderMode::Immediate) {
        render_->present();
        return;
    }
    queued_->recordPresent();
    queued_->endFrame();
}

void RenderBackend::flush() {
    if (mode_ != RenderMode::Immediate) queued_->flush();
}

void RenderBackend::drain() {
    if (mode_ != RenderMode::Immediate) queued_->finish();
}

}   // namespace g64ms
