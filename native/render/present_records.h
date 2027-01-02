// The ring behind G64RenderTakeFrames (frame_records.h): one record per Present, made from the totals before and after it.
#pragma once
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include "../sa12/proftime.h"
#include "frame_records.h"

namespace g64render {

// Written by the thread that presents, one record per Present; emptied by the recorder's worker.
class PresentRecords {
public:
    // Our render queue's own figures; the defaults: another material system draws.
    struct Queue {
        uint64_t framesExecuted = G64PresentRecord::NoQueueFrame, starvedNanoseconds = 0;
        bool threaded = false;
        uint64_t slotWaitNanoseconds = 0;
    };
    void write(const G64PresentTotals& now, const Queue& queue, void (*gpuPassTimes)(G64GpuPasses* out));
    uint32_t take(G64PresentRecord* out, uint32_t capacity, uint64_t* dropped);
    bool gpuPasses(G64GpuPasses* out);

private:
    static constexpr uint64_t kCapacity = 4096;         // several seconds of frames
    static constexpr uint64_t kGpuPassPeriod = 32;      // presents between two copies of the GPU's time per kind of work

    // The writer's: the totals at the end of the Present before.
    struct Before {
        G64PresentTotals totals{};
        uint64_t end = 0, starvedNanoseconds = 0, slotWaitNanoseconds = 0;
    } before_;
    double nanosecondsPerTick_ = 0;

    std::atomic<uint64_t> written_{0}, taken_{0}, dropped_{0};
    G64PresentRecord records_[kCapacity] = {};

    // Two copies: the writer fills the one `gpuPassesShown_` does not name, then names it. The reader copies within the
    // kGpuPassPeriod frames before the writer comes back to that one, and checks that it did.
    std::atomic<uint64_t> gpuPassesShown_{0};
    uint64_t gpuPassesTaken_ = 0;                       // reader
    G64GpuPasses gpuPassCopies_[2] = {};
};

inline uint32_t nanosecondsBetween(uint64_t before, uint64_t now, double nanosecondsPerTick) {
    if (now <= before) return 0;
    const double nanoseconds = double(now - before) * nanosecondsPerTick;
    return nanoseconds >= double(UINT32_MAX) ? UINT32_MAX : uint32_t(nanoseconds);
}
inline uint32_t countBetween(uint64_t before, uint64_t now) {
    return now <= before ? 0 : uint32_t(std::min<uint64_t>(now - before, UINT32_MAX));
}

inline void PresentRecords::write(const G64PresentTotals& now, const Queue& queue, void (*gpuPassTimes)(G64GpuPasses* out)) {
    const uint64_t started = sa12::ProfNow();
    const uint64_t end = __rdtsc();
    const bool first = before_.end == 0;
    if (first || now.presents % 1024 == 0) nanosecondsPerTick_ = 1e9 / sa12::ProfFrequency();
    const double ns = nanosecondsPerTick_;

    const uint64_t at = written_.load(std::memory_order_relaxed);
    if (at - taken_.load(std::memory_order_acquire) >= kCapacity) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
    } else if (!first) {
        const G64PresentTotals& last = before_.totals;
        G64PresentRecord& r = records_[at % kCapacity];
        r = {};
        r.end = end;
        r.queueFrame = queue.framesExecuted;   // the frame whose last command this is
        r.present = now.presents;
        if (now.gpuFrames > last.gpuFrames && now.gpuFrequency) {
            constexpr uint64_t kPresentsUntilTimed = 2;     // Frame::Frames slots less one: the slot that Present frees is that old
            r.gpuPresent = now.presents > kPresentsUntilTimed ? now.presents - kPresentsUntilTimed : 0;
            r.gpuNs = nanosecondsBetween(last.gpu, now.gpu, 1e9 / double(now.gpuFrequency) / double(now.gpuFrames - last.gpuFrames));
        }
        r.wallNs = nanosecondsBetween(before_.end, end, ns);
        r.starvedNs = countBetween(before_.starvedNanoseconds, queue.starvedNanoseconds);
        r.slotWaitNs = countBetween(before_.slotWaitNanoseconds, queue.slotWaitNanoseconds);
        r.gpuWaitNs = nanosecondsBetween(last.gpuWait, now.gpuWait, ns);
        r.swapWaitNs = nanosecondsBetween(last.swapWait, now.swapWait, ns);
        r.swapCallNs = nanosecondsBetween(last.swapCall, now.swapCall, ns);
        r.drawNs = nanosecondsBetween(last.draw, now.draw, ns);
        r.commitNs = nanosecondsBetween(last.commit, now.commit, ns);
        r.passNs = nanosecondsBetween(last.pass, now.pass, ns);
        r.texturesNs = nanosecondsBetween(last.textures, now.textures, ns);
        r.recordNs = nanosecondsBetween(last.record, now.record, ns);
        r.pipelinesNs = nanosecondsBetween(last.pipelines, now.pipelines, ns);
        r.presentNs = nanosecondsBetween(last.present, now.present, ns);
        r.draws = countBetween(last.draws, now.draws);
        r.drawCalls = countBetween(last.drawCalls, now.drawCalls);
        r.passes = countBetween(last.passes, now.passes);
        r.skipped = countBetween(last.skipped, now.skipped);
        r.waiting = countBetween(last.waiting, now.waiting);
        r.pipelinesMade = countBetween(last.pipelinesMade, now.pipelinesMade);
        r.shadersCompiled = countBetween(last.shadersCompiled, now.shadersCompiled);
        r.shadersLoaded = countBetween(last.shadersLoaded, now.shadersLoaded);
        r.uploads = countBetween(last.uploads, now.uploads);
        r.uploadBytes = countBetween(last.uploadBytes, now.uploadBytes);
        r.constantBytes = countBetween(last.constantBytes, now.constantBytes);
        r.submits = countBetween(last.submits, now.submits);
        r.generated = countBetween(last.generated, now.generated);
        if (now.gpuFrequency) r.generationGpuNs = nanosecondsBetween(last.generationGpu, now.generationGpu, 1e9 / double(now.gpuFrequency));
        r.threaded = queue.threaded;
        r.ownNs = nanosecondsBetween(started, sa12::ProfNow(), ns);
        written_.store(at + 1, std::memory_order_release);
    }
    if (now.presents % kGpuPassPeriod == 0) {
        const uint64_t next = gpuPassesShown_.load(std::memory_order_relaxed) + 1;
        gpuPassTimes(&gpuPassCopies_[next % 2]);
        gpuPassesShown_.store(next, std::memory_order_release);
    }
    before_ = {now, end, queue.starvedNanoseconds, queue.slotWaitNanoseconds};
}

inline uint32_t PresentRecords::take(G64PresentRecord* out, uint32_t capacity, uint64_t* dropped) {
    uint64_t at = taken_.load(std::memory_order_relaxed);
    const uint64_t written = written_.load(std::memory_order_acquire);
    uint32_t count = 0;
    while (at < written && count < capacity) out[count++] = records_[at++ % kCapacity];
    taken_.store(at, std::memory_order_release);
    *dropped = dropped_.load(std::memory_order_relaxed);
    return count;
}

inline bool PresentRecords::gpuPasses(G64GpuPasses* out) {
    const uint64_t shown = gpuPassesShown_.load(std::memory_order_acquire);
    if (shown == gpuPassesTaken_) return false;
    *out = gpuPassCopies_[shown % 2];
    std::atomic_thread_fence(std::memory_order_acquire);
    if (gpuPassesShown_.load(std::memory_order_relaxed) != shown) return false;     // it may be half written: the next call takes the newer one
    gpuPassesTaken_ = shown;
    return true;
}

}   // namespace g64render
