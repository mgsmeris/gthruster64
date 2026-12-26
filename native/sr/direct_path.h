// The draws that cannot be recorded off the game thread (docs/studiorender-rewrite.md 2.4, T2): the caller wants a result back,
// or the draw uses a front-end object (an IMesh of the client) that only the game thread may touch. The front calls these
// in order with its normal draws; the real implementation records them into the same open frame buffer through the A2
// front context, so ordering against the ordered slots is the material system's.
#pragma once
#include "bone_matrix.h"
#include "gmod/studio_gmod.h"

#include <cstddef>
#include <cstdint>

namespace sr {

// The materials of the debug draws, found by name under materials/debug: the statistics overlay, the two wireframes, and the
// solid shapes of the bone and hitbox draws.
enum class DebugMaterial {
    ModelStats,          // debug/modelstats
    Wireframe,           // debug/debugmrmwireframe
    WireframeZBuffered,  // debug/debugmrmwireframezbuffer
    Bones,               // debug/debugmodelbones
    SolidHulls,          // debug/debugsolidmodelhulls
};

// A quad of the bone and hitbox draws: four corners in world space in the order the draw emits them (two triangles, 0-1-2 and 0-2-3)
// and the $color the material takes for it.
struct DebugQuad {
    Vec3 corners[4];
    float color[3];
};

struct ShadowState;

class DirectPath {
public:
    virtual ~DirectPath() = default;

    // Waits until the render thread has executed everything submitted so far (stock brackets STUDIORENDER_DRAW_ACCURATETIME with Flush(true)).
    virtual void flush() = 0;
    // Quads in world space with the given debug material, depth-tested as the material says. The implementation sets the material's
    // $color to each quad's colour before drawing it.
    virtual void drawQuads(DebugMaterial material, const DebugQuad* quads, size_t count) = 0;
    // Slot 51's draw: the client's IMesh with its material and its matrix to the world, drawn whole. The bind runs the material's proxies.
    virtual void drawRenderMesh(void* mesh, void* material, void* proxyData, const BoneMatrix& meshToWorld) = 0;
    // What drawRenderMesh and drawQuads draw from here on is lit by this flashlight alone, until null.
    virtual void setFlashlight(const ShadowState* flashlight) = 0;
    // The material of a debug draw, or null when it is missing.
    virtual void* debugMaterial(DebugMaterial material) = 0;
    // The materials of the debug draws are looked up when the studio renderer starts, as stock's are (0x5CB30), and held until it stops: whoever
    // asks for one first decides whether it is read as a model's, without its $ignorez.
    virtual void loadDebugMaterials() {}
    virtual void releaseDebugMaterials() {}
};

}   // namespace sr
