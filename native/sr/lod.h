// LOD choice (docs/studiorender-rewrite.md 3.4), as stock 60790 and the DrawModel prologue make it.
#pragma once
#include "gmod/studio_gmod.h"

namespace sr {

// Stock 60790. `unitSphereSize` is the pixel width of a sphere of radius 0.5 at the model's origin; `*metric` receives
// 100 / size (0 for a size of 0). A LOD whose switch point is negative is the shadow LOD and is never chosen from the view.
int computeModelLod(const StudioHardwareData& hardware, float unitSphereSize, float* metric);

// The LOD a draw uses for a request value: kLodShadow, kLodComputed, or a number clamped to [rootLod, numLods - 1].
int resolveDrawLod(const StudioHardwareData& hardware, int requested, float unitSphereSize, float* metric);

}   // namespace sr
