// Vertex formats of the merged model buffers: the VertexFormat_t bits of the SDK (materialsystem/imaterial.h), the byte
// layout they select, and the conversion of a canonical vertex into that layout.
//
// The layout follows the order the D3D9 material system gives a vertex stream (position, bone weights, bone indices,
// normal, colour, specular, texture coordinates, tangents, user data), so a format means the same bytes here as it does
// for the shaders compiled against it. Compression is the SDK's: the normal and the tangent share one UBYTE4, the bone
// weights are a SHORT2 of 15-bit values (imesh.h, CompressedBoneWeight3fv).
#pragma once
#include "gmod/studio_gmod.h"

#include <cstdint>
#include <string>

namespace sr {

using VertexFormat = uint64_t;

namespace vf {

constexpr VertexFormat kPosition = 0x0001;
constexpr VertexFormat kNormal = 0x0002;
constexpr VertexFormat kColor = 0x0004;
constexpr VertexFormat kSpecular = 0x0008;
constexpr VertexFormat kTangentS = 0x0010;
constexpr VertexFormat kTangentT = 0x0020;
constexpr VertexFormat kWrinkle = 0x0040;
constexpr VertexFormat kBoneIndex = 0x0080;
constexpr VertexFormat kCompressed = 0x0400;
constexpr int kLastBit = 10;
constexpr int kBoneWeightShift = kLastBit + 1;
constexpr int kUserDataShift = kLastBit + 4;
constexpr int kTexCoordShift = kLastBit + 7;
constexpr int kMaxTexCoords = 8;

constexpr VertexFormat boneWeights(int count) { return VertexFormat{static_cast<uint32_t>(count)} << kBoneWeightShift; }
constexpr VertexFormat userData(int floats) { return VertexFormat{static_cast<uint32_t>(floats)} << kUserDataShift; }
constexpr VertexFormat texCoord(int set, int components) { return VertexFormat{static_cast<uint32_t>(components)} << (kTexCoordShift + 3 * set); }

constexpr int boneWeightCount(VertexFormat format) { return static_cast<int>((format >> kBoneWeightShift) & 7); }
constexpr int userDataSize(VertexFormat format) { return static_cast<int>((format >> kUserDataShift) & 7); }
constexpr int texCoordSize(VertexFormat format, int set) { return static_cast<int>((format >> (kTexCoordShift + 3 * set)) & 7); }

}   // namespace vf

// The format stock requests for a skinned model vertex: position, normal, colour, bone index, two weights, one 2D
// coordinate (docs/gmod-studiorender.md 3.9); with a four-float user data (the tangent) it is 0x51087.
constexpr VertexFormat kStockSkinnedFormat =
    vf::kPosition | vf::kNormal | vf::kColor | vf::kBoneIndex | vf::boneWeights(2) | vf::texCoord(0, 2);

// Where each element lies in one vertex. Offset -1 means the format has no such element.
struct VertexLayout {
    VertexFormat format = 0;
    uint32_t stride = 0;
    int32_t position = -1, boneWeights = -1, boneIndex = -1, normal = -1, color = -1, specular = -1;
    int32_t texCoord[vf::kMaxTexCoords] = {-1, -1, -1, -1, -1, -1, -1, -1};
    int32_t tangentS = -1, tangentT = -1, userData = -1;
    int boneWeightCount = 0;
    bool compressed = false;
    bool packedTangent = false;      // compressed with user data: the tangent shares the normal's dword
};

// Computes the layout. Returns false (with a reason) for a format the model packer cannot fill: wrinkle data, or a
// user data size other than 0 or 4 (the tangent with its sign).
bool makeVertexLayout(VertexFormat format, VertexLayout* layout, std::string* error);

// The format a group is stored in: what its materials ask for (the union over the skins), plus what the data forces -
// a position, a normal, one 2D coordinate set, and for skinned groups bone indices with two weights - reduced to what
// the packer can fill (no wrinkle data; the tangent only as four-float user data; at most two stored weights).
VertexFormat completeFormat(VertexFormat materialUnion, bool skinned);

// One vertex as the build holds it before packing. 48 bytes of source data plus the tangent block of the .vvd.
struct SourceVertex {
    Vec3 position, normal;
    Vec4 tangent;                        // xyz tangent S, w the sign of the binormal
    float u, v;
    float weight[kMaxBonesPerVertex];
    uint8_t bone[kMaxBonesPerVertex];    // palette slots after the restriping, model bones before it
    uint8_t numBones;
};

// Writes `vertex` in `layout`. The stream carries layout.boneWeightCount weights; a third weight is implied by the sum.
void packVertex(const VertexLayout& layout, const SourceVertex& vertex, uint8_t* destination);

// Reads a vertex back (tests and the CPU fallbacks). Elements the layout lacks come back zero; a compressed layout gives the
// quantised values. Weights are the stored ones: with two stored weights the third is 1 - w0 - w1.
SourceVertex unpackVertex(const VertexLayout& layout, const uint8_t* source);

// The SDK's UBYTE4 normal and tangent codec (mathlib.h), exposed for the tests.
uint32_t packNormalUbyte4(const Vec3& normal, bool isTangent, float binormalSign);
Vec3 unpackNormalUbyte4(uint32_t packed, bool isTangent, float* binormalSign);

// The bone weights of a vertex as stock stores them (R_AddVertexToMesh, 0x18005E500): the `count` weights of the vertex's bones are scaled
// by one over their sum (a zero sum counts as one). A vertex of at most three bones in the file whose weights sum further from one than
// kBoneWeightSumTolerance is refused: stock drops the strip group it belongs to. Returns false for a refused vertex.
constexpr double kBoneWeightSumTolerance = 0.001;
bool normalizeBoneWeights(float* weights, int count, int fileNumBones);

float halfToFloat(uint16_t half);

}   // namespace sr
