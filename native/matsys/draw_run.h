// The material system's view of a parallel draw run (parallel_draws.h): which thread takes part, as what, and how it reports what
// it cannot do. Every object the run's threads share is read, never changed, while the run lasts; a change that cannot wait is a
// hazard, after which the run is dropped and drawn on the render thread.
#pragma once
#include <atomic>
#include <cstdint>
#include <vector>

namespace g64ms {

class RenderContext;

inline constexpr int kMaxDrawWorkers = 4;
// Slot 0 is the render thread (and every thread outside a run); a worker draws with slot 1 to kMaxDrawWorkers.
inline constexpr int kDrawSlots = kMaxDrawWorkers + 1;

struct DrawRunThread {
    int slot = 0;
    std::atomic<bool>* abort = nullptr;
    const char* hazard = nullptr;   // this thread's first
    // The worker's own context: what the shaders ask of "the current context" (the local cubemap, the bound material) is its
    // state, not the game thread's. Null on the replaying render thread, which is the executor.
    RenderContext* context = nullptr;
    // What a worker's draws did that must count only if its run is kept (a dropped run is drawn again on the render thread, which
    // does it then): ParallelDraws applies them in slice order when the run is kept and drops them otherwise.
    struct Deferred {
        void (*apply)(void* owner, void* item, uint64_t value);
        void* owner;
        void* item;
        uint64_t value;
    };
    std::vector<Deferred> deferred;
};

inline thread_local DrawRunThread* t_drawRun = nullptr;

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
// The run this thread takes part in is being dropped: nothing more of it is drawn, and shared state is no longer read.
inline bool drawRunStopped() {
    return t_drawRun && (t_drawRun->hazard || t_drawRun->abort->load(std::memory_order_relaxed));
}
inline void drawRunHazard(const char* why) {
    DrawRunThread& thread = *t_drawRun;
    if (!thread.hazard) thread.hazard = why;
    thread.abort->store(true, std::memory_order_relaxed);
}

}   // namespace g64ms
