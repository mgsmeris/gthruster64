#include "debug_draw.h"

#include "vec_math.h"

namespace sr {

namespace {

// The part of mstudiobone_t the bone draw reads (216 bytes on disk).
constexpr int64_t kBoneStride = 216;
constexpr int64_t kBoneParentOffset = 4;

// mstudiohitboxset_t (12 bytes) and mstudiobbox_t (0x44 bytes).
constexpr int64_t kHitboxSetStride = 12;
constexpr int64_t kHitboxStride = 0x44;

struct HitboxSetRecord {
    int32_t nameIndex, numHitboxes, hitboxIndex;
};

struct HitboxRecord {
    int32_t bone, group;
    Vec3 min, max;
    int32_t nameIndex;
    int32_t unused[8];
};
static_assert(sizeof(HitboxRecord) == kHitboxStride, "mstudiobbox_t");
static_assert(sizeof(HitboxSetRecord) == kHitboxSetStride, "mstudiohitboxset_t");

// Half the width of a bone's prism across the segment (stock 0x18000EC00 scales the two unit vectors by it).
constexpr float kBonePrismHalfWidth = 2.0f;

constexpr int kBoxCorners = 8;
constexpr int kBoxFaces = 6;

// Corner indices of the faces of a box whose corner bits are x = 1, y = 2, z = 4 (stock's table at 0x1800A8130, shared by both draws).
constexpr int kBoxFaceCorners[kBoxFaces][4] = {{0, 4, 6, 2}, {0, 1, 5, 4}, {0, 2, 3, 1}, {7, 5, 1, 3}, {7, 3, 2, 6}, {7, 6, 4, 5}};

// The hitbox $color by group modulo 8 (stock 0x1800A80D0).
constexpr int kHitboxColorGroups = 8;
constexpr float kHitboxGroupColors[kHitboxColorGroups][3] = {{1.0f, 1.0f, 1.0f}, {1.0f, 0.5f, 0.5f}, {0.5f, 1.0f, 0.5f}, {1.0f, 1.0f, 0.5f},
                                                             {0.5f, 0.5f, 1.0f}, {1.0f, 0.5f, 1.0f}, {0.5f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f}};
constexpr float kBoneColor[3] = {1.0f, 1.0f, 1.0f};

// A point through a bone as the studio code's VectorTransform sums it (stock 0x180065B10): the first two terms and the last two
// are added first, which differs from a left to right sum in the last bit.
Vec3 transformLikeStock(const BoneMatrix& m, const Vec3& p) {
    return {(m.m[0][1] * p.y + m.m[0][0] * p.x) + (m.m[0][2] * p.z + m.m[0][3]),
            (m.m[1][1] * p.y + m.m[1][0] * p.x) + (m.m[1][2] * p.z + m.m[1][3]),
            (m.m[2][1] * p.y + m.m[2][0] * p.x) + (m.m[2][2] * p.z + m.m[2][3])};
}

Vec3 boneOrigin(const BoneMatrix& bone) { return {bone.m[0][3], bone.m[1][3], bone.m[2][3]}; }

// Some vector perpendicular to `d`: its cross product with a fixed vector that depends on which component of `d` is the largest (stock
// compares the signed components, not their magnitudes).
Vec3 perpendicularOf(const Vec3& d) {
    if (d.x > d.y) {
        if (d.x > d.z) return {d.y - d.z, -d.x, d.x};
        return {-d.z, d.z, d.x - d.y};
    }
    if (d.y > d.z) return {d.y, d.z - d.x, -d.y};
    return {-d.z, d.z, d.x - d.y};
}

void appendFaces(const Vec3 (&corners)[kBoxCorners], const float color[3], std::vector<DebugQuad>* out) {
    for (const auto& face : kBoxFaceCorners) {
        DebugQuad quad;
        for (int i = 0; i < 4; ++i) quad.corners[i] = corners[face[i]];
        for (int i = 0; i < 3; ++i) quad.color[i] = color[i];
        out->push_back(quad);
    }
}

}   // namespace

void buildBoneQuads(const MdlView& mdl, const BoneMatrix* bones, int numBones, std::vector<DebugQuad>* out) {
    const MdlHeader& header = mdl.header();
    const int count = numBones < header.numBones ? numBones : header.numBones;
    for (int i = 0; i < count; ++i) {
        const int64_t record = int64_t{header.boneIndex} + int64_t{i} * kBoneStride;
        const int32_t* parent = mdl.bytes().array<int32_t>(record + kBoneParentOffset, 1);
        if (!parent || *parent < 0 || *parent >= count) continue;
        const Vec3 start = boneOrigin(bones[*parent]);
        const Vec3 direction = boneOrigin(bones[i]) - start;

        float first[3] = {};
        const Vec3 perpendicular = perpendicularOf(direction);
        first[0] = perpendicular.x;
        first[1] = perpendicular.y;
        first[2] = perpendicular.z;
        normalizeLikeStock(first);
        float second[3] = {first[2] * direction.y - first[1] * direction.z, first[0] * direction.z - first[2] * direction.x,
                           first[1] * direction.x - first[0] * direction.y};
        normalizeLikeStock(second);
        const Vec3 u = Vec3{first[0], first[1], first[2]} * kBonePrismHalfWidth;
        const Vec3 v = Vec3{second[0], second[1], second[2]} * kBonePrismHalfWidth;

        Vec3 corners[kBoxCorners];
        for (int c = 0; c < kBoxCorners; ++c) {
            Vec3 point = (c & 1) ? start - u : u + start;
            point = (c & 2) ? point - v : v + point;
            if (!(c & 4)) point = direction + point;
            corners[c] = point;
        }
        appendFaces(corners, kBoneColor, out);
    }
}

void buildHitboxQuads(const MdlView& mdl, int hitboxSet, const BoneMatrix* bones, int numBones, std::vector<DebugQuad>* out) {
    const MdlHeader& header = mdl.header();
    if (hitboxSet < 0 || hitboxSet >= header.numHitboxSets) return;
    const int64_t setOffset = int64_t{header.hitboxSetIndex} + int64_t{hitboxSet} * kHitboxSetStride;
    const HitboxSetRecord* set = mdl.bytes().one<HitboxSetRecord>(setOffset);
    if (!set) return;
    const HitboxRecord* boxes = mdl.bytes().array<HitboxRecord>(setOffset + set->hitboxIndex, set->numHitboxes);
    if (!boxes) return;
    for (int32_t i = 0; i < set->numHitboxes; ++i) {
        const HitboxRecord& box = boxes[i];
        if (box.bone < 0 || box.bone >= numBones) continue;
        Vec3 corners[kBoxCorners];
        for (int c = 0; c < kBoxCorners; ++c) {
            // A set bit takes the minimum: stock's x, y and z of corner 0 are all maxima.
            const Vec3 local = {(c & 1) ? box.min.x : box.max.x, (c & 2) ? box.min.y : box.max.y, (c & 4) ? box.min.z : box.max.z};
            corners[c] = transformLikeStock(bones[box.bone], local);
        }
        appendFaces(corners, kHitboxGroupColors[static_cast<uint32_t>(box.group) % kHitboxColorGroups], out);
    }
}

}   // namespace sr
