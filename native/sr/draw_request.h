// The front half and the job half of a model draw (docs/studiorender-rewrite.md 2.4, 3.4).
//
// StudioDrawer::drawModel() runs on the game thread: it picks the LOD, selects the models of the body and the material
// of every mesh, runs the bind preparation (proxies), copies what the draw reads into the frame arena, reserves the
// draw's slot and queues the request into a batch. A batch job (or, in inline mode, the same call) makes the matrices and
// the eyelids of the draw and records it into its sub-stream with recordDraw(), which reads only the request: no argument
// of the caller but blocks lent to the draw (DrawArgs::bonesLentAt), no front object.
#pragma once
#include "context_block.h"
#include "decals.h"
#include "draw_recorder.h"
#include "eye_glint.h"
#include "flex.h"
#include "lod.h"
#include "model_build.h"

#include <atomic>
#include <memory>
#include <optional>
#include <vector>

namespace sr {

// The parts of a draw, in their order: the model, the decals of its list, the model under each flashlight and the decals under each.
enum DrawPass : uint32_t { kPassModel = 1, kPassDecals = 2, kPassShadows = 4, kPassLitDecals = 8, kPassAll = 15 };

// One AddShadow of the frame: the material that draws the projection and the state it needs. Without a material the entry is
// a flashlight (stock 0x18000DA50): the model's own materials are drawn again with the flashlight state set.
struct ShadowCaster {
    void* material = nullptr;
    void* proxyData = nullptr;
    ShadowState state;
};

// What the caller passes (the parts of DrawModelInfo_t and the DrawModel arguments a draw uses).
struct DrawArgs {
    StudioHardwareData* hardware = nullptr;
    int lod = kLodComputed;
    int body = 0, skin = 0;
    float origin[3] = {};
    const BoneMatrix* bones = nullptr;
    int numBones = 0;
    const float* flexWeights = nullptr;
    const float* flexDelayedWeights = nullptr;
    int numFlexWeights = 0;
    // For a block of frame data nobody writes after the call: RenderFront::frameDataSerial() when it was allocated. While that is still
    // the number, the recording reads the block itself. 0: the block is the caller's, and is copied.
    uint64_t bonesLentAt = 0, flexesLentAt = 0;
    void* proxyData = nullptr;        // the client entity; only the game thread uses it
    int flags = 0;                    // DrawFlag bits: the opaque-only and translucent-only filters
    uint32_t passes = kPassModel;
    bool groupable = false;                            // a static prop: its model pass may be drawn grouped with other props' (setGroupable)
    bool runsProxies = true;                           // false for the later instances of an array: stock goes through the meshes once for all
    bool modulates = true;                             // false for a debug material that stands in for the model's: stock leaves its colour alone
    bool leavesBound = true;                           // its last material is the bound one afterwards; false for a prop passed by after the props it stands between
    bool rigid = false;                                // a static prop: every bone is where the model is, without its pose (stock 0x5C8C0)
    std::optional<LightingState> decalLighting;        // DrawModelInfo's own cube and lights (bStaticLighting): stock lights the decals with them
    std::shared_ptr<DecalList> decals;                 // drawn by kPassDecals and kPassLitDecals
    const ShadowCaster* shadows = nullptr;             // for kPassShadows and kPassLitDecals
    int numShadows = 0;
    const ColorMeshInfo* colorMeshes = nullptr;        // the model's baked light per vertex, one entry per group of every LOD
    EyeGlint* eyeGlint = nullptr;                      // makes the $glint of the eyes the draw shows; without it they are drawn without one
    const LightingState* lighting = nullptr;           // what the glint shows; required with `eyeGlint`
    GlintOptions glintOptions;
};

struct DrawResults {
    int lodUsed = 0;
    float lodMetric = 0;
};

struct DrawRequest {
    HardwareModel* model = nullptr;
    const ContextBlock* context = nullptr;
    OrderedSlot slot = 0;
    int lod = 0, body = 0;
    int numBones = 0, numBinds = 0, numFlexWeights = 0;
    const BoneMatrix* bones = nullptr;          // bone to world, in the frame arena
    BoneMatrix* poseRoom = nullptr;             // for `poseToWorld`; null when the bones themselves move the vertices, as a static prop's
    const BoneMatrix* poseToWorld = nullptr;    // what moves the vertices (bone_pose.h): made by recordDraw
    const float* flexWeights = nullptr;         // in the frame arena; from recordDraw on with the eyelids, which it puts into eyelidRoom
    float* eyelidRoom = nullptr;                // as many weights as there are; null when no eye drawn sets any
    const float* flexDelayedWeights = nullptr;  // null when the caller has no delayed ones: `flexWeights` stand for them, as in stock
    uint32_t floatState = 0;                    // the game thread's MXCSR, for what recordDraw makes in its stead
    BindToken* binds = nullptr;                 // of the model's own pass, one per mesh drawn, in draw order: the opaque ones first
    uint32_t* meshIds = nullptr;                // the mesh each bind belongs to
    uint32_t passes = kPassModel;
    bool groupable = false;
    const LightingState* decalLighting = nullptr;  // set before the decals; null leaves the light of the model
    const DecalLodView* decals = nullptr;       // the decals of the drawn LOD at the time of the call; pinned by the drawer until the frame has been executed
    const BindToken* decalBinds = nullptr;      // one per shown decal
    DynamicVertex* placedDecals = nullptr;      // of a model with bones or a draw whose flexes move a decal: room for the vertices of all shown decals,
                                                // which recordDraw fills (frame arena: the stream may read them when the frame is executed)
    const ShadowState* flashlights = nullptr;   // the model is drawn once more under each (frame arena)
    int numFlashlights = 0;
    const ColorStream* colorStreams = nullptr;  // one per group of the LOD (copies in the frame arena); null when the draw has none
    const EyeGlintDraw* eyeGlints = nullptr;    // one per eyeball of the model, made on the game thread (frame arena); null when no eye drawn takes one
    DrawRequest* next = nullptr;                // of the batch
    DrawBatch batch;                            // used in the first draw of one
};

// Finishes `request` (matrices, eyelids) and records the draw. Reads only `request`; safe on any thread.
void recordDraw(DrawRequest& request, SubStream& stream);

// Brings what a draw of the model reads first near.
inline void expectDraw(const HardwareModel* model) { _mm_prefetch(reinterpret_cast<const char*>(&model->numBones), _MM_HINT_T0); }

// Models that were unloaded while frames that draw them may still be recording or executing.
class RetireList {
public:
    void retire(std::unique_ptr<HardwareModel> model, uint64_t lastUseFrame);
    // Frees what no frame in flight uses; `completedFrame` is the render thread's last finished frame.
    size_t collect(uint64_t completedFrame);
    size_t pending() const { return retired_.size(); }

private:
    struct Entry {
        std::unique_ptr<HardwareModel> model;
        uint64_t lastUseFrame;
    };
    std::vector<Entry> retired_;
};

class StudioDrawer {
public:
    enum class Mode { Inline, Parallel };

    StudioDrawer(RenderFront& front, JobSystem& jobs, Mode mode, size_t batchSize = 16);

    // Game thread. A draw of an empty or unbuilt model returns false and records nothing.
    bool drawModel(StudioContext& context, const DrawArgs& args, DrawResults* results);
    // Game thread, for a model that is not drawn because it cannot be seen: its materials get the modulation a draw would leave in them,
    // and their proxies the calls. `results`, when given, takes the LOD the draw would have used.
    void passUndrawn(const ContextBlock& block, const DrawArgs& args, DrawResults* results);
    // One of the client's meshes (slot 51), whose material counts as the model's first: the same, up to the bind, which is the caller's.
    // Null when nothing is bound for it.
    void* enterRenderMesh(const ContextBlock& block, const OverrideState& overrides, const DrawArgs& args, void* material);
    // Game thread, between frames: how the draws are recorded from now on (studio_queue_mode). Queues the open batch first.
    void setMode(Mode mode);
    // Queues the open batch. Call before the frame is handed to the render thread.
    void flush();
    // Game thread, once every draw is recorded: returns when no job of the drawer is left, so that the code they run may go.
    void awaitJobs() const { recorder_.awaitJobs(); }
    // Game thread, once per frame after the render thread reported `completedFrame()`: releases the decals of finished frames.
    void releaseFinishedFrames(RetireList* retired);

    // Takes the model out of use and gives its material references back: it is freed when no frame still drawing it is in flight.
    void unload(StudioHardwareData* hardware, RetireList* retired);

    size_t draws() const { return draws_; }

private:
    struct Entered;
    struct MeshPass;
    struct Prepared;
    void enterEye(const ContextBlock& block, const HardwareModel& model, const DrawArgs& args, const MeshPass& pass, int eye, const Entered& entered);
    EyeGlintDraw glintOf(const ContextBlock& block, const HardwareModel& model, const DrawArgs& args, const MeshPass& pass, int eye, const EyeFrame& frame);
    Entered enterMesh(const ContextBlock& block, const DrawArgs& args, const MeshPass& pass, int texture, void* own);
    Entered readyMaterial(const ContextBlock& block, const DrawArgs& args, const MeshPass& pass, const OverrideState::Choice& choice, int texture, void* own);
    bool walkMeshes(const ContextBlock& block, const HardwareModel& model, const DrawArgs& args, const MeshPass& pass);
    void runDecalProxies(const DecalLodView& decals);
    // Returns the material stock leaves bound after it, null when it binds none.
    void* prepare(const ContextBlock& block, HardwareModel& model, int lod, const DrawArgs& args, const LightingState* lighting, Prepared* out);
    void makeRoomForPlacedDecals(DrawRequest* request);

    RenderFront& front_;
    DrawRecorder recorder_;
    Mode mode_;
    const size_t batchSize_;
    DrawRequest *openFirst_ = nullptr, *openLast_ = nullptr;   // the batch being filled, a list through DrawRequest::next
    size_t openCount_ = 0;
    struct Pinned {
        std::shared_ptr<const DecalLodView> decals;   // kept alive until the frame that draws them is done
        uint64_t frame;
    };
    std::vector<Pinned> pins_;                  // game thread only
    size_t draws_ = 0;
};

}   // namespace sr
