// The budget of the model cache (docs/datacache-rewrite.md 3.6). The vertex files, hardware meshes and animation
// blocks are the data that can be read again; once their accounted bytes pass the data cache's size, the ones
// used longest ago are dropped. Never dropped: headers and collision sets (the engine keeps pointers into them for as
// long as a model lives), anything touched in this or the previous frame, and a vertex file whose hardware mesh is
// still resident.
//
// Locks. The engine holds a header lock (LockStudioHdr) for as long as an entity lives, so those cannot gate eviction: they
// protect the header, which is never dropped. The BeginLock brackets cover the short spans in which a caller works with
// the pointers it was given. Inside one, vertex files and animation blocks are still dropped (their bytes go to the
// retired list and are freed after the last bracket has ended, at least two frames on), but a hardware mesh, which the
// renderer frees at once, waits; when that leaves the cache over its budget the end of the last bracket evicts.
#include "data_cache.h"
#include "mdl_cache.h"

#include <algorithm>

namespace g64dc {

namespace {

constexpr int kRecentFrames = 2;   // used in this frame or the one before

struct Candidate {
    MdlHandle handle;
    DataType type;
    int blockIndex;
    int lastUse;
    size_t bytes;
};

}   // namespace

int MdlCache::enforceBudget() {
    if (!onGameThread()) return 0;
    const size_t limit = dataCache().maxBytes();
    const size_t used = bytesInUse(DataType::StudioHwData) + bytesInUse(DataType::AnimBlock);
    evictionDeferred_ = false;
    if (used <= limit) return 0;
    const bool bracketed = lockDepth_.load() != 0;

    const int frame = frame_.load(std::memory_order_relaxed);
    std::vector<Candidate> candidates;
    const auto consider = [&](MdlHandle handle, DataType type, int blockIndex, const TypeData& data) {
        if (data.state.load(std::memory_order_acquire) != LoadState::Ready || data.job) return;
        const int lastUse = data.lastUse.load(std::memory_order_relaxed);
        if (frame - lastUse < kRecentFrames) return;
        candidates.push_back({handle, type, blockIndex, lastUse, data.block->accountedBytes});
    };
    for (MdlHandle handle = 0; handle < nextHandle_; ++handle) {
        Entry* e = entry(handle);
        if (!e) continue;
        const bool meshResident = e->types[static_cast<int>(DataType::StudioHwData)].state.load() != LoadState::Absent;
        if (!bracketed) consider(handle, DataType::StudioHwData, 0, e->types[static_cast<int>(DataType::StudioHwData)]);
        if (!meshResident) consider(handle, DataType::Vertexes, 0, e->types[static_cast<int>(DataType::Vertexes)]);
        for (int block = 0; block < animBlockCount(*e); ++block) consider(handle, DataType::AnimBlock, block, e->animTableOwner->slots[static_cast<size_t>(block)]);
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.lastUse < b.lastUse; });

    int evicted = 0;
    size_t remaining = used;
    for (const Candidate& victim : candidates) {
        if (remaining <= limit) break;
        Entry* e = entry(victim.handle);
        if (victim.type == DataType::AnimBlock) unloadAnimBlock(*e, victim.blockIndex);
        else unloadType(victim.handle, *e, victim.type, true);
        remaining -= std::min(remaining, victim.bytes);   // vertex files are ModelMesh bytes too
        ++evicted;
        ++stats_.evictions;
    }
    evictionDeferred_ = bracketed && remaining > limit;
    return evicted;
}

}   // namespace g64dc
