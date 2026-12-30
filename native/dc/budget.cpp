// The budget of the model cache (docs/datacache-rewrite.md 3.6). The vertex files and the animation blocks are the data the
// stock cache keeps in sections with a limit, and the data that can be read again: once their accounted bytes pass the data
// cache's size, the ones used longest ago are dropped. Never dropped: headers and collision sets (the engine keeps pointers
// into them for as long as a model lives), hardware meshes (the stock cache never ages one out: a prop whose mesh went would
// lose the lighting it was given at the load and draw without it until the mesh is built again), anything touched in this or
// the previous frame, and a vertex file whose hardware mesh is being built from it.
//
// Locks. The engine holds a header lock (LockStudioHdr) for as long as an entity lives, so those cannot gate eviction: they
// protect the header, which is never dropped. The BeginLock brackets cover the short spans in which a caller works with
// the pointers it was given: what is dropped inside one goes to the retired list and is freed after the last bracket has
// ended, at least two frames on.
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
    const size_t used = bytesInUse(DataType::StudioHwData) + bytesInUse(DataType::AnimBlock);   // the mesh section holds the vertex files alone
    if (used <= limit) return 0;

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
        const bool meshInFlight = e->types[static_cast<int>(DataType::StudioHwData)].state.load() == LoadState::Reading;
        if (!meshInFlight) consider(handle, DataType::Vertexes, 0, e->types[static_cast<int>(DataType::Vertexes)]);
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
        remaining -= std::min(remaining, victim.bytes);
        ++evicted;
        ++stats_.evictions;
    }
    return evicted;
}

}   // namespace g64dc
