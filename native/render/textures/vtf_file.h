// Reading VTF files (versions 7.0 to 7.5) without ever holding more of the file than asked for.
//
// A file is untrusted input: every size and offset in it is checked against the file's length
// before it is used, and nothing here allocates a number of bytes the file itself does not hold.
//
// Layout (docs: public/vtf/vtf.h): header, [resource table in 7.3 and later], thumbnail, image data.
// The image data is stored smallest mip first, and inside a mip frame by frame and face by face
// (a face holds all its depth slices). The big mips therefore come last, and any run of
// consecutive mips is one contiguous range of the file.
#pragma once
#include "byte_source.h"
#include "image_format.h"

#include <cstdint>
#include <vector>

namespace g64tex {

enum class VtfError {
    None,
    Truncated,            // the file ends inside the header or before the data its header promises
    BadSignature,
    UnsupportedVersion,
    BadHeaderSize,
    BadDimensions,
    BadMipCount,
    BadFrameCount,
    BadFormat,            // an image format a VTF cannot carry here (palette, depth, unknown)
    BadResources,
    BadLayout,            // sizes or offsets that overflow or point outside the file
    ReadFailed,           // the byte source returned fewer bytes than the file's size says
};

const char* VtfErrorName(VtfError error);

// The flags the texture code looks at (public/vtf/vtf.h, CompiledVtfFlags).
namespace VtfFlag {
constexpr uint32_t PointSample = 0x1, ClampS = 0x4, ClampT = 0x8, Srgb = 0x40, Normal = 0x80, NoMip = 0x100,
                   NoLod = 0x200, AllMips = 0x400, Procedural = 0x800, OneBitAlpha = 0x1000,
                   EightBitAlpha = 0x2000, EnvMap = 0x4000, RenderTarget = 0x8000, DepthRenderTarget = 0x10000,
                   ImmediateCleanup = 0x100000, IgnorePicmip = 0x200000, NoDepthBuffer = 0x800000, ClampU = 0x2000000, VertexTexture = 0x4000000;
}

// Resource tags: three bytes in the low bits of the entry's first word, the flags in the fourth.
namespace VtfResourceTag {
constexpr uint32_t LowRes = 0x01, Sheet = 0x10, Image = 0x30, Lod = 0x444F4C, Crc = 0x435243;
}

constexpr int kMaxResources = 32;
constexpr uint32_t kMaxHeaderBytes = 4096;
constexpr uint32_t kMaxResourceBytes = 1u << 20;

struct VtfResourceEntry {
    uint32_t tag;          // the three tag bytes
    bool inlineValue;      // RSRCF_HAS_NO_DATA_CHUNK: `value` is the data, not an offset
    uint32_t value;
};

struct VtfInfo {
    uint8_t versionMinor = 0;      // the major version is always 7
    uint32_t headerSize = 0;
    uint32_t width = 0, height = 0, depth = 1;
    uint32_t frames = 1;
    uint32_t firstFrame = 0;
    uint32_t faces = 1;            // 1, 6, or 7 with the spheremap that old cubemaps carry after the six faces
    uint32_t mips = 1;
    uint32_t flags = 0;
    float reflectivity[3] = {};
    float bumpScale = 0;
    ImageFormat format = ImageFormat::Unknown;

    ImageFormat lowResFormat = ImageFormat::Unknown;   // Unknown when the file has no thumbnail
    uint32_t lowResWidth = 0, lowResHeight = 0;
    uint64_t lowResOffset = 0, lowResBytes = 0;

    uint64_t fileSize = 0;
    uint64_t imageOffset = 0, imageEnd = 0;
    uint64_t mipStart[kMaxMipLevels] = {};    // file offset of each mip's block (all frames and faces)
    uint64_t mipBlockBytes[kMaxMipLevels] = {};   // bytes of one frame and face of each mip

    int resourceCount = 0;
    VtfResourceEntry resources[kMaxResources] = {};
    std::vector<const char*> messages;        // what stock prints while it reads this header
    uint8_t lodClampX = 0, lodClampY = 0;     // the LOD resource: log2 of the largest size at picmip 0, 0 if absent

    bool isCubeMap() const { return (flags & VtfFlag::EnvMap) != 0; }
    uint32_t gpuFaces() const { return isCubeMap() ? 6 : 1; }   // the spheremap face is never uploaded
    const VtfResourceEntry* findResource(uint32_t tag) const;
};

// How many bytes from the start of the file the parser needs for the header and resource table,
// from the first 16 bytes. Returns 0 when those 16 bytes are not a VTF header.
uint32_t VtfHeaderBytesNeeded(const uint8_t* first16, size_t length);

// Parses `bytes`, the start of a file of `fileSize` bytes, and checks the whole layout against it.
// `length` must cover VtfHeaderBytesNeeded().
VtfError ParseVtfHeader(const uint8_t* bytes, size_t length, uint64_t fileSize, VtfInfo& out);

// Reads the first bytes of `source` and parses them.
VtfError ReadVtfInfo(const ByteSource& source, VtfInfo& out);

// Absolute file offset of one face of one frame of `mip`.
uint64_t VtfFaceOffset(const VtfInfo& info, int mip, uint32_t frame, uint32_t face);

struct VtfSpan {
    uint64_t offset = 0;
    uint64_t bytes = 0;
};
// The contiguous file range holding mips firstMip..lastMip (firstMip <= lastMip; 0 is the largest) for all frames and faces.
VtfSpan VtfMipSpan(const VtfInfo& info, int firstMip, int lastMip);

// Reads that range. Inside `out`, a face's bytes start at VtfFaceOffset(...) - span.offset.
VtfError ReadVtfMips(const ByteSource& source, const VtfInfo& info, int firstMip, int lastMip, std::vector<uint8_t>& out);

// Reads the thumbnail's bytes (empty when the file has none).
VtfError ReadVtfLowRes(const ByteSource& source, const VtfInfo& info, std::vector<uint8_t>& out);

// The data of a resource: inline values as their 4 bytes, others as the bytes after the length word.
VtfError ReadVtfResource(const ByteSource& source, const VtfInfo& info, uint32_t tag, std::vector<uint8_t>& out);

// The mips the game gives a texture of this size and these flags (stock 0x3C634): the chain ends where the smaller side is 32
// texels, unless the flags ask for all mips or none.
int GameMipCount(uint32_t width, uint32_t height, uint32_t depth, uint32_t flags);

}   // namespace g64tex
