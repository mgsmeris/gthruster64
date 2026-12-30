// Material streaming: the work of a material's first use (reading and parsing its .vmt, building its variables, the shader's
// initialisation and its first state snapshots) runs as a job of the core scheduler instead of on the thread that asked
// (docs/materialsystem-rewrite.md section 16).
//
// One LoadTicket belongs to each material and tracks that job. A thread that needs the result before the job has run takes the
// job over and runs it itself (the calling thread would only wait for the work otherwise); a thread that finds the job running
// waits for it. The job's function is chosen by the material, so this file knows nothing about materials.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>

#include "../core/g64core.h"

namespace g64ms {

enum class LoadPhase : uint8_t {
    Idle,        // no job: never scheduled, or the last one ended
    Queued,      // submitted, nobody has started it
    Running,     // a thread is inside the job's function
    Done,        // the job ended
    Cancelled,   // taken back before it started: the queued job finds this and does nothing
};

struct LoadTicket {
    using Function = void (*)(void* target);

    LoadTicket(Function function, void* target) : function(function), target(target) {}

    const Function function;
    void* const target;
    std::atomic<LoadPhase> phase{LoadPhase::Idle};
};

struct LoaderStats {
    uint64_t scheduled = 0;
    uint64_t ranByScheduler = 0;   // jobs that ran as scheduler jobs (a worker, or a thread helping with a wait)
    uint64_t ranByWaiter = 0;      // jobs a thread needing the result took over
    uint64_t cancelled = 0;
    double jobMilliseconds = 0.0;   // wall time inside the jobs' functions, all threads together
};

class MaterialLoader {
public:
    // Without a core the job runs on the thread that schedules it (the synchronous mode the tests and mode 0 use).
    explicit MaterialLoader(const G64Core* core) : core_(core) {}
    // Returns when no job is inside its function any more. The materials are gone by then: their destructors cancelled or awaited the jobs.
    ~MaterialLoader();
    MaterialLoader(const MaterialLoader&) = delete;
    MaterialLoader& operator=(const MaterialLoader&) = delete;

    bool threaded() const { return core_ != nullptr; }

    // Queues the ticket's job. The ticket must be Idle or Done. It is kept alive by the queued job.
    void schedule(const std::shared_ptr<LoadTicket>& ticket, G64Priority priority);
    // Returns when the ticket is no longer Queued or Running. A job nobody has started runs on the calling thread.
    void await(LoadTicket& ticket);
    // Takes back a job nobody has started, so that it never runs; waits for one that is running.
    void cancel(LoadTicket& ticket);
    // Runs `function(context)` as a job nobody waits for, among the ahead-of-time work; on the calling thread without a core. The
    // function may run after the caller's objects are gone: `context` is all it has.
    void runDetached(LoadTicket::Function function, void* context) {
        if (core_) core_->Submit(function, context, G64_STREAM, nullptr);
        else function(context);
    }

    // Holds every load job out of its function for as long as the lock is kept: returns once the running ones have ended, and
    // jobs that start meanwhile wait. For a change load jobs must not see half made: the texture library swapping a texture's
    // contents for a new picmip, whose properties a job reads while it initialises a material's shader. Never from inside a job.
    [[nodiscard]] std::unique_lock<std::shared_mutex> pause() { return std::unique_lock<std::shared_mutex>(*gate_); }

    LoaderStats stats() const;

private:
    struct QueuedJob;
    static void runQueuedJob(void* context);
    // Queued -> Running; false when another thread was first.
    static bool claim(LoadTicket& ticket);
    void run(LoadTicket& ticket);
    void waitForEnd(LoadTicket& ticket);

    const G64Core* core_;
    std::mutex mutex_;                  // with ended_: the ticket phases a waiter sleeps on
    std::condition_variable ended_;
    std::atomic<uint64_t> scheduled_{0}, ranByScheduler_{0}, ranByWaiter_{0}, cancelled_{0};
    std::atomic<uint64_t> jobNanoseconds_{0};
    std::atomic<uint32_t> running_{0};   // jobs between their claim and the end of run(); the last thing run() touches
    // Held shared by a thread from before it claims a job to the end of its outermost job, exclusively by pause().
    const std::shared_ptr<std::shared_mutex> gate_ = std::make_shared<std::shared_mutex>();
};

}   // namespace g64ms
