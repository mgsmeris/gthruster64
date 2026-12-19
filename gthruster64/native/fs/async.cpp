#include "async.h"

#include "report.h"

#include <algorithm>
#include <climits>

namespace g64fs {
namespace {

AsyncStatus fromStream(int status) {
    switch (status) {
    case G64_STREAM_QUEUED: return AsyncStatus::Pending;
    case G64_STREAM_RUNNING: return AsyncStatus::InProgress;
    case G64_STREAM_OK: return AsyncStatus::Ok;
    case G64_STREAM_ABORTED: return AsyncStatus::Aborted;
    case G64_STREAM_NOT_FOUND: return AsyncStatus::FileOpen;
    case G64_STREAM_READ_ERROR: return AsyncStatus::Reading;
    case G64_STREAM_NO_MEMORY: return AsyncStatus::NoMemory;
    default: return AsyncStatus::Failure;
    }
}

int toStream(AsyncStatus status) {
    switch (status) {
    case AsyncStatus::Ok: return G64_STREAM_OK;
    case AsyncStatus::FileOpen: return G64_STREAM_NOT_FOUND;
    case AsyncStatus::Reading: return G64_STREAM_READ_ERROR;
    default: return G64_STREAM_FAILED;
    }
}

// What a resolved name keeps alive until its request has finished: the search path (so the pack stays mounted),
// the entry's source (the memory its preload bytes live in) and the OS path of a loose file.
struct ResolvedFile {
    Location location;
    PackSource pack;
};

}   // namespace

void* allocateReadBuffer(size_t bytes) {
    const G64Stream* const api = streamApi();
    return api ? api->AllocBuffer(bytes) : nullptr;
}

void freeReadBuffer(void* buffer) { streamApi()->FreeBuffer(buffer); }

AsyncJob::AsyncJob(AsyncEngine& engine, const FileAsyncRequest& request)
    : engine_(engine), request_(request), fileName_(request.fileName), hasPathId_(request.pathId != nullptr), buffer_(request.data) {
    if (hasPathId_) pathId_ = request.pathId;
    request_.fileName = fileName_.c_str();
    request_.pathId = hasPathId_ ? pathId_.c_str() : nullptr;
}

AsyncJob::~AsyncJob() {
    if (stream_) {
        const G64Stream* const api = streamApi();
        const bool callerKeepsBuffer = (request_.flags & kAsyncAllocNoFree) != 0 && api->Status(stream_) == G64_STREAM_OK;
        if (systemBuffer_ && !callerKeepsBuffer) freeReadBuffer(buffer_);
        api->Release(stream_);
    } else if (systemBuffer_) {
        freeReadBuffer(buffer_);
    }
}

void AsyncJob::release() {
    if (references_.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
}

AsyncEngine::AsyncEngine(const FileSystem& fileSystem)
    : fileSystem_(fileSystem), resolver_{this, &AsyncEngine::resolve, &AsyncEngine::releaseSource} {}

// ---------------------------------------------------------------------------------------------
// Submission

AsyncStatus AsyncEngine::submit(const FileAsyncRequest& request, AsyncJob** control) {
    if (control) *control = nullptr;
    if (!request.fileName) return AsyncStatus::FileOpen;
    if ((request.flags & kAsyncFreeDataPtr) && request.data) {
        report("filesystem: an async request with FSASYNC_FLAGS_FREEDATAPTR and a caller buffer is not supported (%s)\n", request.fileName);
        return AsyncStatus::Failure;
    }
    const G64Stream* const api = streamApi();
    if (!api) return AsyncStatus::Failure;

    AsyncJob* const job = new AsyncJob(*this, request);
    const bool synchronous = (request.flags & kAsyncSync) != 0;
    G64StreamReadDesc desc = {};
    desc.size = sizeof desc;
    desc.resolver = &resolver_;
    desc.path = job->fileName_.c_str();
    desc.pathId = job->hasPathId_ ? job->pathId_.c_str() : nullptr;
    desc.offset = static_cast<uint64_t>(std::max(request.offset, 0));
    desc.bytes = request.bytes > 0 ? static_cast<uint64_t>(request.bytes) : 0;
    desc.dest = request.data;
    desc.Alloc = request.data ? nullptr : &AsyncEngine::allocateFor;
    desc.flags = (synchronous ? G64_STREAM_SYNC : 0u) | (request.bytes < 0 ? G64_STREAM_EXISTS_ONLY : 0u) |
                 ((request.flags & kAsyncNullTerminate) ? G64_STREAM_NULL_TERMINATE : 0u);
    desc.cls = G64_LOAD;
    desc.rank = request.priority;
    desc.Done = &AsyncEngine::onDone;
    desc.group = this;
    desc.ctx = job;

    if (control) {
        job->addRef();
        *control = job;
    }
    // Held across the submission: a synchronous read, or a worker that finishes first, drops the stream's reference in onDone.
    job->addRef();
    const int started = api->SubmitRead(&desc, &job->stream_);
    const bool refused = job->stream_ == nullptr;   // nothing will call back
    if (refused) {
        if (control) {
            *control = nullptr;
            job->release();
        }
        job->release();
    }
    job->release();
    if (refused) return AsyncStatus::Failure;
    return synchronous ? fromStream(started) : AsyncStatus::Ok;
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
    return submitJob(job, control);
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
    return submitJob(job, control);
}

// A write is a stream task: it runs on a worker when its turn comes.
AsyncStatus AsyncEngine::submitJob(AsyncJob* job, AsyncJob** control) {
    const G64Stream* const api = streamApi();
    if (!api) {
        job->release();
        return AsyncStatus::Failure;
    }
    G64StreamTaskDesc desc = {};
    desc.size = sizeof desc;
    desc.Run = &AsyncEngine::runWrite;
    desc.cls = G64_LOAD;
    desc.Done = &AsyncEngine::onDone;
    desc.group = this;
    desc.ctx = job;
    if (control) {
        job->addRef();
        *control = job;
    }
    job->addRef();   // held across the submission, as in submit
    api->SubmitTask(&desc, &job->stream_);
    const bool refused = job->stream_ == nullptr;
    if (refused) {
        if (control) {
            *control = nullptr;
            job->release();
        }
        job->release();
    }
    job->release();
    return refused ? AsyncStatus::Failure : AsyncStatus::Ok;
}

// ---------------------------------------------------------------------------------------------
// What the stream asks of us

// Finds the file and what the pack keeps in memory of it. A loose file is opened by the stream when there are bytes to
// read, so an existence test or an empty read never opens it.
bool AsyncEngine::resolve(void* context, const char* path, const char* pathId, bool existsOnly, G64StreamSource* out) {
    const FileSystem& fileSystem = static_cast<AsyncEngine*>(context)->fileSystem_;
    auto resolved = std::make_unique<ResolvedFile>();
    if (!fileSystem.locateFile(path, pathId, kFilterNone, resolved->location)) return false;
    *out = {};
    out->size = resolved->location.size;
    if (!existsOnly) {
        if (resolved->location.isPackFile()) {
            if (!resolved->location.searchPath->pack->openEntry(resolved->location.packEntry, resolved->pack)) return false;
            out->file = resolved->pack.file ? resolved->pack.file->stream() : nullptr;
            out->fileOffset = resolved->pack.fileOffset;
            out->preload = resolved->pack.preload;
            out->preloadBytes = resolved->pack.preloadLength;
        } else {
            out->osPath = resolved->location.osPath.c_str();
        }
    }
    out->keepAlive = resolved.release();
    return true;
}

void AsyncEngine::releaseSource(void*, void* keepAlive) { delete static_cast<ResolvedFile*>(keepAlive); }

void* AsyncEngine::allocateFor(void* context, uint64_t bytes) {
    AsyncJob& job = *static_cast<AsyncJob*>(context);
    if (job.request_.alloc) {
        job.buffer_ = job.request_.alloc(job.fileName_.c_str(), static_cast<unsigned>(bytes));
    } else {
        job.buffer_ = allocateReadBuffer(static_cast<size_t>(bytes));
        job.systemBuffer_ = job.buffer_ != nullptr;
    }
    return job.buffer_;
}

// The callback of the caller runs here, with the final status already stored, before AsyncFinish waiters wake.
void AsyncEngine::onDone(G64StreamRequest* request, void* context) {
    AsyncJob& job = *static_cast<AsyncJob*>(context);
    if (job.request_.callback) {
        uint64_t bytes = 0;
        const AsyncStatus status = fromStream(streamApi()->Result(request, nullptr, &bytes));
        // The buffer of a failed read stays with the job and is freed with it, so the callback must not see it.
        job.request_.data = (status != AsyncStatus::Ok && job.systemBuffer_) ? nullptr : job.buffer_;
        job.request_.callback(job.request_, static_cast<int>(bytes), status);
    }
    job.release();   // the stream's reference
}

int AsyncEngine::runWrite(void* context, uint64_t* bytes) {
    AsyncJob& job = *static_cast<AsyncJob*>(context);
    return toStream(job.engine_.performWrite(job, *bytes));
}

AsyncStatus AsyncEngine::performWrite(AsyncJob& job, uint64_t& bytesWritten) {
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
    bytesWritten = static_cast<uint64_t>(size);
    return AsyncStatus::Ok;
}

// ---------------------------------------------------------------------------------------------
// The caller's side

AsyncStatus AsyncEngine::finish(AsyncJob* job, bool wait) {
    if (!job) return AsyncStatus::Failure;
    const G64Stream* const api = streamApi();
    return fromStream(wait ? api->Wait(job->stream_, G64_FRAME) : api->Status(job->stream_));
}

AsyncStatus AsyncEngine::getResult(AsyncJob* job, void** data, int* size) {
    if (data) *data = nullptr;
    if (size) *size = 0;
    if (!job) return AsyncStatus::Failure;
    uint64_t bytes = 0;
    const AsyncStatus current = fromStream(streamApi()->Result(job->stream_, nullptr, &bytes));
    if (current == AsyncStatus::Ok) {
        if (data && job->request_.bytes >= 0) *data = job->buffer_;
        if (size) *size = static_cast<int>(bytes);
    }
    return current;
}

AsyncStatus AsyncEngine::abort(AsyncJob* job) {
    if (!job) return AsyncStatus::Failure;
    streamApi()->Cancel(job->stream_);
    return AsyncStatus::Ok;
}

AsyncStatus AsyncEngine::status(AsyncJob* job) {
    return job ? fromStream(streamApi()->Status(job->stream_)) : AsyncStatus::Failure;
}

void AsyncEngine::setPriority(AsyncJob* job, int priority) {
    if (job) streamApi()->SetPriority(job->stream_, G64_LOAD, priority);
}

void AsyncEngine::abortAll() { streamApi()->CancelAll(this); }
void AsyncEngine::suspend() { streamApi()->Suspend(this); }
void AsyncEngine::resume() { streamApi()->Resume(this); }
void AsyncEngine::finishAll(int priority) { streamApi()->WaitAll(this, G64_LOAD, priority); }

}   // namespace g64fs
