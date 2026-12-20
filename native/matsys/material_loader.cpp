#include "material_loader.h"

#include <chrono>
#include <thread>

namespace g64ms {

namespace {
// Jobs this thread is inside: a job that needs another material runs that one's job within its own (await), and only the
// outermost takes the gate, since a shared lock taken again while pause() waits would never be granted.
thread_local int t_jobDepth = 0;

// The gate is taken before a job is claimed, never after: a thread that waits at the gate holds no Running ticket, so a job
// awaiting that ticket (and so holding up the pause) cannot be left waiting for it.
class GateEntry {
public:
    explicit GateEntry(std::shared_mutex& gate) {
        if (t_jobDepth == 0) lock_ = std::shared_lock<std::shared_mutex>(gate);
        ++t_jobDepth;
    }
    ~GateEntry() { --t_jobDepth; }
    GateEntry(const GateEntry&) = delete;
    GateEntry& operator=(const GateEntry&) = delete;

private:
    std::shared_lock<std::shared_mutex> lock_;
};
}   // namespace

// What the scheduler holds for a queued job. The ticket keeps the job's target valid to look at (the material cancels its ticket
// before it dies); the loader is only used after the job has been claimed, and a claimed job keeps the material and so the
// dictionary and this loader alive.
struct MaterialLoader::QueuedJob {
    std::shared_ptr<LoadTicket> ticket;
    std::shared_ptr<std::shared_mutex> gate;   // the loader's, kept for a job that runs after its material and loader are gone
    MaterialLoader* loader;
};

MaterialLoader::~MaterialLoader() {
    while (running_.load(std::memory_order_acquire) != 0) std::this_thread::yield();
}

bool MaterialLoader::claim(LoadTicket& ticket) {
    LoadPhase expected = LoadPhase::Queued;
    return ticket.phase.compare_exchange_strong(expected, LoadPhase::Running, std::memory_order_acq_rel);
}

void MaterialLoader::run(LoadTicket& ticket) {
    running_.fetch_add(1, std::memory_order_acq_rel);
    const auto started = std::chrono::steady_clock::now();
    ticket.function(ticket.target);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    jobNanoseconds_.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()),
                              std::memory_order_relaxed);
    {
        // Under the mutex so that a waiter between its test and its sleep cannot miss the change.
        std::lock_guard lock(mutex_);
        ticket.phase.store(LoadPhase::Done, std::memory_order_release);
    }
    ended_.notify_all();
    running_.fetch_sub(1, std::memory_order_acq_rel);
}

void MaterialLoader::runQueuedJob(void* context) {
    const std::unique_ptr<QueuedJob> job(static_cast<QueuedJob*>(context));
    // A ticket another thread took or cancelled is left alone without waiting at the gate.
    if (job->ticket->phase.load(std::memory_order_acquire) != LoadPhase::Queued) return;
    const GateEntry entered(*job->gate);
    if (!claim(*job->ticket)) return;
    job->loader->ranByScheduler_.fetch_add(1, std::memory_order_relaxed);
    job->loader->run(*job->ticket);
}

void MaterialLoader::schedule(const std::shared_ptr<LoadTicket>& ticket, G64Priority priority) {
    scheduled_.fetch_add(1, std::memory_order_relaxed);
    ticket->phase.store(LoadPhase::Queued, std::memory_order_release);
    if (!core_) {
        const GateEntry entered(*gate_);
        claim(*ticket);
        ranByWaiter_.fetch_add(1, std::memory_order_relaxed);
        run(*ticket);
        return;
    }
    core_->Submit(&MaterialLoader::runQueuedJob, new QueuedJob{ticket, gate_, this}, priority, nullptr);
}

void MaterialLoader::waitForEnd(LoadTicket& ticket) {
    std::unique_lock lock(mutex_);
    ended_.wait(lock, [&ticket] {
        const LoadPhase phase = ticket.phase.load(std::memory_order_acquire);
        return phase != LoadPhase::Queued && phase != LoadPhase::Running;
    });
}

void MaterialLoader::await(LoadTicket& ticket) {
    for (;;) {
        const LoadPhase phase = ticket.phase.load(std::memory_order_acquire);
        if (phase == LoadPhase::Queued) {
            const GateEntry entered(*gate_);
            if (!claim(ticket)) continue;
            ranByWaiter_.fetch_add(1, std::memory_order_relaxed);
            run(ticket);
            return;
        }
        if (phase == LoadPhase::Running) waitForEnd(ticket);
        return;
    }
}

void MaterialLoader::cancel(LoadTicket& ticket) {
    LoadPhase expected = LoadPhase::Queued;
    if (ticket.phase.compare_exchange_strong(expected, LoadPhase::Cancelled, std::memory_order_acq_rel)) {
        cancelled_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (expected == LoadPhase::Running) waitForEnd(ticket);
}

LoaderStats MaterialLoader::stats() const {
    LoaderStats result;
    result.scheduled = scheduled_.load(std::memory_order_relaxed);
    result.ranByScheduler = ranByScheduler_.load(std::memory_order_relaxed);
    result.ranByWaiter = ranByWaiter_.load(std::memory_order_relaxed);
    result.cancelled = cancelled_.load(std::memory_order_relaxed);
    constexpr double kNanosecondsPerMillisecond = 1e6;
    result.jobMilliseconds = static_cast<double>(jobNanoseconds_.load(std::memory_order_relaxed)) / kNanosecondsPerMillisecond;
    return result;
}

}   // namespace g64ms
