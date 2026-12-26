// The model cache behind MDLCache004, VStudioDataCache005 and (through data_cache.cpp) VDataCache003.
//
// One MdlCache serves the process. Its design is docs/datacache-rewrite.md section 2:
//   - A model is an Entry, indexed by its 16 bit handle. The studiohdr is read at once (the engine needs it
//     the moment it asks); every other type has a state machine
//         Absent -> Reading -> Ready        (or Failed)
//     driven by the file system's completion callback, a decode job on g64core and a finish step on the game
//     thread (the stages live in the job; the entry shows Reading until the block is published). Getters on any
//     thread read an atomic state and, when Ready, an immutable published block.
//   - Everything that touches another module (the studio renderer, physics, notifications) runs on the game
//     thread, in `pump`, which every getter and MarkFrame call, and for meshes in `advanceBuilds`.
//   - Without g64core or with SetAsyncLoad(type, false) a load completes inside the call that asked for it.
//   - With the studio renderer's G64StudioRender001 the hardware mesh is built in two steps (PrepareModel on the
//     workers, FinishModel on the game thread within a budget) and the getter answers null until it is done. MarkFrame
//     drives the builds, not the getters: a burst of new entities asks thousands of times in one frame, and a mesh never
//     appears between two uses of one frame. The collision set, which the engine waits for, does not wait for the mesh.
//   - Over its budget (datacachesize) the cache evicts vertex data, hardware data and animation blocks, least
//     recently used first (budget.cpp); a getter that finds one gone requests it again.
// Threads: the interface slots other than the getters are for the game thread only.
#pragma once
#include "cvars.h"
#include "stream_client.h"
#include "gmod/g64_ext.h"
#include "gmod/imdlcache_gmod.h"
#include "gmod/studio_gmod.h"
#include "name_ids.h"
#include "scaled_collide.h"
#include "virtual_model.h"
#include "warm_list.h"
#include "../core/g64core.h"

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace g64dc {

// IStudioRender, IPhysicsCollision and hardware config slots the cache calls (docs/gmod-datacache.md 3.4).
constexpr int kStudioRenderLoadModel = 10;
constexpr int kStudioRenderUnloadModel = 11;
constexpr int kPhysicsCollideSize = 17;
constexpr int kPhysicsVCollideLoad = 36;
constexpr int kPhysicsVCollideUnload = 37;
constexpr int kHardwareConfigDxSupportLevel = 32;

// Reading covers the read, the decode job and the wait for the finish step; the job knows which.
enum class LoadState : uint8_t { Absent, Reading, Ready, Failed };

// A published, immutable payload. Which members are used depends on the data type.
struct Block {
    std::vector<uint8_t> bytes;                // studiohdr, vertex file, anim block, .phy text, .vtx bytes
    StudioHwDataImage hardware = {};           // the hardware data the renderer filled
    VCollideImage collide = {};                // the physics module's collision set
    std::unique_ptr<VirtualModel> virtualModel;
    std::unique_ptr<const HeaderNames> names;  // of a studiohdr, made when the first virtual model needs it
    size_t accountedBytes = 0;                 // what the section accounting was charged for this block
    bool borrowed = false;                     // a collision set that points into another model's (docs 10.4)
    MdlHandle owner = kInvalidMdlHandle;       // for a borrowed set: the model that owns the solids
};

struct LoadJob;

struct TypeData {
    std::atomic<LoadState> state{LoadState::Absent};
    std::atomic<const void*> published{nullptr};   // what the getter returns; valid when state is Ready
    std::atomic<int> lastUse{0};                   // frame of the last getter hit, for the eviction order
    std::unique_ptr<Block> block;                  // owner of the published payload (game thread only)
    LoadJob* job = nullptr;                        // the load in flight (game thread only)
};

// The animation blocks of one model, a slot per block of its studio header. The table is replaced as a whole when the
// header is flushed and read again: a thread that fetched it (readers on bone threads) keeps a valid table until the
// retired one is freed, which waits for every reader that was inside it.
struct AnimTable {
    explicit AnimTable(int blockCount) : count(blockCount), slots(std::make_unique<TypeData[]>(static_cast<size_t>(blockCount))) {}
    const int count;
    std::unique_ptr<TypeData[]> slots;
};

struct Entry {
    std::string name;
    uint16_t refs = 0;
    void* userData = nullptr;
    bool errorModel = false;
    bool prefetched = false;                       // created by the warm list, not yet asked for by the engine
    TypeData types[kDataTypeCount];
    std::unique_ptr<AnimTable> animTableOwner;     // the table below, owned by the game thread; null while the header is flushed
    std::atomic<const AnimTable*> animTable{nullptr};   // what any thread reads; set when the header is published, cleared when it is flushed
    std::atomic<int> animReaders{0};               // threads inside animTable; a retired table is freed only at zero
    // Autoplay list of a model with no virtual model. Bone setup asks for it from worker threads, many at once for one model, so it is
    // made once under autoplayLock and only read after; a flush unpublishes it, and every list made stays owned here, since a caller
    // may still hold the pointer it was given.
    std::atomic<const std::vector<uint16_t>*> localAutoplay{nullptr};
    std::vector<std::unique_ptr<const std::vector<uint16_t>>> autoplayLists;
    std::mutex autoplayLock;
    std::vector<MdlHandle> borrowers;              // models whose collision set points into this one's
    std::unique_ptr<ScaledCollideSet> scaled;      // collision sets made for scales other than 1
    std::atomic<int> headerLocks{0};               // LockStudioHdr calls that found a header and are not yet unlocked (headers are never evicted)
    // The stock entry's error flag: set for a model standing in for a missing one and for the error model itself.
    bool isErrorEntry() const { return errorModel || name == "models/error.mdl"; }
};

class MdlCache {
public:
    using FactoryFn = void* (*)(const char*, int*);

    // IAppSystem
    bool connect(FactoryFn factory);
    void disconnect();
    int init();
    void shutdown();

    // MDLCache004
    void setCacheNotify(void* notify) { notify_ = notify; }
    MdlHandle findMdl(const char* name);
    int addRef(MdlHandle handle);
    int release(MdlHandle handle);
    int getRef(MdlHandle handle);
    void* getStudioHdr(MdlHandle handle);
    void* getHardwareData(MdlHandle handle);
    void* getVCollide(MdlHandle handle) { return getVCollideEx(handle, true, 1.0f); }
    void* getVCollideScaled(MdlHandle handle, float scale) { return getVCollideEx(handle, true, scale); }
    void* getVCollideEx(MdlHandle handle, bool synchronous, float scale);
    bool getVCollideSize(MdlHandle handle, int* size);
    void* getAnimBlock(MdlHandle handle, int block);
    void* getVirtualModel(MdlHandle handle);
    void* getVirtualModelFast(const void* studioHdr, MdlHandle handle);
    int getAutoplayList(MdlHandle handle, uint16_t** list);
    void* getVertexData(MdlHandle handle);
    void touchAllData(MdlHandle handle);
    void setUserData(MdlHandle handle, void* data);
    void* getUserData(MdlHandle handle);
    bool isErrorModel(MdlHandle handle);
    void flushHandle(MdlHandle handle, int flags);
    void flushAll(int flags);
    const char* getModelName(MdlHandle handle);
    void beginLock();
    void endLock();
    int* getFrameUnlockCounterPtrOld() { return &frameCounter_[0]; }
    int* getFrameUnlockCounterPtr(int type);
    void finishPendingLoads();
    bool getAsyncLoad(int type);
    bool setAsyncLoad(int type, bool async);
    void beginMapLoad();
    void endMapLoad();
    void markAsLoaded(MdlHandle handle);
    void initPreloadData(bool) {}
    void shutdownPreloadData() {}
    bool isDataLoaded(MdlHandle handle, int type);
    void* lockStudioHdr(MdlHandle handle);
    void unlockStudioHdr(MdlHandle handle);
    bool preloadModel(MdlHandle handle);
    void resetErrorModelStatus(MdlHandle handle);
    void markFrame();

    // VStudioDataCache005
    bool verifyHeaders(const void* studioHdr);
    void* cacheVertexData(const void* studioHdr);

    // G64DataCache002 (ext_interface.cpp)
    void prefetchModel(const char* name, G64Priority priority);
    void getStats(ext::DcStats* stats);
    void setIdleCallback(void (*callback)(void*), void* context) { idleCallback_ = callback; idleContext_ = context; }
    bool waitIdle(int timeoutMs);
    void setMapName(const char* name) { warm_.setMapName(name ? name : ""); }
    void setWarmListDirectory(const char* directory) { warm_.setDirectory(directory ? directory : ""); }
    ext::IG64DataCache::FileSizes fileSizes(const void* studioHdr, const void* vtx) const;
    bool isLoading(MdlHandle handle, int type) const;
    StudioHwDataImage* finishHardwareData(const void* studioHdr);

    size_t bytesInUse(DataType section) const;   // accounted bytes of ModelData, ModelMesh, AnimBlock
    // Frees the least recently used evictable data until the accounted bytes are within the budget; returns the
    // number of blocks freed. The pump calls it once per frame; tests call it directly.
    int enforceBudget();

private:
    // entries and names (mdl_cache.cpp)
    Entry* entry(MdlHandle handle) const;
    int dxSupportLevel() const;
    void loadHeader(MdlHandle handle, Entry& e);
    bool publishHeader(MdlHandle handle, Entry& e, std::vector<uint8_t>&& image);
    void useErrorModel(MdlHandle handle, Entry& e);
    void buildVirtualModel(MdlHandle handle, Entry& e);
    IncludedModel mergeInput(MdlHandle handle, Entry& e);
    void notify(DataType type, MdlHandle handle, bool loaded);
    void unloadType(MdlHandle handle, Entry& e, DataType type, bool notifyUnload);
    void unloadAnimBlock(Entry& e, int index);
    void publishAnimTable(Entry& e, int blockCount);
    void retireAnimTable(Entry& e);
    int animBlockCount(const Entry& e) const { return e.animTableOwner ? e.animTableOwner->count : 0; }
    void retire(std::unique_ptr<Block> block);
    void drainRetired(bool all);
    void destroyEntries();
    void prefetchMaterials(const Entry& e);
    struct MaterialQueue;
    // With the queue's lock held: has a job of the names' class look at the queue, unless one is there already.
    void submitMaterialJob();
    template <bool MaterialQueue::*Queued>
    static void materialJob(void* cache);
    void drainMaterialQueue(std::unique_lock<std::mutex>& lock);
    void cancelMaterialPrefetch();

    // loading (loaders.cpp)
    bool loadCoreModule();
    const void* getData(MdlHandle handle, DataType type, int blockIndex, bool wait);
    void requestData(MdlHandle handle, Entry& e, DataType type, int blockIndex);
    TypeData& typeData(Entry& e, DataType type, int blockIndex) const;
    const void* readyAnimBlock(Entry& e, int blockIndex) const;
    bool asyncFor(DataType type) const;
    void waitFor(LoadJob* job);
    void pump(bool block);
    bool finishJob(LoadJob* job);
    void completeNow(LoadJob* job);
    bool takeFromQueues(LoadJob* job);
    bool canFinish(const Entry& e, DataType type) const;
    void settle(MdlHandle handle, Entry& e, LoadJob* job);
    void account(DataType type, int64_t delta);
    bool onGameThread() const { return std::this_thread::get_id() == gameThread_; }
    void cancelJob(TypeData& data);
    void cancelBuild(LoadJob* job);
    void freeJob(LoadJob* job);
    void finishAllPending();
    void requestEverything(MdlHandle handle);
    void stepPrefetch();

    // hardware builds through the studio renderer's extension (loaders.cpp)
    bool startBuild(LoadJob* job, Entry& e);
    bool advanceBuild(LoadJob* job, uint64_t ticks);
    void advanceBuilds(double budgetMs);
    void advanceBuildsInMapLoad();
    void finishBuilds();
    void dropBuild(LoadJob* job);
    bool acceptHardware(bool built, Block& block);

    // collision sets (collision.cpp)
    void requestCollision(MdlHandle handle, Entry& e);
    bool finishCollisionChain(LoadJob* job, Entry& e);
    void publishBorrowedCollision(MdlHandle handle, Entry& e, MdlHandle lender);
    const VCollideImage* scaledCollision(Entry& e, const VCollideImage& loaded, float scale);
    void unloadCollision(MdlHandle handle, Entry& e, bool notifyUnload);

    static void decodeEntry(G64StreamRequest* request, void* context);

    template <class R, class... A>
    R callHost(void* object, int slot, A... args) const {
        using Fn = R (*)(void*, A...);
        return reinterpret_cast<Fn>((*reinterpret_cast<void***>(object))[slot])(object, args...);
    }

    // interfaces of other modules
    StreamClient stream_;
    void* studioRender_ = nullptr;
    ext::IG64StudioRender* studioExt_ = nullptr;      // G64StudioRender001, when the renderer is ours
    ext::IG64MaterialSystem* materialExt_ = nullptr;  // G64MaterialSystem001, when the material system is ours
    void* physics_ = nullptr;
    void* hardwareConfig_ = nullptr;
    const std::vector<uint8_t>* loadingVtx_ = nullptr;   // the file LoadModel is being called with
    void* notify_ = nullptr;
    const G64Core* core_ = nullptr;

    // entries
    std::unique_ptr<std::atomic<Entry*>[]> entries_;
    std::deque<Entry> owned_;                             // entries never move: callers hold pointers into them
    std::unordered_map<std::string, MdlHandle> byName_;   // lower case name
    MdlHandle nextHandle_ = 0;
    std::vector<uint8_t> errorFile_;                      // models/error.mdl as read from disk, for substitutions

    // loading
    std::mutex completedMutex_;
    std::deque<LoadJob*> completed_;                      // decoded, waiting for the game thread
    std::vector<LoadJob*> active_;                        // every job not yet freed (game thread)
    std::vector<LoadJob*> deferred_;                      // decoded jobs whose finish step waits for another type or the budget
    std::vector<LoadJob*> building_;                      // jobs whose mesh the studio renderer is building, oldest first
    double finishSpentMs_ = 0.0;                          // of this frame's finish budget (with the studio renderer's extension)
    double buildsAdvancedMs_ = 0.0;                       // when the builds were last advanced during a map load
    std::atomic<int> asyncSwitch_[kDataTypeCount];        // SetAsyncLoad overrides, -1: follow the console variable
    G64Priority requestPriority_ = G64_LOAD;              // the job class of the requests being made (G64_STREAM while prefetching)
    bool requestOverridesPriority_ = false;

    // warm list and prefetch
    WarmList warm_;
    std::deque<std::string> prefetchQueue_;

    // Names on their way to the material system. The probes and the reading of the files are a job's, one at a time however many
    // models are loaded: the names of a map would else keep every worker from the frame's jobs.
    struct MaterialQueue {
        std::mutex mutex;
        std::deque<std::string> wanted, ahead;   // of models the engine asked for; of the warm list's, taken after them
        bool loadJobQueued = false, streamJobQueued = false;   // not started; both can be: names the engine waits for came later
        bool draining = false;                                 // one job at a time asks
        G64Counter jobs = {};                    // not guarded by the mutex: waited on
        G64Priority priority() const { return wanted.empty() ? G64_STREAM : G64_LOAD; }
        bool empty() const { return wanted.empty() && ahead.empty(); }
    };
    MaterialQueue materialQueue_;

    // virtual models (game thread)
    NameIds nameIds_;
    std::vector<std::unique_ptr<MergeScratch>> mergeScratch_;   // by depth: an include loaded in the middle of a merge is merged itself
    size_t mergeDepth_ = 0;

    // lifetime
    struct Retired {
        std::unique_ptr<Block> block;
        std::unique_ptr<AnimTable> table;              // a flushed header's animation table
        const std::atomic<int>* tableReaders = nullptr;   // its entry's reader count
        int frame;
    };
    std::vector<Retired> retired_;
    std::atomic<int> lockDepth_{0};                       // BeginLock calls not yet matched by EndLock (header locks are not counted)
    bool evictionDeferred_ = false;                       // over budget while a lock was held: EndLock tries again (game thread)
    int frameCounter_[kDataTypeCount + 1] = {};
    std::atomic<int> frame_{0};
    std::atomic<int64_t> sectionBytes_[3] = {};           // ModelData, ModelMesh, AnimBlock
    std::thread::id gameThread_;
    bool mapLoading_ = false;
    void (*idleCallback_)(void*) = nullptr;
    void* idleContext_ = nullptr;

    // counters (docs 2.5); the sync points are written on the game thread, D5 from any thread
    ext::DcStats stats_;
    std::atomic<uint64_t> workerMisses_{0};
};

constexpr double kMapLoadFinishBudgetMs = 4.0;   // for finish steps between two readings of the clock during a map load

// Milliseconds on the performance counter, for the sync point statistics and the finish budget.
double nowMilliseconds();

inline void recordSyncPoint(ext::SyncPointStats& point, double milliseconds) {
    ++point.count;
    point.totalMs += milliseconds;
    if (milliseconds > point.maxMs) point.maxMs = milliseconds;
}

MdlCache& modelCache();

}   // namespace g64dc
