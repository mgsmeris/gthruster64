// The material system's view of a parallel draw run (parallel_draws.h): which thread takes part, as what, and how it reports what
// it cannot do. Every object the run's threads share is read, never changed, while the run lasts; a change that cannot wait is a
// hazard: the run ends before the thread's slice (run_cut.h), and the render thread draws on from there.
#pragma once
#include <atomic>
#include <cstdint>
#include <vector>

#include "../sa12/run_cut.h"

namespace g64ms {

class RenderContext;

inline constexpr int kMaxDrawWorkers = 4;
// Slot 0 is the render thread (and every thread outside a run); a worker draws with slot 1 to kMaxDrawWorkers.
inline constexpr int kDrawSlots = kMaxDrawWorkers + 1;

// Tests: a hazard made to happen the `countdown`-th time any of a run's threads passes `site`.
enum class DrawRunSite { Material, TextureBinding, ShaderState };
struct ForcedHazard {
    DrawRunSite site = DrawRunSite::Material;
    std::atomic<int> countdown{0};
};

struct DrawRunThread {
    int slot = 0;
    RunCut* cut = nullptr;
    int slice = 0;                  // the slice this thread draws, or replays
    const char* hazard = nullptr;   // this thread's first
    // The worker's own context: what the shaders ask of "the current context" (the local cubemap, the bound material) is its
    // state, not the game thread's. Null on the replaying render thread, which is the executor.
    RenderContext* context = nullptr;
    ForcedHazard* forced = nullptr;
    // What the thread's draws leave for the render thread to do once the run is over: a worker's must count only if its slice is kept
    // (one that is not is drawn again on the render thread, which does it then). ParallelDraws applies the kept slices' in order.
    struct Deferred {
        void (*apply)(void* owner, void* item, uint64_t value);
        void* owner;
        void* item;
        uint64_t value;
    };
    std::vector<Deferred> deferred;
};

inline thread_local DrawRunThread* t_drawRun = nullptr;
inline thread_local bool t_rendersFrames = false;   // the render thread, while there is one
inline thread_local bool t_executesBuffer = false;  // this thread runs a recorded buffer: the render thread, or the game thread without one

// Whether this thread draws what the game thread recorded. Proxies may be Lua and never run on it.
inline bool onDrawingThread() { return t_rendersFrames || t_drawRun != nullptr; }

// A model draw's slot command (CommandKind::Slot) as its owner tells it: filled yet, may it run on a worker, and its draws.
struct SlotWeight {
    bool filled = false;
    bool parallel = false;
    uint32_t draws = 0;
};
// `wait`: wait for the game thread to fill the slot; else an unfilled slot answers as such.
using SlotWeightFn = SlotWeight (*)(const void* payload, bool wait);

inline bool inDrawRun() { return t_drawRun != nullptr; }
inline int drawSlot() { return t_drawRun ? t_drawRun->slot : 0; }
// This thread's slice will not be kept: nothing more of it is drawn, and shared state is no longer read.
inline bool drawRunStopped() {
    return t_drawRun && (t_drawRun->hazard || t_drawRun->cut->Covers(t_drawRun->slice));
}
inline void drawRunHazard(const char* why) {
    DrawRunThread& thread = *t_drawRun;
    if (!thread.hazard) thread.hazard = why;
    thread.cut->At(thread.slice);
}
// Whether a test's hazard is due here. Inside a run only.
inline bool drawRunForced(DrawRunSite site) {
    ForcedHazard* forced = t_drawRun->forced;
    return forced && forced->site == site && forced->countdown.fetch_sub(1, std::memory_order_relaxed) == 1;
}

}   // namespace g64ms
