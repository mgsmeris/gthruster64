// Stand-ins, procedural textures, textures from bits, and render targets.
#include "texture_system.h"

#include "gmod_texture.h"
#include "pixel_convert.h"

#include <algorithm>
#include <cstring>
#include <thread>

namespace g64tex {
namespace {

constexpr uint32_t kStandInSize = 4;
constexpr std::string_view kErrorName = "error";   // stock's error texture is a texture like any other to those who ask IsError
constexpr uint8_t kStandInGrey = 128;
constexpr uint8_t kFlatNormal[4] = {255, 128, 128, 255};   // B, G, R, A: (0.5, 0.5, 1.0) in BGRA order

// Colour formats a render target can take. A format the GPU cannot render to becomes BGRA8888.
bool planRenderTargetColor(ImageFormat requested, GpuFormat& plan, ImageFormat& actual) {
    actual = requested;
    switch (requested) {
        case ImageFormat::Rgba8888: case ImageFormat::Bgra8888: case ImageFormat::Rgba16161616F: case ImageFormat::Rgba16161616:
        case ImageFormat::R32F: case ImageFormat::Rgba32323232F: case ImageFormat::A8:
            return PlanGpuFormat(requested, plan);
        case ImageFormat::I8:   // reads (l, l, l, 1)
            PlanGpuFormat(ImageFormat::A8, plan);
            plan.resource = plan.view = DXGI_FORMAT_R8_UNORM;
            plan.swizzle = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 0, 0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
            return true;
        case ImageFormat::Rgb323232F:
            actual = ImageFormat::Rgba32323232F;
            return PlanGpuFormat(actual, plan);
        default:
            actual = ImageFormat::Bgra8888;
            return PlanGpuFormat(actual, plan);
    }
}

GpuFormat depthPlan(ImageFormat requested, bool reversed, DXGI_FORMAT& depthView) {
    GpuFormat plan;
    const bool sixteen = requested == ImageFormat::NvDst16 || requested == ImageFormat::AtiDst16;
    if (reversed) {   // the float formats the renderer reverses its depth in: a plain float for 16 bits, a float with stencil for 24
        plan.resource = sixteen ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R32G8X24_TYPELESS;
        plan.view = sixteen ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        plan.bytes = sixteen ? 4 : 8;
        depthView = sixteen ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        return plan;
    }
    plan.resource = sixteen ? DXGI_FORMAT_R16_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;
    plan.view = sixteen ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    plan.bytes = sixteen ? 2 : 4;
    depthView = sixteen ? DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_D24_UNORM_S8_UINT;
    return plan;
}

// Whether a pixel of a target of `format` has alpha, in the flags of a texture (stock's own table of formats, 0xB8F80).
uint32_t alphaFlagOf(ImageFormat format) {
    switch (format) {
        case ImageFormat::Rgba8888: case ImageFormat::Abgr8888: case ImageFormat::Ia88: case ImageFormat::A8: case ImageFormat::Argb8888:
        case ImageFormat::Bgra8888: case ImageFormat::Dxt3: case ImageFormat::Dxt5: case ImageFormat::Bgra4444: case ImageFormat::Uvwq8888:
        case ImageFormat::Rgba16161616F: case ImageFormat::Rgba16161616: case ImageFormat::Uvlx8888: case ImageFormat::Rgba32323232F:
        case ImageFormat::NvIntz: case ImageFormat::NvNull:
            return VtfFlag::EightBitAlpha;
        case ImageFormat::Bgra5551:
            return VtfFlag::OneBitAlpha;
        default:
            return 0;
    }
}

// The flags stock gives a render target (0x3E720).
uint32_t targetFlagsOf(const RenderTargetDesc& desc) {
    uint32_t flags = desc.textureFlags | VtfFlag::RenderTarget | VtfFlag::NoMip | alphaFlagOf(desc.format);
    if (desc.depth == RenderTargetDepth::None) flags |= VtfFlag::NoDepthBuffer;
    if (desc.depth == RenderTargetDepth::Separate || desc.depth == RenderTargetDepth::Only) flags |= VtfFlag::DepthRenderTarget;
    return flags;
}

uint32_t roundDownToPowerOfTwo(uint32_t value) {
    uint32_t result = 1;
    while (result * 2 <= value) result *= 2;
    return result;
}

}   // namespace

// The rules of the stock function (materialsystem.dll 0x3BC20), which handles the modes Default to ReplayScreenshot and leaves the
// size alone for every other one, LiteralPicmip included. The two full-frame modes round to a power of two only on hardware without
// other sizes, which Direct3D 12 hardware is not. ReplayScreenshot takes its size from the replay system's quality setting there;
// the game has no replay system, so the size asked for is rounded down instead.
void ResolveRenderTargetSize(const RenderTargetDesc& desc, int backWidth, int backHeight, int picmip, int& width, int& height) {
    width = desc.width;
    height = desc.height;
    const auto halve = [&] {
        width >>= 1;
        height >>= 1;
    };
    switch (desc.sizeMode) {
        case RenderTargetSize::Default:   // halved as a whole until it fits the frame buffer
            while (width > backWidth) halve();
            while (height > backHeight) halve();
            break;
        case RenderTargetSize::Picmip:   // the picmip first, then each side on its own
            for (int level = picmip; level > 0; --level) halve();
            while (width > backWidth) width >>= 1;
            while (height > backHeight) height >>= 1;
            break;
        case RenderTargetSize::Hdr:
            width = backWidth / 4;
            height = backHeight / 4;
            break;
        case RenderTargetSize::FullFrameBuffer:
        case RenderTargetSize::FullFrameBufferRoundedUp:
            width = backWidth;
            height = backHeight;
            break;
        case RenderTargetSize::Offscreen:
            while (width > backWidth || height > backHeight) halve();
            break;
        case RenderTargetSize::ReplayScreenshot:
            width = static_cast<int>(roundDownToPowerOfTwo(static_cast<uint32_t>(std::max(width, 1))));
            height = static_cast<int>(roundDownToPowerOfTwo(static_cast<uint32_t>(std::max(height, 1))));
            break;
        case RenderTargetSize::NoChange:
        case RenderTargetSize::Literal:
        case RenderTargetSize::LiteralPicmip:
            break;
    }
    width = std::max(width, 1);
    height = std::max(height, 1);
}

TextureView TextureSystem::standIn(StandInKind kind) const {
    TextureView view;
    view.gpu = standIns_[static_cast<size_t>(kind)].get();
    return view;
}

bool TextureSystem::createStandIns() {
    GpuFormat plan;
    if (!PlanGpuFormat(ImageFormat::Bgra8888, plan)) return false;
    constexpr uint32_t kPixels = kStandInSize * kStandInSize;
    uint8_t grey[kPixels * 4], normal[kPixels * 4];
    for (uint32_t i = 0; i < kPixels; i++) {
        std::memset(grey + i * 4, kStandInGrey, 4);
        std::memcpy(normal + i * 4, kFlatNormal, 4);
    }
    // Stock's checkerboard (0x4E9F0, 0x52420): magenta, and black at half alpha, in squares of four pixels.
    constexpr uint32_t kErrorSize = 32, kErrorSquare = 4;
    std::vector<uint8_t> error(kErrorSize * kErrorSize * 4);
    for (uint32_t i = 0; i < kErrorSize * kErrorSize; i++) {
        constexpr uint8_t kMagenta[4] = {255, 0, 255, 255}, kBlack[4] = {0, 0, 0, 128};
        std::memcpy(error.data() + i * 4, ((i % kErrorSize) ^ (i / kErrorSize)) & kErrorSquare ? kBlack : kMagenta, 4);
    }
    struct Spec {
        StandInKind kind;
        bool cube;
        uint32_t depth;
        const uint8_t* pixels;
        uint32_t size = kStandInSize;
    };
    const Spec specs[] = {{StandInKind::Texture2D, false, 1, grey}, {StandInKind::Cube, true, 1, grey},
                          {StandInKind::Volume, false, kStandInSize, grey}, {StandInKind::Normal, false, 1, normal},
                          {StandInKind::Error, false, 1, error.data(), kErrorSize}};
    std::vector<uint8_t> volume(kPixels * 4 * kStandInSize);
    for (uint32_t z = 0; z < kStandInSize; z++) std::memcpy(volume.data() + z * kPixels * 4, grey, kPixels * 4);
    for (const Spec& spec : specs) {
        GpuTextureDesc desc;
        desc.width = desc.height = spec.size;
        desc.depth = spec.depth;
        desc.cube = spec.cube;
        desc.format = plan;
        std::unique_ptr<GpuTexture> gpu = GpuTexture::create(config_.device, desc);
        if (!gpu) return false;
        const uint8_t* pixels = spec.depth > 1 ? volume.data() : spec.pixels;
        for (uint32_t slice = 0; slice < gpu->arraySlices(); slice++)
            if (!config_.uploader->uploadImage(*gpu, 0, slice, ImageFormat::Bgra8888, pixels)) return false;
        standIns_[static_cast<size_t>(spec.kind)] = std::move(gpu);
    }
    config_.uploader->waitIdle();
    return true;
}

std::unique_ptr<TextureSystem> TextureSystem::create(const TextureSystemConfig& config) {
    std::unique_ptr<TextureSystem> system(new TextureSystem(config));
    system->picmip_.store(config.picmip);
    if (!system->createStandIns()) return nullptr;
    return system;
}

Texture* TextureSystem::adopt(std::unique_ptr<Texture> texture) {
    Texture* raw = texture.get();
    raw->addRef();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!raw->name_.empty()) byName_[raw->name_] = raw;
    textures_.push_back(std::move(texture));
    return raw;
}

Texture* TextureSystem::createProcedural(std::string_view name, std::string_view group, uint32_t width, uint32_t height,
                                         ImageFormat format, uint32_t flags) {
    GpuFormat plan;
    if (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension || !PlanGpuFormat(format, plan)) return nullptr;
    auto texture = std::unique_ptr<Texture>(new Texture(*this, normalizeName(name), std::string(group), TextureKind::Procedural));
    TextureProps& props = texture->props_;
    props.mappingWidth = props.actualWidth = width;
    props.mappingHeight = props.actualHeight = height;
    props.flags = flags | VtfFlag::Procedural;
    props.format = format;
    props.mips = static_cast<uint32_t>(GameMipCount(width, height, 1, flags));
    GpuTextureDesc desc;
    desc.width = width;
    desc.height = height;
    desc.mips = props.mips;
    desc.format = plan;
    std::unique_ptr<GpuTexture> gpu = GpuTexture::create(config_.device, desc);
    if (!gpu) return nullptr;
    texture->frames_.push_back(std::move(gpu));
    texture->headerReady_.store(true, std::memory_order_release);
    texture->state_.store(TextureState::HeaderRead, std::memory_order_release);   // Full once the first upload ran
    return adopt(std::move(texture));
}

Texture* TextureSystem::createFromBits(std::string_view name, std::string_view group, uint32_t width, uint32_t height, int mips,
                                       ImageFormat format, const uint8_t* bits, size_t bytes, uint32_t flags) {
    if (mips < 1 || mips > FullMipCount(width, height, 1)) return nullptr;
    uint64_t needed = 0;
    for (int mip = 0; mip < mips; mip++) needed += ImageBytes(format, MipDimension(width, mip), MipDimension(height, mip), 1);
    if (needed == 0 || needed > bytes) return nullptr;
    Texture* texture = createProcedural(name, group, width, height, format, mips == 1 ? flags | VtfFlag::NoMip : flags);
    if (!texture) return nullptr;
    texture->props_.mips = static_cast<uint32_t>(mips);
    // createProcedural sized the GPU texture for a full chain; rebuild it with exactly the mips given.
    GpuTextureDesc desc = texture->frames_[0]->desc();
    desc.mips = static_cast<uint32_t>(mips);
    std::unique_ptr<GpuTexture> gpu = GpuTexture::create(config_.device, desc);
    if (!gpu) {
        release(texture);
        return nullptr;
    }
    texture->frames_[0] = std::move(gpu);
    texture->retainedBits_.assign(bits, bits + needed);
    const uint8_t* cursor = bits;
    for (int mip = 0; mip < mips; mip++) {
        if (!texture->uploadImage(static_cast<uint32_t>(mip), 0, 0, format, cursor)) {
            release(texture);
            return nullptr;
        }
        cursor += ImageBytes(format, MipDimension(width, mip), MipDimension(height, mip), 1);
    }
    texture->flushUploads();
    return texture;
}

bool TextureSystem::createRenderTargetResources(Texture& texture, int width, int height) {
    const RenderTargetDesc& desc = texture.renderTarget_;
    TextureProps& props = texture.props_;
    props = TextureProps{};
    props.mappingWidth = props.actualWidth = static_cast<uint32_t>(width);
    props.mappingHeight = props.actualHeight = static_cast<uint32_t>(height);
    props.flags = targetFlagsOf(desc);
    props.mips = 1;
    texture.frames_.clear();
    texture.wholeUploaded_ = false;
    texture.depth_.reset();

    if (desc.depth == RenderTargetDepth::Only || IsDepthFormat(desc.format)) {   // the texture is itself a depth buffer
        GpuTextureDesc depth;
        depth.width = static_cast<uint32_t>(width);
        depth.height = static_cast<uint32_t>(height);
        depth.format = depthPlan(desc.format, config_.reversedDepth, depth.depthView);
        depth.depthStencil = true;
        std::unique_ptr<GpuTexture> gpu = GpuTexture::create(config_.device, depth);
        props.format = desc.format;
        if (!gpu) return false;
        texture.frames_.push_back(std::move(gpu));
        return true;
    }
    if (desc.format != ImageFormat::NvNull) {
        GpuTextureDesc color;
        color.width = static_cast<uint32_t>(width);
        color.height = static_cast<uint32_t>(height);
        color.renderTarget = true;
        if (!planRenderTargetColor(desc.format, color.format, props.format)) return false;
        std::unique_ptr<GpuTexture> gpu = GpuTexture::create(config_.device, color);
        if (!gpu) return false;
        texture.frames_.push_back(std::move(gpu));
    } else {
        props.format = ImageFormat::NvNull;   // a target that takes no memory
    }
    if (desc.depth == RenderTargetDepth::Separate) {
        GpuTextureDesc depth;
        depth.width = static_cast<uint32_t>(width);
        depth.height = static_cast<uint32_t>(height);
        depth.format = depthPlan(ImageFormat::NvDst24, config_.reversedDepth, depth.depthView);
        depth.depthStencil = true;
        texture.depth_ = GpuTexture::create(config_.device, depth);
        if (!texture.depth_) return false;
    }
    return true;
}

// The target a second call for `held` asks for: stock keeps the flags the texture has and adds the new ones (0x3E630).
RenderTargetDesc TextureSystem::redefined(const Texture& held, RenderTargetDesc desc) {
    desc.textureFlags |= held.props_.flags & ~VtfFlag::DepthRenderTarget;
    return desc;
}

RenderTargetUse TextureSystem::renderTargetUse(std::string_view name, const RenderTargetDesc& asked) const {
    Texture* held = name.empty() ? nullptr : findLoaded(name);
    if (!held) return RenderTargetUse::Make;
    held->waitForHeader();
    if (held->isRenderTarget()) {
        const RenderTargetDesc& has = held->renderTarget_;
        const RenderTargetDesc desc = redefined(*held, asked);
        int width, height;
        ResolveRenderTargetSize(desc, backWidth_, backHeight_, picmip_.load(), width, height);
        const bool same = desc.width == has.width && desc.height == has.height && desc.sizeMode == has.sizeMode && desc.format == has.format &&
                          desc.depth == has.depth && desc.renderTargetFlags == has.renderTargetFlags && targetFlagsOf(desc) == held->props_.flags &&
                          static_cast<uint32_t>(width) == held->props_.actualWidth && static_cast<uint32_t>(height) == held->props_.actualHeight;
        return same ? RenderTargetUse::Empty : RenderTargetUse::Redefine;
    }
    return held->kind_ == TextureKind::File && held->state() == TextureState::Failed && held->name_ != kErrorName ? RenderTargetUse::Redefine : RenderTargetUse::Refuse;
}

// As stock (0x4C5D0): one texture for a name. A target that is there is made again in place, and so is a texture whose file is missing
// (a material can name the target before the game makes it, _rt_FullScreen at start). Whatever holds the texture then draws the new
// target; its shader API handles are imported anew (StreamingTextureServices::bind).
Texture* TextureSystem::createRenderTarget(std::string_view name, std::string_view group, const RenderTargetDesc& asked) {
    const RenderTargetUse use = renderTargetUse(name, asked);
    if (use == RenderTargetUse::Refuse) {
        if (config_.warn) config_.warn("Tried to create a render target, but a non RT texture with same name (%s) already exists!\n", std::string(name).c_str());
        return nullptr;
    }
    // The one held, with a reference more. Null also when a load on another thread has read the name anew since the look above: the
    // target is then made as for a name nobody has.
    Texture* held = use == RenderTargetUse::Make ? nullptr : holdLoaded(name);
    if (held && use == RenderTargetUse::Empty) {
        TextureFront::of(*this, held)->Download(nullptr, 0);
        return held;
    }
    auto texture = std::unique_ptr<Texture>(new Texture(*this, normalizeName(name), std::string(group), TextureKind::RenderTarget));
    texture->renderTarget_ = held ? redefined(*held, asked) : asked;
    int width, height;
    ResolveRenderTargetSize(texture->renderTarget_, backWidth_, backHeight_, picmip_.load(), width, height);
    if (!createRenderTargetResources(*texture, width, height)) {
        if (held) release(held);
        return nullptr;
    }
    texture->headerReady_.store(true, std::memory_order_release);
    texture->publish(0);
    if (!held) return adopt(std::move(texture));

    const bool failed = held->state() == TextureState::Failed;
    const Texture::Residency* before = held->residency_.load();
    const uint32_t version = before ? before->version : 0;
    while (!held->swapContents(*texture)) std::this_thread::yield();   // the last step of a failed file's chain ends after its header is ready
    held->residencyHistory_.push_back({0, version + 1});
    held->residency_.store(&held->residencyHistory_.back(), std::memory_order_release);
    if (failed) failed_.fetch_sub(1, std::memory_order_relaxed);
    retired_.push_back({std::move(texture), frame_.load(std::memory_order_relaxed)});
    return held;
}

void TextureSystem::onBackBufferResized(int width, int height) {
    backWidth_ = width;
    backHeight_ = height;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& texture : textures_) {
        if (texture->kind_ != TextureKind::RenderTarget) continue;
        int newWidth, newHeight;
        ResolveRenderTargetSize(texture->renderTarget_, width, height, picmip_.load(), newWidth, newHeight);
        if (static_cast<uint32_t>(newWidth) == texture->props_.actualWidth && static_cast<uint32_t>(newHeight) == texture->props_.actualHeight)
            continue;
        if (!createRenderTargetResources(*texture, newWidth, newHeight)) log("textures: render target %s: resize to %dx%d failed", texture->name_.c_str(), newWidth, newHeight);
        texture->residencyHistory_.push_back({0, texture->residency_.load()->version + 1});
        texture->residency_.store(&texture->residencyHistory_.back(), std::memory_order_release);
    }
}

}   // namespace g64tex
