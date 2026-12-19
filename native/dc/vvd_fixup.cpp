#include "vvd_fixup.h"

#include "gmod/studio_gmod.h"

#include <algorithm>
#include <cstring>

namespace g64dc {
namespace {

struct Fixup {
    int32_t lod;
    int32_t sourceVertexId;
    int32_t numVertexes;
};

}   // namespace

VertexFileError flattenVertexFile(const uint8_t* file, size_t fileSize, int32_t modelChecksum, int rootLod, bool withTangents,
                                  std::vector<uint8_t>& image) {
    const ByteView in(file, fileSize);
    if (fileSize < vvd::HeaderSize) return VertexFileError::Truncated;
    if (in.u32(vvd::Id) != kVertexFileId) return VertexFileError::BadId;
    if (in.i32(vvd::Version) != kVertexFileVersion) return VertexFileError::BadVersion;
    if (in.i32(vvd::Checksum) != modelChecksum) return VertexFileError::BadChecksum;
    const int lods = in.i32(vvd::NumLods);
    if (lods == 0) return VertexFileError::NoLods;
    if (lods < 0 || lods > kMaxLods) return VertexFileError::Truncated;

    const int root = std::clamp(rootLod, 0, lods - 1);
    const size_t vertexes = in.u32(vvd::NumLodVertexes + 4 * static_cast<size_t>(root));
    const size_t vertexStart = in.u32(vvd::VertexDataStart);
    const size_t tangentStart = in.u32(vvd::TangentDataStart);
    const size_t fixups = in.u32(vvd::NumFixups);
    const size_t fixupStart = in.u32(vvd::FixupTableStart);

    const bool fits = vertexStart >= vvd::HeaderSize && vertexStart <= fileSize && fixupStart <= fileSize &&
                      fixups <= (fileSize - fixupStart) / stride::VertexFixup;
    if (!fits) return VertexFileError::Truncated;
    const size_t sourceVertexes = (fileSize - vertexStart) / stride::Vertex;
    if (vertexes > sourceVertexes) return VertexFileError::Truncated;   // the root LOD names more vertexes than the file holds
    const size_t sourceTangents = withTangents && tangentStart >= vertexStart && tangentStart <= fileSize
                                      ? (fileSize - tangentStart) / stride::Tangent : 0;

    const size_t newTangentStart = withTangents ? vertexStart + vertexes * stride::Vertex : 0;
    const size_t total = withTangents ? newTangentStart + vertexes * stride::Tangent : vertexStart + vertexes * stride::Vertex;
    image.assign(total, 0);
    std::memcpy(image.data(), file, vertexStart);
    for (int i = 0; i < root; ++i) std::memcpy(image.data() + vvd::NumLodVertexes + 4 * i, file + vvd::NumLodVertexes + 4 * root, 4);
    std::memcpy(image.data() + vvd::TangentDataStart, &newTangentStart, 4);   // 0 marks "no tangents"

    const auto copyRun = [&](size_t target, size_t source, size_t count) {
        if (target + count > vertexes || source + count > sourceVertexes) return false;
        std::memcpy(image.data() + vertexStart + target * stride::Vertex, file + vertexStart + source * stride::Vertex,
                    count * stride::Vertex);
        if (withTangents) {
            if (source + count > sourceTangents) return false;
            std::memcpy(image.data() + newTangentStart + target * stride::Tangent, file + tangentStart + source * stride::Tangent,
                        count * stride::Tangent);
        }
        return true;
    };

    if (fixups == 0) {
        if (!copyRun(0, 0, vertexes)) return VertexFileError::Truncated;
        return VertexFileError::None;
    }
    size_t target = 0;
    for (size_t i = 0; i < fixups; ++i) {
        Fixup fixup;
        std::memcpy(&fixup, file + fixupStart + i * stride::VertexFixup, sizeof fixup);
        if (fixup.lod < root) continue;   // working bottom up, the higher detail LODs are skipped
        if (fixup.sourceVertexId < 0 || fixup.numVertexes < 0) return VertexFileError::Truncated;
        if (!copyRun(target, static_cast<size_t>(fixup.sourceVertexId), static_cast<size_t>(fixup.numVertexes)))
            return VertexFileError::Truncated;
        target += static_cast<size_t>(fixup.numVertexes);
    }
    const int32_t none = 0;
    std::memcpy(image.data() + vvd::NumFixups, &none, 4);
    return VertexFileError::None;
}

}   // namespace g64dc
