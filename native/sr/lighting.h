// IStudioRender::ComputeLighting and ComputeLightingConstDirectional (slots 37 and 38), reproduced from the stock DLL's
// arithmetic (studiorender.dll 0x180028020 and 0x180028390, the pre-pass 0x1800280D0, the falloff table at 0x1800A8370 and
// the per-light-type routines the dispatch tables at 0x1800ACB50 and 0x1800AC340 select; docs/studiorender-rewrite.md 11.4).
//
// The result is bit-equal to stock for the operation order below: the ambient cube is weighed by the squared normal
// components, then up to four local lights are added in order, each as strength * colour.
#pragma once
#include "gmod/studio_gmod.h"

namespace sr {

// Stock reads at most the first four lights of the array and ignores the rest (the dispatch mask has two bits per light).
constexpr int kLightingMaxLights = 4;

// Light types of LightDesc::type.
enum LightType : int32_t { kLightDisabled = 0, kLightPoint = 1, kLightDirectional = 2, kLightSpot = 3 };

// LightDesc::flags bits that choose the distance falloff (set by the caller, as the SDK's RecalculateDerivedValues does):
// 1 constant attenuation term, 2 linear, 4 quadratic.
constexpr uint32_t kLightFlagsAttenuationMask = 7;

// The distance falloff of one light for the vector from the point to the light (point, spot) or the light's reversed direction
// (directional), before it is normalised: the routine stock picks with the attenuation flags (0x1800A8370).
float localLightFalloff(const LightDesc& light, const Vec3& toLight);

// `ambient` points at the six cube colours in the order +x, -x, +y, -y, +z, -z. `normal` need not be normalised (stock does not).
// Fullbright is the caller's decision (stock returns white before reaching this).
Vec3 computeLighting(const Vec3* ambient, int lightCount, const LightDesc* lights, const Vec3& point, const Vec3& normal);

// The same with the lambert term of point, directional and spot lights replaced by `directionalAmount`.
Vec3 computeLightingConstDirectional(const Vec3* ambient, int lightCount, const LightDesc* lights, const Vec3& point, const Vec3& normal,
                                     float directionalAmount);

}   // namespace sr
