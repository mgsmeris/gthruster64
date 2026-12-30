// The per-type load state machines of MDLCache004 (docs/datacache-rewrite.md 2.3): the vertex file (.vvd), the
// hardware mesh (.vtx), the collision set (.phy) and animation blocks (.ani).
//
//   game thread:   requestData   submits the read to g64stream.dll with decodeEntry as its decode stage
//   stream:        reads the file by priority; the decode runs as a core job (inline for a read the caller waits for)
//   worker:        decodeEntry   result of the read, LZMA, validation, vertex flattening; queues the job
//   game thread:   pump          finish step (studio renderer, physics, notification) and publication; a mesh goes to the
//                                studio renderer's workers here and is published by advanceBuilds
#include "load_job.h"
#include "lzma.h"
#include "mdl_cache.h"
#include "vvd_fixup.h"
#include "../fs/report.h"

#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <utility>

namespace g64dc {

namespace {

constexpr size_t kMaxDecodedBytes = size_t{1} << 30;
constexpr int kBuildWaitMilliseconds = 10000;       // the files of a model or an include walk that has not finished by then is given up
constexpr int kMeshWaitMilliseconds = 3600000;      // the wait for a mesh that is being built ends when the build does, as in LoadModel
constexpr int kMapLoadMeshWaitMilliseconds = 60000; // a map load's ends sooner: no build takes that long unless the waiting itself holds it up
constexpr int kFinishAllMilliseconds = 60000;
constexpr double kFrameFinishBudgetMs = 1.0;
constexpr double kMapLoadBuildPauseMs = 2.0;         // between two rounds over the builds during a map load, whose getters call thousands of times
constexpr int kLongBuildFrames = 60;                 // a mesh that took longer to appear in play is counted for the log
constexpr double kLateMeshLogIntervalMs = 30000.0;   // the late meshes of a backlog that does not end get a line this often
constexpr uint64_t kWholeStep = ext::kFinishAndWait - 1;   // a budget without a limit that still waits for no material
constexpr int kDxSupportLevelHardwareMesh90 = 90;
constexpr int kDxSupportLevelHardwareMesh80 = 80;
constexpr int kDxSupportLevelTangents = 79;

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

double ticksPerMillisecond() {
    static const double ticksPerMs = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart) / 1000.0; }();
    return ticksPerMs;
}

constexpr double kNoDeadline = std::numeric_limits<double>::infinity();

// The checks the stock loader makes on a .phy before the physics module reads it (datacache 104B8 to 10543), with the lines it
// prints, and one it does not make: every solid lies inside the file. The physics module walks the solids by their size fields
// and never looks at the end of the buffer.
bool collisionFileLoads(const uint8_t* bytes, size_t count, const char* modelName) {
    const ByteView view(bytes, count);
    if (count < phy::Size) {
        g64fs::report("MDLCache: Failed load of .PHY data for %s (File too small)\n", modelName);
        return false;
    }
    const int solids = view.i32(phy::SolidCount);
    if (solids < 1 || solids > phy::kMaxSolids) {
        g64fs::report("MDLCache: Failed load of .PHY data for %s (invalid solid count)\n", modelName);
        return false;
    }
    if (view.u32(phy::HeaderSize) != phy::Size) return false;   // the stock loader leaves such a file alone without a word
    uint16_t version = 0;
    if (view.contains(phy::Size + phy::SolidVersion, sizeof version)) std::memcpy(&version, bytes + phy::Size + phy::SolidVersion, sizeof version);
    if (view.u32(phy::Size + phy::SolidBytes) == phy::kSolidId && version != phy::kSolidVersion) {
        g64fs::report("MDLCache: Failed load of .PHY data for %s (Invalid format)\n", modelName);
        return false;
    }
    size_t at = phy::Size;
    for (int solid = 0; solid < solids; ++solid) {
        const int32_t size = view.i32(at);
        if (!view.contains(at, sizeof size) || size < 0 || !view.contains(at + sizeof size, static_cast<size_t>(size))) {
            g64fs::report("datacache: the collision file of %s is damaged: solid %d of %d does not end inside it\n", modelName, solid, solids);
            return false;
        }
        at += sizeof size + static_cast<size_t>(size);
    }
    return true;
}

}   // namespace

double nowMilliseconds() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / ticksPerMillisecond();
}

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
    return type == DataType::AnimBlock ? e.animTableOwner->slots[static_cast<size_t>(blockIndex)] : e.types[static_cast<int>(type)];
}

// The published bytes of a loaded animation block, from any thread. The reader count keeps the table alive for as long as
// the lookup takes: the game thread retires a table when its header is flushed, and frees it only once no reader is inside.
const void* MdlCache::readyAnimBlock(Entry& e, int blockIndex) const {
    e.animReaders.fetch_add(1);
    const AnimTable* table = e.animTable.load();
    const void* ready = nullptr;
    if (table && blockIndex >= 0 && blockIndex < table->count) {
        TypeData& data = table->slots[static_cast<size_t>(blockIndex)];
        if (data.state.load(std::memory_order_acquire) == LoadState::Ready) {
            data.lastUse.store(frame_.load(std::memory_order_relaxed), std::memory_order_relaxed);
            ready = data.published.load(std::memory_order_acquire);
        }
    }
    e.animReaders.fetch_sub(1);
    return ready;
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
    const bool callerWaits = !asyncFor(type);
    job->priority = callerWaits ? G64_FRAME : G64_LOAD;
    job->rank = callerWaits ? 2 : 1;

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
        const char* name = reinterpret_cast<const char*>(view.data()) + nameOffset;
        const size_t nameRoom = nameOffset > 0 && view.contains(static_cast<size_t>(nameOffset), 1) ? view.size() - static_cast<size_t>(nameOffset) : 0;
        if (start < 0 || end <= start || nameRoom == 0 || strnlen(name, nameRoom) == nameRoom) {   // the name must end inside the header
            data.state.store(LoadState::Failed);
            return;
        }
        job->path = name;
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
    StreamRead read;
    read.path = raw->path.c_str();
    read.offset = static_cast<uint64_t>(raw->offset);
    read.bytes = static_cast<uint64_t>(raw->bytes);
    read.flags = G64_STREAM_KEEP_BUFFER | (callerWaits ? G64_STREAM_SYNC : 0u);
    read.cls = raw->priority;
    read.rank = raw->rank;
    read.decode = &MdlCache::decodeEntry;
    read.decodeCls = raw->priority;
    read.ctx = raw;
    stream_.read(read, &raw->request);
    if (!raw->request) {   // the request was not accepted: no decode will come
        raw->ok = false;
        std::lock_guard<std::mutex> lock(completedMutex_);
        completed_.push_back(raw);
    }
}

// ---------------------------------------------------------------------------------------------
// Decoding (a core worker, or the caller's thread for a read it waits for)

// The stream calls this once per read, whatever became of it. Nothing touches the job after it is queued for the game
// thread: the game thread may free it from then on.
void MdlCache::decodeEntry(G64StreamRequest* request, void* context) {
    LoadJob* job = static_cast<LoadJob*>(context);
    MdlCache& cache = *job->cache;
    void* data = nullptr;
    uint64_t size = 0;
    const int status = cache.stream_.api().Result(request, &data, &size);   // the buffer is ours (G64_STREAM_KEEP_BUFFER)
    if (!job->cancelled.load() && status == G64_STREAM_OK && data && size > 0) {
        std::vector<uint8_t> storage;
        const uint8_t* bytes = nullptr;
        size_t count = 0;
        const char* name = job->modelName.c_str();
        // An animation block is a range of its file. A file that ends inside the range is cut: the stream gives what there is, and
        // bone setup would follow the block's offsets past it.
        const bool cut = job->type == DataType::AnimBlock && size < static_cast<uint64_t>(job->bytes);
        if (cut) g64fs::report("datacache: %s ends inside an animation block of %s\n", job->path.c_str(), name);
        bool good = !cut && inflate(static_cast<const uint8_t*>(data), static_cast<size_t>(size), storage, bytes, count);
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
            case DataType::VCollide:
                good = collisionFileLoads(bytes, count, name);
                if (good) job->result.assign(bytes, bytes + count);
                break;
            default:
                job->result.assign(bytes, bytes + count);
                break;
            }
        }
        job->ok = good;
    }
    if (data) cache.stream_.api().FreeBuffer(data);
    std::lock_guard<std::mutex> lock(cache.completedMutex_);
    cache.completed_.push_back(job);
}

// ---------------------------------------------------------------------------------------------
// Finishing (game thread)

bool MdlCache::canFinish(const Entry& e, DataType type) const {
    // The hardware mesh is built from the vertex file. The notification of a mesh LoadModel builds precedes the collision set's, as in
    // stock; one built by the workers can take frames, which the engine's wait for the collision set must not last. The engine keeps
    // nothing of the two together: the first sets model flags, the second its bounds (engine 119860, 1233B0).
    if (type == DataType::StudioHwData) return e.types[static_cast<int>(DataType::Vertexes)].state.load() != LoadState::Reading;
    if (type == DataType::VCollide && !studioExt_) return e.types[static_cast<int>(DataType::StudioHwData)].state.load() != LoadState::Reading;
    return true;
}

// Settles a decoded job, or hands its mesh to the workers. False when it has to wait for another type's job.
bool MdlCache::finishJob(LoadJob* job) {
    Entry* e = entry(job->handle);   // null once the entries are destroyed at shutdown
    const bool blockGone = e && job->type == DataType::AnimBlock && job->blockIndex >= animBlockCount(*e);   // its header was flushed
    if (!e || blockGone || job->cancelled.load() || typeData(*e, job->type, job->blockIndex).job != job) {
        freeJob(job);
        return true;
    }
    if (job->chain) return finishCollisionChain(job, *e);
    if (!canFinish(*e, job->type)) return false;
    if (startBuild(job, *e)) return true;
    settle(job->handle, *e, job);
    freeJob(job);
    return true;
}

// The first step of a mesh build by the studio renderer (docs 4.3), once the vertex file is here: its worker jobs start and the job
// moves to building_. False when the mesh is settled at once: its files are bad, or the renderer builds it in LoadModel.
bool MdlCache::startBuild(LoadJob* job, Entry& e) {
    if (job->type != DataType::StudioHwData || !job->ok || !studioExt_) return false;
    const Block* header = e.types[static_cast<int>(DataType::StudioHdr)].block.get();
    const Block* vertexes = e.types[static_cast<int>(DataType::Vertexes)].block.get();
    if (!vertexes || e.types[static_cast<int>(DataType::Vertexes)].state.load() != LoadState::Ready) return false;
    const ext::PrepareDesc desc = {header->bytes.data(), header->bytes.size(), vertexes->bytes.data(), vertexes->bytes.size(),
                                   job->result.data(), job->result.size(), job->rootLod, job->modelName.c_str()};
    job->building = std::make_unique<Block>();
    job->build = studioExt_->PrepareModel(desc, &job->buildDone);
    if (!job->build) {
        job->building.reset();
        return false;
    }
    job->buildFrame = frame_.load(std::memory_order_relaxed);
    ++stats_.buildsPending;
    building_.push_back(job);
    return true;
}

// The second step, for as long as `ticks` allow. True when the mesh was published or given up and the job is gone.
bool MdlCache::advanceBuild(LoadJob* job, uint64_t ticks) {
    // Out of the list meanwhile: what the renderer or the engine asks for from inside this call must not advance the same build.
    const auto place = std::find(building_.begin(), building_.end(), job);
    if (place == building_.end()) return false;
    const std::ptrdiff_t index = place - building_.begin();
    building_.erase(place);
    const ext::FinishResult result = studioExt_->FinishModel(job->build, &job->building->hardware, ticks);
    if (result == ext::FinishResult::Pending) {
        building_.insert(building_.begin() + std::min<std::ptrdiff_t>(index, static_cast<std::ptrdiff_t>(building_.size())), job);
        return false;
    }
    job->build = nullptr;
    job->builtOk = result == ext::FinishResult::Ready;
    --stats_.buildsPending;
    ++stats_.buildsFinished;
    const int frames = frame_.load(std::memory_order_relaxed) - job->buildFrame;
    stats_.buildFrames += static_cast<uint64_t>(frames);
    stats_.maxBuildFrames = std::max(stats_.maxBuildFrames, static_cast<uint64_t>(frames));
    longestBuildSinceLogged_ = std::max(longestBuildSinceLogged_, static_cast<uint64_t>(frames));
    Entry& e = *entry(job->handle);
    if (frames >= kLongBuildFrames && !mapLoading_) {
        if (lateMeshes_.count++ == 0) lateMeshes_.sinceMs = nowMilliseconds();
        if (frames > lateMeshes_.longestFrames) {
            lateMeshes_.longestFrames = frames;
            lateMeshes_.longestName = e.name;   // of a missing model too, whose files are the error model's
        }
    }
    settle(job->handle, e, job);
    freeJob(job);
    return true;
}

// The meshes that came late in play, in one line: when the backlog they waited in has ended, and every half minute of one that
// does not end.
void MdlCache::logLateMeshes() {
    if (lateMeshes_.count == 0 || (!building_.empty() && nowMilliseconds() - lateMeshes_.sinceMs < kLateMeshLogIntervalMs)) return;
    if (core_)
        core_->Log("datacache: %d meshes were ready %d frames or more after their files were, the slowest after %d (%s); %zu are still being built",
                   lateMeshes_.count, kLongBuildFrames, lateMeshes_.longestFrames, lateMeshes_.longestName.c_str(), building_.size());
    lateMeshes_ = {};
}

// One round over the builds within the budget. A mesh a caller asked for in this frame or the one before and did not get is of
// something on screen: those come first, then the others, oldest first. The first of the round gets its step whole, however long
// it takes, so every round brings a build further.
void MdlCache::advanceBuilds(double budgetMs) {
    if (building_.empty() || !onGameThread()) return;
    const double start = nowMilliseconds();
    const double deadline = start + budgetMs;
    std::vector<LoadJob*> round(building_);
    const int frame = frame_.load(std::memory_order_relaxed);
    std::stable_partition(round.begin(), round.end(), [frame](const LoadJob* job) { return frame - job->wantedFrame < kWantedFrames; });
    bool first = true;
    for (LoadJob* job : round) {
        const double leftMs = deadline - nowMilliseconds();
        if (!first && leftMs <= 0.0) break;
        advanceBuild(job, first ? kWholeStep : static_cast<uint64_t>(leftMs * ticksPerMillisecond()));
        first = false;
    }
    buildsAdvancedMs_ = nowMilliseconds();
    stats_.maxFinishFrameMs = std::max(stats_.maxFinishFrameMs, buildsAdvancedMs_ - start);
}

// During a map load no frame is marked for seconds, so the getters bring the builds on.
void MdlCache::advanceBuildsInMapLoad() {
    if (mapLoading_ && nowMilliseconds() - buildsAdvancedMs_ >= kMapLoadBuildPauseMs) advanceBuilds(kMapLoadFinishBudgetMs);
}

// Every build whose jobs have ended, for a caller that waits for all of them.
void MdlCache::finishBuilds() {
    for (LoadJob* job : std::vector<LoadJob*>(building_)) advanceBuild(job, ext::kFinishAndWait);
}

// The stock rules for a built mesh (docs 10.4): the renderer must have accepted the model, and a result with no studio
// meshes is no mesh (the getter answers null). A mesh that was built but is refused is given back to the renderer.
bool MdlCache::acceptHardware(bool built, Block& block) {
    if (!built) return false;
    if (block.hardware.numStudioMeshes != 0) return true;
    callHost<void>(studioRender_, kStudioRenderUnloadModel, &block.hardware);
    return false;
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
        if (ok) {
            block->bytes = std::move(job->result);
            block->accountedBytes = block->bytes.size();
        }
        break;
    case DataType::StudioHwData:
        // Hardware data is built from the vertex file the renderer asks CacheVertexData for.
        ok = ok && e.types[static_cast<int>(DataType::Vertexes)].state.load() == LoadState::Ready;
        if (ok) {
            bool built = false;
            if (job->building) {
                block = std::move(job->building);
                built = job->builtOk;
            } else {
                const Block* header = e.types[static_cast<int>(DataType::StudioHdr)].block.get();
                const std::vector<uint8_t>* outer = std::exchange(loadingVtx_, &job->result);   // the renderer may ask for other data, which can load too
                built = callHost<bool>(studioRender_, kStudioRenderLoadModel, header->bytes.data(), job->result.data(), &block->hardware);
                loadingVtx_ = outer;
            }
            ok = acceptHardware(built, *block);   // the mesh is the renderer's memory: it counts in no section, as in the stock cache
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
        account(job->type, static_cast<int64_t>(block->accountedBytes));
        data.block = std::move(block);
        data.published.store(published, std::memory_order_release);
        data.lastUse.store(frame_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        data.state.store(LoadState::Ready, std::memory_order_release);
    } else {
        data.state.store(LoadState::Failed, std::memory_order_release);
    }
    // The hardware mesh is announced whenever the vertex file loaded, whether or not the mesh could be built; the
    // collision set only when it was.
    const bool vertexesLoaded = e.types[static_cast<int>(DataType::Vertexes)].state.load() == LoadState::Ready;
    if ((job->type == DataType::StudioHwData && vertexesLoaded) || (job->type == DataType::VCollide && ok)) notify(job->type, handle, true);
}

// A build that was not finished: the renderer ends its jobs before their inputs (header, vertex file) go.
void MdlCache::cancelBuild(LoadJob* job) {
    if (!job->build) return;
    studioExt_->CancelModel(job->build);
    job->build = nullptr;
    --stats_.buildsPending;
    ++stats_.buildsCancelled;
}

// The same for a job that stays: the next pump frees it with the other cancelled ones.
void MdlCache::dropBuild(LoadJob* job) {
    const auto place = std::find(building_.begin(), building_.end(), job);
    if (place != building_.end()) {
        building_.erase(place);
        deferred_.push_back(job);
    }
    cancelBuild(job);
}

void MdlCache::freeJob(LoadJob* job) {
    cancelBuild(job);
    if (!job->cancelled.load()) ++stats_.finished;
    if (job->request) stream_.api().Release(job->request);   // the stream keeps the request until its own work on it has ended
    active_.erase(std::remove(active_.begin(), active_.end(), job), active_.end());
    delete job;
}

void MdlCache::cancelJob(TypeData& data) {
    LoadJob* job = data.job;
    if (!job) return;
    job->cancelled.store(true);
    ++stats_.jobsCancelled;
    // A mesh build reads the vertex file and the header: it ends now. The read is cancelled; whatever became of it the
    // stream still runs the decode stage once, which skips a cancelled job, and the job is freed with the others.
    dropBuild(job);
    if (job->request) stream_.api().Cancel(job->request);
    data.job = nullptr;
    data.state.store(LoadState::Absent);
}

// Settles what is decoded. The budget holds for the steps that cost the game thread time, the collision sets and the meshes LoadModel
// builds; vertex files and animation blocks are published at once, a mesh is only handed to the workers. `block`: without a limit, and
// the builds are brought as far as they go too.
void MdlCache::pump(bool block) {
    if (!onGameThread()) return;
    // With the workers building the meshes a frame has one budget. Without them each call has its own, since a getter called in a loop is
    // then what loads.
    const bool sharedBudget = studioExt_ && !mapLoading_;
    const double budget = !sharedBudget ? (mapLoading_ ? kMapLoadFinishBudgetMs : kFrameFinishBudgetMs) : kFrameFinishBudgetMs - finishSpentMs_;
    std::vector<LoadJob*> batch;
    if (!block && budget <= 0.0) {
        // Nothing that was left over can go on, so only new arrivals are looked at.
        const std::lock_guard<std::mutex> lock(completedMutex_);
        if (completed_.empty()) return;
    }
    batch.swap(deferred_);
    {
        std::lock_guard<std::mutex> lock(completedMutex_);
        batch.insert(batch.end(), completed_.begin(), completed_.end());
        completed_.clear();
    }
    if (batch.empty()) {
        if (block) finishBuilds();
        return;
    }
    const double start = nowMilliseconds();
    const double deadline = block ? kNoDeadline : start + budget;
    const auto costly = [&](const LoadJob* job) {
        return !job->cancelled.load() && job->ok && (job->type == DataType::VCollide || (job->type == DataType::StudioHwData && !studioExt_));
    };
    // A job that has to wait for another type's job goes round again after the others have settled.
    for (size_t pass = 0; !batch.empty() && pass < 3; ++pass) {
        std::vector<LoadJob*> waiting;
        for (LoadJob* job : batch) {
            if ((!block && costly(job) && nowMilliseconds() > deadline) || !finishJob(job)) waiting.push_back(job);
        }
        const bool progress = waiting.size() < batch.size();
        batch.swap(waiting);
        if (!progress) break;
    }
    deferred_.insert(deferred_.end(), batch.begin(), batch.end());
    if (block) {
        finishBuilds();
        return;
    }
    const double spent = nowMilliseconds() - start;
    if (sharedBudget) finishSpentMs_ += spent;
    stats_.maxFinishFrameMs = std::max(stats_.maxFinishFrameMs, spent);
}

// ---------------------------------------------------------------------------------------------
// Waiting

void MdlCache::waitFor(LoadJob* job) {
    ++stats_.waits;
    if (job->chain) {   // the walk has no read of its own: wait for the included model it is on
        if (Entry* included = entry(job->waitingOn))
            if (LoadJob* inner = included->types[static_cast<int>(DataType::VCollide)].job) waitFor(inner);
        return;
    }
    // Returns once the decode stage has run, so the job is on its way to the game thread; a read nobody has started runs here.
    if (job->request) stream_.api().Wait(job->request, G64_FRAME);
    if (core_ && job->build) core_->Wait(&job->buildDone, G64_LOAD);   // the class of its jobs: this thread runs them too
}

// Takes a decoded job out of the queue it waits in. False when its decode has not put it there yet.
bool MdlCache::takeFromQueues(LoadJob* job) {
    if (const auto place = std::find(deferred_.begin(), deferred_.end(), job); place != deferred_.end()) {
        deferred_.erase(place);
        return true;
    }
    const std::lock_guard<std::mutex> lock(completedMutex_);
    const auto place = std::find(completed_.begin(), completed_.end(), job);
    if (place == completed_.end()) return false;
    completed_.erase(place);
    return true;
}

// Brings one job on for a caller that waits for it, with those it depends on: the vertex file of a mesh, the included model a collision
// set looks at. The jobs of other models stay where they are, however far they have come. The job may be gone afterwards.
void MdlCache::completeNow(LoadJob* job) {
    if (std::find(building_.begin(), building_.end(), job) != building_.end()) {
        ++stats_.waits;
        if (core_) core_->Wait(&job->buildDone, G64_LOAD);
        if (!advanceBuild(job, ext::kFinishAndWait)) std::this_thread::yield();   // its geometry is on the way to the video card
        return;
    }
    if (job->chain) {
        if (Entry* included = entry(job->waitingOn))
            if (LoadJob* inner = included->types[static_cast<int>(DataType::VCollide)].job) completeNow(inner);
    } else {
        if (job->type == DataType::StudioHwData)
            if (LoadJob* vertexes = entry(job->handle)->types[static_cast<int>(DataType::Vertexes)].job) completeNow(vertexes);
        waitFor(job);
    }
    if (!takeFromQueues(job)) std::this_thread::yield();
    else if (!finishJob(job)) deferred_.push_back(job);
}

void MdlCache::finishAllPending() {
    const double started = nowMilliseconds();
    const bool hadWork = !active_.empty();
    while (!active_.empty() && nowMilliseconds() - started < kFinishAllMilliseconds) {
        for (LoadJob* job : std::vector<LoadJob*>(active_)) waitFor(job);
        pump(true);
        std::this_thread::yield();
    }
    if (hadWork) recordSyncPoint(stats_.d4, nowMilliseconds() - started);
}

void MdlCache::finishPendingLoads() {
    if (onGameThread()) finishAllPending();
}

// ---------------------------------------------------------------------------------------------
// Getters

const void* MdlCache::getData(MdlHandle handle, DataType type, int blockIndex, bool wait) {
    Entry* e = entry(handle);
    if (!e) return nullptr;
    const auto fast = [&](TypeData& data) -> const void* {
        if (data.state.load(std::memory_order_acquire) != LoadState::Ready) return nullptr;
        data.lastUse.store(frame_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return data.published.load(std::memory_order_acquire);
    };
    if (const void* ready = type == DataType::AnimBlock ? readyAnimBlock(*e, blockIndex) : fast(e->types[static_cast<int>(type)])) return ready;
    if (!onGameThread()) {
        workerMisses_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const void* header = getStudioHdr(handle);
    if (!header) return nullptr;
    if (type == DataType::AnimBlock && (blockIndex < 0 || blockIndex >= animBlockCount(*e))) return nullptr;

    pump(false);
    advanceBuildsInMapLoad();
    TypeData& data = typeData(*e, type, blockIndex);
    if (data.state.load() == LoadState::Absent) {
        if (type == DataType::StudioHwData && ByteView(header, hdr::Size).i32(hdr::NumBodyParts) == 0) {
            data.state.store(LoadState::Failed);   // a model without body parts has no mesh and reads no file (docs 10.4)
            return nullptr;
        }
        if (type == DataType::StudioHwData && e->types[static_cast<int>(DataType::Vertexes)].state.load() == LoadState::Absent)
            requestData(handle, *e, DataType::Vertexes, 0);
        if (type == DataType::VCollide) {
            getVirtualModel(handle);   // the includes decide whether the model's own file is read
            requestCollision(handle, *e);
        } else {
            requestData(handle, *e, type, blockIndex);
        }
    }
    if ((wait || !asyncFor(type)) && data.state.load() == LoadState::Reading) {
        const double started = nowMilliseconds();
        while (data.state.load() == LoadState::Reading) {
            const bool building = data.job && data.job->build;
            const int longest = !building ? kBuildWaitMilliseconds : mapLoading_ ? kMapLoadMeshWaitMilliseconds : kMeshWaitMilliseconds;
            if (nowMilliseconds() - started > longest) {
                if (building) {   // it goes on, and is there later
                    // A build that does not end while the game thread stands here waits for this thread (the render thread creates its
                    // geometry, and may itself wait for model draws that only this thread completes), and so would the next one: the
                    // load waits for no mesh any more, as after EndMapLoad.
                    if (mapLoading_) {
                        g64fs::report("datacache: the mesh of %s was not built within %d seconds; this map load waits for no mesh any more\n", e->name.c_str(),
                                      kMapLoadMeshWaitMilliseconds / 1000);
                        endMapLoad();
                    }
                    break;
                }
                g64fs::report("datacache: giving up on %s of %s\n", type == DataType::VCollide ? "the collision set" : "a model file", e->name.c_str());
                cancelJob(data);
                data.state.store(LoadState::Failed);
                break;
            }
            if (studioExt_ && data.job) {
                completeNow(data.job);
                continue;
            }
            if (LoadJob* job = data.job) waitFor(job);
            if (type == DataType::StudioHwData && e->types[static_cast<int>(DataType::Vertexes)].job) waitFor(e->types[static_cast<int>(DataType::Vertexes)].job);
            if (type == DataType::VCollide && e->types[static_cast<int>(DataType::StudioHwData)].job) waitFor(e->types[static_cast<int>(DataType::StudioHwData)].job);
            pump(true);
        }
        recordSyncPoint(type == DataType::VCollide ? stats_.d2 : stats_.inlineLoads, nowMilliseconds() - started);
    }
    return fast(data);
}

void* MdlCache::getVertexData(MdlHandle handle) { return const_cast<void*>(getData(handle, DataType::Vertexes, 0, false)); }

void* MdlCache::getHardwareData(MdlHandle handle) {
    // The engine lights the static props while it loads a map, from the meshes it finds then (engine 224CA0, 10AD40), and never asks
    // again: during a map load the mesh is read and built for the caller, however far its files have come, as LoadModel builds it.
    const bool gameThread = onGameThread();
    const void* ready = getData(handle, DataType::StudioHwData, 0, gameThread && mapLoading_);
    if (!ready && gameThread) {
        // In play the answer is null until MarkFrame has finished the build: the caller draws without the mesh, so its build goes first.
        const Entry* e = entry(handle);
        if (LoadJob* job = e ? e->types[static_cast<int>(DataType::StudioHwData)].job : nullptr) job->wantedFrame = frame_.load(std::memory_order_relaxed);
    }
    return const_cast<void*>(ready);
}

void* MdlCache::getAnimBlock(MdlHandle handle, int block) { return const_cast<void*>(getData(handle, DataType::AnimBlock, block, false)); }

// A scale of zero or less, or exactly one, is the loaded set; any other scale gets a copy made once (docs 10.4).
void* MdlCache::getVCollideEx(MdlHandle handle, bool synchronous, float scale) {
    const auto* loaded = static_cast<const VCollideImage*>(getData(handle, DataType::VCollide, 0, synchronous));
    if (!loaded || scale <= 0.0f || scale == 1.0f) return const_cast<VCollideImage*>(loaded);
    return const_cast<VCollideImage*>(scaledCollision(*entry(handle), *loaded, scale));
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

namespace {

// The handle the cache wrote into a header it loaded.
MdlHandle handleOf(const void* studioHdr) {
    const int32_t hdr2 = ByteView(studioHdr, hdr::Size).i32(hdr::Studiohdr2Index);
    uint64_t handle = kInvalidMdlHandle;
    if (hdr2 > 0) std::memcpy(&handle, static_cast<const uint8_t*>(studioHdr) + hdr2 + hdr2::CacheHandle, sizeof handle);
    return handle < kInvalidMdlHandle ? static_cast<MdlHandle>(handle) : kInvalidMdlHandle;
}

}   // namespace

void* MdlCache::cacheVertexData(const void* studioHdr) {
    const MdlHandle handle = studioHdr ? handleOf(studioHdr) : kInvalidMdlHandle;
    return handle == kInvalidMdlHandle ? nullptr : const_cast<void*>(getData(handle, DataType::Vertexes, 0, true));
}

StudioHwDataImage* MdlCache::finishHardwareData(const void* studioHdr) {
    const MdlHandle handle = studioHdr && onGameThread() ? handleOf(studioHdr) : kInvalidMdlHandle;
    const Entry* e = handle == kInvalidMdlHandle ? nullptr : entry(handle);
    if (!e || e->types[static_cast<int>(DataType::StudioHdr)].published.load() != studioHdr) return nullptr;   // not a header of ours, or a copy
    return static_cast<StudioHwDataImage*>(const_cast<void*>(getData(handle, DataType::StudioHwData, 0, true)));
}

ext::IG64DataCache::FileSizes MdlCache::fileSizes(const void* studioHdr, const void* vtx) const {
    ext::IG64DataCache::FileSizes sizes;
    const MdlHandle handle = studioHdr ? handleOf(studioHdr) : kInvalidMdlHandle;
    if (const Entry* e = handle == kInvalidMdlHandle ? nullptr : entry(handle)) {
        const Block* header = e->types[static_cast<int>(DataType::StudioHdr)].block.get();
        const Block* vertexes = e->types[static_cast<int>(DataType::Vertexes)].block.get();
        if (header && header->bytes.data() == studioHdr) sizes.header = header->bytes.size();
        if (vertexes) sizes.vertexes = vertexes->bytes.size();
    }
    if (loadingVtx_ && loadingVtx_->data() == vtx) sizes.vtx = loadingVtx_->size();
    return sizes;
}

bool MdlCache::verifyHeaders(const void* studioHdr) {
    if (!studioHdr) return false;
    const ByteView view(studioHdr, hdr::Size);
    const MdlHandle handle = handleOf(studioHdr);
    Entry* e = handle == kInvalidMdlHandle ? nullptr : entry(handle);
    if (!e) return false;
    const std::string modelName = e->errorModel ? "models/error.mdl" : e->name;
    const int checksum = view.i32(hdr::Checksum);

    // Reads the first bytes of a side file; its checksum must be the model's. A file that is missing or
    // compressed is not verified here.
    const auto matches = [&](const std::string& path, int bytes, size_t checksumOffset) {
        const BlockingRead file(stream_, path.c_str(), 0, static_cast<uint64_t>(bytes));
        bool same = true;
        if (file.ok() && file.size() >= static_cast<size_t>(bytes) && !isLzmaContainer(file.data(), file.size()))
            same = ByteView(file.data(), file.size()).i32(checksumOffset) == checksum;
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
