// The draws that cannot be recorded off the game thread (docs/studiorender-rewrite.md 2.4, T2): the caller wants a result back,
// or the draw uses a front-end object (an IMesh of the client) that only the game thread may touch. The front calls these
// in order with its normal draws; the real implementation records them into the same open frame buffer through the A2
// front context, so ordering against the ordered slots is the material system's.
#pragma once
#include "gmod/studio_gmod.h"

#include <cstddef>
#include <cstdint>

namespace sr {

struct DebugLine {
    Vec3 from, to;
    uint32_t colorRgba;
};

class DirectPath {
public:
    virtual ~DirectPath() = default;

    // Waits until the render thread has executed everything submitted so far (stock brackets STUDIORENDER_DRAW_ACCURATETIME with Flush(true)).
    virtual void flush() = 0;
    // Lines in world space, drawn depth-tested with the material the implementation chooses (bone and hitbox debug, wireframe).
    virtual void drawLines(const DebugLine* lines, size_t count) = 0;
    // Slot 51's draw: the client's IMesh with its material and a 4x4 matrix (row major, stock VMatrix), drawn whole.
    virtual void drawRenderMesh(void* mesh, void* material, const float matrix[16]) = 0;
    // The material of STUDIORENDER_GENERATE_STATS draws (`debug/modelstats`), or null when it is missing.
    virtual void* modelStatsMaterial() = 0;
};

}   // namespace sr
