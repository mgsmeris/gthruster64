#include "lighting.h"

#include <algorithm>
#include <cmath>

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

// 0x180065470: v / (|v| + FLT_EPSILON), written as a multiplication by the reciprocal.
Vec3 normalizeWithEpsilon(const Vec3& v) {
    const float scale = 1.0f / (std::sqrt(distanceSquared(v)) + kEpsilon);
    return {v.x * scale, v.y * scale, v.z * scale};
}

// The dot products stock evaluates as (y + x) + z.
float dotYxz(const Vec3& a, const Vec3& b) { return a.y * b.y + a.x * b.x + a.z * b.z; }

LightGeometry prepareLight(const LightDesc& light, const Vec3& point) {
    LightGeometry geometry{};
    switch (light.type & 3) {
        case kLightPoint:
        case kLightSpot:
            geometry.toLight = {light.position.x - point.x, light.position.y - point.y, light.position.z - point.z};
            break;
        case kLightDirectional:
            geometry.toLight = {-light.direction.x, -light.direction.y, -light.direction.z};
            break;
        default:
            return geometry;
    }
    geometry.falloff = lightFalloff(light, geometry.toLight);
    geometry.toLight = normalizeWithEpsilon(geometry.toLight);
    return geometry;
}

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

Vec3 lightSum(const Vec3* ambient, int lightCount, const LightDesc* lights, const Vec3& point, const Vec3& normal, const LambertSource& source) {
    Vec3 result = ambientLight(ambient, normal);
    const int count = std::min(lightCount, kLightingMaxLights);
    for (int i = 0; i < count; ++i) {
        const LightDesc& light = lights[i];
        if ((light.type & 3) == kLightDisabled) continue;
        const LightGeometry geometry = prepareLight(light, point);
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
