// The per-type load state machines of MDLCache004 (docs/datacache-rewrite.md 2.3): the vertex file (.vvd), the
// hardware mesh (.vtx), the collision set (.phy) and animation blocks (.ani).
//
//   game thread:   requestData   issues the read through the file system, with a completion callback
//   read thread:   readCallback  the first of two arrivals
//   game thread:   (requestData) the second arrival, once the read call returned and the control is stored
//   either arrival that comes second submits the decode job to g64core (or runs it inline without a core)
//   worker:        decodeEntry   result of the read, LZMA, validation, vertex flattening; queues the job
//   game thread:   pump          finish step (studio renderer, physics, notification) and publication
#include "lzma.h"
#include "mdl_cache.h"
#include "vvd_fixup.h"
#include "../fs/report.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace g64dc {

struct LoadJob {
    MdlCache* cache = nullptr;
    MdlHandle handle = kInvalidMdlHandle;
    DataType type = DataType::StudioHdr;
    int blockIndex = 0;
    std::string path;
    std::string modelName;
    int offset = 0;
    int bytes = 0;
    bool urgent = false;
    int32_t checksum = 0;
    int rootLod = 0;
    bool withTangents = false;

    std::atomic<int> arrivals{0};   // 1: the callback ran, 2: the control is stored too; the second one decodes
    std::atomic<bool> submitted{false};   // the decode is queued (or has run): `done` is meaningful from here on
    std::atomic<bool> cancelled{false};
    FsControl control = nullptr;
    g64fs::AsyncStatus readStatus = g64fs::AsyncStatus::Failure;
    G64Counter done = {};

    std::vector<uint8_t> result;
    bool ok = false;
};

namespace {

constexpr size_t kMaxDecodedBytes = size_t{1} << 30;
constexpr int kReadWaitMilliseconds = 10000;
constexpr double kFrameFinishBudgetMs = 1.0;
constexpr double kMapLoadFinishBudgetMs = 4.0;
constexpr int kDxSupportLevelHardwareMesh90 = 90;
constexpr int kDxSupportLevelHardwareMesh80 = 80;
constexpr int kDxSupportLevelTangents = 79;
constexpr int kStudioRenderLoadModel = 10;
constexpr int kPhysicsVCollideLoad = 36;
constexpr uint32_t kPhyHeaderSize = 16;

// The file name a model's side file is read from: the model's name with its extension replaced.
std::string sideFile(const std::string& modelName, const char* extension) {
    const size_t slash = modelName.find_last_of('/');
    const size_t dot = modelName.find_last_of('.');
    const size_t end = (dot != std::string::npos && (slash == std::string::npos || dot > slash)) ? dot : modelName.size();
    return modelName.substr(0, end) + extension;
}

// LZMA output, or the input itself when it is not compressed. False (after a report) when the stream is bad.
bool inflate(const uint8_t* in, size_t size, std::vector<uint8_t>& storage, const uint8_t*& out, size_t& outSize) {
    const LzmaResult result = lzmaDecompress(in, size, kMaxDecodedBytes, storage);
    if (result == LzmaResult::NotCompressed) {
        out = in;
        outSize = size;
        return true;
    }
    if (result != LzmaResult::Ok) {
        g64fs::report("LZMA Decompression failed (%i)\n", static_cast<int>(result));
        return false;
    }
    out = storage.data();
    outSize = storage.size();
    return true;
}

double nowMilliseconds() {
    static const double ticksPerMs = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart) / 1000.0; }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / ticksPerMs;
}

}   // namespace

// ---------------------------------------------------------------------------------------------
// The core module

bool MdlCache::loadCoreModule() {
    core_ = nullptr;
    wchar_t mode[8] = {};
    if (GetEnvironmentVariableW(L"G64_DC_MODE", mode, 8) && mode[0] == L'0') return false;   // forced synchronous, for tests

    HMODULE module = GetModuleHandleW(L"gthruster64_core.dll");
    if (!module) {
        HMODULE self = nullptr;
        wchar_t path[MAX_PATH] = {};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&modelCache), &self) ||
            !GetModuleFileNameW(self, path, MAX_PATH))
            return false;
        wchar_t* slash = wcsrchr(path, L'\\');
        if (!slash) return false;
        const std::wstring directory(path, slash + 1);
        for (const wchar_t* relative : {L"gthruster64_core.dll", L"..\\gthruster64_core.dll"}) {
            module = LoadLibraryW((directory + relative).c_str());
            if (module) break;
        }
    }
    const auto get = module ? reinterpret_cast<G64CoreGetFn>(GetProcAddress(module, "G64CoreGet")) : nullptr;
    core_ = get ? get() : nullptr;
    return core_ != nullptr;
}

// ---------------------------------------------------------------------------------------------
// Settings

bool MdlCache::getAsyncLoad(int type) {
    switch (type) {
    case static_cast<int>(DataType::StudioHwData):
    case static_cast<int>(DataType::Vertexes): return cvars().getInt(Cvar::LoadMeshAsync) != 0;
    case static_cast<int>(DataType::VCollide): return cvars().getInt(Cvar::LoadVCollideAsync) != 0;
    case static_cast<int>(DataType::AnimBlock): return cvars().getInt(Cvar::LoadAnimsAsync) != 0;
    default: return false;
    }
}

bool MdlCache::setAsyncLoad(int type, bool async) {
    const bool before = getAsyncLoad(type);
    const int value = async ? 1 : 0;
    switch (type) {
    case static_cast<int>(DataType::StudioHwData):
    case static_cast<int>(DataType::Vertexes): cvars().setInt(Cvar::LoadMeshAsync, value); break;
    case static_cast<int>(DataType::VCollide): cvars().setInt(Cvar::LoadVCollideAsync, value); break;
    case static_cast<int>(DataType::AnimBlock): cvars().setInt(Cvar::LoadAnimsAsync, value); break;
    default: break;
    }
    return before;
}

bool MdlCache::asyncFor(DataType type) const {
    return core_ != nullptr && const_cast<MdlCache*>(this)->getAsyncLoad(static_cast<int>(type));
}

TypeData& MdlCache::typeData(Entry& e, DataType type, int blockIndex) const {
    return type == DataType::AnimBlock ? e.animBlocks[static_cast<size_t>(blockIndex)] : e.types[static_cast<int>(type)];
}

// ---------------------------------------------------------------------------------------------
// Requesting

void MdlCache::requestData(MdlHandle handle, Entry& e, DataType type, int blockIndex) {
    TypeData& data = typeData(e, type, blockIndex);
    const Block* header = e.types[static_cast<int>(DataType::StudioHdr)].block.get();
    if (!header) {
        data.state.store(LoadState::Failed);
        return;
    }
    const ByteView view(header->bytes.data(), header->bytes.size());
    const std::string modelName = e.errorModel ? "models/error.mdl" : e.name;

    auto job = std::make_unique<LoadJob>();
    job->cache = this;
    job->handle = handle;
    job->type = type;
    job->blockIndex = blockIndex;
    job->modelName = modelName;
    job->checksum = view.i32(hdr::Checksum);
    job->rootLod = view.u8(hdr::RootLod);
    const int dxLevel = dxSupportLevel();
    job->withTangents = dxLevel > kDxSupportLevelTangents;
    job->urgent = !asyncFor(type);

    switch (type) {
    case DataType::Vertexes: job->path = sideFile(modelName, ".vvd"); break;
    case DataType::StudioHwData:
        job->path = sideFile(modelName, dxLevel >= kDxSupportLevelHardwareMesh90 ? ".dx90.vtx" : dxLevel >= kDxSupportLevelHardwareMesh80 ? ".dx80.vtx" : ".sw.vtx");
        break;
    case DataType::VCollide: job->path = sideFile(modelName, ".phy"); break;
    case DataType::AnimBlock: {
        const size_t table = static_cast<size_t>(view.i32(hdr::AnimBlockIndex)) + static_cast<size_t>(blockIndex) * stride::AnimBlock;
        const int start = view.i32(table + field::AnimBlockDataStart), end = view.i32(table + field::AnimBlockDataEnd);
        const int nameOffset = view.i32(hdr::AnimBlockNameIndex);
        if (start < 0 || end <= start || nameOffset <= 0 || !view.contains(static_cast<size_t>(nameOffset), 1)) {
            data.state.store(LoadState::Failed);
            return;
        }
        job->path = reinterpret_cast<const char*>(view.data()) + nameOffset;
        job->offset = start;
        job->bytes = end - start;
        break;
    }
    default:
        data.state.store(LoadState::Failed);
        return;
    }

    LoadJob* raw = job.release();
    ++stats_.jobsSubmitted;
    active_.push_back(raw);
    data.job = raw;
    data.state.store(LoadState::Reading, std::memory_order_release);
    fs_.read(raw->path.c_str(), raw->offset, raw->bytes, !asyncFor(type), raw->urgent ? 2 : 1, &MdlCache::readCallback, raw, &raw->control);
    if (!raw->control) {   // the request was not accepted: no callback will come
        raw->ok = false;
        raw->arrivals.store(2);
        std::lock_guard<std::mutex> lock(completedMutex_);
        completed_.push_back(raw);
        return;
    }
    if (raw->arrivals.fetch_add(1) == 1) startDecode(raw);
}

void MdlCache::readCallback(const g64fs::FileAsyncRequest& request, int, g64fs::AsyncStatus status) {
    LoadJob* job = static_cast<LoadJob*>(request.context);
    job->readStatus = status;
    if (job->arrivals.fetch_add(1) == 1) job->cache->startDecode(job);
}

void MdlCache::startDecode(LoadJob* job) {
    if (core_) core_->Submit(&MdlCache::decodeEntry, job, job->urgent ? G64_FRAME : G64_LOAD, &job->done);
    else decodeEntry(job);
    job->submitted.store(true, std::memory_order_release);
}

// ---------------------------------------------------------------------------------------------
// Decoding (worker thread, or the caller's without a core)

void MdlCache::decodeEntry(void* context) {
    LoadJob* job = static_cast<LoadJob*>(context);
    MdlCache& cache = *job->cache;
    void* data = nullptr;
    int size = 0;
    // The read's callback runs just before the request records its final status: wait out that gap.
    g64fs::AsyncStatus got = job->cancelled.load() ? g64fs::AsyncStatus::Failure : cache.fs_.result(job->control, &data, &size);
    if (got == g64fs::AsyncStatus::Pending || got == g64fs::AsyncStatus::InProgress) {
        cache.fs_.finish(job->control);
        got = cache.fs_.result(job->control, &data, &size);
    }
    if (got == g64fs::AsyncStatus::Ok && data && size > 0) {
        std::vector<uint8_t> storage;
        const uint8_t* bytes = nullptr;
        size_t count = 0;
        const char* name = job->modelName.c_str();
        bool good = inflate(static_cast<const uint8_t*>(data), static_cast<size_t>(size), storage, bytes, count);
        if (good) {
            switch (job->type) {
            case DataType::Vertexes: {
                const VertexFileError error = flattenVertexFile(bytes, count, job->checksum, job->rootLod, job->withTangents, job->result);
                if (error != VertexFileError::None) g64fs::report("Error Vertex File for '%s' (%d)\n", name, static_cast<int>(error));
                good = error == VertexFileError::None;
                break;
            }
            case DataType::StudioHwData: {
                const ByteView view(bytes, count);
                good = count >= vtx::VerifySize && view.i32(vtx::Version) == kVtxVersion;
                if (good && view.i32(vtx::Checksum) != job->checksum) {
                    g64fs::report("Model %s has mismatched .vvd + .vtx files!\n", name);
                    good = false;
                }
                if (good) job->result.assign(bytes, bytes + count);
                break;
            }
            case DataType::VCollide: {
                const ByteView view(bytes, count);
                good = count >= kPhyHeaderSize && view.u32(phy::HeaderSize) >= kPhyHeaderSize && view.u32(phy::HeaderSize) <= count && view.i32(phy::SolidCount) > 0;
                if (good) job->result.assign(bytes, bytes + count);
                break;
            }
            default:
                job->result.assign(bytes, bytes + count);
                break;
            }
        }
        job->ok = good;
    }
    if (data) cache.fs_.freeBuffer(data);
    std::lock_guard<std::mutex> lock(cache.completedMutex_);
    cache.completed_.push_back(job);
}

// ---------------------------------------------------------------------------------------------
// Finishing (game thread)

bool MdlCache::canFinish(const Entry& e, DataType type) const {
    // The hardware mesh is built from the vertex file; its notification precedes the collision set's.
    if (type == DataType::StudioHwData) return e.types[static_cast<int>(DataType::Vertexes)].state.load() != LoadState::Reading;
    if (type == DataType::VCollide) return e.types[static_cast<int>(DataType::StudioHwData)].state.load() != LoadState::Reading;
    return true;
}

bool MdlCache::finishJob(LoadJob* job) {
    Entry* e = entry(job->handle);
    const bool blockGone = job->type == DataType::AnimBlock && job->blockIndex >= e->animBlockCount;   // its header was flushed
    if (blockGone || job->cancelled.load() || typeData(*e, job->type, job->blockIndex).job != job) {
        ++stats_.jobsCancelled;
        freeJob(job);
        return true;
    }
    if (!canFinish(*e, job->type)) return false;
    settle(job->handle, *e, job);
    freeJob(job);
    ++stats_.finished;
    return true;
}

void MdlCache::settle(MdlHandle handle, Entry& e, LoadJob* job) {
    TypeData& data = typeData(e, job->type, job->blockIndex);
    data.job = nullptr;
    auto block = std::make_unique<Block>();
    bool ok = job->ok;
    if (!ok) ++stats_.jobsFailed;

    switch (job->type) {
    case DataType::Vertexes:
    case DataType::AnimBlock:
        if (ok) block->bytes = std::move(job->result);
        break;
    case DataType::StudioHwData:
        // Hardware data is built from the vertex file the renderer asks CacheVertexData for.
        ok = ok && e.types[static_cast<int>(DataType::Vertexes)].state.load() == LoadState::Ready;
        if (ok) {
            const Block* header = e.types[static_cast<int>(DataType::StudioHdr)].block.get();
            callHost<void>(studioRender_, kStudioRenderLoadModel, header->bytes.data(), job->result.data(), &block->hardware);
            ok = block->hardware.numLods > block->hardware.rootLod + 1;   // the stock cache refuses a model with a single level
        }
        break;
    case DataType::VCollide:
        if (ok) {
            const ByteView view(job->result.data(), job->result.size());
            const uint32_t headerSize = view.u32(phy::HeaderSize);
            callHost<void>(physics_, kPhysicsVCollideLoad, &block->collide, view.i32(phy::SolidCount),
                           reinterpret_cast<const char*>(job->result.data()) + headerSize, static_cast<int>(job->result.size() - headerSize), false);
        }
        break;
    default:
        break;
    }

    if (ok) {
        const void* published = job->type == DataType::StudioHwData ? static_cast<const void*>(&block->hardware)
                                : job->type == DataType::VCollide   ? static_cast<const void*>(&block->collide)
                                                                    : static_cast<const void*>(block->bytes.data());
        account(job->type, static_cast<int64_t>(block->bytes.size()));
        data.block = std::move(block);
        data.published.store(published, std::memory_order_release);
        data.state.store(LoadState::Ready, std::memory_order_release);
    } else {
        data.state.store(LoadState::Failed, std::memory_order_release);
    }
    // The hardware mesh is announced whenever the vertex file loaded, whether or not the mesh could be built; the
    // collision set only when it was.
    const bool vertexesLoaded = e.types[static_cast<int>(DataType::Vertexes)].state.load() == LoadState::Ready;
    if ((job->type == DataType::StudioHwData && vertexesLoaded) || (job->type == DataType::VCollide && ok)) notify(job->type, handle, true);
}

void MdlCache::freeJob(LoadJob* job) {
    if (core_) core_->Wait(&job->done, G64_FRAME);   // the worker may still be leaving decodeEntry
    if (job->control) fs_.release(job->control);
    active_.erase(std::remove(active_.begin(), active_.end(), job), active_.end());
    delete job;
}

void MdlCache::cancelJob(TypeData& data) {
    LoadJob* job = data.job;
    if (!job) return;
    job->cancelled.store(true);
    // The read is not aborted: the stock file system never calls back for an aborted read, and the job must live until it does.
    // The read completes, the decode is skipped, and the job is freed with the others.
    data.job = nullptr;
    data.state.store(LoadState::Absent);
}

void MdlCache::pump(bool block) {
    if (!onGameThread()) return;
    std::vector<LoadJob*> batch;
    batch.swap(deferred_);
    {
        std::lock_guard<std::mutex> lock(completedMutex_);
        batch.insert(batch.end(), completed_.begin(), completed_.end());
        completed_.clear();
    }
    const double budget = mapLoading_ ? kMapLoadFinishBudgetMs : kFrameFinishBudgetMs;
    const double start = nowMilliseconds();
    // A job that has to wait for another type's job goes round again after the others have settled.
    for (size_t pass = 0; !batch.empty() && pass < 3; ++pass) {
        std::vector<LoadJob*> waiting;
        for (LoadJob* job : batch) {
            if ((!block && nowMilliseconds() - start > budget) || !finishJob(job)) waiting.push_back(job);
        }
        const bool progress = waiting.size() < batch.size();
        batch.swap(waiting);
        if (!progress) break;
    }
    deferred_.insert(deferred_.end(), batch.begin(), batch.end());
}

// ---------------------------------------------------------------------------------------------
// Waiting

void MdlCache::waitFor(LoadJob* job) {
    ++stats_.waits;
    if (job->control) fs_.finish(job->control);   // the read is done; its callback may still be on its way
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kReadWaitMilliseconds);
    while (!job->submitted.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() > deadline) {
            if (job->arrivals.exchange(2) < 2) {
                g64fs::report("datacache: no completion for %s\n", job->path.c_str());
                job->submitted.store(true);
                job->ok = false;
                std::lock_guard<std::mutex> lock(completedMutex_);
                completed_.push_back(job);
            }
            break;
        }
        std::this_thread::yield();
    }
    if (core_) core_->Wait(&job->done, G64_FRAME);
}

void MdlCache::finishAllPending() {
    for (int round = 0; !active_.empty() && round < 1000; ++round) {
        const std::vector<LoadJob*> jobs = active_;
        for (LoadJob* job : jobs) waitFor(job);
        pump(true);
    }
}

void MdlCache::finishPendingLoads() {
    if (onGameThread()) finishAllPending();
}

// ---------------------------------------------------------------------------------------------
// Getters

const void* MdlCache::getData(MdlHandle handle, DataType type, int blockIndex, bool wait) {
    Entry* e = entry(handle);
    if (!e) return nullptr;
    if (type == DataType::AnimBlock && (blockIndex < 0 || blockIndex >= e->animBlockCount)) {
        if (!getStudioHdr(handle) || blockIndex < 0 || blockIndex >= e->animBlockCount) return nullptr;
    }
    const auto fast = [&](TypeData& data) -> const void* {
        return data.state.load(std::memory_order_acquire) == LoadState::Ready ? data.published.load(std::memory_order_acquire) : nullptr;
    };
    if (type != DataType::AnimBlock) {
        if (const void* ready = fast(e->types[static_cast<int>(type)])) return ready;
    } else if (const void* ready = fast(e->animBlocks[static_cast<size_t>(blockIndex)])) {
        return ready;
    }
    if (!onGameThread() || !getStudioHdr(handle)) return nullptr;
    if (type == DataType::AnimBlock && (blockIndex < 0 || blockIndex >= e->animBlockCount)) return nullptr;

    pump(false);
    TypeData& data = typeData(*e, type, blockIndex);
    if (data.state.load() == LoadState::Absent) {
        if (type == DataType::StudioHwData && e->types[static_cast<int>(DataType::Vertexes)].state.load() == LoadState::Absent)
            requestData(handle, *e, DataType::Vertexes, 0);
        requestData(handle, *e, type, blockIndex);
    }
    while ((wait || !asyncFor(type)) && data.state.load() == LoadState::Reading) {
        if (LoadJob* job = data.job) waitFor(job);
        if (type == DataType::StudioHwData && e->types[static_cast<int>(DataType::Vertexes)].job) waitFor(e->types[static_cast<int>(DataType::Vertexes)].job);
        if (type == DataType::VCollide && e->types[static_cast<int>(DataType::StudioHwData)].job) waitFor(e->types[static_cast<int>(DataType::StudioHwData)].job);
        pump(true);
    }
    return fast(data);
}

void* MdlCache::getVertexData(MdlHandle handle) { return const_cast<void*>(getData(handle, DataType::Vertexes, 0, false)); }
void* MdlCache::getHardwareData(MdlHandle handle) { return const_cast<void*>(getData(handle, DataType::StudioHwData, 0, false)); }
void* MdlCache::getAnimBlock(MdlHandle handle, int block) { return const_cast<void*>(getData(handle, DataType::AnimBlock, block, false)); }

void* MdlCache::getVCollideEx(MdlHandle handle, bool synchronous, float) {
    return const_cast<void*>(getData(handle, DataType::VCollide, 0, synchronous));
}

void MdlCache::requestEverything(MdlHandle handle) {
    getData(handle, DataType::Vertexes, 0, false);
    getData(handle, DataType::StudioHwData, 0, false);
    getData(handle, DataType::VCollide, 0, false);
}

void MdlCache::touchAllData(MdlHandle handle) {
    if (!getStudioHdr(handle)) return;
    requestEverything(handle);
}

// ---------------------------------------------------------------------------------------------
// VStudioDataCache005

void* MdlCache::cacheVertexData(const void* studioHdr) {
    if (!studioHdr) return nullptr;
    const ByteView view(studioHdr, hdr::Size);
    const int32_t hdr2 = view.i32(hdr::Studiohdr2Index);
    uint64_t handle = kInvalidMdlHandle;
    if (hdr2 > 0) std::memcpy(&handle, static_cast<const uint8_t*>(studioHdr) + hdr2 + hdr2::CacheHandle, sizeof handle);
    if (handle >= kInvalidMdlHandle) return nullptr;
    return const_cast<void*>(getData(static_cast<MdlHandle>(handle), DataType::Vertexes, 0, true));
}

bool MdlCache::verifyHeaders(const void* studioHdr) {
    if (!studioHdr) return false;
    const ByteView view(studioHdr, hdr::Size);
    const int32_t hdr2 = view.i32(hdr::Studiohdr2Index);
    uint64_t handle = kInvalidMdlHandle;
    if (hdr2 > 0) std::memcpy(&handle, static_cast<const uint8_t*>(studioHdr) + hdr2 + hdr2::CacheHandle, sizeof handle);
    Entry* e = handle < kInvalidMdlHandle ? entry(static_cast<MdlHandle>(handle)) : nullptr;
    if (!e) return false;
    const std::string modelName = e->errorModel ? "models/error.mdl" : e->name;
    const int checksum = view.i32(hdr::Checksum);

    // Reads the first bytes of a side file; its checksum must be the model's. A file that is missing or
    // compressed is not verified here.
    const auto matches = [&](const std::string& path, int bytes, size_t checksumOffset) {
        FsControl control = nullptr;
        void* data = nullptr;
        int size = 0;
        bool same = true;
        if (fs_.read(path.c_str(), 0, bytes, true, 0, nullptr, nullptr, &control) >= g64fs::AsyncStatus::Ok && control &&
            fs_.result(control, &data, &size) == g64fs::AsyncStatus::Ok && data && size >= bytes && !isLzmaContainer(static_cast<const uint8_t*>(data), static_cast<size_t>(size)))
            same = ByteView(data, static_cast<size_t>(size)).i32(checksumOffset) == checksum;
        if (data) fs_.freeBuffer(data);
        if (control) fs_.release(control);
        return same;
    };
    const int dxLevel = dxSupportLevel();
    const char* vtxExtension = dxLevel >= kDxSupportLevelHardwareMesh90 ? ".dx90.vtx" : dxLevel >= kDxSupportLevelHardwareMesh80 ? ".dx80.vtx" : ".sw.vtx";
    if (!matches(sideFile(modelName, ".vvd"), static_cast<int>(vvd::HeaderSize), vvd::Checksum) ||
        !matches(sideFile(modelName, vtxExtension), static_cast<int>(vtx::VerifySize), vtx::Checksum)) {
        g64fs::report("Model %s has mismatched .vvd + .vtx files!\n", modelName.c_str());
        return false;
    }
    return true;
}

}   // namespace g64dc
