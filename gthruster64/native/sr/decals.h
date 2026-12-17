// Decals (docs/studiorender-rewrite.md 3.6): AddDecal appends an operation to its list on the game thread; the draw that
// follows carries the list's length at that moment (its ticket), and the job that records the draw builds the decal meshes
// of the operations before it and draws those that are still shown. An operation's mesh depends only on that operation and
// the model, so the lists can be simulated lazily and in order on any worker and still show what a sequential queue shows.
//
// The projection is stock's, read from studiorender.dll:
//   0x180005260  CStudioRender::AddDecal's body: the decal basis, per mesh the vertex pass and the triangle pass
//   0x180007650  the basis (decal normal, right and up axes) and its concatenation with every bone matrix
//   0x18000AF40  per vertex: facing test (0x18000ABA0), planar coordinates and depth test (0x18000BD70), scaling
//   0x180005D80  per triangle: clip codes, trivial reject, clipping test, vertex emission
//   0x1800074E0 / 0x18000A9B0  Sutherland-Hodgman clip of the triangle against the unit square
//   0x180005020  the clipped polygon as a fan (models with one bone and no flexes only)
//   0x18000B780 / 0x18000A370  decal removal and the per material mesh the index budget is counted on
// The ray is not traced: the decal is centred on the ray's start and projected along its delta.
//
// Where this differs from stock (a decal is built per LOD there, here once on the root LOD's geometry; the per model
// count and the global 1.5 times count are applied to operations instead of to decals that found geometry) is listed in
// docs/studiorender-rewrite.md 11.6.
#pragma once
#include "a2_api.h"
#include "gmod/istudiorender_gmod.h"
#include "model_finish.h"

#include <array>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

namespace sr {

// One model's decal-receiving geometry: the root LOD's vertices and triangles in the .vtx's order, per strip group.
struct DecalGroup {
    int32_t meshId = 0;
    bool receivesDecals = true;              // stock 079B0: no NO_DECAL material, not a translucent mesh of a two pass model, has vertices
    std::vector<DecalVertex> vertices;
    std::vector<uint16_t> indices;           // group-local triangle list
};

struct DecalGeometry {
    bool clipsTriangles = false;             // one bone, no flexes: triangles that cross the decal's edge are clipped, not drawn whole (0x180005260)
    std::vector<DecalGroup> groups;
};

// What the model header says that decals depend on.
struct DecalModelTraits {
    uint32_t headerFlags = 0;                // studiohdr_t::flags
    int numFlexDescs = 0;
};

// `data` must have been built with BuildOptions::keepDecalGeometry. Material properties come from `model` (filled when published).
std::shared_ptr<const DecalGeometry> buildDecalGeometry(const ModelData& data, const HardwareModel& model, const DecalModelTraits& traits);

// AddDecal's arguments (slot 36), copied. `rayStart` is the decal's centre and `rayDelta` the direction it is projected along.
struct DecalOp {
    Vec3 rayStart = {}, rayDelta = {}, up = {};
    void* material = nullptr;
    float radius = 0;
    int body = 0;
    bool noPokethru = false;
    int maxLod = kAddDecalToAllLods;
    float scaleX = 0, scaleY = 0;            // the texture coordinates are divided by these when above zero
    std::vector<BoneMatrix> bones;           // bone to world at the time of the call
};

// The mesh one operation made: empty when nothing of the model faces it.
struct AppliedDecal {
    std::vector<DynamicVertex> vertices;
    std::vector<uint16_t> indices;
};

// The projection, exposed for the tests: the mesh `op` makes on `geometry`.
AppliedDecal projectDecal(const DecalGeometry& geometry, const BodyTable& body, const DecalOp& op);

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

// Stock's per vertex tests, exposed for the tests that compare them with the stock functions.
struct DecalBasis {
    BoneMatrix planes;                       // rows: texture u axis, texture v axis, decal normal; the fourth column holds the offsets
};
bool computeDecalBasis(const Vec3& start, const Vec3& delta, const Vec3& up, DecalBasis* basis);
BoneMatrix concatDecalToBone(const DecalBasis& basis, const BoneMatrix& boneToWorld);
bool decalVertexFacesDecal(const DecalVertex& vertex, const BoneMatrix* decalToBone);
bool decalVertexInRange(const DecalVertex& vertex, const BoneMatrix* decalToBone, bool noPokethru, float radius, float* u, float* v);

// Stock's limit of indices one decal mesh (the decals of one material on one LOD) holds before the oldest decals are removed.
constexpr uint32_t kDecalMeshIndexBudget = 0x800;

class DecalList {
public:
    DecalList(HardwareModel* model, int maxDecals) : model_(model), maxDecals_(maxDecals) {}

    // Game thread. Returns the ticket a draw issued now carries.
    uint32_t add(DecalOp&& op);
    uint32_t ticket() const;
    int maxDecals() const { return maxDecals_; }
    HardwareModel* model() const { return model_; }

    // The operations a draw at `ticket` can show: the newest `maxDecals` of the first `ticket`.
    uint32_t firstVisible(uint32_t ticket) const { return ticket > static_cast<uint32_t>(maxDecals_) ? ticket - static_cast<uint32_t>(maxDecals_) : 0; }

    // Game thread. A later draw no longer shows operation `index` (the global decal limit removed it).
    void removeFromNextDraws(uint32_t index);

    // Any thread. Builds the operations before `ticket` in order (once each) and applies the removals the index budget makes.
    void simulate(uint32_t ticket);
    // After simulate(ticket): whether a draw at `ticket` shows operation `index`, and its mesh.
    bool isShown(uint32_t index, uint32_t ticket) const;
    const AppliedDecal& applied(uint32_t index) const;
    const DecalOp& op(uint32_t index) const;

private:
    static constexpr uint32_t kNever = std::numeric_limits<uint32_t>::max();

    uint32_t& indicesOf(void* material);
    void makeRoomFor(uint32_t index);
    std::deque<uint32_t>::iterator takeOut(std::deque<uint32_t>::iterator it);

    HardwareModel* model_;
    const int maxDecals_;
    mutable std::mutex mutex_;               // the state below; held briefly, never while a decal is projected
    std::mutex simulationMutex_;             // one worker at a time simulates the list
    std::deque<DecalOp> ops_;                // elements keep their address while more are appended
    std::deque<AppliedDecal> results_;       // one per simulated operation
    std::deque<uint32_t> removedFrom_;       // per operation: the first ticket whose draws no longer show it
    std::deque<uint32_t> shownOps_;          // simulated operations that made geometry and are still shown, oldest first
    std::vector<std::pair<void*, uint32_t>> indicesPerMaterial_;   // indices of the shown operations, per decal material
};

}   // namespace sr
