#include "shader_util.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <vector>

#include "diag.h"
#include "render/textures/pixel_convert.h"

namespace g64ms {

namespace {

constexpr const char* kFullFrameName0 = "_rt_FullFrameFB";
constexpr const char* kFullFrameName1 = "_rt_FullFrameFB1";
constexpr const char* kRenderTargetGroup = "RenderTargets";
constexpr const char* kMorphAccumulatorName = "_rt_MorphAccumulator";
constexpr const char* kMorphWeightName = "_rt_MorphWeight";

constexpr const char* kOtherGroup = "Other textures";

// The render target a morph standard texture id stands for, or null for any other id.
const char* morphTextureName(StandardTextureId_t id) {
    if (id == TEXTURE_MORPH_ACCUMULATOR) return kMorphAccumulatorName;
    if (id == TEXTURE_MORPH_WEIGHTS) return kMorphWeightName;
    return nullptr;
}

// The game file a standard texture id stands for, or null for any other id. Stock's texture manager loads these two in
// its standard texture set up (materialsystem.dll 0x18004EE29 and 0x18004EE67, "Other textures").
const char* standardTextureFile(StandardTextureId_t id) {
    if (id == TEXTURE_SHADOW_NOISE_2D) return "engine/NormalizedRandomDirections2D";
    if (id == TEXTURE_IDENTITY_LIGHTWARP) return "dev/IdentityLightWarp";
    return nullptr;
}

// Pitch of one image row, in bytes, for the formats the shader API converts.
size_t rowBytes(g64tex::ImageFormat format, int width) {
    return static_cast<size_t>(g64tex::ImageBytes(format, static_cast<uint32_t>(width), 1, 1));
}

// The library's textures (ITexture of this folder) carry GMod's ITexture layout, which is what the shader DLLs call through the
// SDK's declaration: one object seen through two headers. This is the only place the two meet.
::ITexture* sdkTexture(ITexture* texture) { return reinterpret_cast<::ITexture*>(texture); }

}   // namespace

::ITexture* ShaderUtil::GetRenderTargetEx(int id) { return sdkTexture(targets_ ? targets_->renderTarget(id) : nullptr); }

bool ShaderUtil::ConvertImageFormat(unsigned char* src, ImageFormat srcFormat, unsigned char* dst, ImageFormat dstFormat, int width,
                                    int height, int srcStride, int dstStride) {
    const auto from = static_cast<g64tex::ImageFormat>(srcFormat);
    const auto to = static_cast<g64tex::ImageFormat>(dstFormat);
    if (width <= 0 || height <= 0) return false;
    const size_t pixels = static_cast<size_t>(width) * height;
    const size_t srcPitch = srcStride ? static_cast<size_t>(srcStride) : rowBytes(from, width);
    const size_t dstPitch = dstStride ? static_cast<size_t>(dstStride) : rowBytes(to, width);

    // Rows are gathered into packed buffers, so strides cost nothing extra and the codecs see whole images.
    const size_t srcPacked = rowBytes(from, width);
    const size_t dstPacked = rowBytes(to, width);
    if (!srcPacked || !dstPacked) return false;
    std::vector<uint8_t> source(srcPacked * height);
    for (int row = 0; row < height; ++row) std::memcpy(&source[srcPacked * row], src + srcPitch * row, srcPacked);

    std::vector<float> colour(pixels * 4);
    if (!g64tex::DecodeToRgbaF(from, source.data(), static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1, colour.data())) return false;
    std::vector<uint8_t> result(dstPacked * height);
    if (!g64tex::EncodeFromRgbaF(to, colour.data(), static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1, result.data())) return false;
    for (int row = 0; row < height; ++row) std::memcpy(dst + dstPitch * row, &result[dstPacked * row], dstPacked);
    return true;
}

int ShaderUtil::GetMemRequired(int width, int height, int depth, ImageFormat format, bool mipmap) {
    const auto valveFormat = static_cast<g64tex::ImageFormat>(format);
    uint64_t total = 0;
    for (;;) {
        total += g64tex::ImageBytes(valveFormat, static_cast<uint32_t>(width), static_cast<uint32_t>(height), static_cast<uint32_t>(depth));
        if (!mipmap || (width == 1 && height == 1 && depth == 1)) break;
        width = width > 1 ? width / 2 : 1;
        height = height > 1 ? height / 2 : 1;
        depth = depth > 1 ? depth / 2 : 1;
    }
    return static_cast<int>(total);
}

const ImageFormatInfo_t& ShaderUtil::ImageFormatInfo(ImageFormat format) const {
    // name, bytes per pixel (per 4x4 block when compressed), red, green, blue and alpha bits, compressed
    static const ImageFormatInfo_t kUnknown = {"UNKNOWN", 0, 0, 0, 0, 0, false};
    static const ImageFormatInfo_t kFormats[] = {
        {"RGBA8888", 4, 8, 8, 8, 8, false},   {"ABGR8888", 4, 8, 8, 8, 8, false},   {"RGB888", 3, 8, 8, 8, 0, false},
        {"BGR888", 3, 8, 8, 8, 0, false},     {"RGB565", 2, 5, 6, 5, 0, false},     {"I8", 1, 0, 0, 0, 0, false},
        {"IA88", 2, 0, 0, 0, 8, false},       {"P8", 1, 0, 0, 0, 0, false},         {"A8", 1, 0, 0, 0, 8, false},
        {"RGB888_BLUESCREEN", 3, 8, 8, 8, 0, false}, {"BGR888_BLUESCREEN", 3, 8, 8, 8, 0, false},
        {"ARGB8888", 4, 8, 8, 8, 8, false},   {"BGRA8888", 4, 8, 8, 8, 8, false},   {"DXT1", 8, 0, 0, 0, 0, true},
        {"DXT3", 16, 0, 0, 0, 8, true},       {"DXT5", 16, 0, 0, 0, 8, true},       {"BGRX8888", 4, 8, 8, 8, 0, false},
        {"BGR565", 2, 5, 6, 5, 0, false},     {"BGRX5551", 2, 5, 5, 5, 0, false},   {"BGRA4444", 2, 4, 4, 4, 4, false},
        {"DXT1_ONEBITALPHA", 8, 0, 0, 0, 1, true}, {"BGRA5551", 2, 5, 5, 5, 1, false}, {"UV88", 2, 8, 8, 0, 0, false},
        {"UVWQ8888", 4, 8, 8, 8, 8, false},   {"RGBA16161616F", 8, 16, 16, 16, 16, false}, {"RGBA16161616", 8, 16, 16, 16, 16, false},
        {"UVLX8888", 4, 8, 8, 8, 8, false},   {"R32F", 4, 32, 0, 0, 0, false},      {"RGB323232F", 12, 32, 32, 32, 0, false},
        {"RGBA32323232F", 16, 32, 32, 32, 32, false},
    };
    const int index = static_cast<int>(format);
    return index >= 0 && index < static_cast<int>(std::size(kFormats)) ? kFormats[index] : kUnknown;
}

void ShaderUtil::BindStandardTexture(Sampler_t sampler, StandardTextureId_t id) {
    if (!api_) return;
    if (id == TEXTURE_FRAME_BUFFER_FULL_TEXTURE_0 || id == TEXTURE_FRAME_BUFFER_FULL_TEXTURE_1) {
        const int which = id == TEXTURE_FRAME_BUFFER_FULL_TEXTURE_0 ? 0 : 1;
        // A parallel run's thread does not load (the texture library's lock): it binds the target the render thread found last.
        if (inDrawRun()) {
            ITexture* known = fullFrame_[which].load(std::memory_order_acquire);
            if (!known) drawRunHazard("a frame buffer texture not looked up yet");
            else if (const ShaderApiTextureHandle handle = textures_->apiHandle(known, 0, 0)) api_->BindTexture(sampler, handle);
            return;
        }
        fullFrame_[which].store(bindNamedTexture(sampler, which == 0 ? kFullFrameName0 : kFullFrameName1, kRenderTargetGroup), std::memory_order_release);
        return;
    }
    if (const char* morphName = morphTextureName(id)) {
        if (inDrawRun()) {
            drawRunHazard("a morph texture bound");
            return;
        }
        bindNamedTexture(sampler, morphName, kRenderTargetGroup);
        return;
    }
    const bool isLightmap = id >= TEXTURE_LIGHTMAP && id <= TEXTURE_LIGHTMAP_BUMPED_FULLBRIGHT;
    if (const char* fileName = standardTextureFile(id)) {
        if (ITexture* texture = fileTexture(id == TEXTURE_SHADOW_NOISE_2D ? shadowNoise_ : identityLightwarp_, fileName))
            if (const ShaderApiTextureHandle handle = textures_->apiHandle(texture, 0, 0)) api_->BindTexture(sampler, handle);
        return;
    }
    // The constant textures (white, black, grey, flat normal) and the normalisation cube maps are made by the shader API itself.
    if (!isLightmap) return;
    // The *_FULLBRIGHT ids ask for a lit-everywhere page; a surface without a lightmap page reads white too.
    const bool fullbright = id == TEXTURE_LIGHTMAP_FULLBRIGHT || id == TEXTURE_LIGHTMAP_BUMPED_FULLBRIGHT;
    int page = fullbright ? LightmapPages::kInvalidPage : lightmaps_.currentPage();
    if (page == LightmapPages::kInvalidPage) page = lightmaps_.whitePage();
    if (const intptr_t handle = lightmaps_.handle(page)) api_->BindTexture(sampler, handle);
}

ITexture* ShaderUtil::bindNamedTexture(Sampler_t sampler, const char* name, const char* group) {
    if (!textures_) return nullptr;
    ITexture* texture = textures_->load(name, group, 0);
    if (const ShaderApiTextureHandle handle = textures_->apiHandle(texture, 0, 0)) api_->BindTexture(sampler, handle);
    return texture;
}

// Loaded on the first bind and kept with one reference: these are bound for every flashlight draw, and a load per bind would
// take the texture library's lock and a reference each time. Two threads binding first both load; one keeps its reference.
ITexture* ShaderUtil::fileTexture(std::atomic<ITexture*>& slot, const char* fileName) {
    if (ITexture* known = slot.load(std::memory_order_acquire)) return known;
    if (!textures_) return nullptr;
    if (inDrawRun()) {
        drawRunHazard("a standard texture not loaded yet");
        return nullptr;
    }
    ITexture* loaded = textures_->load(fileName, kOtherGroup, 0);
    if (!loaded) return nullptr;
    ITexture* first = nullptr;
    if (slot.compare_exchange_strong(first, loaded, std::memory_order_acq_rel)) return loaded;
    textures_->release(loaded);
    return first;
}

void ShaderUtil::BindStandardVertexTexture(VertexTextureSampler_t sampler, StandardTextureId_t id) {
    const char* name = morphTextureName(id);
    if (!api_ || !textures_ || !name) return;
    if (inDrawRun()) {
        drawRunHazard("a morph texture bound");
        return;
    }
    ITexture* texture = textures_->load(name, kRenderTargetGroup, 0);
    if (const ShaderApiTextureHandle handle = textures_->apiHandle(texture, 0, 0)) api_->BindVertexTexture(sampler, handle);
}

void ShaderUtil::GetLightmapDimensions(int* width, int* height) {
    *width = lightmaps_.pageWidth();
    *height = lightmaps_.pageHeight();
}

void ShaderUtil::DrawClearBufferQuad(unsigned char r, unsigned char g, unsigned char b, unsigned char a, bool clearColour, bool clearAlpha,
                                     bool clearDepth) {
    if (clearQuad_ && clearContext_) clearQuad_->draw(*clearContext_, r, g, b, a, clearColour, clearAlpha, clearDepth);
}

void ShaderUtil::GetStandardTextureDimensions(int* width, int* height, StandardTextureId_t id) {
    if (const char* morphName = morphTextureName(id)) {
        *width = *height = 1;
        if (textures_) textures_->actualSize(textures_->load(morphName, kRenderTargetGroup, 0), *width, *height);
        return;
    }
    const bool isLightmap = id >= TEXTURE_LIGHTMAP && id <= TEXTURE_LIGHTMAP_BUMPED_FULLBRIGHT;
    *width = isLightmap ? lightmaps_.pageWidth() : 1;
    *height = isLightmap ? lightmaps_.pageHeight() : 1;
}

void ShaderUtil::GetCurrentColorCorrection(ShaderColorCorrectionInfo_t* info) {
    std::memset(info, 0, sizeof *info);
    if (!colorCorrection_) return;
    ShaderColorCorrectionInfo current{};
    colorCorrection_->GetCurrentColorCorrection(&current);
    info->m_bIsEnabled = current.enabled;
    info->m_nLookupCount = current.lookupCount;
    info->m_flDefaultWeight = current.defaultWeight;
    std::copy(std::begin(current.lookupWeights), std::end(current.lookupWeights), info->m_pLookupWeights);
}

}   // namespace g64ms
