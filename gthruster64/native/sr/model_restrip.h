// Bone palette assignment for a strip group: which triangles share a palette of at most `hardwareBones` bones.
//
// Stock leaves this to the .vtx: studiomdl cut the strips so each one fits the 53 constant slots and recorded the
// slot loads as bone state changes. The result is one matrix upload per strip and no way to draw two strips together.
// Here the cut is made again from the vertices' own bone lists, into as few palettes as a greedy fit gives, and a model
// with no more bones than slots needs exactly one (the identity palette) and never uploads a map.
#pragma once
#include <cstdint>
#include <vector>

namespace sr {

// Greedy packs triangles from anywhere in the group into the fewest palettes, which reorders triangles across draws.
// Sequential keeps the group's triangle order: a palette is a run of consecutive triangles and a new one starts where
// the run no longer fits, as the strips of the .vtx do. Alpha-blended materials draw correctly only in source order.
enum class PaletteOrder { Greedy, Sequential };

struct VertexBones {
    uint8_t count;           // bones the vertex is weighted to, 1 to 3
    uint8_t bone[3];
    uint8_t fileCount;       // the .vvd's own bone count, which decides whether stock checks the weights' sum
};

struct PalettePlan {
    std::vector<std::vector<uint16_t>> palettes;    // slot -> model bone; the identity palette lists 0 .. modelBones-1
    std::vector<uint16_t> trianglePalette;          // per triangle
    std::vector<uint8_t> triangleWeightClass;       // per triangle: most bones on one of its vertices, 1 to 3
    bool identity = false;                          // one palette, slot == bone
};

// `indices` is a triangle list over `vertices`. hardwareBones must be at least 9.
void planPalettes(const VertexBones* vertices, const uint16_t* indices, size_t triangleCount, int modelBones, int hardwareBones,
                   PaletteOrder order, PalettePlan* plan);

}   // namespace sr
