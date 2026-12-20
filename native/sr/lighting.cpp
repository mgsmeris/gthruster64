#include "lighting.h"

#include <algorithm>
#include <cmath>
#include <xmmintrin.h>

namespace sr {

namespace {

constexpr float kEpsilon = 1.1920928955078125e-07f;          // FLT_EPSILON: stock's guard against a zero divisor
constexpr float kNoAttenuationFalloff = 8388608.0f;          // 1 / kEpsilon: the falloff of a light with no attenuation term in range

// What the stock pre-pass keeps per light: the vector to the light and its distance falloff.
struct LightGeometry {
    Vec3 toLight;
    float falloff;
};

bool beyondRange(const LightDesc& light, float distanceSquared) {
    return light.range != 0.0f && distanceSquared > light.range * light.range;
}

float distanceSquared(const Vec3& v) { return v.x * v.x + v.y * v.y + v.z * v.z; }

// The eight falloff routines (0x180059540 and the seven after it), chosen by the attenuation flags. Outside the light's
// range the falloff is zero; inside it is 1 / (c0 + c1 * d + c2 * d^2), with FLT_EPSILON added when c0 is not part of it.
float lightFalloff(const LightDesc& light, const Vec3& toLight) {
    const float d2 = distanceSquared(toLight);
    if (beyondRange(light, d2)) return 0.0f;
    switch (light.flags & kLightFlagsAttenuationMask) {
        case 0: return kNoAttenuationFalloff;
        case 1: return 1.0f / light.attenuation0;
        case 2: return 1.0f / (std::sqrt(d2) * light.attenuation1 + kEpsilon);
        case 3: return 1.0f / (std::sqrt(d2) * light.attenuation1 + light.attenuation0);
        case 4: return 1.0f / (d2 * light.attenuation2 + kEpsilon);
        case 5: return 1.0f / (d2 * light.attenuation2 + light.attenuation0);
        case 6: {
            const float linear = std::sqrt(d2) * light.attenuation1;
            return 1.0f / (d2 * light.attenuation2 + linear + kEpsilon);
        }
        default: {
            const float constantAndLinear = light.attenuation0 + std::sqrt(d2) * light.attenuation1;
            return 1.0f / (d2 * light.attenuation2 + constantAndLinear);
        }
    }
}

// The dot products stock evaluates as (y + x) + z.
float dotYxz(const Vec3& a, const Vec3& b) { return a.y * b.y + a.x * b.x + a.z * b.z; }

// Ambient cube: each axis takes the face the normal points at, weighed by the squared component.
Vec3 ambientLight(const Vec3* cube, const Vec3& normal) {
    const Vec3& faceX = normal.x > 0.0f ? cube[0] : cube[1];
    const Vec3& faceY = normal.y > 0.0f ? cube[2] : cube[3];
    const Vec3& faceZ = normal.z > 0.0f ? cube[4] : cube[5];
    const float wx = normal.x * normal.x, wy = normal.y * normal.y, wz = normal.z * normal.z;
    Vec3 sum = {wx * faceX.x, wx * faceX.y, wx * faceX.z};
    sum = {wy * faceY.x + sum.x, wy * faceY.y + sum.y, wy * faceY.z + sum.z};
    return {wz * faceZ.x + sum.x, wz * faceZ.y + sum.y, wz * faceZ.z + sum.z};
}

// The spot cone: the attenuation between the inner and outer angle, applied to the lambert term `lambert`.
float spotStrength(const LightDesc& light, const Vec3& toLight, float lambert) {
    const float cosine = -(toLight.y * light.direction.y + toLight.x * light.direction.x + toLight.z * light.direction.z);
    if (!(cosine > light.phiDot)) return 0.0f;
    if (cosine >= light.thetaDot) return lambert;
    const float ratio = (cosine - light.phiDot) / (light.thetaDot - light.phiDot);
    const float exponent = light.falloff;
    if (exponent == 1.0f || exponent == 0.0f || std::isnan(exponent)) return ratio * lambert;
    return static_cast<float>(std::pow(static_cast<double>(ratio), static_cast<double>(exponent)) * static_cast<double>(lambert));
}

// The lambert term of one light. With a constant directional amount the surface normal plays no part.
struct LambertSource {
    const Vec3* normal;                 // null selects the constant
    float constantAmount;

    float positive(float dot) const { return dot > 0.0f ? dot : 0.0f; }

    float strength(const LightDesc& light, const LightGeometry& geometry) const {
        switch (light.type & 3) {
            case kLightPoint:
                return positive(normal ? dotYxz(geometry.toLight, *normal) : constantAmount);
            case kLightDirectional:
                return positive(normal ? -dotYxz(light.direction, *normal) : constantAmount);
            default: {
                const float lambert = normal ? dotYxz(geometry.toLight, *normal) : constantAmount;
                return lambert >= 0.0f ? spotStrength(light, geometry.toLight, lambert) : 0.0f;
            }
        }
    }
};

// The denominator of the falloff (lightFalloff without the division), for a light in range; `distance` is sqrt(d2).
float falloffDenominator(const LightDesc& light, float d2, float distance) {
    switch (light.flags & kLightFlagsAttenuationMask) {
        case 1: return light.attenuation0;
        case 2: return distance * light.attenuation1 + kEpsilon;
        case 3: return distance * light.attenuation1 + light.attenuation0;
        case 4: return d2 * light.attenuation2 + kEpsilon;
        case 5: return d2 * light.attenuation2 + light.attenuation0;
        case 6: return d2 * light.attenuation2 + distance * light.attenuation1 + kEpsilon;
        default: return d2 * light.attenuation2 + (light.attenuation0 + distance * light.attenuation1);
    }
}

// The vector from `point` to the light (point, spot) or the light's reversed direction (directional) in x, y, z; zero for a
// disabled light and past `count`. Read as four floats from the light: position and direction are followed by more fields.
__m128 toLightOf(const LightDesc* lights, int count, int index, __m128 point) {
    if (index >= count) return _mm_setzero_ps();
    const LightDesc& light = lights[index];
    switch (light.type & 3) {
        case kLightPoint:
        case kLightSpot:
            return _mm_sub_ps(_mm_loadu_ps(&light.position.x), point);
        case kLightDirectional:
            return _mm_xor_ps(_mm_loadu_ps(&light.direction.x), _mm_set1_ps(-0.0f));
        default:
            return _mm_setzero_ps();
    }
}

template <int Lane>
float laneOf(__m128 v) {
    return _mm_cvtss_f32(_mm_shuffle_ps(v, v, _MM_SHUFFLE(Lane, Lane, Lane, Lane)));
}

// The falloff's denominator for lane `Lane`; 1 where the falloff is not a division (no attenuation term, out of range, no light).
template <int Lane>
float denominatorOf(const LightDesc* lights, int count, __m128 d2, __m128 distance) {
    if (Lane >= count) return 1.0f;
    const LightDesc& light = lights[Lane];
    const float squared = laneOf<Lane>(d2);
    if ((light.flags & kLightFlagsAttenuationMask) == 0 || beyondRange(light, squared)) return 1.0f;
    return falloffDenominator(light, squared, laneOf<Lane>(distance));
}

template <int Lane>
float falloffOf(const LightDesc* lights, int count, __m128 d2, __m128 quotients) {
    if (Lane >= count) return 0.0f;
    const LightDesc& light = lights[Lane];
    if (beyondRange(light, laneOf<Lane>(d2))) return 0.0f;
    if ((light.flags & kLightFlagsAttenuationMask) == 0) return kNoAttenuationFalloff;
    return laneOf<Lane>(quotients);
}

// What stock's pre-pass (0x1800280D0) keeps per light, for the four lights it reads, side by side: a static prop's baked
// lighting calls ComputeLighting once per vertex while a map loads (engine 108F10), and the two square roots and two
// divisions per light are most of a call. The packed square root and division round exactly as the scalar ones, no product
// is fused into a sum, and every operation keeps stock's order (d^2 = (x*x + y*y) + z*z, v * (1 / (|v| + FLT_EPSILON)) as in
// 0x180065470), so the results are the same bits. The values stay in registers: a vector load of scalars just stored cannot
// be forwarded from the stores and would wait for them.
void prepareLights(const LightDesc* lights, int count, const Vec3& point, LightGeometry (&out)[kLightingMaxLights]) {
    const __m128 at = _mm_setr_ps(point.x, point.y, point.z, 0.0f);
    __m128 r0 = toLightOf(lights, count, 0, at), r1 = toLightOf(lights, count, 1, at);
    __m128 r2 = toLightOf(lights, count, 2, at), r3 = toLightOf(lights, count, 3, at);
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);   // r0 = x of the four lights, r1 = y, r2 = z
    const __m128 d2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(r0, r0), _mm_mul_ps(r1, r1)), _mm_mul_ps(r2, r2));
    const __m128 distance = _mm_sqrt_ps(d2);
    const __m128 one = _mm_set1_ps(1.0f);
    const __m128 denominators = _mm_setr_ps(denominatorOf<0>(lights, count, d2, distance), denominatorOf<1>(lights, count, d2, distance),
                                            denominatorOf<2>(lights, count, d2, distance), denominatorOf<3>(lights, count, d2, distance));
    const __m128 quotients = _mm_div_ps(one, denominators);
    const __m128 scale = _mm_div_ps(one, _mm_add_ps(distance, _mm_set1_ps(kEpsilon)));
    __m128 g0 = _mm_mul_ps(r0, scale), g1 = _mm_mul_ps(r1, scale), g2 = _mm_mul_ps(r2, scale);
    __m128 g3 = _mm_setr_ps(falloffOf<0>(lights, count, d2, quotients), falloffOf<1>(lights, count, d2, quotients),
                            falloffOf<2>(lights, count, d2, quotients), falloffOf<3>(lights, count, d2, quotients));
    _MM_TRANSPOSE4_PS(g0, g1, g2, g3);   // back to one light per vector: x, y, z, falloff
    static_assert(sizeof(LightGeometry) == 4 * sizeof(float), "a LightGeometry is one vector");
    _mm_storeu_ps(&out[0].toLight.x, g0);
    _mm_storeu_ps(&out[1].toLight.x, g1);
    _mm_storeu_ps(&out[2].toLight.x, g2);
    _mm_storeu_ps(&out[3].toLight.x, g3);
}

Vec3 lightSum(const Vec3* ambient, int lightCount, const LightDesc* lights, const Vec3& point, const Vec3& normal, const LambertSource& source) {
    Vec3 result = ambientLight(ambient, normal);
    const int count = std::min(lightCount, kLightingMaxLights);
    if (count <= 0) return result;
    LightGeometry prepared[kLightingMaxLights];
    prepareLights(lights, count, point, prepared);
    for (int i = 0; i < count; ++i) {
        const LightDesc& light = lights[i];
        if ((light.type & 3) == kLightDisabled) continue;
        const LightGeometry& geometry = prepared[i];
        const float strength = source.strength(light, geometry) * geometry.falloff;
        if (!(strength > 0.0f)) continue;
        result.x = strength * light.color.x + result.x;
        result.y = strength * light.color.y + result.y;
        result.z = strength * light.color.z + result.z;
    }
    return result;
}

}   // namespace

float localLightFalloff(const LightDesc& light, const Vec3& toLight) { return lightFalloff(light, toLight); }

Vec3 computeLighting(const Vec3* ambient, int lightCount, const LightDesc* lights, const Vec3& point, const Vec3& normal) {
    return lightSum(ambient, lightCount, lights, point, normal, LambertSource{&normal, 0.0f});
}

Vec3 computeLightingConstDirectional(const Vec3* ambient, int lightCount, const LightDesc* lights, const Vec3& point, const Vec3& normal,
                                     float directionalAmount) {
    return lightSum(ambient, lightCount, lights, point, normal, LambertSource{nullptr, directionalAmount});
}

}   // namespace sr
