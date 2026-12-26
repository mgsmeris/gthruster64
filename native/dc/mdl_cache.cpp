// Handles, names, headers, virtual models, flushes, locks and the small slots of MDLCache004.
// The load state machines are in loaders.cpp.
#include "mdl_cache.h"

#include "load_job.h"
#include "material_names.h"
#include "studio_convert.h"
#include "../fs/report.h"

#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <utility>

namespace g64dc {
namespace {

constexpr const char* kErrorModelName = "models/error.mdl";
constexpr size_t kMaxHandles = 0xFFFF;
constexpr int kMaterialsPerJob = 32;   // a prefetch job makes room for others after this many names
constexpr double kFrameBuildBudgetMs = 2.5;   // of a frame in play, for finishing meshes
constexpr int kRetireFrames = 2;   // a block is freed once the frame counter advanced this often since it was unloaded

std::string fixedName(const char* name) {
    std::string fixed(name ? name : "");
    for (char& c : fixed)
        if (c == '\\') c = '/';
    return fixed;
}

std::string lowerCase(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// Where the warm lists go unless the host says otherwise: gthruster64\modeluse in the game folder, which is two levels
// above this DLL (bin\win64).
std::string defaultWarmListDirectory() {
    HMODULE self = nullptr;
    char path[MAX_PATH] = {};
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(&modelCache), &self) ||
        !GetModuleFileNameA(self, path, MAX_PATH))
        return {};
    std::string directory(path);
    for (int level = 0; level < 3; ++level) {   // the file name, win64, bin
        const size_t slash = directory.find_last_of('\\');
        if (slash == std::string::npos) return {};
        directory.resize(slash);
    }
    return directory + "\\gthruster64\\modeluse";
}

}   // namespace

MdlCache& modelCache() {
    static MdlCache cache;
    return cache;
}

// ---------------------------------------------------------------------------------------------
// IAppSystem

bool MdlCache::connect(FactoryFn factory) {
    if (!factory) return false;
    if (!stream_.attach(factory("VFileSystem022", nullptr))) {
        g64fs::report("datacache: the file system is not ours (no G64StreamResolver001) or g64stream.dll is missing\n");
        return false;
    }
    studioRender_ = factory("VStudioRender025", nullptr);
    physics_ = factory("VPhysicsCollision007", nullptr);
    hardwareConfig_ = factory("MaterialSystemHardwareConfig012", nullptr);
    studioExt_ = static_cast<ext::IG64StudioRender*>(factory(ext::kStudioRenderName, nullptr));
    materialExt_ = static_cast<ext::IG64MaterialSystem*>(factory(ext::kMaterialSystemName, nullptr));
    cvars().registerAll(factory("VEngineCvar004", nullptr));
    return studioRender_ && physics_ && hardwareConfig_ && factory("VMaterialSystem080", nullptr);
}

void MdlCache::disconnect() {
    cvars().unregisterAll();
    cancelMaterialPrefetch();
    stream_.detach();
    studioRender_ = physics_ = hardwareConfig_ = nullptr;
    studioExt_ = nullptr;
    materialExt_ = nullptr;
}

int MdlCache::init() {
    gameThread_ = std::this_thread::get_id();
    if (!entries_) entries_ = std::make_unique<std::atomic<Entry*>[]>(kMaxHandles);
    loadCoreModule();
    if (warm_.directory().empty()) warm_.setDirectory(defaultWarmListDirectory());
    return 1;   // INIT_OK
}

void MdlCache::shutdown() {
    finishAllPending();
    // Reads that outlived the wait must not decode into the entries destroyed below, nor call into a detached stream.
    stream_.cancelAll();
    // A job still here has a read that never completed; a build it started reads blocks that are about to go.
    for (LoadJob* job : active_) dropBuild(job);
    cancelMaterialPrefetch();
    destroyEntries();
}

// ---------------------------------------------------------------------------------------------
// Handles and names

Entry* MdlCache::entry(MdlHandle handle) const {
    return handle == kInvalidMdlHandle || !entries_ ? nullptr : entries_[handle].load(std::memory_order_acquire);
}

MdlHandle MdlCache::findMdl(const char* name) {
    const std::string fixed = fixedName(name);
    const std::string key = lowerCase(fixed);
    const auto found = byName_.find(key);
    if (found != byName_.end()) {
        Entry* known = entry(found->second);
        if (known && known->prefetched && !requestOverridesPriority_) {
            known->prefetched = false;   // the engine asked for what the warm list had started
            ++stats_.prefetchUsed;
        }
        if (mapLoading_ && !requestOverridesPriority_) warm_.note(fixed);
        addRef(found->second);
        return found->second;
    }
    if (nextHandle_ == kInvalidMdlHandle) return kInvalidMdlHandle;
    const MdlHandle handle = nextHandle_++;
    Entry& e = owned_.emplace_back();
    e.name = fixed;
    e.refs = 1;
    e.prefetched = requestOverridesPriority_;
    if (mapLoading_ && !requestOverridesPriority_) warm_.note(fixed);
    byName_.emplace(key, handle);
    entries_[handle].store(&e, std::memory_order_release);
    return handle;
}

int MdlCache::addRef(MdlHandle handle) {
    Entry* e = entry(handle);
    return e ? ++e->refs : 0;
}

int MdlCache::release(MdlHandle handle) {
    Entry* e = entry(handle);
    if (!e) return 0;
    if (e->refs > 0) --e->refs;
    return e->refs;
}

int MdlCache::getRef(MdlHandle handle) {
    Entry* e = entry(handle);
    return e ? e->refs : 0;
}

const char* MdlCache::getModelName(MdlHandle handle) {
    if (handle == kInvalidMdlHandle) return kErrorModelName;
    Entry* e = entry(handle);
    return e ? e->name.c_str() : "";
}

void MdlCache::setUserData(MdlHandle handle, void* data) {
    if (Entry* e = entry(handle)) e->userData = data;
}

void* MdlCache::getUserData(MdlHandle handle) {
    Entry* e = entry(handle);
    return e ? e->userData : nullptr;
}

bool MdlCache::isErrorModel(MdlHandle handle) {
    Entry* e = entry(handle);
    return e && e->errorModel;
}

// ---------------------------------------------------------------------------------------------
// The studiohdr (D1: read at once, the caller needs it now)

void* MdlCache::getStudioHdr(MdlHandle handle) {
    Entry* e = entry(handle);
    if (!e) return nullptr;
    TypeData& header = e->types[static_cast<int>(DataType::StudioHdr)];
    if (header.state.load(std::memory_order_acquire) == LoadState::Ready) return const_cast<void*>(header.published.load(std::memory_order_acquire));
    if (!onGameThread() || header.state.load() == LoadState::Failed) return nullptr;
    loadHeader(handle, *e);
    return const_cast<void*>(header.published.load(std::memory_order_acquire));
}

void MdlCache::loadHeader(MdlHandle handle, Entry& e) {
    const double started = nowMilliseconds();
    TypeData& header = e.types[static_cast<int>(DataType::StudioHdr)];
    std::vector<uint8_t> image;
    HeaderError error = HeaderError::Truncated;
    {
        const BlockingRead file(stream_, e.name.c_str(), 0, 0);
        if (file.ok() && file.size() > 0) {
            error = buildStudioHeaderImage(file.data(), file.size(), handle, image);
            if (error == HeaderError::NotAStudioFile) g64fs::report("Model %s not a .MDL format file!\n", e.name.c_str());
        }
    }
    // A header the warm list reads ahead of the engine is not a stall of the game thread's own request (D1).
    if (error == HeaderError::None && publishHeader(handle, e, std::move(image))) {
        if (!requestOverridesPriority_) recordSyncPoint(stats_.d1, nowMilliseconds() - started);
        return;
    }
    if (!requestOverridesPriority_) recordSyncPoint(stats_.d1, nowMilliseconds() - started);

    if (e.errorModel || e.name == kErrorModelName) {
        header.state.store(LoadState::Failed);   // the error model itself is missing: nothing to fall back to
        return;
    }
    useErrorModel(handle, e);
}

// A model that cannot be loaded is served the error model's header, converted for its own handle. The error
// model is read from its file directly: a substitution takes no handle, so the numbering of the next models is
// the stock one.
void MdlCache::useErrorModel(MdlHandle handle, Entry& e) {
    TypeData& header = e.types[static_cast<int>(DataType::StudioHdr)];
    if (errorFile_.empty()) {
        const BlockingRead file(stream_, kErrorModelName, 0, 0);
        if (file.ok() && file.size() > 0) errorFile_.assign(file.data(), file.data() + file.size());
    }
    std::vector<uint8_t> image;
    if (errorFile_.empty() || buildStudioHeaderImage(errorFile_.data(), errorFile_.size(), handle, image) != HeaderError::None) {
        header.state.store(LoadState::Failed);
        return;
    }
    e.errorModel = true;
    publishHeader(handle, e, std::move(image));
}

bool MdlCache::publishHeader(MdlHandle handle, Entry& e, std::vector<uint8_t>&& image) {
    TypeData& header = e.types[static_cast<int>(DataType::StudioHdr)];
    auto block = std::make_unique<Block>();
    block->bytes = std::move(image);
    const ByteView view(block->bytes.data(), block->bytes.size());
    const int animBlocks = view.i32(hdr::NumAnimBlocks);
    const int animBlockTable = view.i32(hdr::AnimBlockIndex);
    const bool tableFits = animBlocks > 0 && animBlockTable >= 0 &&
                           view.contains(static_cast<size_t>(animBlockTable), static_cast<size_t>(animBlocks) * stride::AnimBlock);
    publishAnimTable(e, tableFits ? animBlocks : 0);
    block->accountedBytes = block->bytes.size();
    account(DataType::StudioHdr, static_cast<int64_t>(block->accountedBytes));
    const void* pointer = block->bytes.data();
    header.block = std::move(block);
    header.published.store(pointer, std::memory_order_release);
    header.state.store(LoadState::Ready, std::memory_order_release);
    prefetchMaterials(e);
    notify(DataType::StudioHdr, handle, true);
    if (view.i32(hdr::NumIncludeModels) > 0) buildVirtualModel(handle, e);
    return true;
}

// The material system reads and parses every material the model can use while the renderer is still waiting for the
// vertex and mesh files (docs 4.4). Most names are of no file, since every texture is tried in every directory, and each of them is
// looked for in every folder of the game: that is why a job asks. Nothing waits for it, a material it has not reached is loaded by
// the renderer's own call.
void MdlCache::prefetchMaterials(const Entry& e) {
    if (!materialExt_) return;
    const Block& header = *e.types[static_cast<int>(DataType::StudioHdr)].block;
    std::vector<std::string> names = materialNames(header.bytes.data(), header.bytes.size());
    stats_.materialsPrefetched += names.size();
    if (!core_) {
        for (const std::string& name : names) materialExt_->PrefetchMaterial(name.c_str(), requestOverridesPriority_ ? G64_STREAM : G64_LOAD);
        return;
    }
    if (names.empty()) return;
    std::lock_guard lock(materialQueue_.mutex);
    std::deque<std::string>& queue = requestOverridesPriority_ ? materialQueue_.ahead : materialQueue_.wanted;
    std::move(names.begin(), names.end(), std::back_inserter(queue));
    submitMaterialJob();
}

void MdlCache::submitMaterialJob() {
    MaterialQueue& queue = materialQueue_;
    if (queue.draining || queue.empty() || queue.loadJobQueued) return;
    if (!queue.wanted.empty()) {
        queue.loadJobQueued = true;
        core_->Submit(&materialJob<&MaterialQueue::loadJobQueued>, this, G64_LOAD, &queue.jobs);
    } else if (!queue.streamJobQueued) {
        queue.streamJobQueued = true;
        core_->Submit(&materialJob<&MaterialQueue::streamJobQueued>, this, G64_STREAM, &queue.jobs);
    }
}

template <bool MdlCache::MaterialQueue::*Queued>
void MdlCache::materialJob(void* context) {
    auto& cache = *static_cast<MdlCache*>(context);
    std::unique_lock lock(cache.materialQueue_.mutex);
    cache.materialQueue_.*Queued = false;
    if (!cache.materialQueue_.draining) cache.drainMaterialQueue(lock);
}

void MdlCache::drainMaterialQueue(std::unique_lock<std::mutex>& lock) {
    MaterialQueue& queue = materialQueue_;
    queue.draining = true;
    for (int asked = 0; asked < kMaterialsPerJob && !queue.empty(); ++asked) {
        const G64Priority priority = queue.priority();
        std::deque<std::string>& from = queue.wanted.empty() ? queue.ahead : queue.wanted;
        const std::string name = std::move(from.front());
        from.pop_front();
        lock.unlock();
        materialExt_->PrefetchMaterial(name.c_str(), priority);
        lock.lock();
    }
    queue.draining = false;
    submitMaterialJob();   // counted before this job ends, so a wait on the counter waits for the next one too
}

// Drops the names nobody has asked for yet and returns when no job calls the material system any more.
void MdlCache::cancelMaterialPrefetch() {
    if (!core_) return;
    {
        std::lock_guard lock(materialQueue_.mutex);
        materialQueue_.wanted.clear();
        materialQueue_.ahead.clear();
    }
    core_->Wait(&materialQueue_.jobs, G64_FRAME);
}

// ---------------------------------------------------------------------------------------------
// Virtual models

// A model whose header is loaded, as the merge takes it.
IncludedModel MdlCache::mergeInput(MdlHandle handle, Entry& e) {
    Block& header = *e.types[static_cast<int>(DataType::StudioHdr)].block;
    if (!header.names) header.names = std::make_unique<const HeaderNames>(numberNames(header.bytes.data(), header.bytes.size(), nameIds_));
    return {handle, header.bytes.data(), header.bytes.size(), header.names.get()};
}

void MdlCache::buildVirtualModel(MdlHandle handle, Entry& e) {
    TypeData& virtualModel = e.types[static_cast<int>(DataType::VirtualModel)];
    const IncludeResolver resolve = [this](const char* includeName) {
        const MdlHandle included = findMdl(includeName);
        if (!getStudioHdr(included)) return IncludedModel{included};
        return mergeInput(included, *entry(included));
    };
    const double started = nowMilliseconds();
    if (mergeDepth_ == mergeScratch_.size()) mergeScratch_.push_back(std::make_unique<MergeScratch>());
    MergeScratch& scratch = *mergeScratch_[mergeDepth_];
    auto block = std::make_unique<Block>();
    {
        const struct Nesting {
            size_t& depth;
            ~Nesting() { --depth; }
        } nesting{++mergeDepth_};
        block->virtualModel = VirtualModel::build(mergeInput(handle, e), scratch, resolve);
    }
    recordSyncPoint(stats_.d3, nowMilliseconds() - started);
    const void* image = block->virtualModel->image();
    virtualModel.block = std::move(block);
    virtualModel.published.store(image, std::memory_order_release);
    virtualModel.state.store(LoadState::Ready, std::memory_order_release);
}

void* MdlCache::getVirtualModel(MdlHandle handle) {
    Entry* e = entry(handle);
    if (!e) return nullptr;
    TypeData& virtualModel = e->types[static_cast<int>(DataType::VirtualModel)];
    if (virtualModel.state.load(std::memory_order_acquire) == LoadState::Ready) return const_cast<void*>(virtualModel.published.load(std::memory_order_acquire));
    if (!getStudioHdr(handle) || !onGameThread()) return nullptr;
    if (virtualModel.state.load() == LoadState::Absent) {   // flushed: build it again from the header
        const ByteView view(e->types[static_cast<int>(DataType::StudioHdr)].block->bytes.data(), e->types[static_cast<int>(DataType::StudioHdr)].block->bytes.size());
        if (view.i32(hdr::NumIncludeModels) > 0) buildVirtualModel(handle, *e);
    }
    return const_cast<void*>(virtualModel.published.load(std::memory_order_acquire));
}

void* MdlCache::getVirtualModelFast(const void*, MdlHandle handle) { return getVirtualModel(handle); }

int MdlCache::getAutoplayList(MdlHandle handle, uint16_t** list) {
    Entry* e = entry(handle);
    if (list) *list = nullptr;
    if (!e || !getStudioHdr(handle)) return 0;
    if (getVirtualModel(handle)) {
        const VirtualModel& model = *e->types[static_cast<int>(DataType::VirtualModel)].block->virtualModel;
        if (list) *list = const_cast<uint16_t*>(model.autoplay());
        return model.autoplayCount();
    }
    const std::vector<uint16_t>* local = e->localAutoplay.load(std::memory_order_acquire);
    if (!local) {
        std::lock_guard<std::mutex> lock(e->autoplayLock);
        local = e->localAutoplay.load(std::memory_order_relaxed);
        if (!local) {
            const Block& header = *e->types[static_cast<int>(DataType::StudioHdr)].block;
            auto made = std::make_unique<const std::vector<uint16_t>>(localAutoplaySequences(header.bytes.data(), header.bytes.size()));
            local = made.get();
            e->autoplayLists.push_back(std::move(made));
            e->localAutoplay.store(local, std::memory_order_release);
        }
    }
    if (list) *list = const_cast<uint16_t*>(local->data());
    return static_cast<int>(local->size());
}

// ---------------------------------------------------------------------------------------------
// Flush and unload

void MdlCache::notify(DataType type, MdlHandle handle, bool loaded) {
    if (!notify_) return;
    callHost<void>(notify_, loaded ? notify::OnDataLoaded : notify::OnDataUnloaded, static_cast<int>(type), handle);
}

void MdlCache::account(DataType type, int64_t delta) {
    const int section = (type == DataType::AnimBlock) ? 2 : (type == DataType::StudioHwData || type == DataType::Vertexes) ? 1 : 0;
    sectionBytes_[section].fetch_add(delta, std::memory_order_relaxed);
}

void MdlCache::getStats(ext::DcStats* out) {
    if (!out) return;
    *out = stats_;
    out->d5.count = workerMisses_.load(std::memory_order_relaxed);
    for (MdlHandle handle = 0; handle < nextHandle_; ++handle) {
        const Entry* e = entry(handle);
        if (!e) continue;
        for (int type = 0; type < kDataTypeCount; ++type) {
            const LoadState state = e->types[type].state.load(std::memory_order_acquire);
            if (state == LoadState::Ready) ++out->loaded[type];
            else if (state == LoadState::Reading) ++out->pending[type];
        }
    }
    out->bytesModelData = bytesInUse(DataType::StudioHdr);
    out->bytesModelMesh = bytesInUse(DataType::StudioHwData);
    out->bytesAnimBlock = bytesInUse(DataType::AnimBlock);
}

size_t MdlCache::bytesInUse(DataType section) const {
    const int index = section == DataType::AnimBlock ? 2 : section == DataType::StudioHwData ? 1 : 0;
    return static_cast<size_t>(std::max<int64_t>(sectionBytes_[index].load(std::memory_order_relaxed), 0));
}

void MdlCache::retire(std::unique_ptr<Block> block) {
    if (block) retired_.push_back({std::move(block), nullptr, nullptr, frame_.load(std::memory_order_relaxed)});
}

// A header-lock (LockStudioHdr) is held by an entity for as long as it lives and protects only the header, which is
// never evicted: only the BeginLock brackets, which cover the short spans in which a caller uses the pointers of
// other data, hold back the release of retired blocks.
void MdlCache::drainRetired(bool all) {
    if (!all && lockDepth_.load() != 0) return;
    const int frame = frame_.load(std::memory_order_relaxed);
    const auto expired = [&](const Retired& r) {
        if (all) return true;
        return frame - r.frame >= kRetireFrames && (!r.tableReaders || r.tableReaders->load() == 0);
    };
    retired_.erase(std::remove_if(retired_.begin(), retired_.end(), expired), retired_.end());
}

// The table of a model's animation blocks is published when its header is, and withdrawn when the header goes: a thread
// that read the pointer just before keeps a valid table until the readers of the entry are gone (drainRetired).
void MdlCache::publishAnimTable(Entry& e, int blockCount) {
    retireAnimTable(e);
    e.animTableOwner = std::make_unique<AnimTable>(blockCount);
    e.animTable.store(e.animTableOwner.get());
}

void MdlCache::retireAnimTable(Entry& e) {
    if (!e.animTableOwner) return;
    e.animTable.store(nullptr);
    retired_.push_back({nullptr, std::move(e.animTableOwner), &e.animReaders, frame_.load(std::memory_order_relaxed)});
}

void MdlCache::unloadType(MdlHandle handle, Entry& e, DataType type, bool notifyUnload) {
    TypeData& data = e.types[static_cast<int>(type)];
    if (type == DataType::VCollide) {
        unloadCollision(handle, e, notifyUnload);
        return;
    }
    // A hardware build in flight reads this model's vertex data: it ends with it.
    if (type == DataType::Vertexes) cancelJob(e.types[static_cast<int>(DataType::StudioHwData)]);
    cancelJob(data);
    if (data.state.load() != LoadState::Ready) {
        data.state.store(LoadState::Absent);
        return;
    }
    Block* block = data.block.get();
    switch (type) {
    case DataType::StudioHwData:
        callHost<void>(studioRender_, kStudioRenderUnloadModel, &block->hardware);
        if (notifyUnload) notify(type, handle, false);
        break;
    case DataType::VirtualModel:
        for (MdlHandle include : block->virtualModel->includes()) release(include);
        break;
    default:
        break;
    }
    data.state.store(LoadState::Absent, std::memory_order_release);
    data.published.store(nullptr, std::memory_order_release);
    account(type, -static_cast<int64_t>(block->accountedBytes));
    retire(std::move(data.block));
}

void MdlCache::unloadAnimBlock(Entry& e, int index) {
    TypeData& block = e.animTableOwner->slots[static_cast<size_t>(index)];
    cancelJob(block);
    if (block.state.load() == LoadState::Ready) {
        account(DataType::AnimBlock, -static_cast<int64_t>(block.block->accountedBytes));
        block.published.store(nullptr, std::memory_order_release);
        retire(std::move(block.block));
    }
    block.state.store(LoadState::Absent);
}

void MdlCache::flushHandle(MdlHandle handle, int flags) {
    Entry* e = entry(handle);
    if (!e) return;
    const uint32_t mask = static_cast<uint32_t>(flags);
    const double started = nowMilliseconds();
    const bool loadsInFlight = std::any_of(active_.begin(), active_.end(), [&](const LoadJob* job) { return job->handle == handle; });
    if (mask & kFlushStudioHwData) unloadType(handle, *e, DataType::StudioHwData, true);
    if (mask & kFlushVCollide) unloadType(handle, *e, DataType::VCollide, true);
    if (mask & kFlushVertexes) unloadType(handle, *e, DataType::Vertexes, false);
    if (mask & kFlushAnimBlock)
        for (int i = 0; i < animBlockCount(*e); ++i) unloadAnimBlock(*e, i);
    if (mask & kFlushVirtualModel) unloadType(handle, *e, DataType::VirtualModel, false);
    if (mask & kFlushAutoplay) {
        std::lock_guard<std::mutex> lock(e->autoplayLock);
        e->localAutoplay.store(nullptr, std::memory_order_release);
    }
    if (mask & kFlushStudioHdr) {
        // A mesh still being made reads the header, and the animation blocks live in a table sized by it.
        cancelJob(e->types[static_cast<int>(DataType::StudioHwData)]);
        for (int i = 0; i < animBlockCount(*e); ++i) unloadAnimBlock(*e, i);
        unloadType(handle, *e, DataType::VirtualModel, false);
        unloadType(handle, *e, DataType::StudioHdr, false);
        retireAnimTable(*e);
    }
    if (loadsInFlight) recordSyncPoint(stats_.d6, nowMilliseconds() - started);
}

void MdlCache::flushAll(int flags) {
    for (MdlHandle handle = 0; handle < nextHandle_; ++handle) flushHandle(handle, flags);
}

void MdlCache::resetErrorModelStatus(MdlHandle handle) {
    Entry* e = entry(handle);
    if (!e || !e->errorModel) return;
    flushHandle(handle, static_cast<int>(kFlushAll));
    e->errorModel = false;
}

void MdlCache::destroyEntries() {
    for (MdlHandle handle = 0; handle < nextHandle_; ++handle)
        if (Entry* e = entry(handle)) {
            e->scaled.reset();
            for (int type = 0; type < kDataTypeCount; ++type) {
                TypeData& data = e->types[type];
                if (data.state.load() != LoadState::Ready) continue;
                if (type == static_cast<int>(DataType::StudioHwData)) callHost<void>(studioRender_, kStudioRenderUnloadModel, &data.block->hardware);
                if (type == static_cast<int>(DataType::VCollide) && !data.block->borrowed) callHost<void>(physics_, kPhysicsVCollideUnload, &data.block->collide);
            }
            entries_[handle].store(nullptr);
        }
    owned_.clear();
    byName_.clear();
    nextHandle_ = 0;
    errorFile_.clear();
    drainRetired(true);
    nameIds_.clear();   // no header is left that has numbers
    mergeScratch_.clear();
    for (auto& counter : sectionBytes_) counter.store(0);
}

// ---------------------------------------------------------------------------------------------
// Locks, counters, the frame

void MdlCache::beginLock() { lockDepth_.fetch_add(1); }

void MdlCache::endLock() {
    const bool released = lockDepth_.fetch_sub(1) == 1;
    ++frameCounter_[0];
    // The frame's eviction found a lock held; the end of the last lock is the first moment it can go ahead.
    if (released && onGameThread() && evictionDeferred_) enforceBudget();
}

void* MdlCache::lockStudioHdr(MdlHandle handle) {
    void* header = getStudioHdr(handle);
    if (header) entry(handle)->headerLocks.fetch_add(1);
    return header;
}

// Only a lock that was taken is given back: callers unlock unconditionally, also after a lock that found no header.
void MdlCache::unlockStudioHdr(MdlHandle handle) {
    Entry* e = entry(handle);
    if (!e) return;
    int locks = e->headerLocks.load();
    while (locks > 0 && !e->headerLocks.compare_exchange_weak(locks, locks - 1)) {
    }
}

int* MdlCache::getFrameUnlockCounterPtr(int type) {
    return &frameCounter_[type >= 0 && type <= kDataTypeCount ? type : 0];
}

void MdlCache::markFrame() {
    frame_.fetch_add(1, std::memory_order_relaxed);
    for (int& counter : frameCounter_) ++counter;
    finishSpentMs_ = 0.0;
    pump(false);
    advanceBuilds(mapLoading_ ? kMapLoadFinishBudgetMs : kFrameBuildBudgetMs);
    stepPrefetch();
    enforceBudget();
    drainRetired(false);
}

// The warm list of the map being loaded starts reading before the engine asks for its models; the engine's own
// requests during the load are recorded for the next one.
void MdlCache::beginMapLoad() {
    mapLoading_ = true;
    warm_.beginRecording();
    if (!warm_.hasMap()) return;
    for (std::string& name : warm_.read()) prefetchQueue_.push_back(std::move(name));
    stats_.prefetchRequested += prefetchQueue_.size();
}

void MdlCache::endMapLoad() {
    mapLoading_ = false;
    warm_.endRecording();
}

void MdlCache::markAsLoaded(MdlHandle) {}

bool MdlCache::isLoading(MdlHandle handle, int type) const {
    const Entry* e = entry(handle);
    if (!e || type < 0 || type >= kDataTypeCount || type == static_cast<int>(DataType::AnimBlock)) return false;
    return e->types[type].state.load(std::memory_order_acquire) == LoadState::Reading;
}

bool MdlCache::preloadModel(MdlHandle) { return false; }

bool MdlCache::isDataLoaded(MdlHandle handle, int type) {
    Entry* e = entry(handle);
    if (!e || type < 0 || type >= kDataTypeCount || type == static_cast<int>(DataType::AnimBlock)) return false;
    const LoadState state = e->types[type].state.load(std::memory_order_acquire);
    if (type == static_cast<int>(DataType::VCollide)) {
        // The stock entry flags a collision set as loaded once its load was attempted, whether or not a file was there
        // (the error model is never attempted). A set borrowed from an included model is not flagged (docs 10.4).
        if (state == LoadState::Failed) return !e->isErrorEntry();
        return state == LoadState::Ready && !e->types[type].block->borrowed;
    }
    return state == LoadState::Ready;
}

// ---------------------------------------------------------------------------------------------
// The slots that read other modules

// Measures what is loaded and loads nothing: false, with size 0, unless the collision set was loaded (the stock
// entry's flag), and the copies made for other scales are measured too (read from the stock DLL).
bool MdlCache::getVCollideSize(MdlHandle handle, int* size) {
    if (size) *size = 0;
    Entry* e = entry(handle);
    if (!e || !isDataLoaded(handle, static_cast<int>(DataType::VCollide))) return false;
    const TypeData& data = e->types[static_cast<int>(DataType::VCollide)];
    const auto measure = [&](const VCollideImage& set) {
        int total = 0;
        for (unsigned i = 0; i < set.solidCount(); ++i) total += callHost<int>(physics_, kPhysicsCollideSize, set.solids[i]);
        return total + set.descSize;   // the key values text
    };
    int total = 0;
    if (data.state.load() == LoadState::Ready) total += measure(data.block->collide);
    if (e->scaled) total += e->scaled->measure([&](const VCollideImage& set) { return measure(set); });
    if (size) *size = total;
    return true;
}

int MdlCache::dxSupportLevel() const { return callHost<int>(hardwareConfig_, kHardwareConfigDxSupportLevel); }

}   // namespace g64dc
