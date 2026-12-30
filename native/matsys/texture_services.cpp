#include "texture_services.h"

#include <algorithm>

#include "draw_run.h"


namespace g64ms {

namespace {

// ShaderTexFilterMode_t and ShaderTexWrapMode_t as sa12 numbers them.
constexpr uint8_t kFilterNearest = 0, kFilterLinear = 1, kFilterNearestMipNearest = 2, kFilterLinearMipNearest = 3,
                  kFilterLinearMipLinear = 5, kFilterAnisotropic = 6;
constexpr uint8_t kWrapClamp = 0, kWrapRepeat = 1;

constexpr uint32_t kTextureFlagTrilinear = 0x2;
constexpr uint32_t kTextureFlagAnisotropic = 0x10;
constexpr const char* kCubeMapGroup = "CubeMap textures";

// The sampler a texture gets from its flags and the game's Filtering Mode (stock 0x40EA0 for the filters).
Sa12ImportSampler importSampler(uint32_t flags, bool hasMips, const TextureFiltering& filtering) {
    Sa12ImportSampler sampler = {kFilterLinear, kFilterLinear, {}};
    const bool mipped = hasMips && !(flags & g64tex::VtfFlag::NoMip);
    if (flags & g64tex::VtfFlag::PointSample) {
        sampler.minFilter = mipped ? kFilterNearestMipNearest : kFilterNearest;
        sampler.magFilter = kFilterNearest;
    } else if (mipped && (filtering.anisotropicLevel > 1 || (flags & kTextureFlagAnisotropic))) {
        sampler.minFilter = sampler.magFilter = kFilterAnisotropic;
    } else if (mipped) {
        sampler.minFilter = filtering.trilinear || (flags & kTextureFlagTrilinear) ? kFilterLinearMipLinear : kFilterLinearMipNearest;
    }
    sampler.wrap[0] = (flags & g64tex::VtfFlag::ClampS) ? kWrapClamp : kWrapRepeat;
    sampler.wrap[1] = (flags & g64tex::VtfFlag::ClampT) ? kWrapClamp : kWrapRepeat;
    sampler.wrap[2] = (flags & g64tex::VtfFlag::ClampU) ? kWrapClamp : kWrapRepeat;
    return sampler;
}

Sa12ImportInfo importInfo(const g64tex::Texture& texture, const g64tex::GpuTexture& gpu, const TextureFiltering& filtering) {
    const g64tex::TextureProps& props = texture.props();
    const uint32_t flags = props.flags;

    Sa12ImportInfo info = {};
    info.width = static_cast<int>(gpu.desc().width);
    info.height = static_cast<int>(gpu.desc().height);
    info.depth = static_cast<int>(gpu.desc().depth);
    info.mips = static_cast<int>(gpu.desc().mips);
    info.cube = gpu.desc().cube;
    info.volume = gpu.desc().depth > 1;
    info.imageFormat = static_cast<int>(props.format);
    info.sampler = importSampler(flags, gpu.desc().mips > 1, filtering);
    info.srvFormat = static_cast<int>(gpu.desc().format.view);
    if (gpu.desc().depthStencil) {
        info.target = Sa12Depth;
        info.dsvFormat = static_cast<int>(gpu.desc().depthView);
    } else if (gpu.desc().renderTarget) {
        info.target = Sa12Colour;
        info.rtvFormat = static_cast<int>(gpu.desc().format.view);
        info.rtvSrgbFormat = static_cast<int>(gpu.desc().format.viewSrgb != DXGI_FORMAT_UNKNOWN ? gpu.desc().format.viewSrgb : gpu.desc().format.view);
    }
    return info;
}

}   // namespace

StreamingTextureServices::~StreamingTextureServices() {
    forgetBindings();
    for (auto& [texture, frames] : bindings_) releaseBindings(*texture, frames);
}

namespace {
size_t bindingSlot(const g64tex::Texture* texture, uint32_t frameKey, size_t slots) {
    const uint64_t key = reinterpret_cast<uintptr_t>(texture) >> 4;
    return static_cast<size_t>((key ^ (key >> 9) ^ frameKey * 0x9E3779B1u) & (slots - 1));
}
}   // namespace

StreamingTextureServices::Binding* StreamingTextureServices::cachedBinding(g64tex::Texture* texture, uint32_t frameKey) {
    const CachedBinding& slot = bindingCache_[bindingSlot(texture, frameKey, kCachedBindings)];
    if (slot.texture == texture && slot.frameKey == frameKey && slot.generation == bindingGeneration_) return slot.binding;
    return nullptr;
}

const StreamingTextureServices::Binding* StreamingTextureServices::existingBinding(g64tex::Texture& texture, uint32_t frameKey) const {
    const auto textureEntry = bindings_.find(&texture);
    if (textureEntry == bindings_.end()) return nullptr;
    const auto entry = textureEntry->second.find(frameKey);
    return entry == textureEntry->second.end() ? nullptr : &entry->second;
}

void StreamingTextureServices::rememberBinding(g64tex::Texture* texture, uint32_t frameKey, Binding* binding) {
    bindingCache_[bindingSlot(texture, frameKey, kCachedBindings)] = CachedBinding{texture, frameKey, bindingGeneration_, binding};
}

ITexture* StreamingTextureServices::wrap(g64tex::Texture* texture) {
    g64tex::TextureFront* front = g64tex::TextureFront::of(system_, texture);
    return reinterpret_cast<ITexture*>(static_cast<g64tex::gmod::ITexture*>(front));
}

std::string StreamingTextureServices::realName(const char* name) const {
    std::string real = name ? name : "";
    constexpr int kMostAliases = 8;   // stock follows them without end
    for (int i = 0; names_ && i < kMostAliases; ++i) {
        std::optional<std::string> behind = names_->aliased(g64tex::TextureSystem::normalizeName(real));
        if (!behind || system_.findLoaded(real)) break;
        real = std::move(*behind);
    }
    return real;
}

std::string StreamingTextureServices::nameToLoad(const char* name, std::string real) const {
    return !name || system_.findLoaded(real) ? std::move(real) : std::string(name);
}

ITexture* StreamingTextureServices::lightmapPage(const std::string& name) {
    if (!names_ || name.find('[') == std::string::npos || system_.findLoaded(name)) return nullptr;
    return reinterpret_cast<ITexture*>(static_cast<g64tex::gmod::ITexture*>(names_->lightmapPage(g64tex::TextureSystem::normalizeName(name))));
}

bool StreamingTextureServices::isLoaded(const char* name) {
    const std::string real = realName(name);
    return system_.findLoaded(real) || lightmapPage(real);
}

ITexture* StreamingTextureServices::load(const char* wantedName, const char* textureGroup, int) {
    std::string real = realName(wantedName);
    if (ITexture* page = lightmapPage(real)) return page;
    real = nameToLoad(wantedName, std::move(real));
    const char* name = real.c_str();
    // The creation flags a material asks for (the normal map flag) are properties the file already carries.
    g64tex::Texture* texture = system_.loadFile(name, textureGroup);
    // Nobody made the copy of the frame that a material names: stock shows the frame itself (0x1BF17).
    if (_stricmp(name, "_rt_FullFrameFB1") == 0) {
        texture->waitForHeader();
        if (texture->state() == g64tex::TextureState::Failed) {
            system_.release(texture);
            texture = system_.loadFile("_rt_FullScreen", textureGroup);
        }
    }
    system_.tellMessages(*texture);
    return wrap(texture);
}

// The count goes back without the rule of a texture that is removed when its last reference goes (TextureSystem::release): the
// caller has had no chance to take its own yet.
ITexture* StreamingTextureServices::find(const char* name, const char* textureGroup, int creationFlags) {
    ITexture* texture = load(name, textureGroup, creationFlags);
    if (g64tex::TextureFront* front = g64tex::TextureFront::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture))) front->texture().release();
    return texture;
}

ITexture* StreamingTextureServices::loadCubeMap(const char* name, int) {
    std::string real = realName(name);
    if (ITexture* page = lightmapPage(real)) return page;
    g64tex::Texture* texture = system_.loadFile(nameToLoad(name, std::move(real)), kCubeMapGroup);
    system_.tellMessages(*texture);
    return wrap(texture);
}

ITexture* StreamingTextureServices::readAhead(const char* name, const char* textureGroup, bool cubemap) {
    std::string real = realName(name);
    if (ITexture* page = lightmapPage(real)) return page;
    return wrap(system_.loadFile(nameToLoad(name, std::move(real)), cubemap ? kCubeMapGroup : textureGroup));
}

bool StreamingTextureServices::awaitHeader(ITexture* texture) {
    g64tex::TextureFront* front = g64tex::TextureFront::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture));
    if (!front) return LightmapPageTexture::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture)) != nullptr;
    front->texture().waitForHeader();
    return front->texture().state() != g64tex::TextureState::Failed;
}

ShaderApiTextureHandle StreamingTextureServices::apiHandle(ITexture* texture, int frame, int) {
    g64tex::TextureFront* front = g64tex::TextureFront::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture));
    if (!front) {
        const LightmapPageTexture* page = LightmapPageTexture::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture));
        return names_ && page ? names_->lightmapHandle(*page) : 0;
    }
    g64tex::Texture& source = front->texture();
    const uint32_t frames = source.headerReady() ? source.props().frames : 1;
    const uint32_t frameIndex = frames > 1 && frame > 0 ? static_cast<uint32_t>(frame) % frames : 0;
    markBound(source);

    const g64tex::TextureView view = source.view(frameIndex);
    if (!view.gpu && isNullTarget(source)) return bindNullTarget(source, view.version);
    return bind(source, frameIndex, view.gpu ? view : currentView(source, frameIndex));
}

g64tex::TextureView StreamingTextureServices::currentView(const g64tex::Texture& source, uint32_t frameIndex) const {
    const g64tex::TextureView view = source.view(frameIndex);
    return view.gpu ? view : system_.standIn(g64tex::StandInKind::Texture2D);   // the header is not read yet: its type is unknown
}

void StreamingTextureServices::refreshBinding(void* services, void* texture, uint64_t frameKey) {
    auto* self = static_cast<StreamingTextureServices*>(services);
    auto& source = *static_cast<g64tex::Texture*>(texture);
    self->bind(source, static_cast<uint32_t>(frameKey), self->currentView(source, static_cast<uint32_t>(frameKey)));
}

void StreamingTextureServices::markBound(ITexture* texture) {
    if (g64tex::TextureFront* front = g64tex::TextureFront::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture))) markBound(front->texture());
}

void StreamingTextureServices::markBound(g64tex::Texture& texture) {
    // a worker's binds count once its slice is kept: one that is not may have gone past what the render thread then draws
    if (t_drawRun && t_drawRun->context) t_drawRun->deferred.push_back({&StreamingTextureServices::applyBoundMark, this, &texture, system_.frame()});
    else applyBoundMark(this, &texture, system_.frame());
}

void StreamingTextureServices::applyBoundMark(void* services, void* texture, uint64_t frame) {
    if (static_cast<g64tex::Texture*>(texture)->markBound(frame))
        static_cast<StreamingTextureServices*>(services)->boundMarks_.fetch_add(1, std::memory_order_relaxed);
}

bool StreamingTextureServices::askBinding(ITexture* texture) {
    g64tex::TextureFront* front = g64tex::TextureFront::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture));
    return front && front->texture().askBinding();
}

// Not marked bound for the streaming: the variable that names the texture may be one its shader does not read.
void StreamingTextureServices::makeBindings(ITexture* texture) {
    g64tex::TextureFront* front = g64tex::TextureFront::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture));
    if (!front) return;
    g64tex::Texture& source = front->texture();
    const uint32_t frames = source.headerReady() ? std::clamp(source.props().frames, 1u, kFramesAhead) : 1;
    for (uint32_t frame = 0; frame < frames; ++frame) {
        if (existingBinding(source, frame)) continue;   // a draw's own bind brings it up to date
        const g64tex::TextureView view = source.view(frame);
        if (!view.gpu && isNullTarget(source)) bindNullTarget(source, view.version);
        else if (bind(source, frame, view.gpu ? view : currentView(source, frame))) bindings_[&source][frame].ahead = true;
    }
}

void StreamingTextureServices::noteDrawn(g64tex::Texture& source, uint32_t frameKey) {
    if (inDrawRun()) t_drawRun->deferred.push_back({&StreamingTextureServices::refreshBinding, this, &source, frameKey});
    else bindings_[&source][frameKey].ahead = false;
}

bool StreamingTextureServices::isNullTarget(const g64tex::Texture& texture) {
    return texture.headerReady() && (texture.props().flags & g64tex::VtfFlag::RenderTarget) && texture.props().format == g64tex::ImageFormat::NvNull;
}

// The client's flashlight shadow maps are drawn with _rt_ShadowDummy, a null-format target of the shadow map's size, as
// the colour target. A stand-in in its place made sa12 clip every draw and clear to the stand-in's 4x4 pixels. A resize
// changes the view's version and imports the target again at the new size.
ShaderApiTextureHandle StreamingTextureServices::bindNullTarget(g64tex::Texture& source, uint32_t version) {
    if (inDrawRun()) {
        const Binding* binding = existingBinding(source, 0);
        if (binding && binding->handle && binding->target == Sa12NullColour && binding->version == version) return binding->handle;
        drawRunHazard("a texture binding to make");
        return 0;
    }
    auto [textureEntry, textureIsNew] = bindings_.try_emplace(&source);
    if (textureIsNew) source.bindingMade();
    Binding& binding = textureEntry->second[0];
    if (binding.handle && binding.target == Sa12NullColour && binding.version == version) return binding.handle;
    if (binding.handle) Sa12ReleaseImportedTexture(binding.handle);
    binding = Binding{};

    Sa12ImportInfo info = {};
    info.width = static_cast<int>(source.props().actualWidth);
    info.height = static_cast<int>(source.props().actualHeight);
    info.depth = 1;
    info.mips = 1;
    info.imageFormat = static_cast<int>(g64tex::ImageFormat::NvNull);
    info.target = Sa12NullColour;
    Sa12ImportedViews views = {};
    binding.handle = Sa12ImportTexture(nullptr, &info, &views);
    if (!binding.handle) {
        forgetBindings();
        textureEntry->second.erase(0);
        if (textureEntry->second.empty()) {
            bindings_.erase(textureEntry);
            source.bindingReleased();
        }
        return 0;
    }
    binding.version = version;
    binding.target = Sa12NullColour;
    ++imports_;
    return binding.handle;
}

void StreamingTextureServices::actualSize(ITexture* texture, int& width, int& height) {
    auto* gameTexture = reinterpret_cast<g64tex::gmod::ITexture*>(texture);
    width = gameTexture->GetActualWidth();
    height = gameTexture->GetActualHeight();
}

void StreamingTextureServices::retain(ITexture* texture) {
    if (g64tex::TextureFront* front = g64tex::TextureFront::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture))) front->texture().addRef();
}

void StreamingTextureServices::release(ITexture* texture) {
    if (g64tex::TextureFront* front = g64tex::TextureFront::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture))) system_.release(&front->texture());
}

ShaderApiTextureHandle StreamingTextureServices::apiDepthHandle(ITexture* texture) {
    g64tex::TextureFront* front = g64tex::TextureFront::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture));
    if (!front || !front->texture().depthTexture()) return 0;
    g64tex::Texture& source = front->texture();
    g64tex::TextureView view;
    view.gpu = source.depthTexture();
    view.standIn = false;
    view.version = source.view(0).version;   // changes when a resize recreates the buffers
    return bind(source, kDepthKey, view);
}

ShaderApiTextureHandle StreamingTextureServices::bind(g64tex::Texture& source, uint32_t frameKey, g64tex::TextureView view) {
    // The usual case: the binding exists and still shows this view.
    if (Binding* cached = cachedBinding(&source, frameKey))
        if (cached->handle && cached->gpu == view.gpu && cached->firstMip == view.firstMip && cached->version == view.version) {
            if (cached->ahead) noteDrawn(source, frameKey);
            return cached->handle;
        }
    // A parallel run's threads only read the bindings. One behind its texture (more mips have arrived, its contents were replaced) still
    // shows what the draws before the run bound, and its handle keeps that resource alive: the run draws with it, and the render thread
    // brings it up to date after the run. A render target's must be the one it is now, and so must one made ahead that nothing has
    // drawn with (makeBindings), which can be far behind. One to make cuts the run.
    if (inDrawRun()) {
        const Binding* binding = existingBinding(source, frameKey);
        if (binding && binding->handle && !drawRunForced(DrawRunSite::TextureBinding)) {
            if (binding->gpu == view.gpu && binding->firstMip == view.firstMip && binding->version == view.version) {
                if (binding->ahead) noteDrawn(source, frameKey);
                return binding->handle;
            }
            if (!source.isRenderTarget() && !binding->target && !binding->ahead) {
                t_drawRun->deferred.push_back({&StreamingTextureServices::refreshBinding, this, &source, frameKey});
                return binding->handle;
            }
        }
        drawRunHazard("a texture binding to make");
        return 0;
    }
    auto [textureEntry, textureIsNew] = bindings_.try_emplace(&source);
    if (textureIsNew) source.bindingMade();   // the texture is not freed for as long as sa12 holds handles over its resources
    auto [entry, isNew] = textureEntry->second.try_emplace(frameKey);
    Binding& binding = entry->second;
    rememberBinding(&source, frameKey, &binding);
    if (isNew) {
        if (!importView(source, view, binding)) {
            forgetBindings();
            textureEntry->second.erase(entry);
            if (textureEntry->second.empty()) {
                bindings_.erase(textureEntry);
                source.bindingReleased();
            }
            return 0;
        }
    } else if (binding.gpu != view.gpu || binding.firstMip != view.firstMip || binding.version != view.version) {
        // A texture can change kind under its handle: a failed lookup by name becomes the render target of that name when the game
        // makes it (TextureSystem::createRenderTarget). sa12 makes target views only for a handle imported as a target, and keeps a
        // handle's formats on a retarget, so such a change gets a new handle.
        const Sa12ImportInfo info = importInfo(source, *view.gpu, filtering_);
        if (!binding.handle || info.target != binding.target || info.srvFormat != binding.srvFormat || info.rtvFormat != binding.rtvFormat ||
            info.rtvSrgbFormat != binding.rtvSrgbFormat || info.dsvFormat != binding.dsvFormat) {
            if (binding.handle) Sa12ReleaseImportedTexture(binding.handle);
            binding.handle = 0;
            if (!importView(source, view, binding)) return 0;
        } else if (!retargetView(source, view, binding)) {
            return 0;
        }
    }
    binding.ahead = false;
    return binding.handle;
}

bool StreamingTextureServices::importView(g64tex::Texture& texture, const g64tex::TextureView& view, Binding& binding) {
    const Sa12ImportInfo info = importInfo(texture, *view.gpu, filtering_);
    Sa12ImportedViews views = {};
    binding.handle = Sa12ImportTexture(view.gpu->resource(), &info, &views);
    if (!binding.handle) return false;
    writeViews(*view.gpu, view.firstMip, views);
    clearTarget(*view.gpu, binding.handle);
    binding.gpu = view.gpu;
    binding.firstMip = view.firstMip;
    binding.version = view.version;
    binding.mipped = info.mips > 1;
    binding.target = info.target;
    binding.srvFormat = info.srvFormat;
    binding.rtvFormat = info.rtvFormat;
    binding.rtvSrgbFormat = info.rtvSrgbFormat;
    binding.dsvFormat = info.dsvFormat;
    ++imports_;
    return true;
}

bool StreamingTextureServices::retargetView(const g64tex::Texture& texture, const g64tex::TextureView& view, Binding& binding) {
    Sa12ImportedViews views = {};
    if (!Sa12RetargetTexture(binding.handle, view.gpu->resource(), &views)) return false;
    writeViews(*view.gpu, view.firstMip, views);
    clearTarget(*view.gpu, binding.handle);   // a target comes here only with a new resource, after a resize
    binding.mipped = view.gpu->desc().mips > 1;
    applySampler(texture, binding);   // it may have been made for a stand-in, before the texture's header was read
    binding.gpu = view.gpu;
    binding.firstMip = view.firstMip;
    binding.version = view.version;
    ++retargets_;
    return true;
}

// As stock does when it has made one (0x3FFB8). Water that reads a refraction target nothing has drawn into takes its depth from the
// alpha: 1 is deep water, all fog.
void StreamingTextureServices::clearTarget(const g64tex::GpuTexture& gpu, intptr_t handle) {
    constexpr float kOpaqueBlack[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (gpu.desc().renderTarget) Sa12ClearImportedTarget(handle, kOpaqueBlack);
}

void StreamingTextureServices::writeViews(const g64tex::GpuTexture& gpu, uint32_t firstMip, const Sa12ImportedViews& views) const {
    ID3D12Device* device = Sa12Device();
    gpu.writeSrv(device, views.linear, firstMip, false);
    gpu.writeSrv(device, views.srgb, firstMip, true);
    if (gpu.desc().depthStencil) {
        gpu.writeDsv(device, views.dsv);
    } else if (gpu.desc().renderTarget) {
        gpu.writeRtv(device, views.rtvLinear, 0, false);
        gpu.writeRtv(device, views.rtvSrgb, 0, true);
    }
}

void StreamingTextureServices::setFiltering(const TextureFiltering& filtering) {
    filtering_ = filtering;
    for (const auto& [texture, frames] : bindings_)
        for (const auto& [frame, binding] : frames)
            if (binding.handle && binding.target != Sa12NullColour) applySampler(*texture, binding);
}

void StreamingTextureServices::applySampler(const g64tex::Texture& texture, const Binding& binding) const {
    const Sa12ImportSampler sampler = importSampler(texture.props().flags, binding.mipped, filtering_);
    Sa12SetImportedSampler(binding.handle, &sampler);
}

void StreamingTextureServices::releaseUnusedHandles() {
    releaseHandlesWhere([](const g64tex::Texture& texture) { return texture.refCount() == 0; });
}

void StreamingTextureServices::releaseRemovedHandles() {
    releaseHandlesWhere([](const g64tex::Texture& texture) { return texture.removed() && texture.refCount() == 0; });
}

void StreamingTextureServices::releaseHandlesWhere(bool (*gone)(const g64tex::Texture& texture)) {
    for (auto it = bindings_.begin(); it != bindings_.end();) {
        if (!gone(*it->first)) {
            ++it;
            continue;
        }
        forgetBindings();
        releaseBindings(*it->first, it->second);
        it = bindings_.erase(it);
    }
}

// The last thing this object does with the texture: the texture library may free it from here on.
void StreamingTextureServices::releaseBindings(g64tex::Texture& texture, FrameBindings& frames) {
    for (auto& [frame, binding] : frames)
        if (binding.handle) Sa12ReleaseImportedTexture(binding.handle);
    texture.bindingReleased();
}

}   // namespace g64ms
