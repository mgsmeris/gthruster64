// Handles, names, headers, virtual models, flushes, locks and the small slots of MDLCache004.
// The load state machines are in loaders.cpp.
#include "mdl_cache.h"

#include "studio_convert.h"
#include "../fs/report.h"

#include <algorithm>
#include <cstring>

namespace g64dc {
namespace {

constexpr const char* kErrorModelName = "models/error.mdl";
constexpr size_t kMaxHandles = 0xFFFF;
constexpr int kRetireFrames = 2;   // a block is freed once the frame counter advanced this often since it was unloaded

// IStudioRender and IPhysicsCollision slots the cache calls (docs/gmod-datacache.md 3.4).
constexpr int kStudioRenderUnloadModel = 11;
constexpr int kPhysicsCollideSize = 17;
constexpr int kPhysicsVCollideUnload = 37;
constexpr int kHardwareConfigDxSupportLevel = 32;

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

}   // namespace

MdlCache& modelCache() {
    static MdlCache cache;
    return cache;
}

// ---------------------------------------------------------------------------------------------
// IAppSystem

bool MdlCache::connect(FactoryFn factory) {
    if (!factory) return false;
    fs_.attach(factory("VFileSystem022", nullptr));
    studioRender_ = factory("VStudioRender025", nullptr);
    physics_ = factory("VPhysicsCollision007", nullptr);
    hardwareConfig_ = factory("MaterialSystemHardwareConfig012", nullptr);
    cvars().registerAll(factory("VEngineCvar004", nullptr));
    return studioRender_ && physics_ && hardwareConfig_ && factory("VMaterialSystem080", nullptr);
}

void MdlCache::disconnect() {
    cvars().unregisterAll();
    fs_.attach(nullptr);
    studioRender_ = physics_ = hardwareConfig_ = nullptr;
}

int MdlCache::init() {
    gameThread_ = std::this_thread::get_id();
    if (!entries_) entries_ = std::make_unique<std::atomic<Entry*>[]>(kMaxHandles);
    loadCoreModule();
    return 1;   // INIT_OK
}

void MdlCache::shutdown() {
    shuttingDown_ = true;
    finishAllPending();
    destroyEntries();
    shuttingDown_ = false;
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
        addRef(found->second);
        return found->second;
    }
    if (nextHandle_ == kInvalidMdlHandle) return kInvalidMdlHandle;
    const MdlHandle handle = nextHandle_++;
    Entry& e = owned_.emplace_back();
    e.name = fixed;
    e.refs = 1;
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
    TypeData& header = e.types[static_cast<int>(DataType::StudioHdr)];
    FsControl control = nullptr;
    void* data = nullptr;
    int size = 0;
    bool read = fs_.read(e.name.c_str(), 0, 0, true, 0, nullptr, nullptr, &control) >= g64fs::AsyncStatus::Ok && control &&
                fs_.result(control, &data, &size) == g64fs::AsyncStatus::Ok && data && size > 0;
    ++stats_.headerReads;
    std::vector<uint8_t> image;
    HeaderError error = HeaderError::Truncated;
    if (read) {
        stats_.headerBytes += static_cast<uint64_t>(size);
        error = buildStudioHeaderImage(static_cast<const uint8_t*>(data), static_cast<size_t>(size), handle, image);
        if (error == HeaderError::NotAStudioFile) g64fs::report("Model %s not a .MDL format file!\n", e.name.c_str());
    }
    if (data) fs_.freeBuffer(data);
    if (control) fs_.release(control);
    if (error == HeaderError::None && publishHeader(handle, e, std::move(image))) return;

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
        FsControl control = nullptr;
        void* data = nullptr;
        int size = 0;
        if (fs_.read(kErrorModelName, 0, 0, true, 0, nullptr, nullptr, &control) >= g64fs::AsyncStatus::Ok && control &&
            fs_.result(control, &data, &size) == g64fs::AsyncStatus::Ok && data && size > 0)
            errorFile_.assign(static_cast<uint8_t*>(data), static_cast<uint8_t*>(data) + size);
        if (data) fs_.freeBuffer(data);
        if (control) fs_.release(control);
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
    e.animBlockCount = std::max(view.i32(hdr::NumAnimBlocks), 0);
    e.animBlocks = std::make_unique<TypeData[]>(static_cast<size_t>(e.animBlockCount));
    account(DataType::StudioHdr, static_cast<int64_t>(block->bytes.size()));
    const void* pointer = block->bytes.data();
    header.block = std::move(block);
    header.published.store(pointer, std::memory_order_release);
    header.state.store(LoadState::Ready, std::memory_order_release);
    notify(DataType::StudioHdr, handle, true);
    if (view.i32(hdr::NumIncludeModels) > 0) buildVirtualModel(handle, e);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Virtual models

void MdlCache::buildVirtualModel(MdlHandle handle, Entry& e) {
    TypeData& header = e.types[static_cast<int>(DataType::StudioHdr)];
    TypeData& virtualModel = e.types[static_cast<int>(DataType::VirtualModel)];
    const IncludeResolver resolve = [this](const char* includeName) {
        IncludedModel included;
        included.handle = findMdl(includeName);
        if (Entry* includedEntry = entry(included.handle)) includedEntry->included = true;
        void* includeHeader = getStudioHdr(included.handle);
        Entry* includeEntry = entry(included.handle);
        if (includeHeader && includeEntry) {
            included.header = static_cast<uint8_t*>(includeHeader);
            included.headerSize = includeEntry->types[static_cast<int>(DataType::StudioHdr)].block->bytes.size();
        }
        return included;
    };
    Block* headerBlock = header.block.get();
    auto block = std::make_unique<Block>();
    block->virtualModel = VirtualModel::build(handle, headerBlock->bytes.data(), headerBlock->bytes.size(), resolve);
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
    const Block& header = *e->types[static_cast<int>(DataType::StudioHdr)].block;
    e->localAutoplay = localAutoplaySequences(header.bytes.data(), header.bytes.size());
    if (list) *list = e->localAutoplay.data();
    return static_cast<int>(e->localAutoplay.size());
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

size_t MdlCache::bytesInUse(DataType section) const {
    const int index = section == DataType::AnimBlock ? 2 : section == DataType::StudioHwData ? 1 : 0;
    return static_cast<size_t>(std::max<int64_t>(sectionBytes_[index].load(std::memory_order_relaxed), 0));
}

void MdlCache::retire(std::unique_ptr<Block> block) {
    if (block) retired_.push_back({std::move(block), frame_});
}

void MdlCache::drainRetired(bool all) {
    if (!all && lockDepth_.load() != 0) return;
    const auto expired = [&](const Retired& r) { return all || frame_ - r.frame >= kRetireFrames; };
    retired_.erase(std::remove_if(retired_.begin(), retired_.end(), expired), retired_.end());
}

void MdlCache::unloadType(MdlHandle handle, Entry& e, DataType type, bool notifyUnload) {
    TypeData& data = e.types[static_cast<int>(type)];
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
    case DataType::VCollide:
        callHost<void>(physics_, kPhysicsVCollideUnload, &block->collide);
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
    account(type, -static_cast<int64_t>(block->bytes.size()));
    retire(std::move(data.block));
}

void MdlCache::flushHandle(MdlHandle handle, int flags) {
    Entry* e = entry(handle);
    if (!e) return;
    const uint32_t mask = static_cast<uint32_t>(flags);
    if (mask & kFlushStudioHwData) unloadType(handle, *e, DataType::StudioHwData, true);
    if (mask & kFlushVCollide) unloadType(handle, *e, DataType::VCollide, true);
    if (mask & kFlushVertexes) unloadType(handle, *e, DataType::Vertexes, false);
    if (mask & kFlushAnimBlock) {
        for (int i = 0; i < e->animBlockCount; ++i) {
            TypeData& block = e->animBlocks[static_cast<size_t>(i)];
            cancelJob(block);
            if (block.state.load() == LoadState::Ready) {
                account(DataType::AnimBlock, -static_cast<int64_t>(block.block->bytes.size()));
                block.published.store(nullptr, std::memory_order_release);
                retire(std::move(block.block));
            }
            block.state.store(LoadState::Absent);
        }
    }
    if (mask & kFlushVirtualModel) unloadType(handle, *e, DataType::VirtualModel, false);
    if (mask & kFlushAutoplay) e->localAutoplay.clear();
    if (mask & kFlushStudioHdr) {
        unloadType(handle, *e, DataType::VirtualModel, false);
        unloadType(handle, *e, DataType::StudioHdr, false);
        e->animBlocks.reset();
        e->animBlockCount = 0;
    }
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
            for (int type = 0; type < kDataTypeCount; ++type) {
                TypeData& data = e->types[type];
                if (data.state.load() != LoadState::Ready) continue;
                if (type == static_cast<int>(DataType::StudioHwData)) callHost<void>(studioRender_, kStudioRenderUnloadModel, &data.block->hardware);
                if (type == static_cast<int>(DataType::VCollide)) callHost<void>(physics_, kPhysicsVCollideUnload, &data.block->collide);
            }
            entries_[handle].store(nullptr);
        }
    owned_.clear();
    byName_.clear();
    nextHandle_ = 0;
    errorFile_.clear();
    drainRetired(true);
    for (auto& counter : sectionBytes_) counter.store(0);
}

// ---------------------------------------------------------------------------------------------
// Locks, counters, the frame

void MdlCache::beginLock() { lockDepth_.fetch_add(1); }

void MdlCache::endLock() {
    lockDepth_.fetch_sub(1);
    ++frameCounter_[0];
}

void* MdlCache::lockStudioHdr(MdlHandle handle) {
    void* header = getStudioHdr(handle);
    if (header) lockDepth_.fetch_add(1);
    return header;
}

void MdlCache::unlockStudioHdr(MdlHandle handle) {
    if (entry(handle)) lockDepth_.fetch_sub(1);
}

int* MdlCache::getFrameUnlockCounterPtr(int type) {
    return &frameCounter_[type >= 0 && type <= kDataTypeCount ? type : 0];
}

void MdlCache::markFrame() {
    ++frame_;
    for (int& counter : frameCounter_) ++counter;
    pump(false);
    drainRetired(false);
}

void MdlCache::markAsLoaded(MdlHandle) {}

bool MdlCache::preloadModel(MdlHandle) { return false; }

bool MdlCache::isDataLoaded(MdlHandle handle, int type) {
    Entry* e = entry(handle);
    if (!e || type < 0 || type >= kDataTypeCount || type == static_cast<int>(DataType::AnimBlock)) return false;
    if (type == static_cast<int>(DataType::VCollide) && e->included) return true;
    return e->types[type].state.load(std::memory_order_acquire) == LoadState::Ready;
}

// ---------------------------------------------------------------------------------------------
// The slots that read other modules

bool MdlCache::getVCollideSize(MdlHandle handle, int* size) {
    if (size) *size = 0;
    const auto* collide = static_cast<const VCollideImage*>(getVCollideEx(handle, true, 1.0f));
    Entry* e = entry(handle);
    if (!collide) return e && !e->errorModel && e->name != kErrorModelName;   // a model without a collision set measures 0
    int total = 0;
    for (unsigned i = 0; i < collide->solidCount(); ++i) total += callHost<int>(physics_, kPhysicsCollideSize, collide->solids[i]);
    total += collide->descSize;   // the key values text
    if (size) *size = total;
    return true;
}

int MdlCache::dxSupportLevel() const { return callHost<int>(hardwareConfig_, kHardwareConfigDxSupportLevel); }

}   // namespace g64dc
