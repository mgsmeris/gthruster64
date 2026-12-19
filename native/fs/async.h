// Asynchronous reads: the AsyncReadMultiple family, served on top of g64stream.dll. A request becomes a stream read
// that names its file through this file system's resolver (search paths, packs, preload data); the stream queues it
// by priority, reads it and calls back, and the callback of the caller runs on the stream's completion thread.
// Writes run as stream tasks.
//
// Status values and the request flags keep the stock semantics: flag 1 (alloc, caller frees) and
// flag 5 (the same, finished before AsyncReadMultiple returns) are what the model loader sends.
#pragma once
#include "abi.h"
#include "file_system.h"
#include "io.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace g64fs {

// Buffers handed out for AllocOptimalReadBuffer and for async reads that allocate. The alignment suits
// unbuffered reads on 4K-sector disks. They come from g64stream.dll, which frees them too, so a buffer can cross
// the DLLs of ours that share the stream.
void* allocateReadBuffer(size_t bytes);
void freeReadBuffer(void* buffer);

class AsyncEngine;

// What an asynchronous write does: AsyncWrite and AsyncAppend carry their own copy of the bytes, AsyncAppendFile names
// a file to read through the search paths.
struct WriteTask {
    std::string target;        // as the caller named it
    std::vector<uint8_t> bytes;
    std::string appendFrom;    // AsyncAppendFile only
    bool append = false;
    bool fromFile = false;
};

// One request. Handed to the caller as FSAsyncControl_t; the caller releases it with AsyncRelease.
class AsyncJob {
public:
    AsyncJob(AsyncEngine& engine, const FileAsyncRequest& request);
    ~AsyncJob();

    void addRef() { references_.fetch_add(1, std::memory_order_relaxed); }
    void release();

private:
    friend class AsyncEngine;

    AsyncEngine& engine_;
    std::atomic<int> references_{1};   // held by the stream until the caller's callback has returned
    G64StreamRequest* stream_ = nullptr;
    FileAsyncRequest request_;         // the caller's request with its strings replaced by ours
    std::string fileName_;
    std::string pathId_;
    bool hasPathId_;
    std::unique_ptr<WriteTask> write_;   // set for a write: the job writes instead of reads
    void* buffer_ = nullptr;
    bool systemBuffer_ = false;        // allocated by allocateReadBuffer; freed with the job unless the caller keeps it
};

class AsyncEngine {
public:
    explicit AsyncEngine(const FileSystem& fileSystem);

    // Queues the request, or runs it before returning when it carries the sync flag. `control`, when not null,
    // receives the job; the caller then owes one release(). Returns Ok when queued, else the error of a request
    // that failed at once (or the final status of a synchronous one).
    AsyncStatus submit(const FileAsyncRequest& request, AsyncJob** control);

    // Queues a write of `bytes` bytes (copied now: the caller's memory is not needed once this returns) to `target`.
    AsyncStatus submitWrite(std::string target, const void* source, int bytes, bool append, AsyncJob** control);
    AsyncStatus submitAppendFile(std::string target, std::string source, AsyncJob** control);

    // Moves a job that has not started to its new place in the queue; a running job keeps going.
    static void setPriority(AsyncJob* job, int priority);
    // Aborts every job that has not finished, and waits for them.
    void abortAll();
    // While suspended, no queued job starts; jobs already reading finish.
    void suspend();
    void resume();

    // With `wait`, a job no worker has started yet runs on the calling thread instead of waiting its turn.
    static AsyncStatus finish(AsyncJob* job, bool wait);
    static AsyncStatus getResult(AsyncJob* job, void** data, int* size);
    static AsyncStatus abort(AsyncJob* job);
    static AsyncStatus status(AsyncJob* job);

    // Finishes every job whose priority is at least `priority`, as finish(job, true) does for one.
    void finishAll(int priority);

    // The lookup the stream calls for a request by name; other modules of ours (the data cache) read through it too.
    const G64StreamResolver* resolver() const { return &resolver_; }

private:
    friend class AsyncJob;

    static bool resolve(void* context, const char* path, const char* pathId, bool existsOnly, G64StreamSource* out);
    static void releaseSource(void* context, void* keepAlive);
    static void* allocateFor(void* context, uint64_t bytes);
    static void onDone(G64StreamRequest* request, void* context);
    static int runWrite(void* context, uint64_t* bytes);

    AsyncStatus submitJob(AsyncJob* job, AsyncJob** control);
    AsyncStatus performWrite(AsyncJob& job, uint64_t& bytesWritten);

    const FileSystem& fileSystem_;
    G64StreamResolver resolver_;
};

}   // namespace g64fs
