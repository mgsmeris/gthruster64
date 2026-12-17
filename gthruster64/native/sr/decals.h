// Decals (docs/studiorender-rewrite.md 3.6): AddDecal appends an operation to its list on the game thread; the draw that
// follows carries the list's length at that moment (its ticket), and the job that records the draw builds the decal meshes
// of the first `ticket` operations and draws them after the model. An operation's mesh depends only on that operation and the
// model, so draws of one list at different tickets can run on different workers and still see what a sequential queue shows.
//
// Not stock code: stock builds decals in CStudioRender 0x1800082E0 / 0x180005260 / 0x18005E500, which have not been read.
// The projection here is the plain one (nearest front-facing hit of the ray, every front-facing triangle within the radius of
// the hit, planar coordinates from `up`); the ordering, limits and ownership are the design's, the geometry is functional.
#pragma once
#include "a2_api.h"
#include "gmod/istudiorender_gmod.h"
#include "model_finish.h"

#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace sr {

// One model's decal-receiving geometry: the root LOD's vertices and triangles in the .vtx's order, per strip group.
struct DecalGroup {
    int32_t meshId = 0;
    std::vector<DecalVertex> vertices;
    std::vector<uint16_t> indices;           // group-local triangle list
};

struct DecalGeometry {
    std::vector<DecalGroup> groups;
};

// `data` must have been built with BuildOptions::keepDecalGeometry.
std::shared_ptr<const DecalGeometry> buildDecalGeometry(const ModelData& data);

// AddDecal's arguments (slot 36), copied. The ray is stock's three vectors (start, delta, and the decal's up vector).
struct DecalOp {
    Vec3 rayStart = {}, rayDelta = {}, up = {};
    void* material = nullptr;
    float radius = 0;
    int body = 0;
    bool noPokethru = false;
    int maxLod = kAddDecalToAllLods;
    std::vector<BoneMatrix> bones;           // bone to world at the time of the call
};

// The mesh one operation made: empty when the ray missed.
struct AppliedDecal {
    std::vector<DynamicVertex> vertices;
    std::vector<uint16_t> indices;
};

class DecalList {
public:
    DecalList(HardwareModel* model, int maxDecals) : model_(model), maxDecals_(maxDecals) {}

    // Game thread. Returns the ticket a draw issued now carries.
    uint32_t add(DecalOp&& op);
    uint32_t ticket() const;
    int maxDecals() const { return maxDecals_; }
    HardwareModel* model() const { return model_; }

    // The operations a draw at `ticket` shows: the newest `maxDecals` of the first `ticket`.
    uint32_t firstVisible(uint32_t ticket) const { return ticket > static_cast<uint32_t>(maxDecals_) ? ticket - static_cast<uint32_t>(maxDecals_) : 0; }

    // Any thread. Builds the mesh of operation `index` (once; later calls return it).
    const AppliedDecal& applied(uint32_t index);
    const DecalOp& op(uint32_t index) const;

private:
    HardwareModel* model_;
    const int maxDecals_;
    mutable std::mutex mutex_;
    std::deque<DecalOp> ops_;                // elements keep their address while more are appended
    std::deque<std::unique_ptr<AppliedDecal>> results_;
};

// The projection, exposed for the tests: the mesh `op` makes on `geometry`.
AppliedDecal projectDecal(const DecalGeometry& geometry, const BodyTable& body, const DecalOp& op);

}   // namespace sr
