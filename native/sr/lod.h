// LOD choice (docs/studiorender-rewrite.md 3.4), as stock 60790 and the DrawModel prologue make it.
#pragma once
#include "gmod/studio_gmod.h"

namespace sr {

// Stock 60790. `unitSphereSize` is the pixel width of a sphere of radius 0.5 at the model's origin; `*metric` receives
// 100 / size (0 for a size of 0). A LOD whose switch point is negative is the shadow LOD and is never chosen from the view.
int computeModelLod(const StudioHardwareData& hardware, float unitSphereSize, float* metric);

// The LOD a draw uses for a request value: kLodShadow, kLodComputed, or a number clamped to [rootLod, numLods - 1].
int resolveDrawLod(const StudioHardwareData& hardware, int requested, float unitSphereSize, float* metric);

// gfx_unlimited_distance (docs/far-view.md): how a far static prop is drawn. `unitSphereSize` is the same measure as above: twice the
// pixel height of one unit at the prop's origin, so the metric 100 / size is 50 where one unit covers one pixel.
//
// The LOD: up to the metric kFarLodStart (a unit two pixels high) the switch points decide as stock does; beyond, the metric they are
// compared with grows linearly to twice its value at 2 * kFarLodStart and stays doubled, so a prop already small on screen takes its
// lower LODs at up to half the distance. Never a LOD below the one the caller asked for, never the shadow LOD; a request of
// kLodShadow or kLodComputed is returned as it is.
constexpr float kFarLodStart = 25.0f;
int farModelLod(const StudioHardwareData& hardware, int requested, float unitSphereSize);

// Whether a model whose bounding sphere has `radius` units about the point `unitSphereSize` was measured at covers less than one pixel.
// The render context measures a sphere by two points a radius above and below its centre along the view's up vector, both at the
// centre's view depth, so the measured height is linear in the radius: radius * unitSphereSize pixels.
bool coversLessThanOnePixel(float unitSphereSize, float radius);
// The same measure against `pixels`. A far prop's decals and its shadow are not drawn under kFarDetailPixels: a decal or a shadow on
// a prop that small does not show, and each would be a draw of its own.
constexpr float kFarDetailPixels = 4.0f;
bool coversLessThan(float unitSphereSize, float radius, float pixels);

}   // namespace sr
