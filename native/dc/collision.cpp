// Collision sets of MDLCache004 (docs/datacache-rewrite.md 3.4 and 10.4), after CMDLCache::UnserializeVCollide and
// GetVCollideEx of the stock DLL:
//   - a model with included models looks at them first, in order: each one's own collision set is loaded (its own
//     includes first), and the first that has solids is shared by the model instead of reading the model's own file;
//   - a set that was tried and found nothing still counts as loaded (IsDataLoaded), the error model is never tried;
//   - a scale other than 1 returns a copy of the set rebuilt at that scale, made once per scale.
// The include walk runs as a job without a file: the pump advances it as the included models' sets settle.
#include "load_job.h"
#include "mdl_cache.h"

#include <algorithm>

namespace g64dc {

// The handles of the models this one includes, in the order of the virtual model's groups (group 0 is the model itself).
static std::vector<MdlHandle> includedModels(const Entry& e) {
    const TypeData& virtualModel = e.types[static_cast<int>(DataType::VirtualModel)];
    if (virtualModel.state.load(std::memory_order_acquire) != LoadState::Ready) return {};
    return virtualModel.block->virtualModel->includes();
}

void MdlCache::requestCollision(MdlHandle handle, Entry& e) {
    TypeData& data = e.types[static_cast<int>(DataType::VCollide)];
    if (e.isErrorEntry()) {
        data.state.store(LoadState::Failed, std::memory_order_release);   // the stock DLL never reads a collision set for the error model
        return;
    }
    std::vector<MdlHandle> includes = includedModels(e);
    if (includes.empty()) {
        requestData(handle, e, DataType::VCollide, 0);
        return;
    }
    auto job = std::make_unique<LoadJob>();
    job->cache = this;
    job->handle = handle;
    job->type = DataType::VCollide;
    job->chain = true;
    job->includes = std::move(includes);
    job->ok = true;
    LoadJob* raw = job.release();
    ++stats_.jobsSubmitted;
    active_.push_back(raw);
    data.job = raw;
    data.state.store(LoadState::Reading, std::memory_order_release);
    std::lock_guard<std::mutex> lock(completedMutex_);
    completed_.push_back(raw);
}

// True when the include walk of `from`, or the walk that one waits for and so on, waits for the set of `target`.
bool MdlCache::walkWaitsFor(MdlHandle from, MdlHandle target) const {
    for (MdlHandle steps = 0; steps < nextHandle_; ++steps) {   // a ring of walks that does not hold the target ends here
        const Entry* e = entry(from);
        const LoadJob* walk = e ? e->types[static_cast<int>(DataType::VCollide)].job : nullptr;
        if (!walk || !walk->chain || walk->waitingOn == kInvalidMdlHandle) return false;
        if (walk->waitingOn == target) return true;
        from = walk->waitingOn;
    }
    return false;
}

// Advances the include walk. Returns true when it has decided (the job is finished and freed): the model shares an
// included set, or its own file is read now. False while an included model's set is still loading.
bool MdlCache::finishCollisionChain(LoadJob* job, Entry& e) {
    while (job->chainIndex < job->includes.size()) {
        const MdlHandle member = job->includes[job->chainIndex];
        Entry* included = entry(member);
        if (!included || member == job->handle) {
            ++job->chainIndex;
            continue;
        }
        TypeData& set = included->types[static_cast<int>(DataType::VCollide)];
        if (set.state.load() == LoadState::Absent) requestCollision(member, *included);
        const LoadState state = set.state.load();
        if (state == LoadState::Reading) {
            // Models that include each other: the included one's walk waits for this set, which waits for it. This walk passes it by,
            // as it passes the model itself, so the ring ends with one of them reading its own file.
            if (walkWaitsFor(member, job->handle)) {
                ++job->chainIndex;
                continue;
            }
            job->waitingOn = member;
            return false;
        }
        if (state == LoadState::Ready) {
            job->shareFrom = member;
            break;
        }
        ++job->chainIndex;
    }

    TypeData& data = e.types[static_cast<int>(DataType::VCollide)];
    const MdlHandle handle = job->handle;
    data.job = nullptr;
    if (job->shareFrom != kInvalidMdlHandle) publishBorrowedCollision(handle, e, job->shareFrom);
    else requestData(handle, e, DataType::VCollide, 0);
    freeJob(job);
    return true;
}

void MdlCache::publishBorrowedCollision(MdlHandle handle, Entry& e, MdlHandle lender) {
    const Block& lent = *entry(lender)->types[static_cast<int>(DataType::VCollide)].block;
    auto block = std::make_unique<Block>();
    block->collide = lent.collide;
    block->borrowed = true;
    block->owner = lent.borrowed ? lent.owner : lender;   // the solids belong to the model that loaded them
    entry(block->owner)->borrowers.push_back(handle);
    TypeData& data = e.types[static_cast<int>(DataType::VCollide)];
    data.published.store(&block->collide, std::memory_order_release);
    data.block = std::move(block);
    data.lastUse.store(frame_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    data.state.store(LoadState::Ready, std::memory_order_release);
}

const VCollideImage* MdlCache::scaledCollision(Entry& e, const VCollideImage& loaded, float scale) {
    if (!onGameThread()) return nullptr;   // the set of copies is the game thread's
    if (!e.scaled) e.scaled = std::make_unique<ScaledCollideSet>(physics_);
    if (const VCollideImage* made = e.scaled->find(scale)) return made;
    return e.scaled->add(loaded, scale);
}

void MdlCache::unloadCollision(MdlHandle handle, Entry& e, bool notifyUnload) {
    TypeData& data = e.types[static_cast<int>(DataType::VCollide)];
    cancelJob(data);
    if (data.state.load() != LoadState::Ready) {
        data.state.store(LoadState::Absent);
        return;
    }
    Block* block = data.block.get();
    // Models that share this set lose it first; their next getter walks their includes again.
    for (const MdlHandle borrower : std::vector<MdlHandle>(e.borrowers)) {
        if (Entry* other = entry(borrower)) unloadCollision(borrower, *other, false);
    }
    e.borrowers.clear();
    e.scaled.reset();
    if (block->borrowed) {
        if (Entry* owner = entry(block->owner)) {
            auto& list = owner->borrowers;
            list.erase(std::remove(list.begin(), list.end(), handle), list.end());
        }
    } else {
        callHost<void>(physics_, kPhysicsVCollideUnload, &block->collide);
        if (notifyUnload) notify(DataType::VCollide, handle, false);
    }
    data.state.store(LoadState::Absent, std::memory_order_release);
    data.published.store(nullptr, std::memory_order_release);
    account(DataType::VCollide, -static_cast<int64_t>(block->accountedBytes));
    retire(std::move(data.block));
}

}   // namespace g64dc
