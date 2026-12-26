// The interfaces between our own DLLs (docs/datacache-rewrite.md 4.3 to 4.5). Stock code never asks for these
// names, so a game with a stock studiorender or material system keeps the synchronous model path.
//
// The classes are compiled by us on both sides of each call (the datacache on one, studiorender or the material
// system on the other), so they are plain abstract classes; nothing here is a layout the engine reads.
#pragma once
#include "imdlcache_gmod.h"
#include "studio_gmod.h"
#include "../../core/g64core.h"

#include <cstddef>
#include <cstdint>

namespace g64dc::ext {

constexpr int kStatsTypeCount = kDataTypeCount;

constexpr const char* kStudioRenderName = "G64StudioRender001";
constexpr const char* kMaterialSystemName = "G64MaterialSystem001";
constexpr const char* kDataCacheName = "G64DataCache002";

// What a model build is made from. Every pointer stays valid until FinishModel or CancelModel returns the build.
struct PrepareDesc {
    const void* studioHdr;
    size_t studioHdrBytes;
    const void* vertexData;   // the flattened .vvd, read only
    size_t vertexBytes;
    const void* vtxData;      // the decompressed .dx90.vtx (or the version this DX level reads)
    size_t vtxBytes;
    int rootLod;
    const char* name;
};

struct ModelBuild;   // owned by the studio renderer

enum class FinishResult : int { Pending, Ready, Failed };

// A budget for FinishModel: no limit, and the loads of the materials are waited for. With any other one they are not, and a material that
// is still being loaded makes the answer Pending.
constexpr uint64_t kFinishAndWait = UINT64_MAX;

// G64StudioRender001: the split LoadModel. The stock entry is Prepare plus an inline Finish.
class IG64StudioRender {
public:
    // Game thread. Starts the worker jobs and counts them, and those FinishModel starts, into `done`; nullptr when the model cannot be
    // built this way (the renderer is not connected): the caller uses LoadModel then.
    virtual ModelBuild* PrepareModel(const PrepareDesc& desc, G64Counter* done) = 0;
    // Game thread. Resolves materials and creates geometry for as long as `budgetTicks` of the performance counter
    // allow; Pending means "call again next frame". On Ready `out` holds the studiohwdata_t the engine reads and
    // the build is consumed; on Failed it is consumed too. Either comes only once no job of the build counts in `done` any more, so the
    // caller may free the counter and the files.
    virtual FinishResult FinishModel(ModelBuild* build, StudioHwDataImage* out, uint64_t budgetTicks) = 0;
    // Drops a build that is not finished (its handle was flushed). Returns only when no job of the build reads
    // the inputs of its PrepareDesc any more: the caller frees them right after.
    virtual void CancelModel(ModelBuild* build) = 0;

protected:
    ~IG64StudioRender() = default;
};

// G64MaterialSystem001: the part the datacache uses. Warms the material before the renderer asks for it.
class IG64MaterialSystem {
public:
    virtual void PrefetchMaterial(const char* name, G64Priority priority) = 0;

protected:
    ~IG64MaterialSystem() = default;
};

// Counters of the datacache for the in-game module's load summary (docs 4.5). The synchronisation points are the
// ones of docs 2.5: D1 header read, D2 collision wait, D3 virtual model wait, D4 FinishPendingLoads, D5 a worker
// getter that found nothing, D6 flush with loads in flight.
struct SyncPointStats {
    uint64_t count = 0;
    double totalMs = 0.0;
    double maxMs = 0.0;
};

struct DcStats {
    SyncPointStats d1, d2, d3, d4, d5, d6;
    SyncPointStats inlineLoads;   // loads finished inside the call that asked, because the type is set to synchronous
    uint64_t loaded[kStatsTypeCount] = {};    // entries whose type is Ready, per MDLCacheDataType_t
    uint64_t pending[kStatsTypeCount] = {};   // entries whose type is being loaded
    uint64_t bytesModelData = 0, bytesModelMesh = 0, bytesAnimBlock = 0;
    uint64_t jobsSubmitted = 0, jobsFailed = 0, jobsCancelled = 0, finished = 0, waits = 0;
    uint64_t evictions = 0;
    uint64_t prefetchRequested = 0, prefetchUsed = 0;   // models the warm list asked for, and how many the engine then asked for
    uint64_t materialsPrefetched = 0;
    uint64_t buildsPending = 0, buildsFinished = 0, buildsCancelled = 0;
    double maxFinishFrameMs = 0.0;   // the longest finish step of one pump
    uint64_t buildFrames = 0, maxBuildFrames = 0;   // frames from the start of a mesh's build to its publication: all together, the longest
};

// G64DataCache002: ours. Slots in this order.
class IG64DataCache {
public:
    // Loads a model's header and everything it needs at a background priority; a name that is already known only
    // raises its priority.
    virtual void Prefetch(const char* name, G64Priority priority) = 0;
    virtual void GetStats(DcStats* stats) = 0;
    // Called from the wait of D4 about every 100 ms so a host can keep its window alive; null removes it.
    virtual void SetIdleCallback(void (*callback)(void* context), void* context) = 0;
    // Waits until no load is in flight or the time is up; true when idle. For tests and level transitions.
    virtual bool WaitIdle(int timeoutMs) = 0;
    // The map the engine is loading, keying the warm list (the engine gives BeginMapLoad no name).
    virtual void SetMapName(const char* name) = 0;
    // Where the warm lists live; the default is gthruster64\modeluse next to the game folder.
    virtual void SetWarmListDirectory(const char* directory) = 0;
    // The bytes of a loaded model's header, of its flattened .vvd, and of `vtx` while the studio renderer's LoadModel is being called
    // with it; 0 for what is not there. Game thread.
    struct FileSizes {
        size_t header = 0, vertexes = 0, vtx = 0;
    };
    virtual void GetFileSizes(const void* studioHdr, const void* vtx, FileSizes* sizes) = 0;
    // Whether the data of an MDLCacheDataType_t the model was asked for is on its way: it is neither there nor given up. Game thread.
    virtual bool IsLoading(MdlHandle handle, int type) = 0;
    // The hardware data of the model whose header this is, as GetHardwareData answers with synchronous loading: this one mesh is read
    // and built now, no other pending load is finished for it. Null when it has none. Game thread.
    virtual StudioHwDataImage* FinishHardwareData(const void* studioHdr) = 0;

protected:
    ~IG64DataCache() = default;
};

}   // namespace g64dc::ext
