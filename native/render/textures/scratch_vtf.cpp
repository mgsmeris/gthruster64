#include "scratch_vtf.h"

#include "pixel_convert.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace g64tex {
namespace {

constexpr int kFileHeaderBytes = 80;           // the 7.2 layout the file-info queries describe
constexpr float kReflectivityGamma = 2.2f;
constexpr int kLowResSize = 16;
constexpr size_t kMaxResources = 32;

std::atomic<const G64Core*> g_core{nullptr};

}   // namespace

void ScratchVtf::setCore(const G64Core* core) { g_core.store(core); }

void ScratchVtf::reportUnsupported(const char* function) const {
    // Once per function name per process: the tools that call these never run in the game.
    static std::atomic<uint32_t> seenMask{0};
    static const char* const kNames[] = {"GenerateSpheremap", "GenerateHemisphereMap", "FixCubemapFaceOrientation", "PostProcess",
                                         "MatchCubeMapBorders", "Unserialize", "Serialize", "ConvertImageFormat"};
    for (uint32_t i = 0; i < sizeof kNames / sizeof kNames[0]; i++) {
        if (std::strcmp(kNames[i], function) != 0) continue;
        if (!(seenMask.fetch_or(1u << i) & (1u << i)))
            if (const G64Core* core = g_core.load()) core->Log("textures: IVTFTexture::%s is not supported and does nothing", function);
        return;
    }
}

bool ScratchVtf::Init(int width, int height, int depth, ImageFormat format, int flags, int frameCount, int forceMipCount) {
    if (format == gmod::kImageFormatDefault) format = ImageFormat::Rgba32323232F;
    const FormatInfo* info = GetFormatInfo(format);
    if (width < 1 || height < 1 || depth < 1 || frameCount < 1 || width > static_cast<int>(kMaxDimension) ||
        height > static_cast<int>(kMaxDimension) || depth > static_cast<int>(kMaxDimension) || !info || !info->inVtf ||
        format == ImageFormat::P8)
        return false;
    const bool cube = (flags & VtfFlagEnvMap) != 0;
    if (cube && (width != height || depth != 1)) return false;

    width_ = width;
    height_ = height;
    depth_ = depth;
    format_ = format;
    flags_ = flags;
    frames_ = frameCount;
    faces_ = cube ? 6 : 1;
    const int full = FullMipCount(static_cast<uint32_t>(width), static_cast<uint32_t>(height), static_cast<uint32_t>(depth));
    mips_ = forceMipCount > 0 ? std::min(forceMipCount, full) : ((flags & VtfFlagNoMip) ? 1 : full);

    faceBytes_ = 0;
    for (int mip = 0; mip < mips_; mip++) faceBytes_ += static_cast<uint64_t>(ComputeMipSize(mip));
    const uint64_t total = faceBytes_ * static_cast<uint64_t>(faces_) * static_cast<uint64_t>(frames_);
    constexpr uint64_t kMaxImageBytes = 1ull << 31;
    if (total > kMaxImageBytes) {
        width_ = height_ = 0;
        mips_ = 0;
        return false;
    }
    image_.assign(static_cast<size_t>(total), 0);
    return true;
}

void ScratchVtf::mipDimensions(int mip, uint32_t& width, uint32_t& height, uint32_t& depth) const {
    width = MipDimension(static_cast<uint32_t>(width_), mip);
    height = MipDimension(static_cast<uint32_t>(height_), mip);
    depth = MipDimension(static_cast<uint32_t>(depth_), mip);
}

void ScratchVtf::ComputeMipLevelDimensions(int mipLevel, int* width, int* height, int* depth) const {
    uint32_t w, h, d;
    mipDimensions(mipLevel, w, h, d);
    *width = static_cast<int>(w);
    *height = static_cast<int>(h);
    *depth = static_cast<int>(d);
}

int ScratchVtf::ComputeMipSize(int mipLevel) const {
    uint32_t w, h, d;
    mipDimensions(mipLevel, w, h, d);
    return static_cast<int>(ImageBytes(format_, w, h, d));
}

int ScratchVtf::RowSizeInBytes(int mipLevel) const {
    uint32_t w, h, d;
    mipDimensions(mipLevel, w, h, d);
    const FormatInfo* info = GetFormatInfo(format_);
    return static_cast<int>(uint64_t{(w + info->blockSize - 1) / info->blockSize} * info->bytes);
}

int ScratchVtf::FaceSizeInBytes(int mipLevel) const {
    uint32_t w, h, d;
    mipDimensions(mipLevel, w, h, d);
    return static_cast<int>(ImageBytes(format_, w, h, 1));
}

int ScratchVtf::ComputeFaceSize(int startingMipLevel) const {
    int total = 0;
    for (int mip = std::max(startingMipLevel, 0); mip < mips_; mip++) total += ComputeMipSize(mip);
    return total;
}

int ScratchVtf::ComputeTotalSize() const { return ComputeFaceSize(0) * faces_ * frames_; }

void ScratchVtf::ComputeMipLevelSubRect(Rect* source, int mipLevel, Rect* subRect) const {
    if (mipLevel == 0) {
        *subRect = *source;
        return;
    }
    const int roundUp = (1 << mipLevel) - 1;
    subRect->x = source->x >> mipLevel;
    subRect->y = source->y >> mipLevel;
    const int right = (source->x + source->width + roundUp) >> mipLevel;
    const int bottom = (source->y + source->height + roundUp) >> mipLevel;
    int w, h, d;
    ComputeMipLevelDimensions(mipLevel, &w, &h, &d);
    subRect->width = std::min(right, w) - subRect->x;
    subRect->height = std::min(bottom, h) - subRect->y;
}

uint64_t ScratchVtf::mipOffset(int mip) const {
    uint64_t offset = 0;
    for (int m = 0; m < mip; m++) offset += static_cast<uint64_t>(ComputeMipSize(m));
    return offset;
}

unsigned char* ScratchVtf::ImageData(int frame, int face, int mipLevel) {
    if (frame < 0 || frame >= frames_ || face < 0 || face >= faces_ || mipLevel < 0 || mipLevel >= mips_) return nullptr;
    const uint64_t offset = (static_cast<uint64_t>(frame) * faces_ + face) * faceBytes_ + mipOffset(mipLevel);
    return image_.data() + offset;
}

unsigned char* ScratchVtf::ImageData(int frame, int face, int mipLevel, int x, int y, int z) {
    unsigned char* base = ImageData(frame, face, mipLevel);
    if (!base) return nullptr;
    const FormatInfo* info = GetFormatInfo(format_);
    uint32_t w, h, d;
    mipDimensions(mipLevel, w, h, d);
    const uint64_t rowBytes = uint64_t{(w + info->blockSize - 1) / info->blockSize} * info->bytes;
    const uint64_t sliceBytes = rowBytes * ((h + info->blockSize - 1) / info->blockSize);
    return base + static_cast<uint64_t>(z) * sliceBytes + static_cast<uint64_t>(y / info->blockSize) * rowBytes +
           static_cast<uint64_t>(x / info->blockSize) * info->bytes;
}

void ScratchVtf::InitLowResImage(int width, int height, ImageFormat format) {
    const FormatInfo* info = GetFormatInfo(format);
    if (width < 1 || height < 1 || width > 255 || height > 255 || !info || !info->inVtf) {
        lowResWidth_ = lowResHeight_ = 0;
        lowResFormat_ = ImageFormat::Unknown;
        lowRes_.clear();
        return;
    }
    lowResWidth_ = width;
    lowResHeight_ = height;
    lowResFormat_ = format;
    lowRes_.assign(static_cast<size_t>(ImageBytes(format, static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1)), 0);
}

const ScratchVtf::Resource* ScratchVtf::findResource(uint32_t type) const {
    for (const Resource& resource : resources_)
        if (resource.type == type) return &resource;
    return nullptr;
}

void* ScratchVtf::SetResourceData(uint32_t type, const void* data, size_t bytes) {
    type &= 0x00FFFFFF;
    for (size_t i = 0; i < resources_.size(); i++) {
        if (resources_[i].type != type) continue;
        if (bytes == 0) {
            resources_.erase(resources_.begin() + static_cast<ptrdiff_t>(i));
            return nullptr;
        }
        resources_[i].bytes.resize(bytes);
        if (data) std::memcpy(resources_[i].bytes.data(), data, bytes);
        return resources_[i].bytes.data();
    }
    if (bytes == 0 || resources_.size() >= kMaxResources) return nullptr;
    resources_.push_back({type, std::vector<uint8_t>(bytes)});
    if (data) std::memcpy(resources_.back().bytes.data(), data, bytes);
    return resources_.back().bytes.data();
}

void* ScratchVtf::GetResourceData(uint32_t type, size_t* bytes) const {
    const Resource* resource = findResource(type & 0x00FFFFFF);
    if (!resource) return nullptr;
    if (bytes) *bytes = resource->bytes.size();
    return const_cast<uint8_t*>(resource->bytes.data());
}

unsigned int ScratchVtf::GetResourceTypes(uint32_t* types, int capacity) const {
    for (size_t i = 0; i < resources_.size() && static_cast<int>(i) < capacity; i++) types[i] = resources_[i].type;
    return static_cast<unsigned int>(resources_.size());
}

bool ScratchVtf::Unserialize(gmod::CUtlBuffer&, bool, int) {
    reportUnsupported("Unserialize");
    return false;
}

bool ScratchVtf::Serialize(gmod::CUtlBuffer&) {
    reportUnsupported("Serialize");
    return false;
}

// The file positions the 7.2 layout would give: header, thumbnail, then the mips smallest first.
void ScratchVtf::LowResFileInfo(int* startLocation, int* sizeInBytes) const {
    *startLocation = kFileHeaderBytes;
    *sizeInBytes = lowRes_.empty() ? 0 : static_cast<int>(lowRes_.size());
}

void ScratchVtf::ImageFileInfo(int frame, int face, int mip, int* startLocation, int* sizeInBytes) const {
    uint64_t start = kFileHeaderBytes + lowRes_.size();
    for (int m = mips_ - 1; m > mip; m--) start += static_cast<uint64_t>(ComputeMipSize(m)) * frames_ * faces_;
    *startLocation = static_cast<int>(start + (static_cast<uint64_t>(frame) * faces_ + face) * ComputeMipSize(mip));
    *sizeInBytes = ComputeMipSize(mip);
}

int ScratchVtf::FileSize(int mipSkipCount) const {
    return kFileHeaderBytes + static_cast<int>(lowRes_.size()) + ComputeFaceSize(std::min(mipSkipCount, mips_ - 1)) * faces_ * frames_;
}

// ---------------------------------------------------------------- tools that work on pixels

bool ScratchVtf::decodeMip(int frame, int face, int mip, std::vector<float>& pixels) const {
    uint32_t w, h, d;
    mipDimensions(mip, w, h, d);
    pixels.resize(size_t{w} * h * d * 4);
    return DecodeToRgbaF(format_, const_cast<ScratchVtf*>(this)->ImageData(frame, face, mip), w, h, d, pixels.data());
}

bool ScratchVtf::encodeMip(int frame, int face, int mip, const std::vector<float>& pixels) {
    uint32_t w, h, d;
    mipDimensions(mip, w, h, d);
    return EncodeFromRgbaF(format_, pixels.data(), w, h, d, ImageData(frame, face, mip));
}

void ScratchVtf::ConvertImageFormat(ImageFormat format, bool normalToDuDv) {
    if (format == gmod::kImageFormatDefault) format = ImageFormat::Rgba32323232F;
    if (format == format_) return;
    const FormatInfo* target = GetFormatInfo(format);
    if (normalToDuDv || !target || !target->inVtf || target->blockSize > 1 || format == ImageFormat::P8) {
        reportUnsupported("ConvertImageFormat");   // block compression and normal-to-DuDv are tool work
        return;
    }
    ScratchVtf converted;
    converted.Init(width_, height_, depth_, format, flags_, frames_, mips_);
    std::vector<float> pixels;
    for (int frame = 0; frame < frames_; frame++)
        for (int face = 0; face < faces_; face++)
            for (int mip = 0; mip < mips_; mip++)
                if (!decodeMip(frame, face, mip, pixels) || !converted.encodeMip(frame, face, mip, pixels)) return;
    image_ = std::move(converted.image_);
    format_ = format;
    faceBytes_ = converted.faceBytes_;
}

// Box filter over 2x2(x2) texels of the level above.
void ScratchVtf::GenerateMipmaps() {
    std::vector<float> above, below;
    for (int frame = 0; frame < frames_; frame++) {
        for (int face = 0; face < faces_; face++) {
            for (int mip = 1; mip < mips_; mip++) {
                if (!decodeMip(frame, face, mip - 1, above)) return;
                uint32_t w0, h0, d0, w1, h1, d1;
                mipDimensions(mip - 1, w0, h0, d0);
                mipDimensions(mip, w1, h1, d1);
                below.assign(size_t{w1} * h1 * d1 * 4, 0.0f);
                for (uint32_t z = 0; z < d1; z++)
                    for (uint32_t y = 0; y < h1; y++)
                        for (uint32_t x = 0; x < w1; x++) {
                            float sum[4] = {};
                            int count = 0;
                            for (uint32_t dz = 0; dz < (d0 > d1 ? 2u : 1u); dz++)
                                for (uint32_t dy = 0; dy < (h0 > h1 ? 2u : 1u); dy++)
                                    for (uint32_t dx = 0; dx < (w0 > w1 ? 2u : 1u); dx++) {
                                        const float* texel = &above[((size_t{z * (d0 > d1 ? 2u : 1u) + dz} * h0 + y * (h0 > h1 ? 2u : 1u) + dy) * w0 +
                                                                     x * (w0 > w1 ? 2u : 1u) + dx) * 4];
                                        for (int c = 0; c < 4; c++) sum[c] += texel[c];
                                        count++;
                                    }
                            for (int c = 0; c < 4; c++) below[((size_t{z} * h1 + y) * w1 + x) * 4 + c] = sum[c] / static_cast<float>(count);
                        }
                if (!encodeMip(frame, face, mip, below)) return;
            }
        }
    }
}

void ScratchVtf::PutOneOverMipLevelInAlpha() {
    std::vector<float> pixels;
    for (int frame = 0; frame < frames_; frame++)
        for (int face = 0; face < faces_; face++)
            for (int mip = 0; mip < mips_; mip++) {
                if (!decodeMip(frame, face, mip, pixels)) return;
                for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 1.0f / static_cast<float>(mip + 1);
                if (!encodeMip(frame, face, mip, pixels)) return;
            }
}

void ScratchVtf::ComputeReflectivity() {
    std::vector<float> pixels;
    double sum[3] = {};
    uint64_t count = 0;
    for (int frame = 0; frame < frames_; frame++)
        for (int face = 0; face < faces_; face++) {
            if (!decodeMip(frame, face, 0, pixels)) return;
            for (size_t i = 0; i < pixels.size(); i += 4) {
                for (int c = 0; c < 3; c++) sum[c] += std::pow(std::clamp(pixels[i + c], 0.0f, 1.0f), kReflectivityGamma);
                count++;
            }
        }
    if (count == 0) return;
    reflectivity_ = {static_cast<float>(sum[0] / static_cast<double>(count)), static_cast<float>(sum[1] / static_cast<double>(count)),
                     static_cast<float>(sum[2] / static_cast<double>(count))};
}

void ScratchVtf::ComputeAlphaFlags() {
    constexpr int kOneBitAlpha = 0x1000, kEightBitAlpha = 0x2000;
    flags_ &= ~(kOneBitAlpha | kEightBitAlpha);
    std::vector<float> pixels;
    bool partial = false, any = false;
    for (int frame = 0; frame < frames_; frame++)
        for (int face = 0; face < faces_; face++) {
            if (!decodeMip(frame, face, 0, pixels)) return;
            for (size_t i = 3; i < pixels.size(); i += 4) {
                if (pixels[i] < 1.0f) any = true;
                if (pixels[i] > 0.0f && pixels[i] < 1.0f) partial = true;
            }
        }
    if (partial) flags_ |= kEightBitAlpha;
    else if (any) flags_ |= kOneBitAlpha;
}

bool ScratchVtf::ConstructLowResImage() {
    std::vector<float> pixels;
    if (!decodeMip(0, 0, 0, pixels)) return false;
    const int w = std::min(kLowResSize, width_), h = std::min(kLowResSize, height_);
    InitLowResImage(w, h, ImageFormat::Rgb888);
    std::vector<float> reduced(size_t{static_cast<uint32_t>(w)} * h * 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int x0 = x * width_ / w, x1 = std::max((x + 1) * width_ / w, x0 + 1);
            const int y0 = y * height_ / h, y1 = std::max((y + 1) * height_ / h, y0 + 1);
            float sum[4] = {};
            for (int sy = y0; sy < y1; sy++)
                for (int sx = x0; sx < x1; sx++)
                    for (int c = 0; c < 4; c++) sum[c] += pixels[(static_cast<size_t>(sy) * static_cast<size_t>(width_) + static_cast<size_t>(sx)) * 4 + static_cast<size_t>(c)];
            for (int c = 0; c < 4; c++) reduced[(static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4 + static_cast<size_t>(c)] = sum[c] / static_cast<float>((x1 - x0) * (y1 - y0));
        }
    return EncodeFromRgbaF(ImageFormat::Rgb888, reduced.data(), static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1, lowRes_.data());
}

void ScratchVtf::SetAlphaTestThreshholds(float base, float highFrequency) {
    alphaTestBase_ = base;
    alphaTestHighFrequency_ = highFrequency;
}

void ScratchVtf::SetPostProcessingSettings(const gmod::VtfProcessingOptions* options) {
    options_ = {};
    if (options) std::memcpy(&options_, options, std::min<size_t>(options->size, sizeof options_));
}

void ScratchVtf::GenerateSpheremap(gmod::LookDir) { reportUnsupported("GenerateSpheremap"); }
void ScratchVtf::GenerateHemisphereMap(unsigned char*, int, int, gmod::LookDir, int) { reportUnsupported("GenerateHemisphereMap"); }
void ScratchVtf::FixCubemapFaceOrientation() { reportUnsupported("FixCubemapFaceOrientation"); }
void ScratchVtf::PostProcess(bool, gmod::LookDir, bool) { reportUnsupported("PostProcess"); }
void ScratchVtf::MatchCubeMapBorders(int, ImageFormat, bool) { reportUnsupported("MatchCubeMapBorders"); }

}   // namespace g64tex
