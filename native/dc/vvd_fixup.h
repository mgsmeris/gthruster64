// The flattened .vvd the stock loader hands to GetVertexData (docs/datacache-rewrite.md 3.3): the header, the
// vertexes of the root LOD and everything below it placed in mesh order by the fixup table, and the tangents
// after them when the hardware wants tangents. Studio_LoadVertexes of the SDK's studio.h, on a byte image.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace g64dc {

enum class VertexFileError {
    None,
    BadId,        // "Error Vertex File for '%s' id %d should be %d"
    BadVersion,   // "... version %d should be %d"
    BadChecksum,  // "... checksum %d should be %d"
    NoLods,       // numLODs is zero: the stock loader returns no data
    Truncated,    // a table or block that does not fit the file
};

// `modelChecksum` is the studiohdr_t's checksum, `rootLod` its root LOD byte; tangents are kept when
// `withTangents` (the hardware's DX support level is above 79). On success `image` holds exactly the bytes the
// engine reads: header, vertexes, tangents.
VertexFileError flattenVertexFile(const uint8_t* file, size_t fileSize, int32_t modelChecksum, int rootLod, bool withTangents,
                                  std::vector<uint8_t>& image);

}   // namespace g64dc
