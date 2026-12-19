// The triangles stock's decal projection reads from a strip (0x180005A00), which are not the triangles the model is drawn with:
// a triangle strip yields every triangle, degenerate ones included, and its even triangles come out as (a, c, b), the reverse of
// the drawn winding, so a decal on a strip is wound against the surface unless this order is kept. A triangle list yields
// (a, b, c) as it is.
#pragma once
#include "gmod/studio_gmod.h"

#include <cstdint>
#include <vector>

namespace sr {

// Appends the triangles of the strip whose first index is `indices[0]` as group-local vertex indices, three per triangle.
inline void appendDecalStripTriangles(bool triangleStrip, const VtxIndex* indices, int numIndices, std::vector<uint16_t>* out) {
    if (triangleStrip) {
        for (int i = 0; i + 2 < numIndices; ++i) {
            const bool even = (i & 1) == 0;
            out->push_back(indices[i].value);
            out->push_back(even ? indices[i + 2].value : indices[i + 1].value);
            out->push_back(even ? indices[i + 1].value : indices[i + 2].value);
        }
        return;
    }
    for (int i = 0; i + 2 < numIndices; i += 3) {
        out->push_back(indices[i].value);
        out->push_back(indices[i + 1].value);
        out->push_back(indices[i + 2].value);
    }
}

}   // namespace sr
