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
    return enqueue(new AsyncJob(*this, request), control);
}

AsyncStatus AsyncEngine::submitWrite(std::string target, const void* source, int bytes, bool append, AsyncJob** control) {
    if (control) *control = nullptr;
    if (target.empty() || bytes < 0 || (bytes > 0 && !source)) return AsyncStatus::Failure;
    FileAsyncRequest request = {};
    request.fileName = target.c_str();
    AsyncJob* job = new AsyncJob(*this, request);
    job->write_ = std::make_unique<WriteTask>();
    job->write_->target = std::move(target);
    job->write_->append = append;
    if (bytes > 0) job->write_->bytes.assign(static_cast<const uint8_t*>(source), static_cast<const uint8_t*>(source) + bytes);
    return enqueue(job, control);
}

AsyncStatus AsyncEngine::submitAppendFile(std::string target, std::string source, AsyncJob** control) {
    if (control) *control = nullptr;
    if (target.empty() || source.empty()) return AsyncStatus::Failure;
    FileAsyncRequest request = {};
    request.fileName = target.c_str();
    AsyncJob* job = new AsyncJob(*this, request);
    job->write_ = std::make_unique<WriteTask>();
    job->write_->target = std::move(target);
    job->write_->appendFrom = std::move(source);
    job->write_->append = true;
    job->write_->fromFile = true;
    return enqueue(job, control);
}

AsyncStatus AsyncEngine::enqueue(AsyncJob* job, AsyncJob** control) {
    if (control) {
        job->addRef();
        *control = job;
    }
    const bool synchronous = (job->request_.flags & kAsyncSync) != 0;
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
        if (queue_.empty() || suspended_) return;   // resume() posts a token for every job that waited
        std::pop_heap(queue_.begin(), queue_.end(), &AsyncEngine::runsLater);
        job = queue_.back();
        queue_.pop_back();
    }
    if (!job->claimed_.exchange(true)) startRead(*job);
    job->release();   // the queue's reference
}

void AsyncEngine::startRead(AsyncJob& job) {
    if (job.write_) {
        job.status_.store(AsyncStatus::InProgress);
        return finishJob(job, performWrite(job));
    }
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
        }
    } else if (wanted != 0) {
        if (!job.looseFile_.open(location.osPath.c_str())) return AsyncStatus::FileOpen;
        job.source_ = &job.looseFile_;
        job.sourceOffset_ = offset;
        job.sourceLength_ = wanted;
    }
    needsRead = job.sourceLength_ != 0;
    return AsyncStatus::Ok;
}

AsyncStatus AsyncEngine::runBlocking(AsyncJob& job) {
    if (job.write_) {
        job.status_.store(AsyncStatus::InProgress);
        const AsyncStatus written = performWrite(job);
        finishJob(job, written);
        return written;
    }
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

AsyncStatus AsyncEngine::performWrite(AsyncJob& job) {
    const WriteTask& task = *job.write_;
    const std::string osPath = fileSystem_.writeTargetFor(task.target, nullptr);
    if (osPath.empty()) return AsyncStatus::FileOpen;
    std::vector<uint8_t> fromFile;
    const std::vector<uint8_t>* bytes = &task.bytes;
    if (task.fromFile) {
        const std::unique_ptr<FileObject> source = fileSystem_.open(task.appendFrom.c_str(), "rb", nullptr);
        if (!source) return AsyncStatus::FileOpen;
        fromFile.resize(source->size());
        const int got = fromFile.empty() ? 0 : source->read(fromFile.data(), static_cast<int>(fromFile.size()));
        if (got != static_cast<int>(fromFile.size())) return AsyncStatus::Reading;
        bytes = &fromFile;
    }
    const std::unique_ptr<FileWriter> file = FileWriter::open(osPath, task.target, task.append ? WriteMode::Append : WriteMode::Truncate, false);
    if (!file) return AsyncStatus::FileOpen;
    const int size = static_cast<int>(bytes->size());
    if (size > 0 && file->write(bytes->data(), size) != size) return AsyncStatus::Failure;
    job.bytesRead_ = size;
    return AsyncStatus::Ok;
}

void AsyncEngine::finishJob(AsyncJob& job, AsyncStatus result) {
    // The buffer of a failed read stays with the job and is freed with it, so the callback must not see it.
    if (result != AsyncStatus::Ok && job.systemBuffer_) job.request_.data = nullptr;
    if (result == AsyncStatus::Ok && (job.request_.flags & kAsyncNullTerminate) && job.buffer_)
        static_cast<char*>(job.buffer_)[job.bytesRead_] = '\0';
    // The final status is stored before the callback so the callback, and any thread it hands the result to, reads it.
    // AsyncFinish waiters sleep on finished_ and wake only once the callback has returned, as the stock job does.
    job.status_.store(result);
    if (job.request_.callback) job.request_.callback(job.request_, job.bytesRead_, result);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        live_.erase(&job);
    }
    job.finished_.store(true);
    job.finished_.notify_all();
    job.release();
}

AsyncStatus AsyncEngine::finish(AsyncJob* job, bool wait) {
    if (!job) return AsyncStatus::Failure;
    if (wait) {
        if (!job->claimed_.exchange(true)) job->engine_.runBlocking(*job);
        job->finished_.wait(false);
    }
    return job->status_.load();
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

void AsyncEngine::setPriority(AsyncJob* job, int priority) {
    if (!job) return;
    AsyncEngine& engine = job->engine_;
    std::lock_guard<std::mutex> lock(engine.mutex_);
    job->request_.priority = priority;
    std::make_heap(engine.queue_.begin(), engine.queue_.end(), &AsyncEngine::runsLater);
}

void AsyncEngine::abortAll() {
    std::vector<AsyncJob*> pending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (AsyncJob* job : live_) {
            job->addRef();
            pending.push_back(job);
        }
    }
    for (AsyncJob* job : pending) {
        abort(job);
        finish(job, true);
        job->release();
    }
}

void AsyncEngine::suspend() {
    std::lock_guard<std::mutex> lock(mutex_);
    suspended_ = true;
}

void AsyncEngine::resume() {
    size_t waiting;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        suspended_ = false;
        waiting = queue_.size();
    }
    for (size_t i = 0; i < waiting; ++i) PostQueuedCompletionStatus(completionPort(), 0, reinterpret_cast<ULONG_PTR>(this), nullptr);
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
