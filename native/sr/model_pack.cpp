#include "model_pack.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace sr {

namespace {

size_t alignUp(size_t value) { return (value + kBlobAlignment - 1) & ~(kBlobAlignment - 1); }

}   // namespace

bool packGeometry(const LodData& lod, std::span<const uint32_t> groups, const VertexLayout& layout, GeometryBlob* blob) {
    uint64_t vertexTotal = 0, indexTotal = 0;
    for (const uint32_t index : groups) {
        const GroupData& group = lod.groups[index];
        vertexTotal += group.vertexCount;
        for (uint32_t r = 0; r < group.numRanges; ++r) indexTotal += lod.ranges[group.firstRange + r].indexCount;
    }
    if (vertexTotal > std::numeric_limits<uint32_t>::max() || indexTotal > std::numeric_limits<uint32_t>::max()) return false;

    *blob = GeometryBlob();
    blob->layout = layout;
    blob->vertexCount = static_cast<uint32_t>(vertexTotal);
    blob->indexCount = static_cast<uint32_t>(indexTotal);
    blob->indexOffset = alignUp(static_cast<size_t>(vertexTotal) * layout.stride);
    blob->bytes.assign(alignUp(blob->indexOffset + static_cast<size_t>(indexTotal) * sizeof(uint16_t)), 0);
    blob->groups.reserve(groups.size());

    uint8_t* vertexOut = blob->bytes.data();
    uint16_t* indexOut = reinterpret_cast<uint16_t*>(blob->bytes.data() + blob->indexOffset);
    uint32_t vertexBase = 0, indexBase = 0;
    for (const uint32_t index : groups) {
        const GroupData& group = lod.groups[index];
        BlobGroup entry;
        entry.group = index;
        entry.firstVertex = vertexBase;
        entry.firstRange = static_cast<uint32_t>(blob->ranges.size());
        entry.numRanges = group.numRanges;

        for (uint32_t v = 0; v < group.vertexCount; ++v)
            packVertex(layout, lod.vertices[group.firstVertex + v], vertexOut + (static_cast<size_t>(vertexBase) + v) * layout.stride);

        // A group's ranges are consecutive in the index array.
        uint32_t groupIndices = 0;
        const uint32_t firstSourceIndex = group.numRanges ? lod.ranges[group.firstRange].firstIndex : 0;
        for (uint32_t r = 0; r < group.numRanges; ++r) {
            const DrawRange& range = lod.ranges[group.firstRange + r];
            blob->ranges.push_back({vertexBase + (range.baseVertex - group.firstVertex), indexBase + (range.firstIndex - firstSourceIndex),
                                    range.indexCount, range.palette, range.weightClass});
            groupIndices += range.indexCount;
        }
        if (groupIndices) std::memcpy(indexOut + indexBase, lod.indices.data() + firstSourceIndex, groupIndices * sizeof(uint16_t));

        vertexBase += group.vertexCount;
        indexBase += groupIndices;
        blob->groups.push_back(entry);
    }
    return true;
}

}   // namespace sr
