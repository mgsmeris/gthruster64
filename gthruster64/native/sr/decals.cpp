#include "decals.h"

#include "vec_math.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace sr {

namespace {

constexpr size_t kMaxDecalVertices = 0xFFF0;     // 16-bit indices
constexpr float kRayParallelEpsilon = 1e-8f;

struct SkinnedVertex {
    Vec3 position, normal;
};

SkinnedVertex skin(const DecalVertex& vertex, const std::vector<BoneMatrix>& bones) {
    SkinnedVertex out{};
    for (int k = 0; k < vertex.numBones; ++k) {
        if (vertex.bone[k] >= bones.size()) continue;
        const BoneMatrix& bone = bones[vertex.bone[k]];
        out.position = out.position + transformPoint(bone, vertex.position) * vertex.weight[k];
        out.normal = out.normal + rotateVector(bone, vertex.normal) * vertex.weight[k];
    }
    out.normal = normalized(out.normal);
    return out;
}

// Moeller-Trumbore against the front face only (the ray runs against the triangle's normal); returns the distance in units of `delta`, or -1.
float rayHitsFrontFace(const Vec3& start, const Vec3& delta, const Vec3& a, const Vec3& b, const Vec3& c) {
    const Vec3 edge1 = b - a, edge2 = c - a;
    const Vec3 p = cross(delta, edge2);
    const float determinant = dot(edge1, p);
    if (determinant > -kRayParallelEpsilon) return -1.0f;       // back face or parallel
    const float inverse = 1.0f / determinant;
    const Vec3 toStart = start - a;
    const float u = dot(toStart, p) * inverse;
    if (u < 0.0f || u > 1.0f) return -1.0f;
    const Vec3 q = cross(toStart, edge1);
    const float v = dot(delta, q) * inverse;
    if (v < 0.0f || u + v > 1.0f) return -1.0f;
    const float t = dot(edge2, q) * inverse;
    return t >= 0.0f && t <= 1.0f ? t : -1.0f;
}

bool groupIsShown(const DecalGroup& group, const BodyTable& body, int bodyValue) {
    for (size_t part = 0; part < body.bodyParts.size(); ++part) {
        const ModelSpan* span = body.selectModel(part, bodyValue);
        if (span && group.meshId >= static_cast<int32_t>(span->firstMesh) && group.meshId < static_cast<int32_t>(span->firstMesh + span->numMeshes)) return true;
    }
    return false;
}

struct ShownTriangle {
    const DecalGroup* group;
    uint32_t first;                  // index of the triangle's first index in the group
    SkinnedVertex v[3];
    Vec3 faceNormal;
};

}   // namespace

std::shared_ptr<const DecalGeometry> buildDecalGeometry(const ModelData& data) {
    auto geometry = std::make_shared<DecalGeometry>();
    if (data.rootLod < 0 || static_cast<size_t>(data.rootLod) >= data.lods.size()) return geometry;
    const LodData& lod = data.lods[static_cast<size_t>(data.rootLod)];
    for (const GroupData& group : lod.groups) {
        DecalGroup built;
        built.meshId = group.meshId;
        built.vertices.assign(lod.decalVertices.begin() + group.firstDecalVertex, lod.decalVertices.begin() + group.firstDecalVertex + group.sourceVertexCount);
        built.indices.assign(lod.decalIndices.begin() + group.firstDecalIndex, lod.decalIndices.begin() + group.firstDecalIndex + size_t{group.triangleCount} * 3);
        geometry->groups.push_back(std::move(built));
    }
    return geometry;
}

AppliedDecal projectDecal(const DecalGeometry& geometry, const BodyTable& body, const DecalOp& op) {
    AppliedDecal result;

    // Skin the triangles of the shown meshes once, and find the nearest front-facing hit.
    std::vector<std::vector<SkinnedVertex>> skinned(geometry.groups.size());
    std::vector<ShownTriangle> triangles;
    float nearest = std::numeric_limits<float>::max();
    const ShownTriangle* hit = nullptr;
    size_t hitIndex = 0;
    for (size_t g = 0; g < geometry.groups.size(); ++g) {
        const DecalGroup& group = geometry.groups[g];
        if (!groupIsShown(group, body, op.body)) continue;
        skinned[g].reserve(group.vertices.size());
        for (const DecalVertex& vertex : group.vertices) skinned[g].push_back(skin(vertex, op.bones));
        for (uint32_t i = 0; i + 2 < group.indices.size(); i += 3) {
            ShownTriangle triangle{&group, i, {skinned[g][group.indices[i]], skinned[g][group.indices[i + 1]], skinned[g][group.indices[i + 2]]}, {}};
            triangle.faceNormal = normalized(cross(triangle.v[1].position - triangle.v[0].position, triangle.v[2].position - triangle.v[0].position));
            const float t = rayHitsFrontFace(op.rayStart, op.rayDelta, triangle.v[0].position, triangle.v[1].position, triangle.v[2].position);
            if (t >= 0.0f && t < nearest) {
                nearest = t;
                hitIndex = triangles.size();
            }
            triangles.push_back(triangle);
        }
    }
    if (nearest == std::numeric_limits<float>::max()) return result;
    hit = &triangles[hitIndex];

    const Vec3 center = op.rayStart + op.rayDelta * nearest;
    const Vec3 facing = hit->faceNormal;
    Vec3 axisU = cross(op.up, facing);
    if (length(axisU) < 1e-6f) axisU = cross(Vec3{0, 0, 1}, facing);
    if (length(axisU) < 1e-6f) axisU = cross(Vec3{0, 1, 0}, facing);
    axisU = normalized(axisU);
    const Vec3 axisV = cross(facing, axisU);
    const float scale = op.radius > 0 ? 0.5f / op.radius : 0.0f;

    for (const ShownTriangle& triangle : triangles) {
        if (op.noPokethru && dot(triangle.faceNormal, facing) <= 0.0f) continue;
        if (dot(triangle.faceNormal, normalized(op.rayDelta)) >= 0.0f) continue;
        float u[3], v[3];
        bool anyInside = false;
        float minU = 2, maxU = -1, minV = 2, maxV = -1;
        for (int k = 0; k < 3; ++k) {
            const Vec3 offset = triangle.v[k].position - center;
            if (std::abs(dot(offset, facing)) > op.radius) { anyInside = false; minU = 2; maxU = -1; break; }
            u[k] = dot(offset, axisU) * scale + 0.5f;
            v[k] = dot(offset, axisV) * scale + 0.5f;
            minU = std::min(minU, u[k]); maxU = std::max(maxU, u[k]);
            minV = std::min(minV, v[k]); maxV = std::max(maxV, v[k]);
            anyInside = true;
        }
        if (!anyInside || maxU < 0.0f || minU > 1.0f || maxV < 0.0f || minV > 1.0f) continue;
        if (result.vertices.size() + 3 > kMaxDecalVertices) break;

        const DecalGroup& group = *triangle.group;
        for (int k = 0; k < 3; ++k) {
            const DecalVertex& source = group.vertices[group.indices[triangle.first + static_cast<uint32_t>(k)]];
            DynamicVertex vertex{};
            vertex.position[0] = source.position.x; vertex.position[1] = source.position.y; vertex.position[2] = source.position.z;
            vertex.normal[0] = source.normal.x; vertex.normal[1] = source.normal.y; vertex.normal[2] = source.normal.z;
            vertex.texCoord[0] = u[k]; vertex.texCoord[1] = v[k];
            for (int b = 0; b < 3; ++b) { vertex.bone[b] = source.bone[b]; vertex.weight[b] = source.weight[b]; }
            vertex.numBones = source.numBones;
            result.indices.push_back(static_cast<uint16_t>(result.vertices.size()));
            result.vertices.push_back(vertex);
        }
    }
    return result;
}

uint32_t DecalList::add(DecalOp&& op) {
    std::lock_guard<std::mutex> lock(mutex_);
    ops_.push_back(std::move(op));
    return static_cast<uint32_t>(ops_.size());
}

uint32_t DecalList::ticket() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<uint32_t>(ops_.size());
}

const DecalOp& DecalList::op(uint32_t index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ops_[index];
}

const AppliedDecal& DecalList::applied(uint32_t index) {
    std::lock_guard<std::mutex> lock(mutex_);
    while (results_.size() <= index) {
        const DecalOp& op = ops_[results_.size()];
        results_.push_back(std::make_unique<AppliedDecal>(model_->decals ? projectDecal(*model_->decals, model_->body, op) : AppliedDecal{}));
    }
    return *results_[index];
}

}   // namespace sr
