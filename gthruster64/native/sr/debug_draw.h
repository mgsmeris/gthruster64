// The line lists of the debug draws (docs/studiorender-rewrite.md 3.5, "Debug"): bones (StudioRenderConfig::drawEntities == 2),
// hitboxes (== 3) and the wireframe flag. They read the .mdl and the decal geometry, never the render side, and hand the lines
// to DirectPath. The shapes follow what the draws show (parent-to-child bone lines with axes, the twelve edges of each hitbox box,
// the edges of the skinned triangles); the colours and sizes are ours, stock's (0x18000EC00, 0x1800116B0) were not read.
#pragma once
#include "decals.h"
#include "direct_path.h"
#include "mdl_view.h"

#include <vector>

namespace sr {

// One line per bone from its parent's origin to its own, and a short axis cross at every bone. `bones` is bone to world.
void buildBoneLines(const MdlView& mdl, const BoneMatrix* bones, int numBones, std::vector<DebugLine>* out);

// The edges of every hitbox of set `hitboxSet`, transformed by the bone the box belongs to. A set out of range draws nothing.
void buildHitboxLines(const MdlView& mdl, int hitboxSet, const BoneMatrix* bones, int numBones, std::vector<DebugLine>* out);

// The three edges of every triangle of the root LOD's meshes `body` shows, skinned to world.
void buildWireframeLines(const DecalGeometry& geometry, const BodyTable& body, int bodyValue, const BoneMatrix* bones, int numBones, std::vector<DebugLine>* out);

}   // namespace sr
