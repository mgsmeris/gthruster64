#include "async.h"

#include "report.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <mutex>
#include <thread>

namespace g64fs {
namespace {

constexpr size_t kReadBufferAlignment = 4096;

bool isActive(AsyncStatus status) {
    return status == AsyncStatus::Pending || status == AsyncStatus::InProgress || status == AsyncStatus::Unserviced;
}

}   // namespace

void* allocateReadBuffer(size_t bytes) { return _aligned_malloc(bytes == 0 ? 1 : bytes, kReadBufferAlignment); }
void freeReadBuffer(void* buffer) { _aligned_free(buffer); }

AsyncJob::AsyncJob(AsyncEngine& engine, const FileAsyncRequest& request)
    : OVERLAPPED{}, engine_(engine), request_(request), fileName_(request.fileName), hasPathId_(request.pathId != nullptr) {
    if (hasPathId_) pathId_ = request.pathId;
    request_.fileName = fileName_.c_str();
    request_.pathId = hasPathId_ ? pathId_.c_str() : nullptr;
}

AsyncJob::~AsyncJob() {
    const bool callerKeepsBuffer = (request_.flags & kAsyncAllocNoFree) != 0 && status_.load() == AsyncStatus::Ok;
    if (systemBuffer_ && !callerKeepsBuffer) freeReadBuffer(buffer_);
}

void AsyncJob::release() {
    if (references_.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
}

AsyncStatus AsyncEngine::submit(const FileAsyncRequest& request, AsyncJob** control) {
    if (control) *control = nullptr;
    if (!request.fileName) return AsyncStatus::FileOpen;
    if ((request.flags & kAsyncFreeDataPtr) && request.data) {
        report("filesystem: an async request with FSASYNC_FLAGS_FREEDATAPTR and a caller buffer is not supported (%s)\n", request.fileName);
        return AsyncStatus::Failure;
    }

    AsyncJob* job = new AsyncJob(*this, request);
    if (control) {
        job->addRef();
        *control = job;
    }
    const bool synchronous = (request.flags & kAsyncSync) != 0;
    if (synchronous) job->claimed_.store(true);
    else job->addRef();   // the queue's reference
    {
        std::lock_guard<std::mutex> lock(mutex_);
        live_.insert(job);
        if (!synchronous) {
            job->sequence_ = nextSequence_++;
            queue_.push_back(job);
            std::push_heap(queue_.begin(), queue_.end(), &AsyncEngine::runsLater);
        }
    }
    if (synchronous) return runBlocking(*job);

    static std::once_flag workersStarted;
    std::call_once(workersStarted, &AsyncEngine::startWorkers);
    PostQueuedCompletionStatus(completionPort(), 0, reinterpret_cast<ULONG_PTR>(this), nullptr);
    return AsyncStatus::Ok;
}

// The workers live for the rest of the process and run this DLL's code whenever a packet arrives, so the
// DLL is pinned: a FreeLibrary by the engine must not unmap it under them.
void AsyncEngine::startWorkers() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(&AsyncEngine::workerLoop), &self))
        report("filesystem: cannot pin the DLL for the async workers, error %lu\n", GetLastError());
    for (int i = 0; i < kWorkerCount; ++i) std::thread(workerLoop).detach();
}

// Heap order: the job that runs first is the one with the highest priority, and among equals the earlier one.
bool AsyncEngine::runsLater(const AsyncJob* a, const AsyncJob* b) {
    if (a->request_.priority != b->request_.priority) return a->request_.priority < b->request_.priority;
    return a->sequence_ > b->sequence_;
}

void AsyncEngine::workerLoop() {
    for (;;) {
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* overlapped = nullptr;
        const BOOL succeeded = GetQueuedCompletionStatus(completionPort(), &bytes, &key, &overlapped, INFINITE);
        if (overlapped) completeRead(*static_cast<AsyncJob*>(overlapped), succeeded ? bytes : 0, succeeded ? 0 : GetLastError());
        else if (key) reinterpret_cast<AsyncEngine*>(key)->startNext();
        else if (!succeeded) return;
    }
}

void AsyncEngine::startNext() {
    AsyncJob* job;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty()) return;
        std::pop_heap(queue_.begin(), queue_.end(), &AsyncEngine::runsLater);
        job = queue_.back();
        queue_.pop_back();
    }
    if (!job->claimed_.exchange(true)) startRead(*job);
    job->release();   // the queue's reference
}

void AsyncEngine::startRead(AsyncJob& job) {
    bool needsRead = false;
    const AsyncStatus prepared = prepare(job, needsRead);
    if (prepared != AsyncStatus::Ok) return finishJob(job, prepared);
    if (!needsRead) {
        job.bytesRead_ = static_cast<int>(job.preloadLength_);
        return finishJob(job, AsyncStatus::Ok);
    }

    // InProgress first, then the abort test: an AsyncAbort that misses this test sees InProgress and cancels the read.
    job.status_.store(AsyncStatus::InProgress);
    if (job.abortRequested_.load()) return finishJob(job, AsyncStatus::Aborted);

    const uint64_t position = job.sourceOffset_;
    job.Internal = job.InternalHigh = 0;
    job.Offset = static_cast<DWORD>(position);
    job.OffsetHigh = static_cast<DWORD>(position >> 32);
    job.hEvent = nullptr;
    const bool started = ReadFile(job.source_->native(), static_cast<char*>(job.buffer_) + job.preloadLength_,
                                  static_cast<DWORD>(job.sourceLength_), nullptr, &job) != FALSE;
    if (!started && GetLastError() != ERROR_IO_PENDING) finishJob(job, AsyncStatus::Reading);
}

// A read issued for sourceLength_ > 0 bytes that returns none (ERROR_HANDLE_EOF included) means the file is
// shorter than its size said, as for a pack whose chunk file was cut: that is a read error, as in runBlocking.
void AsyncEngine::completeRead(AsyncJob& job, DWORD bytes, DWORD error) {
    AsyncStatus result = AsyncStatus::Ok;
    if (error == ERROR_OPERATION_ABORTED || (error != 0 && job.abortRequested_.load())) result = AsyncStatus::Aborted;
    else if ((error != 0 && error != ERROR_HANDLE_EOF) || bytes == 0) result = AsyncStatus::Reading;
    job.bytesRead_ = static_cast<int>(job.preloadLength_ + (error == 0 ? bytes : 0));
    job.engine_.finishJob(job, result);
}

AsyncStatus AsyncEngine::prepare(AsyncJob& job, bool& needsRead) {
    needsRead = false;
    Location location;
    if (!fileSystem_.locateFile(job.fileName_, job.hasPathId_ ? job.pathId_.c_str() : nullptr, kFilterNone, location))
        return AsyncStatus::FileOpen;
    if (job.request_.bytes < 0) return AsyncStatus::Ok;   // existence test

    const uint64_t offset = static_cast<uint64_t>(std::max(job.request_.offset, 0));
    const uint64_t available = offset < location.size ? location.size - offset : 0;
    const uint64_t wantedBytes = job.request_.bytes > 0 ? std::min<uint64_t>(job.request_.bytes, available) : available;
    // The byte count goes back to the caller as an int and one ReadFile takes a DWORD.
    if (wantedBytes >= INT_MAX) return AsyncStatus::Failure;
    const size_t wanted = static_cast<size_t>(wantedBytes);
    const size_t terminator = (job.request_.flags & kAsyncNullTerminate) ? 1 : 0;

    if (job.request_.data) {
        job.buffer_ = job.request_.data;
    } else if (job.request_.alloc) {
        job.buffer_ = job.request_.alloc(job.fileName_.c_str(), static_cast<unsigned>(wanted + terminator));
    } else {
        job.buffer_ = allocateReadBuffer(wanted + terminator);
        job.systemBuffer_ = job.buffer_ != nullptr;
    }
    if (!job.buffer_) return AsyncStatus::NoMemory;
    job.request_.data = job.buffer_;

    if (location.isPackFile()) {
        PackSource source;
        if (!location.searchPath->pack->openEntry(location.packEntry, source)) return AsyncStatus::FileOpen;
        const uint64_t preloadSize = source.preloadLength;
        job.preloadLength_ = offset < preloadSize ? static_cast<size_t>(std::min<uint64_t>(wanted, preloadSize - offset)) : 0;
        if (job.preloadLength_) std::memcpy(job.buffer_, source.preload + offset, job.preloadLength_);
        job.sourceLength_ = wanted - job.preloadLength_;
        if (job.sourceLength_) {
            job.source_ = source.file;
            if (!job.source_) return AsyncStatus::FileOpen;
            job.sourceOffset_ = source.fileOffset + (offset + job.preloadLength_ - preloadSize);
            job.keepPackMounted_ = location.searchPath;
        }    } else if (wanted != 0) {
        if (!job.looseFile_.open(location.osPath.c_str())) return AsyncStatus::FileOpen;
        job.source_ = &job.looseFile_;
        job.sourceOffset_ = offset;
        job.sourceLength_ = wanted;
    }
    needsRead = job.sourceLength_ != 0;
    return AsyncStatus::Ok;
}

AsyncStatus AsyncEngine::runBlocking(AsyncJob& job) {
    bool needsRead = false;
    AsyncStatus result = prepare(job, needsRead);
    job.status_.store(AsyncStatus::InProgress);
    job.bytesRead_ = static_cast<int>(job.preloadLength_);
    if (result == AsyncStatus::Ok && needsRead) {
        const size_t got = job.source_->readAt(job.sourceOffset_, static_cast<char*>(job.buffer_) + job.preloadLength_, job.sourceLength_);
        job.bytesRead_ += static_cast<int>(got);
        if (got == 0) result = AsyncStatus::Reading;
    }
    finishJob(job, result);
    return result;
}

void AsyncEngine::finishJob(AsyncJob& job, AsyncStatus result) {
    if (result == AsyncStatus::Ok && (job.request_.flags & kAsyncNullTerminate) && job.buffer_)
        static_cast<char*>(job.buffer_)[job.bytesRead_] = '\0';
    if (job.request_.callback) job.request_.callback(job.request_, job.bytesRead_, result);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        live_.erase(&job);
    }
    job.status_.store(result);
    job.status_.notify_all();
    job.release();
}

AsyncStatus AsyncEngine::finish(AsyncJob* job, bool wait) {
    if (!job) return AsyncStatus::Failure;
    if (wait && !job->claimed_.exchange(true)) job->engine_.runBlocking(*job);
    AsyncStatus current = job->status_.load();
    while (wait && isActive(current)) {
        job->status_.wait(current);
        current = job->status_.load();
    }
    return current;
}

AsyncStatus AsyncEngine::getResult(AsyncJob* job, void** data, int* size) {
    if (data) *data = nullptr;
    if (size) *size = 0;
    if (!job) return AsyncStatus::Failure;
    const AsyncStatus current = job->status_.load();
    if (current == AsyncStatus::Ok) {
        if (data && job->request_.bytes >= 0) *data = job->buffer_;
        if (size) *size = job->bytesRead_;
    }
    return current;
}

AsyncStatus AsyncEngine::abort(AsyncJob* job) {
    if (!job) return AsyncStatus::Failure;
    if (!job->claimed_.exchange(true)) {
        job->engine_.finishJob(*job, AsyncStatus::Aborted);
        return AsyncStatus::Ok;
    }
    job->abortRequested_.store(true);
    if (job->status_.load() == AsyncStatus::InProgress && job->source_) CancelIoEx(job->source_->native(), job);
    return AsyncStatus::Ok;
}

AsyncStatus AsyncEngine::status(AsyncJob* job) {
    return job ? job->status_.load() : AsyncStatus::Failure;
}

void AsyncEngine::finishAll(int priority) {
    std::vector<AsyncJob*> pending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (AsyncJob* job : live_) {
            if (job->request_.priority < priority) continue;
            job->addRef();
            pending.push_back(job);
        }
    }
    for (AsyncJob* job : pending) {
        finish(job, true);
        job->release();
    }
}

}   // namespace g64fs
