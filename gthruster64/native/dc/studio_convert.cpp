#include "studio_convert.h"

#include "gmod/studio_gmod.h"

#include <cstring>

namespace g64dc {
namespace {

// mstudioanimdesc_t fields touched by the version conversion (studio.h, 100 bytes).
namespace animdesc {
constexpr size_t NumFrames = 16, AnimBlock = 52, SectionFrames = 84, ZeroFrameSpan = 88, ZeroFrameIndex = 92, Size = 100;
}

void put32(std::vector<uint8_t>& image, size_t offset, int32_t value) {
    std::memcpy(image.data() + offset, &value, sizeof value);
}

int32_t get32(const std::vector<uint8_t>& image, size_t offset) {
    return ByteView(image.data(), image.size()).i32(offset);
}

// Studio_ConvertStudioHdrToNewVersion of studio.h, on the image.
void convertVersion(std::vector<uint8_t>& image) {
    const int version = get32(image, hdr::Version);
    if (version == kStudioVersion) return;

    const int animCount = get32(image, hdr::NumLocalAnim);
    const size_t animBase = static_cast<size_t>(get32(image, hdr::LocalAnimIndex));
    const auto animAt = [&](int i) { return animBase + static_cast<size_t>(i) * stride::LocalAnim; };
    const bool fits = animCount >= 0 && animBase <= image.size() &&
                      static_cast<size_t>(animCount) <= (image.size() - animBase) / stride::LocalAnim;
    if (version < 46 && fits) {
        for (int i = 0; i < animCount; ++i) {
            if (get32(image, animAt(i) + animdesc::SectionFrames) == 0) continue;
            // old .ani files that used sections are not compatible: zero the animation, disable fetching
            std::memset(image.data() + animAt(i) + animdesc::NumFrames, 0, animdesc::Size - animdesc::NumFrames);
            put32(image, animAt(i) + animdesc::NumFrames, 1);
            put32(image, animAt(i) + animdesc::AnimBlock, -1);
        }
    }
    if (version < 47) {
        put32(image, hdr::Unused4, 0);
        for (int i = 0; fits && i < animCount; ++i) {
            put32(image, animAt(i) + animdesc::ZeroFrameIndex, 0);
            std::memset(image.data() + animAt(i) + animdesc::ZeroFrameSpan, 0, 2);
        }
    } else if (version == 47 && fits) {
        for (int i = 0; i < animCount; ++i) {
            if (get32(image, animAt(i) + animdesc::ZeroFrameIndex) == 0) continue;
            put32(image, animAt(i) + animdesc::ZeroFrameIndex, 0);
            std::memset(image.data() + animAt(i) + animdesc::ZeroFrameSpan, 0, 2);
        }
    }
    put32(image, hdr::Version, kStudioVersion);
}

// float16::GetFloat of the SDK's compressed_vector.h.
float halfToFloat(uint16_t bits) {
    const uint32_t sign = (bits >> 15) & 1u;
    const uint32_t exponent = (bits >> 10) & 0x1Fu;
    const uint32_t mantissa = bits & 0x3FFu;
    if (exponent == 31 && mantissa == 0) return sign ? -65504.0f : 65504.0f;
    if (exponent == 31) return 0.0f;
    if (exponent == 0 && mantissa != 0) return (sign ? -1.0f : 1.0f) * (static_cast<float>(mantissa) / 1024.0f) * (1.0f / 16384.0f);
    const uint32_t biased = exponent == 0 ? 0 : exponent - 15 + 127;
    const uint32_t raw = (sign << 31) | (biased << 23) | (mantissa << 13);
    float value;
    std::memcpy(&value, &raw, sizeof value);
    return value;
}

// Delta flexes are stored as 16 bit floats on disk and as fixed point shorts in memory; the stock loader
// converts them once and marks the header (STUDIOHDR_FLAGS_FLEXES_CONVERTED).
void convertFlexData(std::vector<uint8_t>& image) {
    const ByteView view(image.data(), image.size());
    const uint32_t flags = view.u32(hdr::Flags);
    float scale = 1.0f / 4096.0f;
    if (flags & kFlagVertAnimFixedPointScale) {
        const uint32_t bits = view.u32(hdr::VertAnimFixedPointScale);
        std::memcpy(&scale, &bits, sizeof scale);
    }
    const auto inside = [&](int64_t offset, int64_t bytes) { return offset >= 0 && bytes >= 0 && offset + bytes <= static_cast<int64_t>(image.size()); };
    const int bodyParts = view.i32(hdr::NumBodyParts);
    const int64_t bodyBase = view.i32(hdr::BodyPartIndex);
    for (int b = 0; b < bodyParts; ++b) {
        const int64_t part = bodyBase + static_cast<int64_t>(b) * stride::BodyPart;
        if (!inside(part, stride::BodyPart)) return;
        const int models = view.i32(static_cast<size_t>(part) + field::BodyPartNumModels);
        const int64_t modelBase = part + view.i32(static_cast<size_t>(part) + field::BodyPartModelIndex);
        for (int m = 0; m < models; ++m) {
            const int64_t model = modelBase + static_cast<int64_t>(m) * stride::Model;
            if (!inside(model, stride::Model)) return;
            const int meshes = view.i32(static_cast<size_t>(model) + field::ModelNumMeshes);
            const int64_t meshBase = model + view.i32(static_cast<size_t>(model) + field::ModelMeshIndex);
            for (int k = 0; k < meshes; ++k) {
                const int64_t mesh = meshBase + static_cast<int64_t>(k) * stride::Mesh;
                if (!inside(mesh, stride::Mesh)) return;
                const int flexes = view.i32(static_cast<size_t>(mesh) + field::MeshNumFlexes);
                const int64_t flexBase = mesh + view.i32(static_cast<size_t>(mesh) + field::MeshFlexIndex);
                for (int f = 0; f < flexes; ++f) {
                    const int64_t flex = flexBase + static_cast<int64_t>(f) * stride::Flex;
                    if (!inside(flex, stride::Flex)) return;
                    const int verts = view.i32(static_cast<size_t>(flex) + field::FlexNumVerts);
                    const size_t entry = view.u8(static_cast<size_t>(flex) + field::FlexVertAnimType) == field::kVertAnimNormal
                                             ? field::VertAnimSize : field::VertAnimWrinkleSize;
                    const int64_t vertBase = flex + view.i32(static_cast<size_t>(flex) + field::FlexVertIndex);
                    for (int v = 0; v < verts; ++v) {
                        const int64_t at = vertBase + static_cast<int64_t>(v) * static_cast<int64_t>(entry);
                        if (!inside(at, static_cast<int64_t>(entry))) return;
                        for (int d = 0; d < 6; ++d) {
                            uint8_t* cell = image.data() + at + field::VertAnimDeltas + 2 * d;
                            uint16_t half;
                            std::memcpy(&half, cell, 2);
                            const int16_t fixed = static_cast<int16_t>(halfToFloat(half) / scale);
                            std::memcpy(cell, &fixed, 2);
                        }
                    }
                }
            }
        }
    }
}

}   // namespace

HeaderError buildStudioHeaderImage(const uint8_t* file, size_t fileSize, MdlHandle handle, std::vector<uint8_t>& image) {
    if (fileSize < hdr::Size) return HeaderError::Truncated;
    image.assign(file, file + fileSize);
    if (ByteView(image.data(), image.size()).u32(hdr::Id) != kStudioId) return HeaderError::NotAStudioFile;

    if (get32(image, hdr::Studiohdr2Index) == 0) {
        const size_t aligned = (fileSize + 3) & ~size_t(3);
        image.resize(aligned + hdr2::Size, 0);
        put32(image, aligned + hdr2::MaxEyeDeflection, static_cast<int32_t>(hdr2::kDefaultMaxEyeDeflectionBits));
        put32(image, hdr::Length, get32(image, hdr::Length) + static_cast<int32_t>(image.size() - fileSize));
        put32(image, hdr::Studiohdr2Index, static_cast<int32_t>(aligned));
    }

    const int controllers = get32(image, hdr::NumFlexControllers);
    const size_t controllerBase = static_cast<size_t>(get32(image, hdr::FlexControllerIndex));
    if (controllers > 0 && controllerBase <= image.size() &&
        static_cast<size_t>(controllers) <= (image.size() - controllerBase) / stride::FlexController) {
        for (int i = 0; i < controllers; ++i)
            put32(image, controllerBase + static_cast<size_t>(i) * stride::FlexController + field::FlexControllerLocalToGlobal, -1);
    }

    if (!(static_cast<uint32_t>(get32(image, hdr::Flags)) & kFlagFlexesConverted)) convertFlexData(image);
    convertVersion(image);
    put32(image, hdr::Flags, get32(image, hdr::Flags) | static_cast<int32_t>(kFlagFlexesConverted));

    // Every reader of the image (the cache's own VStudioDataCache005 slots, the renderer, the engine) follows
    // studiohdr2index without a bound: a header whose studiohdr2 does not lie inside the file is refused.
    const int32_t hdr2Base = get32(image, hdr::Studiohdr2Index);
    if (hdr2Base < static_cast<int32_t>(hdr::Size) || !ByteView(image.data(), image.size()).contains(static_cast<size_t>(hdr2Base), hdr2::CacheHandle + sizeof(uint64_t)))
        return HeaderError::Truncated;
    const uint64_t value = handle;
    std::memcpy(image.data() + hdr2Base + hdr2::CacheHandle, &value, sizeof value);
    return HeaderError::None;
}

}   // namespace g64dc
