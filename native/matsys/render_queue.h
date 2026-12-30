// RenderQueue: hands the buffers the game thread records to a render thread that executes them in order, and paces
// the two (section 3.4 of docs/materialsystem-rewrite.md).
//
//   game thread:   record into recording() ... endFrame() ... record ... endFrame()
//   render thread: execute buffer, execute buffer, ...   (named "MatRender"; the only thread that calls the executor)
//
// Rules the queue keeps:
//  - The game thread is at most `maxLead` frames ahead of the render thread. endFrame() publishes the frame and then
//    waits only if more than `maxLead` published frames are still unexecuted; otherwise it never waits.
//  - Everything recorded runs in recording order. A synchronous call (runSync, drain) publishes what is recorded so
//    far first, so the work it asks for sees every earlier command's effect.
//  - Objects a buffer retains are released on the game thread, when it collects the buffer after execution.
//  - A queue made inline (no thread) executes at the moment of publication, on the game thread: the single-thread
//    debug mode, whose result must equal the threaded one.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "frame_buffer.h"

namespace g64ms {

// Work the render thread runs between buffers on the game thread's behalf; the game thread waits for it.
using ServiceFn = void (*)(void* executor, void* argument);

// Runs a buffer's commands in its place (parallel_draws.h); the commands' executor is the queue's.
class BufferExecutor {
public:
    virtual ~BufferExecutor() = default;
    virtual void execute(const FrameBuffer& buffer, void* executor) = 0;
};

struct RenderQueueConfig {
    void* executor = nullptr;
    int maxLead = 2;          // published, unexecuted frames the game thread may be ahead by
    bool threaded = true;     // false: execute inline at publication
    BufferExecutor* bufferExecutor = nullptr;   // null: the buffer runs its commands itself
};

struct RenderQueueStats {
    uint64_t framesRecorded = 0;     // frames the game thread closed
    uint64_t framesExecuted = 0;     // frames the render thread finished
    uint64_t buffersExecuted = 0;
    uint64_t commandsExecuted = 0;
    uint64_t gameWaits = 0;          // times the game thread had to wait (pacing, drain or a synchronous call)
    uint64_t pacingWaits = 0;        // the part of gameWaits caused by the frame lead
    uint64_t waitNanoseconds = 0;
    uint64_t executeNanoseconds = 0; // the executor's time in jobs (the render thread's busy time)
    uint64_t starvedNanoseconds = 0; // the render thread's waits for something to execute
    uint64_t maxLeadSeen = 0;        // the largest number of published, unexecuted frames at any publication
};

class RenderQueue {
public:
    explicit RenderQueue(const RenderQueueConfig& config);
    RenderQueue(const RenderQueue&) = delete;
    RenderQueue& operator=(const RenderQueue&) = delete;
    ~RenderQueue();   // shutdown()

    // ---- game thread

    // The buffer commands are recorded into.
    FrameBuffer& recording() {
        if (hasLate_.load(std::memory_order_acquire) && !recordingLate_) recordLate();
        return *recording_;
    }
    // Whether the caller is the thread that records, the one the queue was made on. Any thread.
    bool onRecorder() const { return std::this_thread::get_id() == recorderThread_; }
    // Any thread: has the game thread call `record` before it records its next command, so before anything that uses its result.
    void recordLater(std::function<void()> record);

    // Closes the frame: publishes the recording buffer, starts a new one, and applies the frame lead.
    void endFrame();
    // Publishes what is recorded without closing the frame (a flush in the middle of a frame).
    void publishPartial();
    // Publishes, then waits until the render thread has executed everything published.
    void drain();
    // Publishes, then has the render thread run `fn(executor, argument)` after all earlier commands, and waits for it.
    void runSync(ServiceFn fn, void* argument);
    // Has the render thread run `fn(executor, argument)` between buffers, after the jobs published before it; does not wait. Any thread.
    // On a queue without a thread the job runs the next time the game thread publishes or waits.
    void post(ServiceFn fn, void* argument);
    // Runs what was posted, on a queue without a thread and its own thread, outside a job; does nothing otherwise.
    void runPosted() { if (!threaded() && !inlineExecuting_ && std::this_thread::get_id() == executorThread_) executePending(); }
    // Releases the retained objects of the buffers the render thread finished. Called by endFrame and drain; callable
    // by itself to release early. A buffer marked holdForFrame waits until the last one of its frame has run, unless `all`.
    // endFrame gives it a time limit: the first frames after a load keep far more objects than others.
    void collectCompleted(bool all = false) { collect(all, (std::chrono::steady_clock::time_point::max)()); }
    // Executes what is published, stops the render thread and releases everything. Safe to call twice.
    void shutdown();
    // Game thread: `fn(context)` runs at the start of drain, runSync and endFrame, before anything is published for the wait.
    // A recorder that hands commands to the render thread later than it reserves their place (the studio drawer's slots)
    // completes them here, or the render thread would wait for them while the game thread waits for the render thread.
    void setBeforeWait(void (*fn)(void* context), void* context) { beforeWait_ = fn; beforeWaitContext_ = context; }
    // Game thread: `fn(context)` runs before a buffer is handed to the executor, and at the start of drain and runSync. What it does
    // is done before any command recorded so far runs: uploads that were left to be submitted together are submitted here.
    void setBeforePublish(void (*fn)(void* context), void* context) { beforePublish_ = fn; beforePublishContext_ = context; }

    // Counts the buffers published so far: an object the game thread keeps alive for a buffer is stamped with it, so one
    // keepalive per buffer is enough however often the buffer uses the object.
    uint64_t bufferSerial() const { return bufferSerial_; }
    uint64_t frameNumber() const { return stats_.framesRecorded; }     // the frame being recorded has this number
    uint64_t framesExecuted() const { return executedFrames_.load(std::memory_order_acquire); }
    RenderQueueStats stats() const;
    uint64_t starvedNanoseconds() const { return starvedNanoseconds_.load(std::memory_order_relaxed); }
    bool threaded() const { return thread_.joinable(); }
    int maxLead() const { return maxLead_; }
    // The thread that executes commands (the game thread when inline).
    std::thread::id executorThread() const { return executorThread_; }
    // True on the thread that is executing commands right now: the render thread, or the game thread while it runs the published jobs
    // inline. Code the executor calls back into (a proxy, a shader) uses it to read the executor's state, not the recording one.
    bool onExecutor() const { return threaded() ? std::this_thread::get_id() == executorThread_ : inlineExecuting_; }
    // `enter` is called on the game thread right before (true) and after (false) it waits for the render thread. Null: nobody asks.
    static void setWaitObserver(void (*enter)(bool begins)) { waitObserver_.store(enter, std::memory_order_release); }
    // The Windows thread id of the render thread; 0 while the queue runs inline.
    unsigned long nativeThreadId() const { return nativeThreadId_.load(std::memory_order_acquire); }

private:
    struct Job {
        std::unique_ptr<FrameBuffer> buffer;   // null for a service call
        ServiceFn service = nullptr;
        void* argument = nullptr;
    };

    struct ObservedWait;
    static inline std::atomic<void (*)(bool)> waitObserver_{nullptr};

    void recordLate();
    void publish(bool endsFrame);
    void collect(bool all, std::chrono::steady_clock::time_point deadline);
    void collectWithinFrame();
    void runJob(Job& job);
    void renderThreadMain();
    std::unique_ptr<FrameBuffer> takeFreeBuffer();
    void executePending();                       // inline mode: runs the published jobs now
    void waitForJobs(uint64_t jobCount);         // until `jobCount` jobs have finished

    void* executor_;
    BufferExecutor* bufferExecutor_;
    int maxLead_;

    std::unique_ptr<FrameBuffer> recording_;
    const std::thread::id recorderThread_ = std::this_thread::get_id();
    std::mutex lateMutex_;
    std::vector<std::function<void()>> late_;   // under lateMutex_
    std::atomic<bool> hasLate_{false};
    bool recordingLate_ = false;                // game thread
    RenderQueueStats stats_;

    std::mutex mutex_;
    std::condition_variable jobsAdded_;     // render thread waits on it
    std::condition_variable progress_;      // game thread waits on it
    std::deque<Job> jobs_;                  // published, not yet started
    std::vector<std::unique_ptr<FrameBuffer>> finished_;   // executed, waiting for the game thread to recycle
    static constexpr size_t kMaxFreeBuffers = 16;
    std::vector<std::unique_ptr<FrameBuffer>> free_;
    std::vector<std::unique_ptr<FrameBuffer>> held_;       // game thread: executed, but their frame has not been, or not released in time
    uint64_t bufferSerial_ = 0;             // game thread only
    uint64_t jobsPublished_ = 0;            // under mutex_
    uint64_t jobsFinished_ = 0;             // under mutex_
    bool stopping_ = false;                 // under mutex_

    std::atomic<uint64_t> executedFrames_{0};
    std::atomic<uint64_t> executedBuffers_{0};
    std::atomic<uint64_t> executedCommands_{0};
    std::atomic<uint64_t> executeNanoseconds_{0};
    std::atomic<uint64_t> starvedNanoseconds_{0};
    std::thread::id executorThread_;
    std::atomic<unsigned long> nativeThreadId_{0};
    std::thread thread_;
    bool shutDown_ = false;
    bool inlineExecuting_ = false;          // game thread, inline mode: a job is running
    void (*beforeWait_)(void*) = nullptr;   // game thread
    void* beforeWaitContext_ = nullptr;
    void (*beforePublish_)(void*) = nullptr;   // game thread
    void* beforePublishContext_ = nullptr;
};

}   // namespace g64ms
