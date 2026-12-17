// Asynchronous reads: the AsyncReadMultiple family. A request is resolved and issued by a small pool of
// worker threads, reads run as overlapped I/O, and the completions come back on the same pool, which
// calls the request's callback. One engine serves the whole process (the completion port is global).
//
// Status values and the request flags keep the stock semantics: flag 1 (alloc, caller frees) and
// flag 5 (the same, finished before AsyncReadMultiple returns) are what the model loader sends.
#pragma once
#include "abi.h"
#include "file_system.h"
#include "io.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace g64fs {

// Buffers handed out for AllocOptimalReadBuffer and for async reads that allocate. The alignment suits
// unbuffered reads on 4K-sector disks.
void* allocateReadBuffer(size_t bytes);
void freeReadBuffer(void* buffer);

class AsyncEngine;

// One request. Handed to the caller as FSAsyncControl_t; the caller releases it with AsyncRelease.
class AsyncJob : public OVERLAPPED {
public:
    AsyncJob(AsyncEngine& engine, const FileAsyncRequest& request);
    ~AsyncJob();

    void addRef() { references_.fetch_add(1, std::memory_order_relaxed); }
    void release();

private:
    friend class AsyncEngine;

    AsyncEngine& engine_;
    std::atomic<int> references_{1};   // held by whoever runs the job until it finishes
    std::atomic<AsyncStatus> status_{AsyncStatus::Pending};
    // Set by the one thread that runs or aborts the job: a worker, a caller of AsyncFinish that would
    // otherwise wait for a worker, or AsyncAbort on a job that has not started.
    std::atomic<bool> claimed_{false};
    std::atomic<bool> abortRequested_{false};
    FileAsyncRequest request_;         // the caller's request with its strings and data pointer replaced by ours
    std::string fileName_;
    std::string pathId_;
    bool hasPathId_;
    uint64_t sequence_ = 0;

    // Set while the request runs. source_ is published by the store of InProgress to status_.
    SearchPathPtr keepPackMounted_;
    IoFile looseFile_;
    const IoFile* source_ = nullptr;
    uint64_t sourceOffset_ = 0;
    size_t sourceLength_ = 0;          // bytes to read from source_, after the part served from preload
    size_t preloadLength_ = 0;         // bytes already copied from the pack's preload data
    void* buffer_ = nullptr;
    bool systemBuffer_ = false;        // allocated by allocateReadBuffer; freed with the job unless the caller keeps it
    int bytesRead_ = 0;
};

class AsyncEngine {
public:
    explicit AsyncEngine(const FileSystem& fileSystem) : fileSystem_(fileSystem) {}

    // Queues the request, or runs it before returning when it carries the sync flag. `control`, when not null,
    // receives the job; the caller then owes one release(). Returns Ok when queued, else the error of a request
    // that failed at once (or the final status of a synchronous one).
    AsyncStatus submit(const FileAsyncRequest& request, AsyncJob** control);

    // With `wait`, a job no worker has started yet runs on the calling thread instead of waiting its turn.
    static AsyncStatus finish(AsyncJob* job, bool wait);
    static AsyncStatus getResult(AsyncJob* job, void** data, int* size);
    static AsyncStatus abort(AsyncJob* job);
    static AsyncStatus status(AsyncJob* job);

    // Finishes every job whose priority is at least `priority`, as finish(job, true) does for one.
    void finishAll(int priority);

private:
    friend class AsyncJob;

    static constexpr int kWorkerCount = 4;

    // Workers take two kinds of packets from the completion port: a finished read (an OVERLAPPED, completion
    // key 0) and a "start the next queued job" token (no OVERLAPPED, the engine's address as the key).
    static bool runsLater(const AsyncJob* a, const AsyncJob* b);
    static void startWorkers();
    static void workerLoop();
    static void completeRead(AsyncJob& job, DWORD bytes, DWORD error);
    void startNext();
    void startRead(AsyncJob& job);

    // Resolves the request, allocates its buffer and copies what the pack keeps in memory. Ok with
    // `needsRead` false means the job is complete; an error status means it failed.
    AsyncStatus prepare(AsyncJob& job, bool& needsRead);
    AsyncStatus runBlocking(AsyncJob& job);
    void finishJob(AsyncJob& job, AsyncStatus result);

    const FileSystem& fileSystem_;
    std::mutex mutex_;                         // guards queue_, live_ and nextSequence_
    std::vector<AsyncJob*> queue_;             // a heap, highest priority first; holds a reference to each job
    std::unordered_set<AsyncJob*> live_;
    uint64_t nextSequence_ = 0;
};

}   // namespace g64fs
