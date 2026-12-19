// The engine behind g64stream.h: the request queue, the workers, the backends that read.
//
// Workers block on one completion port and take two kinds of packets from it:
//   - a start token (no OVERLAPPED, the engine's address as the key): pop the most urgent queued request and start it;
//   - a finished read (the request's OVERLAPPED), from overlapped I/O or posted by the IoRing thread.
// Starting a request resolves its name, allocates its buffer and issues the read; the completion packet comes back
// to any worker, which ends the request: Decode as a core job, then Done.
#pragma once
#include "g64stream.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace g64stream {

class Engine;
class RingBackend;

struct File {
    HANDLE handle = INVALID_HANDLE_VALUE;
    uint64_t size = 0;
    std::atomic<int> refs{1};
};

// Key of a completion packet that comes from the IoRing thread: the low 32 bits carry the HRESULT of the read.
constexpr ULONG_PTR kRingKeyFlag = ULONG_PTR{1} << 32;

class Request : public OVERLAPPED {
public:
    Request(Engine& engine, const G64StreamReadDesc& desc);
    Request(Engine& engine, const G64StreamTaskDesc& desc);
    ~Request();

    void addRef() { references_.fetch_add(1, std::memory_order_relaxed); }
    void release();

    int status() const { return status_.load(); }
    // The data of an OK request that reads, and the bytes it holds once the status is final.
    int result(void** data, uint64_t* bytes) const {
        const int current = status_.load();
        if (data) *data = current == G64_STREAM_OK && !(flags_ & G64_STREAM_EXISTS_ONLY) ? buffer_ : nullptr;
        if (bytes) *bytes = current >= G64_STREAM_OK ? bytesDone_ : 0;
        return current;
    }

private:
    friend class Engine;
    friend class RingBackend;

    Engine& engine_;
    std::atomic<int> references_{1};
    std::atomic<int> status_{G64_STREAM_QUEUED};
    std::atomic<bool> claimed_{false};          // set by the one thread that runs or aborts the request
    std::atomic<bool> abortRequested_{false};
    std::atomic<bool> readEnded_{false};        // the status is final; Decode is queued or has run
    std::atomic<bool> finished_{false};         // Decode and Done have returned
    std::atomic<G64Counter*> decodeCounter_{nullptr};

    // The description, copied.
    const G64StreamResolver* resolver_ = nullptr;
    std::string path_, pathId_;
    bool hasPathId_ = false;
    File* file_ = nullptr;                      // a reference taken at submission
    uint64_t offset_ = 0, bytes_ = 0;
    void* dest_ = nullptr;
    void* (*alloc_)(void*, uint64_t) = nullptr;
    uint32_t flags_ = 0;
    G64Priority cls_ = G64_STREAM;
    int rank_ = 0;
    uint64_t sequence_ = 0;
    G64StreamStage decode_ = nullptr;
    G64Priority decodeCls_ = G64_LOAD;
    G64StreamStage done_ = nullptr;
    int (*run_)(void*, uint64_t*) = nullptr;    // set for a task
    void* group_ = nullptr;
    void* ctx_ = nullptr;
    int64_t submittedTicks_ = 0;
    bool holdsSlot_ = false;                    // counted in Engine::running_ from its start until it ends

    // Set while the request runs.
    G64StreamSource source_ = {};
    bool hasSource_ = false;
    File* ownedFile_ = nullptr;                 // the file read, opened from source_.osPath or a reference to source_.file; released with the request
    const File* readFile_ = nullptr;
    uint64_t readOffset_ = 0;
    size_t readLength_ = 0;
    size_t preloadLength_ = 0;
    void* buffer_ = nullptr;
    bool ownBuffer_ = false;                    // allocated by the engine
    uint64_t bytesDone_ = 0;
};

class Engine {
public:
    static Engine& get();

    // files
    static File* openFile(const char* path);
    static void addRefFile(File* file) { file->refs.fetch_add(1, std::memory_order_relaxed); }
    static void releaseFile(File* file);
    static size_t readAt(const File& file, uint64_t offset, void* destination, size_t length);

    // requests
    int submitRead(const G64StreamReadDesc& desc, G64StreamRequest** out);
    int submitTask(const G64StreamTaskDesc& desc, G64StreamRequest** out);
    int wait(Request& request, G64Priority help);
    void cancel(Request& request);
    void setPriority(Request& request, G64Priority cls, int rank);
    void waitAll(void* group, G64Priority cls, int rank);
    void cancelAll(void* group);
    void suspend(void* group);
    void resume(void* group);
    void stats(G64StreamStats& out);
    int backend() const { return backend_; }

    static void* allocateBuffer(size_t bytes);
    static void freeBuffer(void* buffer);

private:
    friend class Request;
    friend class RingBackend;

    Engine();
    void startWorkers();
    static void workerLoop();

    static bool runsLater(const Request* a, const Request* b);
    int enqueue(Request* request, G64StreamRequest** out);
    void startNext();
    bool suspendedLocked(const void* group) const;
    void start(Request& request);
    void issueRead(Request& request);
    void completeRead(Request& request, DWORD bytes, DWORD error);
    int prepare(Request& request, bool& needsRead);
    int runInline(Request& request, bool inlineDecode);
    int runTask(Request& request);
    void finish(Request& request, int result, bool inlineDecode);
    void afterDecode(Request& request);
    static void decodeJob(void* context);
    G64Counter* acquireCounter();
    void recycleCounter(G64Counter* counter);
    void recordStart(Request& request);
    void releaseSlot();

    HANDLE port_ = nullptr;
    int backend_ = G64_STREAM_BACKEND_OVERLAPPED;
    std::unique_ptr<RingBackend> ring_;
    const G64Core* core_ = nullptr;

    std::mutex mutex_;                          // guards queue_, parked_, live_, suspended_, counters_ and sequence_
    std::vector<Request*> queue_;               // a heap, most urgent first; holds a reference to each request
    std::vector<Request*> parked_;              // popped while their group was suspended; hold a reference too
    std::unordered_set<Request*> live_;
    std::vector<void*> suspended_;
    std::vector<G64Counter*> counters_;         // decode counters not in use; reused once they read zero
    uint64_t nextSequence_ = 0;
    int running_ = 0;                           // requests started by a worker and not yet ended; guarded by mutex_

    std::atomic<uint64_t> submitted_{0}, finished_{0}, aborted_{0}, failed_{0}, bytesRead_{0};
    std::atomic<uint32_t> readsInFlight_{0}, readsPeak_{0};
    std::atomic<uint64_t> started_[G64_PRIORITIES] = {};
    std::atomic<uint64_t> waitTicks_[G64_PRIORITIES] = {};
    std::atomic<uint64_t> waitMaxTicks_[G64_PRIORITIES] = {};
};

// ring.cpp: the IoRing backend. Reads are handed over from any worker; each one comes back as a packet on the port.
class RingBackend {
public:
    // Null when this system has no IoRing.
    static std::unique_ptr<RingBackend> create(HANDLE port);
    ~RingBackend();
    void read(HANDLE file, void* destination, uint32_t length, uint64_t offset, OVERLAPPED* tag);

private:
    struct Impl;
    explicit RingBackend(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}   // namespace g64stream
