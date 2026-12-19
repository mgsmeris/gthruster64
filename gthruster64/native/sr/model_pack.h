// Packing a LOD's groups into one vertex buffer and one index buffer (docs/studiorender-rewrite.md 3.3).
//
// The blob is what the material system's CreateGeometry takes: all the groups' vertices back to back in one vertex
// format, then (after padding to 16 bytes) their 16-bit indices, each group's indices relative to its own first vertex.
// A range of the blob is drawn with DrawIndexed(indexCount, firstIndex, baseVertex): one bind of the two buffers serves
// every group of the LOD that uses the format. The blob is plain system memory, never write-combined memory, because
// the fill reads and rewrites it (the measured cost of stock's staged fill was in write-combined mesh locks).
#pragma once
#include "model_data.h"

#include <span>

namespace sr {

constexpr size_t kBlobAlignment = 16;

// A DrawRange with its positions made relative to the blob.
struct BlobRange {
    uint32_t baseVertex, firstIndex, indexCount;
    uint16_t palette;
    uint8_t weightClass;
};

struct BlobGroup {
    uint32_t group = 0;                  // index into LodData::groups
    uint32_t firstVertex = 0;            // the group's first vertex in the blob
    uint32_t firstRange = 0, numRanges = 0;   // in GeometryBlob::ranges
};

struct GeometryBlob {
    VertexLayout layout;
    uint32_t vertexCount = 0, indexCount = 0;
    size_t indexOffset = 0;              // byte offset of the indices in `bytes`
    std::vector<uint8_t> bytes;
    std::vector<BlobGroup> groups;
    std::vector<BlobRange> ranges;
};

// Packs the listed groups of `lod` (in the given order) in `layout`. A LOD whose groups together exceed 2^32 vertices
// or indices is not representable and is refused with false; no model comes near.
bool packGeometry(const LodData& lod, std::span<const uint32_t> groups, const VertexLayout& layout, GeometryBlob* blob);

}   // namespace sr
