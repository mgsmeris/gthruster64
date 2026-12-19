#include "vertex_format.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace sr {

namespace {

constexpr uint32_t kPackedWeightScale = 32768;      // imesh.h: weights are scaled to sum to 32768 and stored minus one
constexpr uint32_t kUbyte4Bias = 128;

uint32_t sizeOf(int components) { return static_cast<uint32_t>(components) * sizeof(float); }

}   // namespace

bool makeVertexLayout(VertexFormat format, VertexLayout* layout, std::string* error) {
    const auto refuse = [&](const char* reason) {
        if (error) *error = reason;
        return false;
    };
    if (format & vf::kWrinkle) return refuse("wrinkle vertex data is not packed");
    const int userDataFloats = vf::userDataSize(format);
    if (userDataFloats != 0 && userDataFloats != 4) return refuse("user data other than a four-float tangent");

    VertexLayout result;
    result.format = format;
    result.compressed = (format & vf::kCompressed) != 0;
    result.boneWeightCount = vf::boneWeightCount(format);
    if (result.boneWeightCount > 2) return refuse("more than two stored bone weights");
    if (result.compressed && (format & (vf::kTangentS | vf::kTangentT))) return refuse("compressed vertices carry the tangent in the normal");
    result.packedTangent = result.compressed && userDataFloats == 4;

    uint32_t offset = 0;
    const auto place = [&](int32_t* slot, uint32_t bytes) {
        *slot = static_cast<int32_t>(offset);
        offset += bytes;
    };
    if (format & vf::kPosition) place(&result.position, sizeOf(3));
    if (result.boneWeightCount > 0) place(&result.boneWeights, result.compressed ? 4 : sizeOf(result.boneWeightCount));
    if (format & vf::kBoneIndex) place(&result.boneIndex, 4);
    if (format & vf::kNormal) place(&result.normal, result.compressed ? 4 : sizeOf(3));
    if (format & vf::kColor) place(&result.color, 4);
    if (format & vf::kSpecular) place(&result.specular, 4);
    for (int set = 0; set < vf::kMaxTexCoords; ++set)
        if (const int size = vf::texCoordSize(format, set)) place(&result.texCoord[set], sizeOf(size));
    if (format & vf::kTangentS) place(&result.tangentS, sizeOf(3));
    if (format & vf::kTangentT) place(&result.tangentT, sizeOf(3));
    if (userDataFloats != 0 && !result.compressed) place(&result.userData, sizeOf(userDataFloats));
    if (result.packedTangent && result.normal < 0) return refuse("a packed tangent needs a normal");

    result.stride = offset;
    *layout = result;
    return true;
}

VertexFormat completeFormat(VertexFormat materialUnion, bool skinned) {
    VertexFormat format = materialUnion | vf::kPosition | vf::kNormal;
    // Reduce to what packVertex can fill: no wrinkle, the tangent only as four-float user data, at most two stored weights.
    format &= ~vf::kWrinkle;
    constexpr VertexFormat explicitTangents = vf::kTangentS | vf::kTangentT;
    const bool compressed = (format & vf::kCompressed) != 0;
    const bool wantsTangent = vf::userDataSize(format) != 0 || (compressed && (format & explicitTangents));
    if (compressed) format &= ~explicitTangents;
    if (wantsTangent) format = (format & ~(VertexFormat{7} << vf::kUserDataShift)) | vf::userData(4);
    if (vf::boneWeightCount(format) > 2) format = (format & ~vf::boneWeights(7)) | vf::boneWeights(2);
    if (vf::texCoordSize(format, 0) < 2) format = (format & ~vf::texCoord(0, 7)) | vf::texCoord(0, 2);
    constexpr VertexFormat boneBits = vf::kBoneIndex | vf::boneWeights(7);
    if (!skinned) return format & ~boneBits;
    if (vf::boneWeightCount(format) < 2) format = (format & ~vf::boneWeights(7)) | vf::boneWeights(2);
    return format | vf::kBoneIndex;
}

float halfToFloat(uint16_t half) {
    const uint32_t sign = (half >> 15) & 1u;
    const uint32_t exponent = (half >> 10) & 0x1Fu;
    const uint32_t mantissa = half & 0x3FFu;
    float value;
    if (exponent == 0) value = std::ldexp(static_cast<float>(mantissa), -24);
    else if (exponent == 31) value = mantissa ? std::nanf("") : INFINITY;
    else value = std::ldexp(static_cast<float>(mantissa | 0x400u), static_cast<int>(exponent) - 25);
    return sign ? -value : value;
}

bool normalizeBoneWeights(float* weights, int count, int fileNumBones) {
    float sum = 0.0f;
    for (int k = 0; k < count; ++k) sum += weights[k];
    constexpr int kUncheckedBones = 3;
    if (count != 0 && fileNumBones <= kUncheckedBones && static_cast<double>(std::fabs(sum - 1.0f)) > kBoneWeightSumTolerance) return false;
    if (sum == 0.0f) sum = 1.0f;
    const float scale = 1.0f / sum;
    for (int k = 0; k < count; ++k) weights[k] = scale * weights[k];
    return true;
}

// PackNormal_UBYTE4 as stock compiled it (0x18000C590 for a normal, 0x18000C6E0 for a tangent): per-octant projection onto x+y+z=1 through
// a reciprocal of the sum, signs of z and the binormal folded into the bytes. A normal's second byte gets its bias in one addition.
uint32_t packNormalUbyte4(const Vec3& normal, bool isTangent, float binormalSign) {
    const float xSign = normal.x < 0.0f ? -1.0f : 1.0f;
    const float ySign = normal.y < 0.0f ? -1.0f : 1.0f;
    const float zSign = normal.z < 0.0f ? -1.0f : 1.0f;
    const float xSignBit = 0.5f * (1 - xSign);
    const float ySignBit = 0.5f * (1 - ySign);
    const float zSignBit = 0.5f * (1 - zSign);
    const float tSignBit = 0.5f * (1 - binormalSign);

    const float absX = xSign * normal.x, absY = ySign * normal.y, absZ = zSign * normal.z;
    const float scale = 1.0f / (absZ + (absY + absX));
    float xBits = (scale * absX) * 63;
    float yBits = (scale * absY) * 63;
    xBits = xBits * xSign - xSignBit + 64.0f;
    yBits = yBits * ySign - ySignBit;
    xBits = xBits * zSign - zSignBit + 128.0f;
    if (isTangent) {
        yBits = (yBits + 64.0f) * binormalSign - tSignBit + 128.0f;
    } else {
        yBits += 192.0f;
    }

    const uint32_t x = static_cast<uint8_t>(xBits);
    const uint32_t y = static_cast<uint8_t>(yBits);
    return isTangent ? (x << 16) | (y << 24) : x | (y << 8);
}

Vec3 unpackNormalUbyte4(uint32_t packed, bool isTangent, float* binormalSign) {
    const uint8_t cx = static_cast<uint8_t>(isTangent ? packed >> 16 : packed);
    const uint8_t cy = static_cast<uint8_t>(isTangent ? packed >> 24 : packed >> 8);
    float x = cx - static_cast<float>(kUbyte4Bias);
    float y = cy - static_cast<float>(kUbyte4Bias);

    const float zSignBit = x < 0 ? 1.0f : 0.0f;
    const float tSignBit = y < 0 ? 1.0f : 0.0f;
    const float zSign = -(2 * zSignBit - 1);
    const float tSign = -(2 * tSignBit - 1);
    x = x * zSign - zSignBit - 64;
    y = y * tSign - tSignBit - 64;

    const float xSignBit = x < 0 ? 1.0f : 0.0f;
    const float ySignBit = y < 0 ? 1.0f : 0.0f;
    const float xSign = -(2 * xSignBit - 1);
    const float ySign = -(2 * ySignBit - 1);
    x = (x * xSign - xSignBit) / 63.0f;
    y = (y * ySign - ySignBit) / 63.0f;
    const float z = 1.0f - x - y;

    const float inverseLength = 1.0f / std::sqrt(x * x + y * y + z * z);
    if (binormalSign) *binormalSign = tSign;
    return {x * inverseLength * xSign, y * inverseLength * ySign, z * inverseLength * zSign};
}

namespace {

template <class T>
void store(uint8_t* destination, int32_t offset, const T& value) {
    std::memcpy(destination + offset, &value, sizeof(T));
}

template <class T>
T load(const uint8_t* source, int32_t offset) {
    T value;
    std::memcpy(&value, source + offset, sizeof(T));
    return value;
}

uint32_t scaledWeight(float weight) { return static_cast<uint32_t>(weight * static_cast<float>(kPackedWeightScale)); }

// CompressedBoneWeight3fv: the residual of the three scaled weights goes to the second, so the shader's computed
// third weight equals the stored remainder exactly.
uint32_t packCompressedWeights(const SourceVertex& vertex, int storedCount) {
    const uint32_t first = scaledWeight(vertex.weight[0]);
    uint32_t packed = (first - 1) & 0xFFFFu;
    if (storedCount > 1) {
        uint32_t second = scaledWeight(vertex.weight[1]);
        const uint32_t third = scaledWeight(vertex.weight[2]);
        second += kPackedWeightScale - (first + second + third);
        packed |= ((second - 1) & 0xFFFFu) << 16;
    }
    return packed;
}

}   // namespace

void packVertex(const VertexLayout& layout, const SourceVertex& vertex, uint8_t* destination) {
    if (layout.position >= 0) store(destination, layout.position, vertex.position);
    if (layout.boneWeights >= 0) {
        if (layout.compressed) {
            store(destination, layout.boneWeights, packCompressedWeights(vertex, layout.boneWeightCount));
        } else {
            for (int i = 0; i < layout.boneWeightCount; ++i) store(destination, layout.boneWeights + 4 * i, vertex.weight[i]);
        }
    }
    if (layout.boneIndex >= 0) {
        const uint32_t indices = vertex.bone[0] | (vertex.bone[1] << 8) | (vertex.bone[2] << 16);
        store(destination, layout.boneIndex, indices);
    }
    if (layout.normal >= 0) {
        if (layout.compressed) {
            uint32_t packed = packNormalUbyte4(vertex.normal, false, 1.0f);
            if (layout.packedTangent) {
                const Vec3 tangent{vertex.tangent.x, vertex.tangent.y, vertex.tangent.z};
                packed |= packNormalUbyte4(tangent, true, vertex.tangent.w < 0 ? -1.0f : 1.0f);
            }
            store(destination, layout.normal, packed);
        } else {
            store(destination, layout.normal, vertex.normal);
        }
    }
    if (layout.color >= 0) store(destination, layout.color, uint32_t{0xFFFFFFFFu});
    if (layout.specular >= 0) store(destination, layout.specular, uint32_t{0});
    for (int set = 0; set < vf::kMaxTexCoords; ++set) {
        if (layout.texCoord[set] < 0) continue;
        const int components = vf::texCoordSize(layout.format, set);
        float coordinates[4] = {};
        if (set == 0) {
            coordinates[0] = vertex.u;
            coordinates[1] = vertex.v;
        }
        std::memcpy(destination + layout.texCoord[set], coordinates, sizeOf(components));
    }
    if (layout.tangentS >= 0) store(destination, layout.tangentS, Vec3{vertex.tangent.x, vertex.tangent.y, vertex.tangent.z});
    if (layout.tangentT >= 0) {
        const Vec3& n = vertex.normal;
        const Vec4& t = vertex.tangent;
        const Vec3 binormal{(n.y * t.z - n.z * t.y) * t.w, (n.z * t.x - n.x * t.z) * t.w, (n.x * t.y - n.y * t.x) * t.w};
        store(destination, layout.tangentT, binormal);
    }
    if (layout.userData >= 0) store(destination, layout.userData, vertex.tangent);
}

SourceVertex unpackVertex(const VertexLayout& layout, const uint8_t* source) {
    SourceVertex vertex{};
    if (layout.position >= 0) vertex.position = load<Vec3>(source, layout.position);
    if (layout.boneWeights >= 0) {
        if (layout.compressed) {
            const uint32_t packed = load<uint32_t>(source, layout.boneWeights);
            const float scale = 1.0f / static_cast<float>(kPackedWeightScale);
            // The stored values are signed 16-bit (SHORT2N); the shader adds one back.
            vertex.weight[0] = static_cast<float>(static_cast<int16_t>(packed) + 1) * scale;
            if (layout.boneWeightCount > 1) vertex.weight[1] = static_cast<float>(static_cast<int16_t>(packed >> 16) + 1) * scale;
        } else {
            for (int i = 0; i < layout.boneWeightCount; ++i) vertex.weight[i] = load<float>(source, layout.boneWeights + 4 * i);
        }
        if (layout.boneWeightCount > 1) vertex.weight[2] = std::max(0.0f, 1.0f - vertex.weight[0] - vertex.weight[1]);
    }
    if (layout.boneIndex >= 0) {
        const uint32_t indices = load<uint32_t>(source, layout.boneIndex);
        for (int i = 0; i < kMaxBonesPerVertex; ++i) vertex.bone[i] = static_cast<uint8_t>(indices >> (8 * i));
    }
    if (layout.normal >= 0) {
        if (layout.compressed) {
            const uint32_t packed = load<uint32_t>(source, layout.normal);
            vertex.normal = unpackNormalUbyte4(packed, false, nullptr);
            if (layout.packedTangent) {
                float sign = 1.0f;
                const Vec3 tangent = unpackNormalUbyte4(packed, true, &sign);
                vertex.tangent = {tangent.x, tangent.y, tangent.z, sign};
            }
        } else {
            vertex.normal = load<Vec3>(source, layout.normal);
        }
    }
    if (layout.texCoord[0] >= 0) {
        vertex.u = load<float>(source, layout.texCoord[0]);
        vertex.v = load<float>(source, layout.texCoord[0] + 4);
    }
    if (layout.tangentS >= 0) {
        const Vec3 tangent = load<Vec3>(source, layout.tangentS);
        vertex.tangent = {tangent.x, tangent.y, tangent.z, 1.0f};
    }
    if (layout.userData >= 0) vertex.tangent = load<Vec4>(source, layout.userData);
    return vertex;
}

}   // namespace sr
