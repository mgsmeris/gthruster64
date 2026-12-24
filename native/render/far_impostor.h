// Impostors of far static props (gfx_far_impostors, docs/impostors.md): what the studio renderer, the material system and the
// shader API say to each other about a prop's picture. A picture is the prop as one frame of the scene view drew it, at twice the
// screen's resolution, in a square tile of an atlas; the prop is then drawn as a quad that shows its tile until the eye has moved
// far enough for the picture to be wrong.
#pragma once
#include <cstdint>

namespace impostor
{
// The atlas is a square of cells; a tile is 1, 2 or 4 cells wide and is named by its first cell.
constexpr int AtlasTexels = 3072, CellTexels = 16;
constexpr int AtlasCells = AtlasTexels / CellTexels, CellCount = AtlasCells * AtlasCells;
constexpr int TexelsPerPixel = 2;
// The picture lies this much (texels) right of and below its rectangle's corner: the centres of the screen's pixels, where the
// draws were sampled, then fall on centres of texels, and the outline seen from where the picture was taken is the prop's own.
constexpr float TexelShift = 0.5f;

// A picture to take: the rectangle of the screen the prop lies in and the tile it goes to.
struct Capture
{
    uint32_t stamp = 0;             // names this picture; 0: none
    uint32_t tile = 0;
    int16_t left = 0, top = 0;      // pixels
    int16_t width = 0, height = 0;
    float distance = 0.0f;          // view distance of the prop's centre: where the quad stands
};

// A picture to draw.
struct Picture { uint32_t tile, stamp; };

// What became of the last picture taken into a tile: its stamp once it is in the atlas, with FailedBit when it could not be taken.
constexpr uint32_t FailedBit = 0x80000000u;
}  // namespace impostor
