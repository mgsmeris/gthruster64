#include "vtf_file.h"

#include <cmath>
#include <cstring>

namespace g64tex {
namespace {

constexpr uint32_t kSignature = 0x00465456;          // "VTF\0"
constexpr uint32_t kBaseHeaderBytes = 16;
constexpr uint32_t kMinHeaderBytesV70 = 63;           // up to and including the thumbnail height
constexpr uint32_t kMinHeaderBytesV72 = 65;           // plus the depth
constexpr uint32_t kMinHeaderBytesV73 = 72;           // plus three padding bytes and the resource count
constexpr uint32_t kResourceTableOffset = 80;         // the table starts on a 16-byte boundary
constexpr uint32_t kResourceEntryBytes = 8;
constexpr uint32_t kResourceFlagNoDataChunk = 0x02;
constexpr uint16_t kNoSpheremapStartFrame = 0xFFFF;
constexpr uint8_t kLastMinorVersion = 5;
constexpr uint32_t kFlagsBeforeV74 = 0x2E87FBFF;      // the flags files of version 7.3 and before can carry (stock 0x79B83)

template <class T>
T load(const uint8_t* bytes, size_t offset) {
    T value;
    std::memcpy(&value, bytes + offset, sizeof value);
    return value;
}

// a * b, unless it exceeds `limit`.
bool mulWithin(uint64_t a, uint64_t b, uint64_t limit, uint64_t& out) {
    if (a != 0 && b > limit / a) return false;
    out = a * b;
    return out <= limit;
}

// What stock's reader does to a file's flags, with its messages (0x79A40).
void correctFlags(VtfInfo& info, std::vector<const char*>& messages) {
    const auto remove = [&](uint32_t flag, const char* message) {
        if (!(info.flags & flag)) return;
        messages.push_back(message);
        info.flags &= ~flag;
    };
    const auto require = [&](uint32_t flag, const char* message) {
        if (info.flags & flag) return;
        messages.push_back(message);
        info.flags |= flag;
    };
    if (info.versionMinor <= 3) info.flags &= kFlagsBeforeV74;
    remove(VtfFlag::RenderTarget, "*** Encountered VTF rendertarget texture loaded from a file? Removing the flag.\n");
    remove(VtfFlag::DepthRenderTarget, "*** Encountered VTF depth rendertarget texture loaded from a file? Removing the flag.\n");
    remove(VtfFlag::VertexTexture, "*** Encountered VTF vertex texture loaded from a file? Removing the flag.\n");
    if (info.mips > 1 || (info.width <= 1 && info.height <= 1)) return;
    require(VtfFlag::NoLod, "*** Encountered VTF with 1 mip level and without NoLOD flag! Fixing..\n");
    require(VtfFlag::NoMip, "*** Encountered VTF with 1 mip level and without NoMIP flag! Fixing..\n");
}

uint32_t minHeaderBytes(uint32_t minor) {
    if (minor < 2) return kMinHeaderBytesV70;
    if (minor < 3) return kMinHeaderBytesV72;
    return kMinHeaderBytesV73;
}

// Image formats that the image data of a file may use: everything a GPU path exists for.
bool isImageFormat(ImageFormat format) {
    const FormatInfo* info = GetFormatInfo(format);
    return info && info->inVtf;
}

VtfError parseResources(const uint8_t* bytes, VtfInfo& info) {
    const uint32_t count = load<uint32_t>(bytes, 68);
    if (count > kMaxResources) return VtfError::BadResources;
    if (kResourceTableOffset + uint64_t{count} * kResourceEntryBytes > info.headerSize) return VtfError::BadResources;
    for (uint32_t i = 0; i < count; i++) {
        const size_t at = kResourceTableOffset + i * kResourceEntryBytes;
        const uint32_t word = load<uint32_t>(bytes, at);
        VtfResourceEntry& entry = info.resources[i];
        entry.tag = word & 0x00FFFFFF;
        entry.inlineValue = ((word >> 24) & kResourceFlagNoDataChunk) != 0;
        entry.value = load<uint32_t>(bytes, at + 4);
        for (uint32_t j = 0; j < i; j++)
            if (info.resources[j].tag == entry.tag) return VtfError::BadResources;   // a tag twice has no meaning
    }
    info.resourceCount = static_cast<int>(count);
    if (const VtfResourceEntry* lod = info.findResource(VtfResourceTag::Lod); lod && lod->inlineValue) {
        info.lodClampX = static_cast<uint8_t>(lod->value & 0xFF);
        info.lodClampY = static_cast<uint8_t>((lod->value >> 8) & 0xFF);
    }
    return VtfError::None;
}

// Where the thumbnail and the image data start, and the size of the thumbnail.
VtfError locateData(VtfInfo& info) {
    if (info.lowResFormat != ImageFormat::Unknown)
        info.lowResBytes = ImageBytes(info.lowResFormat, info.lowResWidth, info.lowResHeight, 1);
    if (info.versionMinor < 3) {
        info.lowResOffset = info.headerSize;
        info.imageOffset = info.lowResOffset + info.lowResBytes;
        return VtfError::None;
    }
    const VtfResourceEntry* image = info.findResource(VtfResourceTag::Image);
    if (!image || image->inlineValue) return VtfError::BadResources;
    info.imageOffset = image->value;
    if (info.lowResBytes != 0) {
        const VtfResourceEntry* lowRes = info.findResource(VtfResourceTag::LowRes);
        if (!lowRes || lowRes->inlineValue) return VtfError::BadResources;
        info.lowResOffset = lowRes->value;
    }
    return VtfError::None;
}

VtfError computeImageLayout(VtfInfo& info) {
    uint64_t cursor = info.imageOffset;
    const uint64_t perMipCopies = uint64_t{info.frames} * info.faces;
    for (int mip = static_cast<int>(info.mips) - 1; mip >= 0; mip--) {
        const uint64_t block = ImageBytes(info.format, MipDimension(info.width, mip), MipDimension(info.height, mip),
                                          MipDimension(info.depth, mip));
        uint64_t mipBytes;
        if (!mulWithin(block, perMipCopies, info.fileSize, mipBytes)) return VtfError::Truncated;
        if (cursor + mipBytes > info.fileSize) return VtfError::Truncated;
        info.mipBlockBytes[mip] = block;
        info.mipStart[mip] = cursor;
        cursor += mipBytes;
    }
    info.imageEnd = cursor;
    return VtfError::None;
}

}   // namespace

const char* VtfErrorName(VtfError error) {
    switch (error) {
        case VtfError::None: return "none";
        case VtfError::Truncated: return "truncated";
        case VtfError::BadSignature: return "bad signature";
        case VtfError::UnsupportedVersion: return "unsupported version";
        case VtfError::BadHeaderSize: return "bad header size";
        case VtfError::BadDimensions: return "bad dimensions";
        case VtfError::BadMipCount: return "bad mip count";
        case VtfError::BadFrameCount: return "bad frame count";
        case VtfError::BadFormat: return "bad image format";
        case VtfError::BadResources: return "bad resources";
        case VtfError::BadLayout: return "bad layout";
        case VtfError::ReadFailed: return "read failed";
    }
    return "unknown";
}

const VtfResourceEntry* VtfInfo::findResource(uint32_t tag) const {
    for (int i = 0; i < resourceCount; i++)
        if (resources[i].tag == tag) return &resources[i];
    return nullptr;
}

uint32_t VtfHeaderBytesNeeded(const uint8_t* first16, size_t length) {
    if (length < kBaseHeaderBytes || load<uint32_t>(first16, 0) != kSignature) return 0;
    const uint32_t major = load<uint32_t>(first16, 4);
    const uint32_t minor = load<uint32_t>(first16, 8);
    const uint32_t headerSize = load<uint32_t>(first16, 12);
    if (major != 7 || minor > kLastMinorVersion) return 0;
    if (headerSize < minHeaderBytes(minor) || headerSize > kMaxHeaderBytes) return 0;
    return headerSize;
}

VtfError ParseVtfHeader(const uint8_t* bytes, size_t length, uint64_t fileSize, VtfInfo& out) {
    out = VtfInfo{};
    if (length < kBaseHeaderBytes) return VtfError::Truncated;
    if (load<uint32_t>(bytes, 0) != kSignature) return VtfError::BadSignature;
    if (load<uint32_t>(bytes, 4) != 7 || load<uint32_t>(bytes, 8) > kLastMinorVersion) return VtfError::UnsupportedVersion;

    VtfInfo info;
    info.fileSize = fileSize;
    info.versionMinor = static_cast<uint8_t>(load<uint32_t>(bytes, 8));
    const uint32_t headerSize = load<uint32_t>(bytes, 12);
    if (headerSize < minHeaderBytes(info.versionMinor) || headerSize > kMaxHeaderBytes) return VtfError::BadHeaderSize;
    if (headerSize > fileSize || headerSize > length) return VtfError::Truncated;
    info.headerSize = headerSize;

    info.width = load<uint16_t>(bytes, 16);
    info.height = load<uint16_t>(bytes, 18);
    info.flags = load<uint32_t>(bytes, 20);
    info.frames = load<uint16_t>(bytes, 24);
    info.firstFrame = load<uint16_t>(bytes, 26);
    for (int i = 0; i < 3; i++) info.reflectivity[i] = load<float>(bytes, 32 + 4 * i);
    info.bumpScale = load<float>(bytes, 48);
    info.format = static_cast<ImageFormat>(load<int32_t>(bytes, 52));
    info.mips = load<uint8_t>(bytes, 56);
    const ImageFormat lowResFormat = static_cast<ImageFormat>(load<int32_t>(bytes, 57));
    info.lowResWidth = load<uint8_t>(bytes, 61);
    info.lowResHeight = load<uint8_t>(bytes, 62);
    info.depth = info.versionMinor >= 2 ? load<uint16_t>(bytes, 63) : 1;
    if (info.depth == 0) info.depth = 1;

    if (info.width == 0 || info.height == 0 || info.width > kMaxDimension || info.height > kMaxDimension ||
        info.depth > kMaxDimension)
        return VtfError::BadDimensions;
    if (info.frames == 0) return VtfError::BadFrameCount;
    if (!isImageFormat(info.format) || info.format == ImageFormat::P8) return VtfError::BadFormat;
    if (info.mips == 0 || info.mips > static_cast<uint32_t>(FullMipCount(info.width, info.height, info.depth)))
        return VtfError::BadMipCount;

    correctFlags(info, info.messages);

    if (info.isCubeMap()) {
        if (info.width != info.height || info.depth != 1) return VtfError::BadDimensions;
        info.faces = (info.versionMinor < 5 && info.firstFrame != kNoSpheremapStartFrame) ? 7 : 6;
    }

    if (info.lowResWidth != 0 && info.lowResHeight != 0 && isImageFormat(lowResFormat) && lowResFormat != ImageFormat::P8) {
        info.lowResFormat = lowResFormat;
    } else if (info.lowResWidth != 0 && info.lowResHeight != 0 && lowResFormat != ImageFormat::Unknown) {
        return VtfError::BadFormat;
    } else {
        info.lowResWidth = info.lowResHeight = 0;
    }

    if (info.versionMinor >= 3) {
        if (const VtfError error = parseResources(bytes, info); error != VtfError::None) return error;
    }
    if (const VtfError error = locateData(info); error != VtfError::None) return error;
    if (info.lowResBytes != 0 && (info.lowResOffset < info.headerSize || info.lowResOffset + info.lowResBytes > fileSize))
        return VtfError::Truncated;
    if (info.imageOffset < info.headerSize) return VtfError::BadLayout;
    if (const VtfError error = computeImageLayout(info); error != VtfError::None) return error;

    out = std::move(info);
    return VtfError::None;
}

VtfError ReadVtfInfo(const ByteSource& source, VtfInfo& out) {
    uint8_t buffer[kMaxHeaderBytes];
    const uint64_t fileSize = source.size();
    const size_t first = static_cast<size_t>(std::min<uint64_t>(fileSize, kBaseHeaderBytes));
    if (source.readAt(0, buffer, first) != first) return VtfError::ReadFailed;
    const uint32_t needed = VtfHeaderBytesNeeded(buffer, first);
    if (needed == 0) return first < kBaseHeaderBytes ? VtfError::Truncated : VtfError::BadSignature;
    if (needed > fileSize) return VtfError::Truncated;
    if (source.readAt(0, buffer, needed) != needed) return VtfError::ReadFailed;
    return ParseVtfHeader(buffer, needed, fileSize, out);
}

uint64_t VtfFaceOffset(const VtfInfo& info, int mip, uint32_t frame, uint32_t face) {
    return info.mipStart[mip] + (uint64_t{frame} * info.faces + face) * info.mipBlockBytes[mip];
}

VtfSpan VtfMipSpan(const VtfInfo& info, int firstMip, int lastMip) {
    const uint64_t perMipCopies = uint64_t{info.frames} * info.faces;
    VtfSpan span;
    span.offset = info.mipStart[lastMip];
    span.bytes = info.mipStart[firstMip] + info.mipBlockBytes[firstMip] * perMipCopies - span.offset;
    return span;
}

VtfError ReadVtfMips(const ByteSource& source, const VtfInfo& info, int firstMip, int lastMip, std::vector<uint8_t>& out) {
    if (firstMip < 0 || firstMip > lastMip || lastMip >= static_cast<int>(info.mips)) return VtfError::BadMipCount;
    const VtfSpan span = VtfMipSpan(info, firstMip, lastMip);
    out.resize(static_cast<size_t>(span.bytes));
    return source.readAt(span.offset, out.data(), out.size()) == out.size() ? VtfError::None : VtfError::ReadFailed;
}

VtfError ReadVtfLowRes(const ByteSource& source, const VtfInfo& info, std::vector<uint8_t>& out) {
    out.resize(static_cast<size_t>(info.lowResBytes));
    if (out.empty()) return VtfError::None;
    return source.readAt(info.lowResOffset, out.data(), out.size()) == out.size() ? VtfError::None : VtfError::ReadFailed;
}

VtfError ReadVtfResource(const ByteSource& source, const VtfInfo& info, uint32_t tag, std::vector<uint8_t>& out) {
    out.clear();
    const VtfResourceEntry* entry = info.findResource(tag);
    if (!entry) return VtfError::BadResources;
    if (entry->inlineValue) {
        out.resize(4);
        std::memcpy(out.data(), &entry->value, 4);
        return VtfError::None;
    }
    uint32_t length;
    if (uint64_t{entry->value} + sizeof length > info.fileSize || source.readAt(entry->value, &length, sizeof length) != sizeof length)
        return VtfError::Truncated;
    if (length > kMaxResourceBytes || uint64_t{entry->value} + sizeof length + length > info.fileSize) return VtfError::BadResources;
    out.resize(length);
    return source.readAt(uint64_t{entry->value} + sizeof length, out.data(), length) == length ? VtfError::None : VtfError::ReadFailed;
}

int GameMipCount(uint32_t width, uint32_t height, uint32_t depth, uint32_t flags) {
    if (flags & VtfFlag::NoMip) return 1;
    if (flags & VtfFlag::AllMips) return FullMipCount(width, height, depth);
    constexpr uint32_t kSmallestSide = 32;
    int count = 1;
    for (uint32_t smaller = std::min(width, height); smaller > kSmallestSide; smaller >>= 1) count++;
    return count;
}

}   // namespace g64tex
