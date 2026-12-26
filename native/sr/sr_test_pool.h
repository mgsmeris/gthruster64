// A small thread pool for the offline tests: a JobSystem whose workers can be made to start jobs late and out of step.
#pragma once
#include "model_build.h"

#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <random>
#include <thread>

namespace sr::test {

class ThreadPool final : public JobSystem {
public:
    explicit ThreadPool(unsigned threads, unsigned maxDelayMicroseconds) : maxDelay_(maxDelayMicroseconds) {
        for (unsigned i = 0; i < threads; ++i) workers_.emplace_back([this, i] { run(i); });
    }
    ~ThreadPool() override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        for (std::thread& worker : workers_) worker.join();
    }
    void submit(std::function<void()> job, G64Priority = G64_LOAD, G64Counter* done = nullptr) override {
        if (done) InterlockedIncrement(&done->pending);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push_back({std::move(job), done});
            ++pending_;
        }
        wake_.notify_one();
    }
    // The caller does not help: the pool's workers run everything.
    void wait(G64Counter& done, G64Priority) override {
        for (long pending = done.pending; pending != 0; pending = done.pending) WaitOnAddress(&done.pending, &pending, sizeof pending, INFINITE);
    }
    // Time between the end of a job's function and the count that says it has returned.
    void delayReturns(unsigned microseconds) { returnDelay_ = microseconds; }
    void drain() {
        std::unique_lock<std::mutex> lock(mutex_);
        idle_.wait(lock, [this] { return pending_ == 0; });
    }

private:
    struct Queued {
        std::function<void()> run;
        G64Counter* done = nullptr;
    };

    void run(unsigned seed) {
        std::mt19937 random(seed + 1);
        for (;;) {
            Queued job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) return;
                job = std::move(queue_.front());
                queue_.pop_front();
            }
            if (maxDelay_) std::this_thread::sleep_for(std::chrono::microseconds(random() % maxDelay_));
            job.run();
            job.run = nullptr;
            if (returnDelay_) std::this_thread::sleep_for(std::chrono::microseconds(returnDelay_.load()));
            // As the core does: once the count is at zero its memory may be gone, only the address is used after that.
            if (job.done && InterlockedDecrement(&job.done->pending) == 0) WakeByAddressAll(const_cast<long*>(&job.done->pending));
            std::lock_guard<std::mutex> lock(mutex_);
            if (--pending_ == 0) idle_.notify_all();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_, idle_;
    std::deque<Queued> queue_;
    std::atomic<unsigned> returnDelay_{0};
    size_t pending_ = 0;
    bool stopping_ = false;
    unsigned maxDelay_;
    std::vector<std::thread> workers_;
};

}   // namespace sr::test
