#include "render_backend.h"

#include <windows.h>

#include "diag.h"
#include "studio_services.h"
#include "key_values_bridge.h"

extern "C" const G64Core* G64CoreGet();

namespace g64ms {

namespace {
constexpr int kQueueLead = 2;

// The folder of this module: the workers' copies of the shader DLLs go in a folder beside it.
std::wstring moduleFolder() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&moduleFolder), &self))
        return {};
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(self, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return {};
    std::wstring folder(path, length);
    return folder.substr(0, folder.find_last_of(L"\\/"));
}
}

RenderBackend::RenderBackend(const RenderBackendParts& parts) : parts_(parts), mode_(parts.mode) {}

RenderBackend::~RenderBackend() {
    if (queue_) queue_->shutdown();
    if (lightmapSystem_) lightmapSystem_->setQueue(nullptr);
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

// The part without the device: the shader DLLs, the material dictionary and the lightmap pages. The engine's app systems
// (vguimatsurface's Init) make materials before the video mode is set, which the stock DLL allows; they stay data until
// the device is attached, when the runtime that initialises their shaders is set.
std::unique_ptr<RenderBackend> RenderBackend::create(const RenderBackendParts& parts) {
    std::unique_ptr<RenderBackend> backend(new RenderBackend(parts));
    backend->shaders_ = std::make_unique<ShaderSystem>(parts.api, parts.shadow, nullptr, &parts.hardware, &parts.config, parts.appFactory);
    for (const std::wstring& path : parts.shaderDlls) {
        std::string error;
        if (!backend->shaders_->loadShaderDll(path, error)) Warn("Could not load a shader DLL: %s\n", error.c_str());
    }
    MaterialConditions conditions;
    conditions.hdr = [&hardware = parts.hardware] { return hardware.GetHDRType() != HDR_TYPE_NONE; };
    conditions.dxLevel = [&hardware = parts.hardware] { return hardware.GetDXSupportLevel(); };
    conditions.srgb = [&hardware = parts.hardware] { return hardware.UsesSRGBCorrectBlending(); };
    backend->dict_ = std::make_unique<MaterialDict>(parts.files, backend->shaders_->catalog(), std::move(conditions));
    // The immediate mode is the reference: it loads on the calling thread. The queued modes stream.
    if (parts.mode != RenderMode::Immediate) backend->dict_->enableStreaming(G64CoreGet());
    static KeyValuesProxyBridge proxyBridge;   // stateless: builds each proxy's tree on demand
    backend->dict_->proxyHost().setBridge(&proxyBridge);
    backend->clearQuad_ = std::make_unique<ClearBufferQuad>(*backend->dict_);
    backend->lightmapSystem_ = std::make_unique<LightmapSystem>(parts.lightmaps, parts.hardware);
    parts.lightmaps.setMonitorGamma(parts.config.m_fMonitorGamma);
    parts.util.setShaderApi(&parts.api);
    return backend;
}

// The part that needs the device, once SetMode has made it: the texture stack, the contexts, the render queue and the morph
// targets. Then the shader runtime, from which on materials initialise their shaders.
bool RenderBackend::attachDevice() {
    if (hasDevice()) return true;
    const RenderBackendParts& parts = parts_;
    stack_ = TextureStack::create(parts.files, &parts.textureNames);
    if (!stack_) return false;
    shaders_->setTextures(&stack_->services());
    shaders_->setLocalCubemapSource(&parts.util);
    immediate_ = std::make_unique<ImmediateContext>(parts.api, parts.device);
    queries_ = std::make_unique<OcclusionQueries>(parts.api);
    toneMapping_ = std::make_unique<ToneMapping>(parts.hardware, parts.toneMapSettings);
    // The tone mapping belongs to the context the game calls: this one only in immediate mode.
    render_ = std::make_unique<RenderContext>(RenderContextParts{parts.api, parts.device, *immediate_, parts.lightmaps, parts.util,
                                                                 stack_->services(), *queries_, &dict_->hiddenMaterial(),
                                                                 mode_ == RenderMode::Immediate ? toneMapping_.get() : nullptr,
                                                                 &parts.hardware});

    parts.util.setTextures(&stack_->services());
    parts.util.setClearBufferQuad(clearQuad_.get(), immediate_.get());
    parts.util.setRenderTargetSource(render_.get());

    // Queued modes record the draws of long runs on worker threads (docs/parallel-draw-recording.md).
    if (mode_ != RenderMode::Immediate) {
        const std::wstring folder = moduleFolder();
        if (!folder.empty())
            parallel_ = ParallelDraws::create(ParallelDrawsParts{parts.api, parts.device, parts.lightmaps, parts.util, parts.config, stack_->services(),
                                                                 *queries_, &dict_->hiddenMaterial(), &parts.hardware, *shaders_, &StudioServices::slotWeight, *render_,
                                                                 folder + L"\\shadercopies"});
    }

    RenderQueueConfig queueConfig;
    queueConfig.executor = render_.get();
    queueConfig.bufferExecutor = parallel_.get();
    queueConfig.maxLead = kQueueLead;
    queueConfig.threaded = mode_ == RenderMode::QueuedThreaded;
    queue_ = std::make_unique<RenderQueue>(queueConfig);

    if (mode_ != RenderMode::Immediate) {
        lightmapSystem_->setQueue(queue_.get());
        // The small texture updates of a frame (a character's rectangle in a page of text) are submitted together, before the
        // commands recorded after them reach the executor, and the executor waits for the copies before it runs any of those.
        stack_->collectUploadSubmissions();
        queue_->setBeforePublish([](void* self) {
            auto& backend = *static_cast<RenderBackend*>(self);
            if (!backend.stack_->submitCollectedUploads()) return;
            backend.queue_->post([](void*, void* stack) { static_cast<TextureStack*>(stack)->awaitCollectedUploads(); }, backend.stack_.get());
        }, this);
    }

    int width = 0, height = 0;
    parts.device.GetBackBufferDimensions(width, height);
    queued_ = std::make_unique<QueuedRenderContext>(QueuedContextParts{*queue_, *render_, stack_->services(), *queries_, *toneMapping_, width, height});

    runtime_ = std::make_unique<SynchronisedRuntime>(*shaders_, *queue_);
    runtime_->onMaterialGone([](void* self, const Material& material) { static_cast<QueuedRenderContext*>(self)->forgetMaterial(material); },
                             queued_.get());
    dict_->setShaderRuntime(runtime_.get());

    morphRenderer_ = std::make_unique<MorphRenderer>(*render_, *stack_, *dict_);
    morphs_ = std::make_unique<MorphManager>(*morphRenderer_);
    morphs_->AllocateTargets();
    morphs_->AllocateMaterials();
    render_->setMorphs(morphs_.get());
    queued_->setMorphs(morphs_.get());
    return true;
}

void RenderBackend::beginFrame(float frameTime) {
    if (!hasDevice()) return;
    toneMapping_->setFrameTime(frameTime);
    stack_->beginFrame();
    if (stack_->takeHandlesToRelease()) releaseRemovedTextureHandles();
    if (mode_ == RenderMode::Immediate) render_->beginFrame();
    else queued_->recordBeginFrame();
}

// A removed texture is freed once the renderer has given its shader API handles back. The thread that binds does that: the render
// thread between two buffers, where no draw of its own or of a parallel run reads the handles.
void RenderBackend::releaseRemovedTextureHandles() {
    if (mode_ == RenderMode::Immediate) stack_->releaseRemovedHandles();
    else queue_->post([](void*, void* stack) { static_cast<TextureStack*>(stack)->releaseRemovedHandles(); }, stack_.get());
}

void RenderBackend::endFrame() {
    if (!hasDevice()) return;
    if (mode_ == RenderMode::Immediate) render_->endFrame();
    else queued_->recordEndFrame();
}

void RenderBackend::swapBuffers() {
    if (!hasDevice()) return;
    if (mode_ == RenderMode::Immediate) {
        render_->present();
    } else {
        queued_->recordPresent();
        queued_->endFrame();
    }
    // Textures read again for a new texture detail go in together, once all are ready: one wait for the render thread in all.
    // The swap changes a texture's size, mips, flags and frames at once. The render thread reads them while it draws, and so does a
    // material load job while its shader initialises (any worker thread): both are stopped for it.
    if (stack_->replacementsReady()) {
        drain();
        const auto loadsPaused = dict_->loader().pause();
        stack_->applyReplacements();
    }
}

void RenderBackend::flush() {
    if (!hasDevice()) return;
    if (mode_ != RenderMode::Immediate) queued_->flush();
}

void RenderBackend::drain() {
    if (!hasDevice()) return;
    if (mode_ != RenderMode::Immediate) queued_->finish();
}

ITexture* RenderBackend::createRenderTarget(const char* name, const char* group, const RenderTargetRequest& request) {
    if (!stack_->redefinesTexture(name, request)) return stack_->createRenderTarget(name, group, request);
    drain();
    const auto loadsPaused = dict_->loader().pause();
    return stack_->createRenderTarget(name, group, request);
}

void RenderBackend::backBufferResized(int width, int height) {
    drain();   // the engine's mode change callbacks may have recorded since the caller's drain
    stack_->onBackBufferResized(width, height);
    render_->backBufferResized(width, height);
    queued_->backBufferResized(width, height);
}

}   // namespace g64ms
