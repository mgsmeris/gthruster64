// Carries recorded draws from the game thread to the workers that fill their slots.
//
// A job per batch would wake a worker per batch, which costs the game thread more than the draws of a small one. A recording job stays
// instead for a short while after its last batch and takes the next from a list the game thread pushes to: the draws of one pass over the
// entities, and the single draws of scripts that follow each other closely, find it there. Another job is asked for only when batches
// pile up.
#pragma once
#include "model_build.h"

#include <intrin.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>

namespace sr {

struct DrawRequest;
class RenderFront;

// Draws in the order they were made, a list through DrawRequest::next. The first one carries it.
struct DrawBatch {
    DrawRequest* first = nullptr;
    DrawBatch* before = nullptr;   // while it waits: the batch pushed before it
};

class DrawRecorder {
public:
    using RecordFn = void (*)(RenderFront& front, DrawRequest* first);

    DrawRecorder(RenderFront& front, JobSystem& jobs, RecordFn record) : jobs_(jobs), shared_(std::make_shared<Shared>(front, record)) {}

    // Game thread. The batch is recorded from now on without another call.
    void push(DrawBatch* batch) {
        Shared& shared = *shared_;
        DrawBatch* before = shared.waiting.load(std::memory_order_relaxed);
        do batch->before = before;
        while (!shared.waiting.compare_exchange_weak(before, batch));
        // A job that ends says so first and looks once more afterwards (run), so a batch is never left behind. One that still waits for the
        // jobs there are shows that they do not keep up.
        if (shared.jobs.load() >= (before ? kMaxJobs : 1)) return;
        shared.jobs.fetch_add(1);
        jobs_.submit([shared = shared_, gameThread = std::this_thread::get_id()] { run(*shared, std::this_thread::get_id() != gameThread); });
    }

    // Game thread, after the last push: returns when no job runs or is queued any more. One may be although every batch is recorded: it
    // looks for the next, or another took the batch it was asked for.
    void awaitJobs() const {
        while (shared_.use_count() > 1) std::this_thread::yield();
    }

private:
    static constexpr int kMaxJobs = 4;
    static constexpr uint64_t kStayTicks = 400'000;   // of the time stamp counter: some 100 microseconds
    static constexpr int kPausesPerLook = 8;

    // The jobs hold it: the last may still be looking when the drawer has gone.
    struct Shared {
        Shared(RenderFront& front, RecordFn record) : front(front), record(record) {}
        RenderFront& front;
        const RecordFn record;
        std::atomic<DrawBatch*> waiting{nullptr};   // the batch pushed last
        std::atomic<int> looking{0};                // jobs without a batch, of which one looks for the next
        std::atomic<int> jobs{0};
    };

    static bool recordWaiting(Shared& shared) {
        if (!shared.waiting.load()) return false;
        DrawBatch* batch = shared.waiting.exchange(nullptr);
        DrawBatch* oldest = nullptr;
        while (batch) {
            DrawBatch* const before = batch->before;
            batch->before = oldest;
            oldest = batch;
            batch = before;
        }
        const bool any = oldest != nullptr;
        while (oldest) {
            // Once its last draw is recorded the frame may be over, and the memory of the batch with it.
            DrawBatch* const next = oldest->before;
            shared.record(shared.front, oldest->first);
            oldest = next;
        }
        return any;
    }

    // `stays` is false where the game thread runs the job itself while it waits for another: nobody would push meanwhile.
    static void run(Shared& shared, bool stays) {
        for (;;) {
            while (recordWaiting(shared) || (stays && comesInTime(shared))) {}
            shared.jobs.fetch_sub(1);
            if (!shared.waiting.load()) return;
            shared.jobs.fetch_add(1);   // pushed by a call that still counted on this job
        }
    }

    // Looks for the next batch for a while; one job at a time does.
    static bool comesInTime(Shared& shared) {
        bool came = false;
        if (shared.looking.fetch_add(1) == 0) {
            const uint64_t since = __rdtsc();
            while (!(came = shared.waiting.load(std::memory_order_relaxed) != nullptr) && __rdtsc() - since < kStayTicks)
                for (int i = 0; i < kPausesPerLook; ++i) _mm_pause();
        }
        shared.looking.fetch_sub(1);
        return came;
    }

    JobSystem& jobs_;
    const std::shared_ptr<Shared> shared_;
};

}   // namespace sr
