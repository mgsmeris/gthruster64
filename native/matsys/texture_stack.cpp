#include "texture_stack.h"

#include <algorithm>

#include "core/g64core.h"
#include "diag.h"
#include "render/textures/fs_source.h"
#include "render/textures/pixel_convert.h"
#include "sa12/sa12_import.h"
#include "texture_services.h"

extern "C" const G64Core* G64CoreGet();

namespace g64ms {

namespace {
constexpr uint64_t kUploadRingBytes = 8ull << 20;
}

struct TextureStack::Impl {
    g64fs::SearchPaths paths;                          // the search paths of the stack made from directories and packs
    std::unique_ptr<g64tex::SearchPathOpener> ownFiles;
    const g64tex::FileOpener* files = nullptr;
    TextureNames* names = nullptr;
    g64tex::GpuUploader uploader;
    std::unique_ptr<g64tex::TextureSystem> system;
    std::unique_ptr<StreamingTextureServices> services;
};

TextureStack::TextureStack(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

TextureStack::~TextureStack() {
    if (!impl_) return;
    impl_->system->waitForIdle(5000);
    impl_->services.reset();   // releases the shader API handles before the textures go
    impl_->system.reset();
}

std::unique_ptr<TextureStack> TextureStack::create(const std::vector<std::string>& searchPaths) {
    auto impl = std::make_unique<Impl>();
    for (const std::string& path : searchPaths) impl->paths.add(path, "game", g64fs::AddType::ToTail);
    impl->ownFiles = std::make_unique<g64tex::SearchPathOpener>(impl->paths);
    impl->files = impl->ownFiles.get();
    return start(std::move(impl));
}

std::unique_ptr<TextureStack> TextureStack::create(const g64tex::FileOpener& files, TextureNames* names) {
    auto impl = std::make_unique<Impl>();
    impl->names = names;
    impl->files = &files;
    return start(std::move(impl));
}

std::unique_ptr<TextureStack> TextureStack::start(std::unique_ptr<Impl> impl) {
    ID3D12Device* device = Sa12Device();
    if (!device || !impl->uploader.create(device, kUploadRingBytes)) return nullptr;
    g64tex::TextureSystemConfig config;
    config.core = G64CoreGet();
    config.device = device;
    config.integerHdr = &Sa12IntegerHdr;
    config.warn = &Warn;
    config.reversedDepth = Sa12ReversedDepth();
    config.uploader = &impl->uploader;
    config.files = impl->files;
    impl->system = g64tex::TextureSystem::create(config);
    if (!impl->system) return nullptr;
    impl->services = std::make_unique<StreamingTextureServices>(*impl->system, impl->names);
    return std::unique_ptr<TextureStack>(new TextureStack(std::move(impl)));
}

TextureServices& TextureStack::services() { return *impl_->services; }

bool TextureStack::isLoaded(const char* name) const { return impl_->services->isLoaded(name); }

std::string TextureStack::realName(const char* name) const { return impl_->services->realName(name); }

// The reference goes back without the rule of a texture that is removed with its last one (TextureSystem::release): the texture
// waits for its first use.
void TextureStack::prefetch(const char* name, const char* group) {
    impl_->system->loadFile(name, group)->release();
}

ITexture* TextureStack::createProcedural(const char* name, const char* group, int width, int height, int format, uint32_t flags) {
    g64tex::Texture* texture = impl_->system->createProcedural(name, group, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                                                               static_cast<g64tex::ImageFormat>(format), flags);
    return texture ? impl_->services->wrap(texture) : nullptr;
}

ITexture* TextureStack::createFromBits(const char* name, const char* group, int width, int height, int mips, int format,
                                       const uint8_t* bits, size_t bytes, uint32_t flags) {
    g64tex::Texture* texture = impl_->system->createFromBits(name, group, static_cast<uint32_t>(width), static_cast<uint32_t>(height), mips,
                                                             static_cast<g64tex::ImageFormat>(format), bits, bytes, flags);
    return texture ? impl_->services->wrap(texture) : nullptr;
}

void TextureStack::finishUploads(ITexture* texture) { impl_->system->finishUploads(g64tex::TextureFront::from(reinterpret_cast<g64tex::gmod::ITexture*>(texture))->texture()); }

static g64tex::RenderTargetDesc descOf(const RenderTargetRequest& request) {
    g64tex::RenderTargetDesc desc;
    desc.width = request.width;
    desc.height = request.height;
    desc.sizeMode = static_cast<g64tex::RenderTargetSize>(request.sizeMode);
    desc.format = static_cast<g64tex::ImageFormat>(request.format);
    desc.depth = static_cast<g64tex::RenderTargetDepth>(request.depthMode);
    desc.textureFlags = request.textureFlags;
    desc.renderTargetFlags = request.renderTargetFlags;
    return desc;
}

bool TextureStack::redefinesTexture(const char* name, const RenderTargetRequest& request) const {
    return impl_->system->renderTargetUse(name, descOf(request)) == g64tex::RenderTargetUse::Redefine;
}

ITexture* TextureStack::createRenderTarget(const char* name, const char* group, const RenderTargetRequest& request) {
    g64tex::Texture* texture = impl_->system->createRenderTarget(name, group, descOf(request));
    return texture ? impl_->services->wrap(texture) : nullptr;
}

void TextureStack::setTargetClear(std::function<void(ITexture*)> clear) {
    impl_->system->setTargetClear([clear = std::move(clear)](g64tex::gmod::ITexture* target) { clear(reinterpret_cast<ITexture*>(target)); });
}

void TextureStack::onBackBufferResized(int width, int height) { impl_->system->onBackBufferResized(width, height); }

void TextureStack::setPicmip(int picmip) { impl_->system->setPicmip(picmip); }
void TextureStack::setFiltering(bool trilinear, int anisotropicLevel) { impl_->services->setFiltering({trilinear, anisotropicLevel}); }
bool TextureStack::replacementsReady() const { return impl_->system->replacementsReady(); }
void TextureStack::applyReplacements() { impl_->system->applyReplacements(); }

size_t TextureStack::textureCount() const {
    const g64tex::TextureStats stats = impl_->system->stats();
    return static_cast<size_t>(stats.texturesLoaded + stats.texturesFailed);
}

bool TextureStack::settle(uint32_t timeoutMs) { return impl_->system->waitForIdle(timeoutMs); }

void TextureStack::beginFrame() {
    impl_->system->beginFrame(impl_->system->frame() + 1);
}

void TextureStack::releaseUnusedHandles() { impl_->services->releaseUnusedHandles(); }

void TextureStack::removeUnused() {
    impl_->services->releaseUnusedHandles();
    impl_->system->removeUnused();
}

void TextureStack::noteMount() { impl_->system->noteMount(); }

size_t TextureStack::reread(const std::function<bool(const std::string& name)>& wanted) {
    return impl_->system->reread([&](const g64tex::Texture& texture) { return wanted(texture.name()); });
}

bool TextureStack::takeHandlesToRelease() { return impl_->system->takeHandlesToRelease(); }
void TextureStack::releaseRemovedHandles() { impl_->services->releaseRemovedHandles(); }
void TextureStack::collectUploadSubmissions() { impl_->system->collectSubmissions(); }
bool TextureStack::submitCollectedUploads() { return impl_->system->submitCollected(); }
void TextureStack::awaitCollectedUploads() { impl_->system->awaitCollected(); }

bool TextureStack::averageColour(const char* name, float rgba[4]) const {
    const std::string file = "materials/" + g64tex::TextureSystem::normalizeName(name) + ".vtf";
    const std::unique_ptr<g64tex::ByteSource> source = impl_->files->open(file);
    g64tex::VtfInfo info;
    if (!source || g64tex::ReadVtfInfo(*source, info) != g64tex::VtfError::None) return false;
    const int last = static_cast<int>(info.mips) - 1;
    std::vector<uint8_t> bytes;
    if (g64tex::ReadVtfMips(*source, info, last, last, bytes) != g64tex::VtfError::None) return false;
    const uint64_t offset = g64tex::VtfFaceOffset(info, last, 0, 0) - g64tex::VtfMipSpan(info, last, last).offset;
    const uint32_t width = std::max(info.width >> last, 1u), height = std::max(info.height >> last, 1u);
    std::vector<float> colour(static_cast<size_t>(width) * height * 4);
    if (!g64tex::DecodeToRgbaF(info.format, bytes.data() + offset, width, height, 1, colour.data())) return false;
    rgba[0] = rgba[1] = rgba[2] = rgba[3] = 0;
    for (size_t pixel = 0; pixel < static_cast<size_t>(width) * height; ++pixel)
        for (int channel = 0; channel < 4; ++channel) rgba[channel] += colour[pixel * 4 + channel];
    for (int channel = 0; channel < 4; ++channel) rgba[channel] /= static_cast<float>(width * height);
    return true;
}

bool TextureStack::failed(const char* name) const {
    const g64tex::Texture* texture = impl_->system->findLoaded(name);
    return texture && texture->state() == g64tex::TextureState::Failed;
}

uint64_t TextureStack::imports() const { return impl_->services->imports(); }
uint64_t TextureStack::retargets() const { return impl_->services->retargets(); }

}   // namespace g64ms
