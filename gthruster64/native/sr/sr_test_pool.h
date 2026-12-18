// A small thread pool for the offline tests: a JobSystem whose workers can be made to start jobs late and out of step.
#pragma once
#include "model_build.h"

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
    void submit(std::function<void()> job) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push_back(std::move(job));
            ++pending_;
        }
        wake_.notify_one();
    }
    void drain() {
        std::unique_lock<std::mutex> lock(mutex_);
        idle_.wait(lock, [this] { return pending_ == 0; });
    }

private:
    void run(unsigned seed) {
        std::mt19937 random(seed + 1);
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) return;
                job = std::move(queue_.front());
                queue_.pop_front();
            }
            if (maxDelay_) std::this_thread::sleep_for(std::chrono::microseconds(random() % maxDelay_));
            job();
            std::lock_guard<std::mutex> lock(mutex_);
            if (--pending_ == 0) idle_.notify_all();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_, idle_;
    std::deque<std::function<void()>> queue_;
    size_t pending_ = 0;
    bool stopping_ = false;
    unsigned maxDelay_;
    std::vector<std::thread> workers_;
};

}   // namespace sr::test
