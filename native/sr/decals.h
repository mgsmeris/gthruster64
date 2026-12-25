// Decals (docs/studiorender-rewrite.md 3.6): AddDecal projects a decal onto the model on the game thread, as stock does, and the
// meshes it makes live in the model's DecalList, one set per LOD. A draw takes the LOD's immutable view of the list at the time
// of the call, so the jobs that record draws later never see a decal added or removed after their draw.
//
// The projection is stock's, read from studiorender.dll:
//   0x180005260  CStudioRender::AddDecal's body: the decal basis, the vertex pass, the limits, then per LOD the triangle pass
//   0x180007650  the basis (decal normal, right and up axes) and its concatenation with every bone matrix
//   0x18000AF40  per vertex: facing test (0x18000ABA0), planar coordinates and depth test (0x18000BD70), scaling
//   0x180005A00  the triangles of a mesh's strips (decal_triangles.h), 0x180005D80 per triangle: clip codes, trivial reject,
//                clipping test, vertex emission
//   0x1800074E0 / 0x18000A9B0  Sutherland-Hodgman clip of the triangle against the unit square
//   0x180005020  the clipped polygon as a fan (models with one bone and no flexes only)
//   0x18000B780 / 0x18000A370  decal removal and the per LOD, per material mesh the index budget is counted on
// The ray is not traced: the decal is centred on the ray's start and projected along its delta.
#pragma once
#include "a2_api.h"
#include "gmod/istudiorender_gmod.h"
#include "model_finish.h"

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

namespace sr {

// One strip group of a LOD: its vertices and triangles in the .vtx's order.
struct DecalGroup {
    int32_t meshId = 0;
    bool receivesDecals = true;              // stock 079B0: no NO_DECAL material, not a translucent mesh of a two pass model, has vertices
    std::vector<DecalVertex> vertices;
    std::vector<uint16_t> indices;           // group-local triangle list, in the order stock reads the strips
    std::vector<FlexDelta> flexDeltas;       // of its vertices, by flex
};

struct DecalLodGeometry {
    std::vector<DecalGroup> groups;
};

// One model's decal-receiving geometry, per LOD.
struct DecalGeometry {
    bool clipsTriangles = false;             // one bone, no flexes: triangles that cross the decal's edge are clipped, not drawn whole (0x180005260)
    int rootLod = 0;
    std::vector<DecalLodGeometry> lods;      // one per LOD of the model; those below the root have no groups
};

// What the model header says that decals depend on.
struct DecalModelTraits {
    uint32_t headerFlags = 0;                // studiohdr_t::flags
    int numFlexDescs = 0;
};

// `data` must have been built with BuildOptions::keepDecalGeometry. Material properties come from `model` (filled when published).
std::shared_ptr<const DecalGeometry> buildDecalGeometry(const ModelData& data, const HardwareModel& model, const DecalModelTraits& traits);

// AddDecal's arguments (slot 36). `rayStart` is the decal's centre and `rayDelta` the direction it is projected along.
// `bones` is pose to world (bone_pose.h) and is read during the call only.
struct DecalOp {
    Vec3 rayStart = {}, rayDelta = {}, up = {};
    void* material = nullptr;
    float radius = 0;
    int body = 0;
    bool noPokethru = false;
    int maxLod = kAddDecalToAllLods;         // the decal goes on the LODs below this one
    float scaleX = 0, scaleY = 0;            // the texture coordinates are divided by these when above zero
    const BoneMatrix* bones = nullptr;
    int numBones = 0;
};

// The mesh one decal makes on one LOD: empty when nothing of the model faces it.
struct AppliedDecal {
    std::vector<DynamicVertex> vertices;
    std::vector<uint16_t> indices;
    std::vector<FlexDelta> flexDeltas;       // of its vertices: a decal follows the flexes of the model (stock 0x9E90, 0x91B0)
};

// Stock's per vertex tests, exposed for the tests that compare them with the stock functions.
struct DecalBasis {
    BoneMatrix planes;                       // rows: texture u axis, texture v axis, decal normal; the fourth column holds the offsets
};
bool computeDecalBasis(const Vec3& start, const Vec3& delta, const Vec3& up, DecalBasis* basis);
BoneMatrix concatDecalToBone(const DecalBasis& basis, const BoneMatrix& boneToWorld);
bool decalVertexFacesDecal(const DecalVertex& vertex, const BoneMatrix* decalToBone);
bool decalVertexInRange(const DecalVertex& vertex, const BoneMatrix* decalToBone, bool noPokethru, float radius, float* u, float* v);

// A vertex of the polygon the clipping works on (stock's 0x2C byte record without its bookkeeping): the model vertex's position and
// normal, its texture coordinates, the corner of the triangle it came from (-1 for a vertex the clipping made) and its clip code.
struct DecalClipVertex {
    Vec3 position, normal;
    float u = 0, v = 0;
    int source = -1;
    uint32_t code = 0;
};
// The polygon a triangle leaves inside the unit square of the texture coordinates (0x1800074E0 four times); empty when it is less than a triangle.
std::vector<DecalClipVertex> clipDecalTriangle(const std::array<DecalClipVertex, 3>& triangle);
uint32_t decalClipCode(float u, float v);

// A decal projected onto the LODs it applies to (stock 0x180005260 up to the limits): `meshes[i]` is LOD `firstLod + i`, null where
// the decal found no triangle of that LOD to cover.
struct ProjectedDecal {
    void* material = nullptr;
    int firstLod = 0;
    std::vector<std::shared_ptr<const AppliedDecal>> meshes;
    bool coversAnything() const;
};

// Stock refuses a decal whose LODs and meshes make 255 or more unique meshes; `projectDecal` returns false for that and for a
// ray without a usable direction. A decal whose LOD range is empty is accepted and covers nothing.
bool projectDecal(const DecalGeometry& geometry, const BodyTable& body, const DecalOp& op, ProjectedDecal* out);

// The mesh of one LOD, exposed for the tests.
AppliedDecal projectDecalOnLod(const DecalGeometry& geometry, const BodyTable& body, int lod, const DecalOp& op, const std::vector<BoneMatrix>& decalToBone);

// Stock's limit of indices the decals of one material on one LOD of one model hold before the oldest decals are removed.
constexpr uint32_t kDecalMeshIndexBudget = 0x800;

struct ShownDecal {
    void* material;
    const AppliedDecal* mesh;
};

// The decals a draw at one LOD shows, in stock's order: by material, the one first used last, and each material's oldest first. Immutable; `owners` keeps the meshes alive.
struct DecalLodView {
    std::vector<ShownDecal> shown;
    std::vector<std::shared_ptr<const AppliedDecal>> owners;
};

// The decals of one model. Game thread only; draws read the views.
class DecalList {
public:
    explicit DecalList(HardwareModel* model) : model_(model), loaded_(model->loaded) {}

    // The model the list belongs to; null once the model is unloaded, however long the engine keeps the list.
    HardwareModel* model() const { return loaded_.expired() ? nullptr : model_; }

    // The view a draw at `lod` takes; rebuilt only after the LOD's decals changed.
    std::shared_ptr<const DecalLodView> view(int lod);

    // Decals on `lod`, the oldest one's serial (0 when there is none), and the indices of the decals of `material` on that LOD.
    size_t count(int lod) const { return lods_[static_cast<size_t>(lod)].decals.size(); }
    uint64_t oldest(int lod) const;
    uint32_t indexCount(int lod, void* material) const;

    // Gives `material` its place among the LOD's, which it keeps for as long as the list lives (stock 0xA370).
    void useMaterial(int lod, void* material);
    void insert(int lod, uint64_t serial, void* material, std::shared_ptr<const AppliedDecal> mesh);
    // Removes the decal with `serial` from every LOD (stock 0x18000B780).
    void remove(uint64_t serial);

private:
    struct LodDecal {
        uint64_t serial;
        void* material;
        std::shared_ptr<const AppliedDecal> mesh;
    };
    struct LodState {
        std::deque<LodDecal> decals;         // oldest first
        std::vector<void*> materials;        // the one last added first
        std::shared_ptr<const DecalLodView> cachedView;
    };

    HardwareModel* model_;
    std::weak_ptr<const void> loaded_;
    std::array<LodState, kMaxLods> lods_;
};

// Every decal list of a front, and the order their decals were added in for the limit that spans models.
class DecalRegistry {
public:
    // Stock's AddDecal (0x180005260) for `list`: the projection, the global and per model limits (`maxDecalsPerModel` is the
    // config's), the per LOD index budget, then the decal's meshes on every LOD that has one. The material is `op.material`.
    void add(DecalList& list, const DecalOp& op, int maxDecalsPerModel);
    // The list is going away: its decals leave the global order.
    void forget(const DecalList& list);

private:
    struct Entry {
        DecalList* list;
        uint64_t serial;
    };
    void removeDecal(DecalList* list, uint64_t serial);

    std::deque<Entry> order_;                // oldest first
    uint64_t nextSerial_ = 1;
};

}   // namespace sr
