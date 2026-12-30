#include "render_queue.h"
#include "draw_run.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <iterator>
#include <utility>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace g64ms {

namespace {

constexpr wchar_t kRenderThreadName[] = L"MatRender";
// The game thread's time at the end of a frame for releasing what finished buffers kept: more than the whole hand over of a usual frame takes. It grows
// with the buffers that wait, so that a scene that always needs more does not fall behind without end.
constexpr std::chrono::microseconds kReleaseTimePerFrame{1500};
constexpr std::chrono::microseconds kReleaseTimePerWaitingBuffer{100};

uint64_t nanosecondsSince(std::chrono::steady_clock::time_point start) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
}

}   // namespace

// One wait of the game thread for the render thread: counted, and told to the observer.
struct RenderQueue::ObservedWait {
    explicit ObservedWait(uint64_t& nanoseconds) : nanoseconds_(nanoseconds), observer_(waitObserver_.load(std::memory_order_acquire)) {
        if (observer_) observer_(true);
    }
    ~ObservedWait() {
        nanoseconds_ += nanosecondsSince(start_);
        if (observer_) observer_(false);
    }
    ObservedWait(const ObservedWait&) = delete;
    ObservedWait& operator=(const ObservedWait&) = delete;

private:
    uint64_t& nanoseconds_;
    void (*const observer_)(bool);
    const std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

RenderQueue::RenderQueue(const RenderQueueConfig& config)
    : executor_(config.executor), bufferExecutor_(config.bufferExecutor), maxLead_(std::max(config.maxLead, 1)), recording_(std::make_unique<FrameBuffer>()) {
    executorThread_ = std::this_thread::get_id();
    if (config.threaded) {
        thread_ = std::thread(&RenderQueue::renderThreadMain, this);
        executorThread_ = thread_.get_id();
    }
}

RenderQueue::~RenderQueue() { shutdown(); }

RenderQueueStats RenderQueue::stats() const {
    RenderQueueStats result = stats_;
    result.framesExecuted = executedFrames_.load(std::memory_order_acquire);
    result.buffersExecuted = executedBuffers_.load(std::memory_order_relaxed);
    result.commandsExecuted = executedCommands_.load(std::memory_order_relaxed);
    result.executeNanoseconds = executeNanoseconds_.load(std::memory_order_relaxed);
    result.starvedNanoseconds = starvedNanoseconds_.load(std::memory_order_relaxed);
    return result;
}

std::unique_ptr<FrameBuffer> RenderQueue::takeFreeBuffer() {
    if (free_.empty()) return std::make_unique<FrameBuffer>();
    std::unique_ptr<FrameBuffer> buffer = std::move(free_.back());
    free_.pop_back();
    return buffer;
}

void RenderQueue::recordLater(std::function<void()> record) {
    std::lock_guard<std::mutex> lock(lateMutex_);
    late_.push_back(std::move(record));
    hasLate_.store(true, std::memory_order_release);
}

void RenderQueue::recordLate() {
    std::vector<std::function<void()>> late;
    {
        std::lock_guard<std::mutex> lock(lateMutex_);
        late.swap(late_);
        hasLate_.store(false, std::memory_order_relaxed);
    }
    recordingLate_ = true;
    for (const std::function<void()>& record : late) record();
    recordingLate_ = false;
}

void RenderQueue::publish(bool endsFrame) {
    if (beforePublish_) beforePublish_(beforePublishContext_);
    recording_->runBeforeDraw();
    recording_->setFrame(stats_.framesRecorded);
    recording_->setEndsFrame(endsFrame);
    if (endsFrame) ++stats_.framesRecorded;
    ++bufferSerial_;
    Job job;
    job.buffer = std::move(recording_);
    recording_ = takeFreeBuffer();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        jobs_.push_back(std::move(job));
        ++jobsPublished_;
        const uint64_t lead = stats_.framesRecorded - executedFrames_.load(std::memory_order_relaxed);
        stats_.maxLeadSeen = std::max(stats_.maxLeadSeen, lead);
    }
    if (threaded()) jobsAdded_.notify_one();
    else executePending();
}

void RenderQueue::publishPartial() {
    if (!recording_->empty()) publish(false);
}

void RenderQueue::collectWithinFrame() {
    collect(false, std::chrono::steady_clock::now() + kReleaseTimePerFrame + kReleaseTimePerWaitingBuffer * static_cast<int64_t>(held_.size()));
}

void RenderQueue::collect(bool all, std::chrono::steady_clock::time_point deadline) {
    std::vector<std::unique_ptr<FrameBuffer>> done;
    done.swap(held_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::move(finished_.begin(), finished_.end(), std::back_inserter(done));
        finished_.clear();
    }
    const uint64_t framesDone = executedFrames_.load(std::memory_order_acquire);
    bool inTime = true;
    for (std::unique_ptr<FrameBuffer>& buffer : done) {
        if (!inTime || (!all && buffer->heldForFrame() && buffer->frame() >= framesDone) || !(inTime = buffer->recycleUntil(deadline))) {
            held_.push_back(std::move(buffer));
            continue;
        }
        if (free_.size() < kMaxFreeBuffers) free_.push_back(std::move(buffer));
    }
}

void RenderQueue::waitForJobs(uint64_t jobCount) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (jobsFinished_ >= jobCount) return;
    ++stats_.gameWaits;
    const ObservedWait observed(stats_.waitNanoseconds);
    progress_.wait(lock, [&] { return jobsFinished_ >= jobCount; });
}

void RenderQueue::endFrame() {
    if (beforeWait_) beforeWait_(beforeWaitContext_);
    publish(true);
    if (!threaded()) {
        collectWithinFrame();
        return;
    }
    {
        std::unique_lock<std::mutex> lock(mutex_);
        const auto behind = [this] { return stats_.framesRecorded - executedFrames_.load(std::memory_order_relaxed) > static_cast<uint64_t>(maxLead_); };
        if (behind()) {
            ++stats_.gameWaits;
            ++stats_.pacingWaits;
            const ObservedWait observed(stats_.waitNanoseconds);
            progress_.wait(lock, [&] { return !behind(); });
        }
    }
    collectWithinFrame();
}

void RenderQueue::drain() {
    if (beforeWait_) beforeWait_(beforeWaitContext_);
    if (beforePublish_) beforePublish_(beforePublishContext_);   // also when nothing is recorded: the caller may use the executor itself next
    publishPartial();
    uint64_t target;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        target = jobsPublished_;
    }
    waitForJobs(target);
    collectCompleted();
}

void RenderQueue::runSync(ServiceFn fn, void* argument) {
    assert(std::this_thread::get_id() != executorThread_ || !threaded());
    if (beforeWait_) beforeWait_(beforeWaitContext_);
    if (beforePublish_) beforePublish_(beforePublishContext_);
    publishPartial();
    Job job;
    job.service = fn;
    job.argument = argument;
    uint64_t target;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        jobs_.push_back(std::move(job));
        target = ++jobsPublished_;
    }
    if (threaded()) jobsAdded_.notify_one();
    else executePending();
    waitForJobs(target);
    collectCompleted();
}

void RenderQueue::post(ServiceFn fn, void* argument) {
    Job job;
    job.service = fn;
    job.argument = argument;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        jobs_.push_back(std::move(job));
        ++jobsPublished_;
    }
    if (threaded()) jobsAdded_.notify_one();
    else if (std::this_thread::get_id() == executorThread_) executePending();
}

void RenderQueue::runJob(Job& job) {
    struct FlagScope {
        bool& flag;
        bool saved;
        FlagScope(bool& f, bool on) : flag(f), saved(f) { if (on) flag = true; }
        ~FlagScope() { flag = saved; }
    } inlineScope(inlineExecuting_, !threaded()), bufferScope(t_executesBuffer, job.buffer != nullptr);
    uint64_t commands = 0;
    bool endsFrame = false;
    const auto start = std::chrono::steady_clock::now();
    if (job.buffer) {
        job.buffer->runPreparations(executor_);
        if (bufferExecutor_) bufferExecutor_->execute(*job.buffer, executor_);
        else job.buffer->execute(executor_);
        commands = job.buffer->commandCount();
        endsFrame = job.buffer->endsFrame();
    } else {
        job.service(executor_, job.argument);
    }
    executeNanoseconds_.fetch_add(nanosecondsSince(start), std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(mutex_);
    if (job.buffer) {
        executedBuffers_.fetch_add(1, std::memory_order_relaxed);
        executedCommands_.fetch_add(commands, std::memory_order_relaxed);
        finished_.push_back(std::move(job.buffer));
    }
    if (endsFrame) executedFrames_.fetch_add(1, std::memory_order_release);
    ++jobsFinished_;
    progress_.notify_all();
}

void RenderQueue::executePending() {
    for (;;) {
        Job job;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (jobs_.empty()) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        runJob(job);
    }
}

void RenderQueue::renderThreadMain() {
    SetThreadDescription(GetCurrentThread(), kRenderThreadName);
    t_rendersFrames = true;
    nativeThreadId_.store(GetCurrentThreadId(), std::memory_order_release);
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            const auto somethingToDo = [this] { return stopping_ || !jobs_.empty(); };
            if (!somethingToDo()) {
                const auto start = std::chrono::steady_clock::now();
                jobsAdded_.wait(lock, somethingToDo);
                starvedNanoseconds_.fetch_add(nanosecondsSince(start), std::memory_order_relaxed);
            }
            if (jobs_.empty()) return;   // stopping, and everything published has run
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        runJob(job);
    }
}

void RenderQueue::shutdown() {
    if (shutDown_) return;
    shutDown_ = true;
    publishPartial();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    jobsAdded_.notify_all();
    if (thread_.joinable()) thread_.join();
    executePending();
    collectCompleted(true);
}

}   // namespace g64ms
