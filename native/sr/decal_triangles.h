// The triangles stock's decal projection reads from a strip (0x180005A00), which are not the triangles the model is drawn with:
// a triangle strip yields every triangle, degenerate ones included, and its even triangles come out as (a, c, b), the reverse of
// the drawn winding, so a decal on a strip is wound against the surface unless this order is kept. A triangle list yields
// (a, b, c) as it is.
#pragma once
#include "gmod/studio_gmod.h"

#include <algorithm>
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

// Takes out the triangles, from the one at `first`, that name a vertex their group does not have: a damaged file can hold them.
inline void dropTrianglesOutside(int numVertices, size_t first, std::vector<uint16_t>* triangles) {
    size_t kept = first;
    for (size_t i = first; i + 2 < triangles->size(); i += 3) {
        const uint16_t* triangle = triangles->data() + i;
        if (std::max({triangle[0], triangle[1], triangle[2]}) >= numVertices) continue;
        std::copy_n(triangle, 3, triangles->data() + kept);
        kept += 3;
    }
    triangles->resize(kept);
}

}   // namespace sr
