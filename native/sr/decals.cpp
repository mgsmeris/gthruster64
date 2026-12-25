#include "decals.h"

#include "vec_math.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace sr {

namespace {

constexpr float kMinimumAxisLength = 0.001f;
constexpr float kFacingThreshold = 0.1f;                // a vertex faces the decal when its weighted normal dot the decal normal reaches this
constexpr size_t kMaxDecalVertices = 0x7FFF;            // stock draws no decal mesh with more indices than this
constexpr uint32_t kHeaderTranslucentTwoPass = 0x8;     // STUDIOHDR_FLAGS_TRANSLUCENT_TWOPASS
constexpr double kGlobalLimitFactor = 1.5;               // decals of all models together are limited to this times the per model limit

// Clip codes of a point in the decal's unit square (0x180005D80).
constexpr uint32_t kOutsideLeft = 1, kOutsideBottom = 2, kOutsideRight = 4, kOutsideTop = 8;

// Vertex flags (the byte at +0xB of stock's 12 byte vertex record).
constexpr uint8_t kFacesDecal = 1;
constexpr uint8_t kInRange = 2;

struct VertexProjection {
    float u = 0, v = 0;
    uint8_t flags = 0;
};

// One of the three rows of a decal-to-bone matrix dotted with a point (the first three columns, and the fourth when `translated`).
float rowDot(const BoneMatrix& matrix, int row, const Vec3& point) {
    return (point.y * matrix.m[row][1] + point.x * matrix.m[row][0]) + point.z * matrix.m[row][2];
}

uint32_t clipCodeOf(float u, float v) {
    uint32_t code = 0;
    if (!(0.0f <= u)) code = kOutsideLeft;
    else if (1.0f < u) code = kOutsideRight;
    if (!(0.0f <= v)) code |= kOutsideBottom;
    else if (1.0f < v) code |= kOutsideTop;
    return code;
}

// 0x18000A9B0: the point of the edge from `from` to `to` where texture coordinate `axis` equals `value`.
DecalClipVertex intersect(const DecalClipVertex& from, const DecalClipVertex& to, int axis, float value) {
    const float fromAxis = axis == 0 ? from.u : from.v;
    const float deltaAxis = axis == 0 ? to.u - from.u : to.v - from.v;
    const float t = (value - fromAxis) / deltaAxis;
    const float s = 1.0f - t;
    DecalClipVertex out;
    out.position = {t * to.position.x + s * from.position.x, s * from.position.y + t * to.position.y, s * from.position.z + t * to.position.z};
    // Stock normalises the interpolated position into the normal's slot (not the interpolated normal); kept as it is.
    float normal[3] = {t * to.position.x + s * from.position.x, s * from.position.y + t * to.position.y, s * from.position.z + t * to.position.z};
    normalizeLikeStock(normal);
    out.normal = {normal[0], normal[1], normal[2]};
    out.u = (to.u - from.u) * t + from.u;
    out.v = (to.v - from.v) * t + from.v;
    out.code = clipCodeOf(out.u, out.v);
    return out;
}

// 0x1800074E0: clips the polygon against one side of the square; `outsideBit` is the code of the side, `axis` the coordinate it is on.
void clipAgainstSide(std::vector<DecalClipVertex>* polygon, uint32_t outsideBit, int axis, float value) {
    std::vector<DecalClipVertex> result;
    result.reserve(polygon->size() + 1);
    DecalClipVertex last = polygon->back();
    for (const DecalClipVertex& current : *polygon) {
        const bool lastOutside = (last.code & outsideBit) != 0;
        const bool currentOutside = (current.code & outsideBit) != 0;
        if (!currentOutside) {
            if (lastOutside) result.push_back(intersect(last, current, axis, value));
            result.push_back(current);
        } else if (!lastOutside) {
            result.push_back(intersect(last, current, axis, value));
        }
        last = current;
    }
    *polygon = std::move(result);
}

bool groupIsShown(const DecalGroup& group, const BodyTable& body, int bodyValue) {
    for (size_t part = 0; part < body.bodyParts.size(); ++part) {
        const ModelSpan* span = body.selectModel(part, bodyValue);
        if (span && group.meshId >= static_cast<int32_t>(span->firstMesh) && group.meshId < static_cast<int32_t>(span->firstMesh + span->numMeshes)) return true;
    }
    return false;
}

// The mesh being built: vertices of the model are added once per group, in the order triangles first use them.
class DecalMeshBuilder {
public:
    explicit DecalMeshBuilder(AppliedDecal* result) : result_(result) {}

    bool full() const { return result_->vertices.size() + kMaxPolygonVertices > kMaxDecalVertices; }

    void beginGroup(const DecalGroup& group) {
        group_ = &group;
        firstUse_.assign(group.vertices.size(), -1);
    }

    // The index of a model vertex in the mesh, adding it with the texture coordinates `projection` gives it on first use.
    uint16_t modelVertex(uint16_t vertex, const VertexProjection& projection) {
        int32_t& slot = firstUse_[vertex];
        if (slot < 0) {
            const DecalVertex& source = group_->vertices[vertex];
            DynamicVertex out{};
            out.position[0] = source.position.x; out.position[1] = source.position.y; out.position[2] = source.position.z;
            out.normal[0] = source.normal.x; out.normal[1] = source.normal.y; out.normal[2] = source.normal.z;
            out.texCoord[0] = projection.u; out.texCoord[1] = projection.v;
            for (int k = 0; k < 3; ++k) {
                out.bone[k] = source.bone[k];
                out.weight[k] = source.weight[k];
            }
            out.numBones = source.numBones;
            slot = static_cast<int32_t>(result_->vertices.size());
            result_->vertices.push_back(out);
        }
        return static_cast<uint16_t>(slot);
    }

    // A vertex the clipping made; models that clip have one bone, which every vertex of them uses.
    uint16_t clippedVertex(const DecalClipVertex& vertex) {
        DynamicVertex out{};
        out.position[0] = vertex.position.x; out.position[1] = vertex.position.y; out.position[2] = vertex.position.z;
        out.normal[0] = vertex.normal.x; out.normal[1] = vertex.normal.y; out.normal[2] = vertex.normal.z;
        out.texCoord[0] = vertex.u; out.texCoord[1] = vertex.v;
        out.numBones = 1;
        out.weight[0] = 1.0f;
        result_->vertices.push_back(out);
        return static_cast<uint16_t>(result_->vertices.size() - 1);
    }

    // After a group's triangles: the flexes of the vertices they use.
    void endGroup() {
        for (FlexDelta delta : group_->flexDeltas) {
            const int32_t vertex = firstUse_[delta.vertex];
            if (vertex < 0) continue;
            delta.vertex = static_cast<uint32_t>(vertex);
            result_->flexDeltas.push_back(delta);
        }
    }

    void index(uint16_t value) { result_->indices.push_back(value); }

private:
    static constexpr size_t kMaxPolygonVertices = 7;
    AppliedDecal* result_;
    const DecalGroup* group_ = nullptr;
    std::vector<int32_t> firstUse_;
};

// 0x180005D80 for one triangle of `group`.
void addTriangle(const DecalGroup& group, const uint16_t corner[3], const std::vector<VertexProjection>& projections, bool clips, DecalMeshBuilder* mesh) {
    const VertexProjection* p[3] = {&projections[corner[0]], &projections[corner[1]], &projections[corner[2]]};
    if (!(p[0]->flags & p[1]->flags & p[2]->flags & kFacesDecal)) return;
    if (!((p[0]->flags | p[1]->flags | p[2]->flags) & kInRange)) return;

    const uint32_t code[3] = {clipCodeOf(p[0]->u, p[0]->v), clipCodeOf(p[1]->u, p[1]->v), clipCodeOf(p[2]->u, p[2]->v)};
    if (code[0] & code[1] & code[2]) return;

    const bool anyInside = code[0] == 0 || code[1] == 0 || code[2] == 0;
    const bool allInside = code[0] == 0 && code[1] == 0 && code[2] == 0;
    if (clips ? !allInside : !anyInside) {
        std::array<DecalClipVertex, 3> triangle;
        for (int k = 0; k < 3; ++k) {
            const DecalVertex& source = group.vertices[corner[k]];
            triangle[static_cast<size_t>(k)] = {source.position, source.normal, p[k]->u, p[k]->v, k, code[k]};
        }
        const std::vector<DecalClipVertex> polygon = clipDecalTriangle(triangle);
        if (polygon.empty()) return;
        if (clips) {
            // 0x180005020: the clipped polygon as a fan around its first vertex.
            std::vector<uint16_t> ids;
            for (const DecalClipVertex& vertex : polygon) ids.push_back(vertex.source >= 0 ? mesh->modelVertex(corner[vertex.source], *p[vertex.source]) : mesh->clippedVertex(vertex));
            for (size_t i = 1; i + 1 < ids.size(); ++i) {
                mesh->index(ids[0]);
                mesh->index(ids[i]);
                mesh->index(ids[i + 1]);
            }
            return;
        }
    }
    for (int k = 0; k < 3; ++k) mesh->index(mesh->modelVertex(corner[k], *p[k]));
}

}   // namespace

std::vector<DecalClipVertex> clipDecalTriangle(const std::array<DecalClipVertex, 3>& triangle) {
    std::vector<DecalClipVertex> polygon(triangle.begin(), triangle.end());
    clipAgainstSide(&polygon, kOutsideLeft, 0, 0.0f);
    if (polygon.size() < 3) return {};
    clipAgainstSide(&polygon, kOutsideRight, 0, 1.0f);
    if (polygon.size() < 3) return {};
    clipAgainstSide(&polygon, kOutsideBottom, 1, 0.0f);
    if (polygon.size() < 3) return {};
    clipAgainstSide(&polygon, kOutsideTop, 1, 1.0f);
    if (polygon.size() < 3) return {};
    return polygon;
}

uint32_t decalClipCode(float u, float v) { return clipCodeOf(u, v); }

bool computeDecalBasis(const Vec3& start, const Vec3& delta, const Vec3& up, DecalBasis* basis) {
    float normal[3] = {-delta.x, -delta.y, -delta.z};
    if (normalizeLikeStock(normal) == 0.0f) return false;

    float right[3] = {up.y * normal[2] - up.z * normal[1], up.z * normal[0] - up.x * normal[2], up.x * normal[1] - up.y * normal[0]};
    if (normalizeLikeStock(right) < kMinimumAxisLength) {
        right[0] = up.z * normal[2] - up.x * normal[1];
        right[2] = up.y * normal[1] - up.z * normal[0];
        right[1] = up.x * normal[0] - up.y * normal[2];
        if (normalizeLikeStock(right) < kMinimumAxisLength) return false;
    }
    const float vAxis[3] = {normal[1] * right[2] - normal[2] * right[1], normal[2] * right[0] - normal[0] * right[2], normal[0] * right[1] - normal[1] * right[0]};

    float (&m)[3][4] = basis->planes.m;
    for (int c = 0; c < 3; ++c) {
        m[0][c] = right[c];
        m[1][c] = vAxis[c];
        m[2][c] = normal[c];
    }
    m[0][3] = -(start.x * right[0] + start.y * right[1] + start.z * right[2]);
    m[1][3] = -(start.y * vAxis[1] + start.x * vAxis[0] + start.z * vAxis[2]);
    m[2][3] = -(start.x * normal[0] + start.y * normal[1] + start.z * normal[2]);
    return true;
}

// 0x180065670: the SSE concatenation, each element summed as ((a2 b2 + a1 b1) + a0 b0) + translation.
BoneMatrix concatDecalToBone(const DecalBasis& basis, const BoneMatrix& boneToWorld) {
    BoneMatrix out;
    for (int r = 0; r < 3; ++r) {
        const float* a = basis.planes.m[r];
        for (int c = 0; c < 4; ++c) out.m[r][c] = ((a[2] * boneToWorld.m[2][c] + a[1] * boneToWorld.m[1][c]) + a[0] * boneToWorld.m[0][c]) + (c == 3 ? a[3] : 0.0f);
    }
    return out;
}

// 0x18000ABA0.
bool decalVertexFacesDecal(const DecalVertex& vertex, const BoneMatrix* decalToBone) {
    if (vertex.numBones == 1) return kFacingThreshold <= rowDot(decalToBone[vertex.bone[0]], 2, vertex.normal);
    float weighted = 0.0f;
    for (int k = 0; k < vertex.numBones; ++k) weighted = weighted + rowDot(decalToBone[vertex.bone[k]], 2, vertex.normal) * vertex.weight[k];
    return kFacingThreshold <= weighted;
}

// 0x18000BD70 and the scaling at the end of 0x18000AF40's loop: the raw planar coordinates, whether the vertex is within the
// decal's depth (when it is limited), and u and v.
bool decalVertexInRange(const DecalVertex& vertex, const BoneMatrix* decalToBone, bool noPokethru, float radius, float* u, float* v) {
    const Vec3& p = vertex.position;
    // The compiled order: the translation joins the z term before the sum with the x and y terms.
    const auto planeAt = [&](const BoneMatrix& m, int row) { return (p.y * m.m[row][1] + p.x * m.m[row][0]) + (p.z * m.m[row][2] + m.m[row][3]); };
    float x, y;
    if (vertex.numBones == 1) {
        const BoneMatrix& m = decalToBone[vertex.bone[0]];
        x = planeAt(m, 0);
        y = planeAt(m, 1);
    } else {
        x = 0.0f;
        y = 0.0f;
        for (int k = 0; k < vertex.numBones; ++k) {
            const BoneMatrix& m = decalToBone[vertex.bone[k]];
            x = planeAt(m, 0) * vertex.weight[k] + x;
            y = y + planeAt(m, 1) * vertex.weight[k];
        }
    }
    *u = x;
    *v = y;
    if (!noPokethru) return true;

    float depth;
    if (vertex.numBones == 1) {
        depth = planeAt(decalToBone[vertex.bone[0]], 2);
    } else {
        depth = 0.0f;
        for (int k = 0; k < vertex.numBones; ++k) depth = depth + planeAt(decalToBone[vertex.bone[k]], 2) * vertex.weight[k];
    }
    return std::abs(depth) < radius;
}

bool ProjectedDecal::coversAnything() const {
    for (const auto& mesh : meshes)
        if (mesh) return true;
    return false;
}

namespace {

// The meshes of the models `body` shows, counted the way stock's limit counts them (0x180004570 and mstudiomodel_t::nummeshes).
uint32_t meshesShownBy(const BodyTable& body, int bodyValue) {
    uint32_t count = 0;
    for (size_t part = 0; part < body.bodyParts.size(); ++part) {
        const ModelSpan* span = body.selectModel(part, bodyValue);
        if (span) count += span->numMeshes;
    }
    return count;
}

constexpr uint32_t kMaxUniqueDecalMeshes = 255;   // stock: "Unable to apply decals to model, it has more than 255 unique meshes!"

}   // namespace

AppliedDecal projectDecalOnLod(const DecalGeometry& geometry, const BodyTable& body, int lod, const DecalOp& op, const std::vector<BoneMatrix>& decalToBone) {
    AppliedDecal result;
    const float inverseRadius = op.radius == 0.0f ? 1.0f : 1.0f / op.radius;
    DecalMeshBuilder mesh(&result);
    std::vector<VertexProjection> projections;
    for (const DecalGroup& group : geometry.lods[static_cast<size_t>(lod)].groups) {
        if (!group.receivesDecals || !groupIsShown(group, body, op.body)) continue;
        projections.assign(group.vertices.size(), {});
        for (size_t i = 0; i < group.vertices.size(); ++i) {
            const DecalVertex& vertex = group.vertices[i];
            if (vertex.bone[0] >= decalToBone.size() || (vertex.numBones > 1 && vertex.bone[1] >= decalToBone.size()) || (vertex.numBones > 2 && vertex.bone[2] >= decalToBone.size())) continue;
            VertexProjection& projection = projections[i];
            if (!decalVertexFacesDecal(vertex, decalToBone.data())) continue;
            projection.flags = kFacesDecal;
            float x, y;
            if (decalVertexInRange(vertex, decalToBone.data(), op.noPokethru, op.radius, &x, &y)) projection.flags |= kInRange;
            float u = inverseRadius * 0.5f * x;
            float v = inverseRadius * 0.5f * y;
            if (0.0f < op.scaleX) u = u / op.scaleX;
            if (0.0f < op.scaleY) v = v / op.scaleY;
            projection.u = u + 0.5f;
            projection.v = v + 0.5f;
        }
        mesh.beginGroup(group);
        for (size_t i = 0; i + 2 < group.indices.size() && !mesh.full(); i += 3) {
            const uint16_t corner[3] = {group.indices[i], group.indices[i + 1], group.indices[i + 2]};
            addTriangle(group, corner, projections, geometry.clipsTriangles, &mesh);
        }
        mesh.endGroup();
    }
    return result;
}

bool projectDecal(const DecalGeometry& geometry, const BodyTable& body, const DecalOp& op, ProjectedDecal* out) {
    DecalBasis basis;
    if (!computeDecalBasis(op.rayStart, op.rayDelta, op.up, &basis)) return false;

    // The LODs from the root up to, not including, the one the caller limits the decal to.
    const int numLods = static_cast<int>(geometry.lods.size());
    const int endLod = op.maxLod == kAddDecalToAllLods ? numLods : std::min(numLods, op.maxLod);
    if (endLod > geometry.rootLod && static_cast<uint32_t>(endLod - geometry.rootLod) * meshesShownBy(body, op.body) >= kMaxUniqueDecalMeshes) return false;

    std::vector<BoneMatrix> decalToBone;
    decalToBone.reserve(static_cast<size_t>(op.numBones));
    for (int i = 0; i < op.numBones; ++i) decalToBone.push_back(concatDecalToBone(basis, op.bones[i]));

    out->material = op.material;
    out->firstLod = geometry.rootLod;
    out->meshes.clear();
    for (int lod = geometry.rootLod; lod < endLod; ++lod) {
        AppliedDecal applied = projectDecalOnLod(geometry, body, lod, op, decalToBone);
        out->meshes.push_back(applied.indices.empty() ? nullptr : std::make_shared<const AppliedDecal>(std::move(applied)));
    }
    return true;
}

std::shared_ptr<const DecalGeometry> buildDecalGeometry(const ModelData& data, const HardwareModel& model, const DecalModelTraits& traits) {
    auto geometry = std::make_shared<DecalGeometry>();
    geometry->clipsTriangles = model.numBones <= 1 && traits.numFlexDescs == 0;
    geometry->rootLod = std::max(data.rootLod, 0);
    geometry->lods.resize(static_cast<size_t>(data.numLods));
    for (int lodIndex = geometry->rootLod; lodIndex < data.numLods; ++lodIndex) {
        const LodData& lod = data.lods[static_cast<size_t>(lodIndex)];
        DecalLodGeometry& built = geometry->lods[static_cast<size_t>(lodIndex)];
        for (const GroupData& group : lod.groups) {
            DecalGroup decalGroup;
            decalGroup.meshId = group.meshId;
            const size_t texture = static_cast<size_t>(model.body.textureOf(0, group.textureSlot));
            const bool translucent = texture < model.materialTranslucent.size() && model.materialTranslucent[texture];
            const bool noDecal = texture < model.materialNoDecal.size() && model.materialNoDecal[texture];
            decalGroup.receivesDecals = group.sourceVertexCount != 0 && !noDecal && !((traits.headerFlags & kHeaderTranslucentTwoPass) && translucent);
            decalGroup.vertices.assign(lod.decalVertices.begin() + group.firstDecalVertex, lod.decalVertices.begin() + group.firstDecalVertex + group.sourceVertexCount);
            decalGroup.indices.assign(lod.decalIndices.begin() + group.firstDecalIndex, lod.decalIndices.begin() + group.firstDecalIndex + group.decalIndexCount);
            decalGroup.flexDeltas.assign(lod.decalFlexDeltas.begin() + group.firstDecalFlexDelta, lod.decalFlexDeltas.begin() + group.firstDecalFlexDelta + group.numDecalFlexDeltas);
            built.groups.push_back(std::move(decalGroup));
        }
    }
    return geometry;
}

std::shared_ptr<const DecalLodView> DecalList::view(int lod) {
    LodState& state = lods_[static_cast<size_t>(lod)];
    if (!state.cachedView) {
        auto built = std::make_shared<DecalLodView>();
        for (void* material : state.materials)
            for (const LodDecal& decal : state.decals) {
                if (decal.material != material) continue;
                built->shown.push_back({material, decal.mesh.get()});
                built->owners.push_back(decal.mesh);
            }
        state.cachedView = std::move(built);
    }
    return state.cachedView;
}

uint64_t DecalList::oldest(int lod) const {
    const LodState& state = lods_[static_cast<size_t>(lod)];
    return state.decals.empty() ? 0 : state.decals.front().serial;
}

uint32_t DecalList::indexCount(int lod, void* material) const {
    uint32_t total = 0;
    for (const LodDecal& decal : lods_[static_cast<size_t>(lod)].decals)
        if (decal.material == material) total += static_cast<uint32_t>(decal.mesh->indices.size());
    return total;
}

void DecalList::useMaterial(int lod, void* material) {
    std::vector<void*>& materials = lods_[static_cast<size_t>(lod)].materials;
    if (std::find(materials.begin(), materials.end(), material) == materials.end()) materials.insert(materials.begin(), material);
}

void DecalList::insert(int lod, uint64_t serial, void* material, std::shared_ptr<const AppliedDecal> mesh) {
    LodState& state = lods_[static_cast<size_t>(lod)];
    useMaterial(lod, material);
    state.decals.push_back({serial, material, std::move(mesh)});
    state.cachedView.reset();
}

void DecalList::remove(uint64_t serial) {
    for (LodState& state : lods_) {
        const auto found = std::find_if(state.decals.begin(), state.decals.end(), [serial](const LodDecal& decal) { return decal.serial == serial; });
        if (found == state.decals.end()) continue;
        state.decals.erase(found);
        state.cachedView.reset();
    }
}

void DecalRegistry::add(DecalList& list, const DecalOp& op, int maxDecalsPerModel) {
    const HardwareModel* model = list.model();
    ProjectedDecal projected;
    if (!model || !model->decals || !projectDecal(*model->decals, model->body, op, &projected)) return;
    const int rootLod = projected.firstLod;
    const int endLod = rootLod + static_cast<int>(projected.meshes.size());

    // The decals of all models together are limited to 1.5 times the per model limit; the oldest of all goes first.
    if (!order_.empty() && static_cast<double>(maxDecalsPerModel) * kGlobalLimitFactor <= static_cast<double>(order_.size())) removeDecal(order_.front().list, order_.front().serial);
    // The model's own limit counts the decals on its root LOD.
    if (list.count(rootLod) != 0 && list.count(rootLod) >= static_cast<size_t>(std::max(maxDecalsPerModel, 0))) removeDecal(&list, list.oldest(rootLod));
    // A decal mesh holds at most the index budget: the oldest decals of the LOD go while it is over, from the highest LOD down.
    for (int lod = endLod - 1; lod >= rootLod; --lod) {
        list.useMaterial(lod, op.material);
        while (list.indexCount(lod, op.material) > kDecalMeshIndexBudget) removeDecal(&list, list.oldest(lod));
    }

    if (!projected.coversAnything()) return;
    const uint64_t serial = nextSerial_++;
    for (int lod = endLod - 1; lod >= rootLod; --lod)
        if (projected.meshes[static_cast<size_t>(lod - rootLod)]) list.insert(lod, serial, op.material, projected.meshes[static_cast<size_t>(lod - rootLod)]);
    order_.push_back({&list, serial});
}

void DecalRegistry::forget(const DecalList& list) {
    std::erase_if(order_, [&list](const Entry& entry) { return entry.list == &list; });
}

void DecalRegistry::removeDecal(DecalList* list, uint64_t serial) {
    std::erase_if(order_, [serial](const Entry& entry) { return entry.serial == serial; });
    list->remove(serial);
}

}   // namespace sr
