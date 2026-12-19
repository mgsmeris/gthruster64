// The matrices that move a model's vertices.
//
// A vertex is stored in the pose of the model file, the engine hands studiorender one bone-to-world matrix per bone, and the matrix
// that moves a vertex is the product of the two: bone-to-world times the bone's pose-to-bone. Stock makes these before every draw
// (studiorender.dll 0x180059E32, with the bones the LOD's vertices use), every decal (0x1800052EA, with every bone) and every triangle
// query (0x180027322), all through 0x1800043F0. A static prop has one bone and is drawn as that bone is posed.
#pragma once
#include "bone_matrix.h"
#include "mdl_view.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace sr {

constexpr uint32_t kHeaderStaticProp = 0x10;             // STUDIOHDR_FLAGS_STATIC_PROP
constexpr uint32_t kBoneUsedByAnything = 0x0007FF00;     // BONE_USED_BY_ANYTHING
constexpr uint32_t kBoneUsedByVertexLod0 = 0x400;        // BONE_USED_BY_VERTEX_LOD0; one bit per LOD above it
constexpr int kMaxStudioBones = 256;                     // stock's bone loops stop at 0x100

// What the conversion reads of a bone (mstudiobone_t).
struct BonePose {
    BoneMatrix poseToBone;
    uint32_t flags = 0;
};

// The bones of a model file, in file order. Empty for a static prop, and for a file whose bone records do not fit.
inline std::vector<BonePose> readBonePoses(const MdlView& mdl) {
    constexpr int64_t kBoneStride = 216, kPoseToBoneOffset = 0x60, kFlagsOffset = 0xA0;   // mstudiobone_t
    const MdlHeader& header = mdl.header();
    std::vector<BonePose> poses;
    if (header.flags & kHeaderStaticProp) return poses;
    const int count = (std::min)(header.numBones, kMaxStudioBones);
    poses.reserve(static_cast<size_t>((std::max)(count, 0)));
    for (int bone = 0; bone < count; ++bone) {
        const int64_t record = int64_t{header.boneIndex} + int64_t{bone} * kBoneStride;
        const uint8_t* flags = mdl.bytes().array<uint8_t>(record + kFlagsOffset, sizeof(uint32_t));
        const uint8_t* poseToBone = mdl.bytes().array<uint8_t>(record + kPoseToBoneOffset, sizeof(BoneMatrix));
        if (!flags || !poseToBone) return {};
        BonePose pose;
        std::memcpy(&pose.flags, flags, sizeof pose.flags);
        std::memcpy(&pose.poseToBone, poseToBone, sizeof pose.poseToBone);
        poses.push_back(pose);
    }
    return poses;
}

// ConcatTransforms, with the sums in stock's order.
inline BoneMatrix concatTransforms(const BoneMatrix& a, const BoneMatrix& b) {
    BoneMatrix out;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 4; ++c) out.m[r][c] = ((a.m[r][2] * b.m[2][c] + a.m[r][1] * b.m[1][c]) + a.m[r][0] * b.m[0][c]) + (c == 3 ? a.m[r][3] : 0.0f);
    return out;
}

// poseToWorld[i] for every bone whose flags meet `boneMask`; the other entries keep what they hold, as stock's do. With no poses (a
// static prop) the first matrix is copied and nothing else.
inline void computePoseToWorld(std::span<const BonePose> poses, uint32_t boneMask, const BoneMatrix* boneToWorld, BoneMatrix* poseToWorld) {
    if (poses.empty()) {
        poseToWorld[0] = boneToWorld[0];
        return;
    }
    for (size_t bone = 0; bone < poses.size(); ++bone) {
        if (poses[bone].flags & boneMask) poseToWorld[bone] = concatTransforms(boneToWorld[bone], poses[bone].poseToBone);
    }
}

}   // namespace sr
