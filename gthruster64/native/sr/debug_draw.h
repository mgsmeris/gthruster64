// The solid shapes of the debug draws (docs/studiorender-rewrite.md 3.5, "Debug"), read from stock's bone draw (0x18000EC00) and
// hitbox draw (0x1800116B0): bones (StudioRenderConfig::drawEntities == 2) and hitboxes (== 3). They read the .mdl, never the render
// side, and hand quads to DirectPath. The wireframe flag is not a shape: it draws the model with a wireframe material.
#pragma once
#include "a2_api.h"
#include "direct_path.h"
#include "mdl_view.h"

#include <vector>

namespace sr {

// Per bone with a parent, a rectangular prism from the parent's origin to the bone's origin (half width kBonePrismHalfWidth, the
// cross section spanned by two vectors perpendicular to the segment), as its six faces. `bones` is bone to world.
void buildBoneQuads(const MdlView& mdl, const BoneMatrix* bones, int numBones, std::vector<DebugQuad>* out);

// The six faces of every hitbox of set `hitboxSet`, transformed by the bone the box belongs to and coloured by the box's group. A
// set out of range draws nothing.
void buildHitboxQuads(const MdlView& mdl, int hitboxSet, const BoneMatrix* bones, int numBones, std::vector<DebugQuad>* out);

}   // namespace sr
