#include "texture_stack.h"

#include <algorithm>

#include "core/g64core.h"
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
    g64fs::SearchPaths paths;
    std::unique_ptr<g64tex::SearchPathOpener> files;
    g64tex::GpuUploader uploader;
    std::unique_ptr<g64tex::TextureSystem> system;
    std::unique_ptr<StreamingTextureServices> services;
    uint64_t frame = 0;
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
    impl->files = std::make_unique<g64tex::SearchPathOpener>(impl->paths);

    ID3D12Device* device = Sa12Device();
    if (!device || !impl->uploader.create(device, kUploadRingBytes)) return nullptr;
    g64tex::TextureSystemConfig config;
    config.core = G64CoreGet();
    config.device = device;
    config.uploader = &impl->uploader;
    config.files = impl->files.get();
    impl->system = g64tex::TextureSystem::create(config);
    if (!impl->system) return nullptr;
    impl->services = std::make_unique<StreamingTextureServices>(*impl->system);
    return std::unique_ptr<TextureStack>(new TextureStack(std::move(impl)));
}

TextureServices& TextureStack::services() { return *impl_->services; }

bool TextureStack::settle(uint32_t timeoutMs) { return impl_->system->waitForIdle(timeoutMs); }

void TextureStack::beginFrame() {
    impl_->system->beginFrame(++impl_->frame);
    impl_->system->pump();
}

void TextureStack::releaseUnusedHandles() { impl_->services->releaseUnusedHandles(); }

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
