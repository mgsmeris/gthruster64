// Bone palette assignment for a strip group: which triangles share a palette of at most `hardwareBones` bones.
//
// Stock leaves this to the .vtx: studiomdl cut the strips so each one fits the 53 constant slots and recorded the
// slot loads as bone state changes. The result is one matrix upload per strip and no way to draw two strips together.
// Here the cut is made again from the vertices' own bone lists, into as few palettes as a greedy fit gives.
//
// Slot 0 is kept for the bone the .vtx has there. Its matrix is also the model matrix of the draw, which the shaders read besides the
// skinning: $treesway turns and measures the sway with it. The bones the vertices name start at slot 1, and a model that fits has them all
// there in order: from one group to the next only slot 0 changes. The plan leaves slot 0 open and does not cut where its bone changes, which
// only a material that reads the model matrix sees (DrawRange). A group the .vtx does not mark for the hardware has none of its own and
// keeps the last: stock skins its vertices on the CPU and draws them in the world with the identity (0xFB1A). The sway of
// such a group is not quite stock's.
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
    std::vector<std::vector<uint16_t>> palettes;    // slot -> model bone; slot 0 is left open
    std::vector<uint16_t> trianglePalette;          // per triangle
    std::vector<uint8_t> triangleWeightClass;       // per triangle: most bones on one of its vertices, 1 to 3
};

// `indices` is a triangle list over `vertices`. hardwareBones must be at least 10.
void planPalettes(const VertexBones* vertices, const uint16_t* indices, size_t triangleCount, int modelBones, int hardwareBones, PaletteOrder order,
                  PalettePlan* plan);

}   // namespace sr
