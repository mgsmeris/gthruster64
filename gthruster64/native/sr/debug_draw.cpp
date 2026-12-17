#include "debug_draw.h"

#include "vec_math.h"

namespace sr {

namespace {

// The part of mstudiobone_t the debug draw reads (216 bytes on disk).
constexpr int64_t kBoneStride = 216;
constexpr int64_t kBoneParentOffset = 4;
constexpr int64_t kBonePositionOffset = 32;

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

constexpr uint32_t kBoneLineColor = 0xFFFF00FF;
constexpr uint32_t kAxisColors[3] = {0xFF0000FF, 0x00FF00FF, 0x0000FFFF};
constexpr uint32_t kWireframeColor = 0xFFFFFFFF;
constexpr float kAxisLength = 2.0f;
constexpr uint32_t kHitboxGroupColors[4] = {0xFF8000FF, 0x00C0FFFF, 0xC000FFFF, 0x80FF00FF};

Vec3 boneOrigin(const BoneMatrix& bone) { return {bone.m[0][3], bone.m[1][3], bone.m[2][3]}; }

}   // namespace

void buildBoneLines(const MdlView& mdl, const BoneMatrix* bones, int numBones, std::vector<DebugLine>* out) {
    const MdlHeader& header = mdl.header();
    const int count = numBones < header.numBones ? numBones : header.numBones;
    for (int i = 0; i < count; ++i) {
        const int64_t record = int64_t{header.boneIndex} + int64_t{i} * kBoneStride;
        const int32_t* parent = mdl.bytes().array<int32_t>(record + kBoneParentOffset, 1);
        const Vec3 origin = boneOrigin(bones[i]);
        if (parent && *parent >= 0 && *parent < count) out->push_back({boneOrigin(bones[*parent]), origin, kBoneLineColor});
        const Vec3 axes[3] = {{bones[i].m[0][0], bones[i].m[1][0], bones[i].m[2][0]},
                              {bones[i].m[0][1], bones[i].m[1][1], bones[i].m[2][1]},
                              {bones[i].m[0][2], bones[i].m[1][2], bones[i].m[2][2]}};
        for (int axis = 0; axis < 3; ++axis) out->push_back({origin, origin + axes[axis] * kAxisLength, kAxisColors[axis]});
    }
}

void buildHitboxLines(const MdlView& mdl, int hitboxSet, const BoneMatrix* bones, int numBones, std::vector<DebugLine>* out) {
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
        Vec3 corners[8];
        for (int c = 0; c < 8; ++c) {
            const Vec3 local = {(c & 1) ? box.max.x : box.min.x, (c & 2) ? box.max.y : box.min.y, (c & 4) ? box.max.z : box.min.z};
            corners[c] = transformPoint(bones[box.bone], local);
        }
        const uint32_t color = kHitboxGroupColors[static_cast<uint32_t>(box.group) & 3];
        for (int c = 0; c < 8; ++c)
            for (int bit = 1; bit <= 4; bit <<= 1)
                if (!(c & bit)) out->push_back({corners[c], corners[c | bit], color});
    }
}

void buildWireframeLines(const DecalGeometry& geometry, const BodyTable& body, int bodyValue, const BoneMatrix* bones, int numBones, std::vector<DebugLine>* out) {
    std::vector<Vec3> skinned;
    if (geometry.rootLod >= static_cast<int>(geometry.lods.size())) return;
    for (const DecalGroup& group : geometry.lods[static_cast<size_t>(geometry.rootLod)].groups) {
        bool shown = false;
        for (size_t part = 0; part < body.bodyParts.size() && !shown; ++part) {
            const ModelSpan* span = body.selectModel(part, bodyValue);
            shown = span && group.meshId >= static_cast<int32_t>(span->firstMesh) && group.meshId < static_cast<int32_t>(span->firstMesh + span->numMeshes);
        }
        if (!shown) continue;
        skinned.clear();
        for (const DecalVertex& vertex : group.vertices) {
            Vec3 position = {};
            for (int k = 0; k < vertex.numBones; ++k)
                if (vertex.bone[k] < numBones) position = position + transformPoint(bones[vertex.bone[k]], vertex.position) * vertex.weight[k];
            skinned.push_back(position);
        }
        for (size_t i = 0; i + 2 < group.indices.size(); i += 3) {
            const Vec3& a = skinned[group.indices[i]];
            const Vec3& b = skinned[group.indices[i + 1]];
            const Vec3& c = skinned[group.indices[i + 2]];
            out->push_back({a, b, kWireframeColor});
            out->push_back({b, c, kWireframeColor});
            out->push_back({c, a, kWireframeColor});
        }
    }
}

}   // namespace sr
