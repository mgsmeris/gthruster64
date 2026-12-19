#include "engine.h"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <mutex>
#include <thread>

namespace g64stream {
namespace {

constexpr int kWorkerCount = 4;
// Reads the OS holds at once. The OS serves them in the order it got them, so a deeper queue would make an urgent request wait
// behind work already issued; 32 keeps an SSD busy and an urgent read behind at most 32 others.
constexpr int kMaxRunning = 32;
constexpr size_t kBufferAlignment = 4096;       // unbuffered reads on 4K-sector disks
constexpr DWORD kMaxSingleRead = 1u << 30;
constexpr uint32_t kStatusCancelled = 0xC0000120;
constexpr uint32_t kStatusEndOfFile = 0xC0000011;
constexpr uint32_t kNtFacilityBit = 0x10000000;

int64_t now() {
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

double ticksToMs(uint64_t ticks) {
    static const double perMs = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart) / 1000.0; }();
    return static_cast<double>(ticks) / perMs;
}

class ThreadEvent {
public:
    ThreadEvent() : event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ThreadEvent(const ThreadEvent&) = delete;
    ThreadEvent& operator=(const ThreadEvent&) = delete;
    ~ThreadEvent() { CloseHandle(event_); }
    HANDLE get() const { return event_; }

private:
    HANDLE event_;
};

// The low bit of OVERLAPPED::hEvent keeps the completion off the port: a blocking read on a handle that is attached
// to the port must not wake a worker.
HANDLE eventForBlockingRead() {
    thread_local const ThreadEvent event;
    return reinterpret_cast<HANDLE>(reinterpret_cast<uintptr_t>(event.get()) | 1);
}

DWORD errorOfResult(HRESULT result) {
    if (SUCCEEDED(result)) return 0;
    const uint32_t code = static_cast<uint32_t>(result);
    if (code == (kStatusCancelled | kNtFacilityBit)) return ERROR_OPERATION_ABORTED;
    if (code == (kStatusEndOfFile | kNtFacilityBit)) return ERROR_HANDLE_EOF;
    return ERROR_READ_FAULT;
}

const G64Core* loadCore() {
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&loadCore), &self) ||
        !GetModuleFileNameW(self, path, MAX_PATH))
        return nullptr;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash) return nullptr;
    const std::wstring directory(path, slash + 1);
    for (const wchar_t* relative : {L"gthruster64_core.dll", L"..\\gthruster64_core.dll"}) {
        if (const HMODULE module = LoadLibraryW((directory + relative).c_str())) {
            const auto get = reinterpret_cast<G64CoreGetFn>(GetProcAddress(module, "G64CoreGet"));
            if (get) return get();
        }
    }
    return nullptr;
}

}   // namespace

// ---------------------------------------------------------------------------------------------
// Request

Request::Request(Engine& engine, const G64StreamReadDesc& desc)
    : OVERLAPPED{}, engine_(engine), resolver_(desc.resolver), path_(desc.path ? desc.path : ""), hasPathId_(desc.pathId != nullptr),
      file_(reinterpret_cast<File*>(desc.file)), offset_(desc.offset), bytes_(desc.bytes), dest_(desc.dest), alloc_(desc.Alloc),
      flags_(desc.flags), cls_(desc.cls), rank_(desc.rank), decode_(desc.Decode), decodeCls_(desc.decodeCls), done_(desc.Done),
      group_(desc.group), ctx_(desc.ctx) {
    if (hasPathId_) pathId_ = desc.pathId;
    if (file_) Engine::addRefFile(file_);
}

Request::Request(Engine& engine, const G64StreamTaskDesc& desc)
    : OVERLAPPED{}, engine_(engine), flags_(desc.flags), cls_(desc.cls), rank_(desc.rank), done_(desc.Done), run_(desc.Run),
      group_(desc.group), ctx_(desc.ctx) {}

Request::~Request() {
    if (ownedFile_) Engine::releaseFile(ownedFile_);
    if (file_) Engine::releaseFile(file_);
    const bool callerKeepsBuffer = (flags_ & G64_STREAM_KEEP_BUFFER) != 0 && status_.load() == G64_STREAM_OK;
    if (ownBuffer_ && !callerKeepsBuffer) Engine::freeBuffer(buffer_);
    if (G64Counter* counter = decodeCounter_.load()) engine_.recycleCounter(counter);
}

void Request::release() {
    if (references_.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
}

// ---------------------------------------------------------------------------------------------
// Files and buffers

void* Engine::allocateBuffer(size_t bytes) { return _aligned_malloc(bytes == 0 ? 1 : bytes, kBufferAlignment); }
void Engine::freeBuffer(void* buffer) { _aligned_free(buffer); }

File* Engine::openFile(const char* path) {
    const HANDLE handle = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_OVERLAPPED | FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return nullptr;
    Engine& engine = get();
    LARGE_INTEGER size;
    // A null port would make CreateIoCompletionPort create a new one for this file, whose completions no worker sees.
    // Files read through the IoRing are not attached: the ring reports their reads itself.
    const bool attached = engine.ring_ != nullptr || (engine.port_ && CreateIoCompletionPort(handle, engine.port_, 0, 0) == engine.port_);
    if (!attached || !GetFileSizeEx(handle, &size)) {
        CloseHandle(handle);
        return nullptr;
    }
    File* file = new File;
    file->handle = handle;
    file->size = static_cast<uint64_t>(size.QuadPart);
    return file;
}

void Engine::releaseFile(File* file) {
    if (file->refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    CloseHandle(file->handle);
    delete file;
}

size_t Engine::readAt(const File& file, uint64_t offset, void* destination, size_t length) {
    auto* bytes = static_cast<unsigned char*>(destination);
    size_t done = 0;
    while (done < length) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(length - done, kMaxSingleRead));
        OVERLAPPED overlapped = {};
        const uint64_t position = offset + done;
        overlapped.Offset = static_cast<DWORD>(position);
        overlapped.OffsetHigh = static_cast<DWORD>(position >> 32);
        overlapped.hEvent = eventForBlockingRead();
        DWORD transferred = 0;
        const bool started = ReadFile(file.handle, bytes + done, chunk, nullptr, &overlapped) != FALSE;
        if (!started && GetLastError() != ERROR_IO_PENDING) break;
        if (!GetOverlappedResult(file.handle, &overlapped, &transferred, TRUE)) break;
        if (transferred == 0) break;
        done += transferred;
    }
    return done;
}

// ---------------------------------------------------------------------------------------------
// Engine

Engine& Engine::get() {
    static Engine* const instance = new Engine();   // lives until the process ends: the workers outlive any static destructor
    return *instance;
}

Engine::Engine() : port_(CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0)), core_(loadCore()) {
    wchar_t wanted[16] = {};
    if (GetEnvironmentVariableW(L"G64_STREAM_BACKEND", wanted, 16) && wcscmp(wanted, L"ioring") == 0) {
        ring_ = RingBackend::create(port_);
        if (ring_) backend_ = G64_STREAM_BACKEND_IORING;
        else if (core_) core_->Log("stream: IoRing is not available, reading with overlapped I/O\n");
    }
}

// The workers live for the rest of the process and run this DLL's code whenever a packet arrives, so the DLL is
// pinned: a FreeLibrary by the host must not unmap it under them.
void Engine::startWorkers() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&Engine::workerLoop), &self);
    for (int i = 0; i < kWorkerCount; ++i) std::thread(workerLoop).detach();
}

void Engine::workerLoop() {
    Engine& engine = get();
    SetThreadDescription(GetCurrentThread(), L"g64stream worker");
    for (;;) {
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* overlapped = nullptr;
        const BOOL succeeded = GetQueuedCompletionStatus(engine.port_, &bytes, &key, &overlapped, INFINITE);
        if (overlapped) {
            Request& request = *static_cast<Request*>(overlapped);
            if (key & kRingKeyFlag) engine.completeRead(request, bytes, errorOfResult(static_cast<HRESULT>(static_cast<uint32_t>(key))));
            else engine.completeRead(request, succeeded ? bytes : 0, succeeded ? 0 : GetLastError());
        } else if (key) {
            engine.startNext();
        } else if (!succeeded) {
            return;
        }
    }
}

// Heap order: the request that runs first has the most urgent class, then the highest rank, then the earliest submission.
bool Engine::runsLater(const Request* a, const Request* b) {
    if (a->cls_ != b->cls_) return a->cls_ > b->cls_;
    if (a->rank_ != b->rank_) return a->rank_ < b->rank_;
    return a->sequence_ > b->sequence_;
}

int Engine::submitRead(const G64StreamReadDesc& desc, G64StreamRequest** out) {
    if (out) *out = nullptr;
    const bool named = desc.resolver && desc.path;
    if (desc.size < sizeof desc || (!named && !desc.file) || desc.cls < G64_FRAME || desc.cls >= G64_PRIORITIES) return G64_STREAM_FAILED;
    return enqueue(new Request(*this, desc), out);
}

int Engine::submitTask(const G64StreamTaskDesc& desc, G64StreamRequest** out) {
    if (out) *out = nullptr;
    if (desc.size < sizeof desc || !desc.Run || desc.cls < G64_FRAME || desc.cls >= G64_PRIORITIES) return G64_STREAM_FAILED;
    return enqueue(new Request(*this, desc), out);
}

int Engine::enqueue(Request* request, G64StreamRequest** out) {
    if (out) {
        request->addRef();
        *out = reinterpret_cast<G64StreamRequest*>(request);
    }
    const bool synchronous = (request->flags_ & G64_STREAM_SYNC) != 0;
    if (synchronous) request->claimed_.store(true);
    else request->addRef();   // the queue's reference
    request->submittedTicks_ = now();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        live_.insert(request);
        if (!synchronous) {
            request->sequence_ = nextSequence_++;
            queue_.push_back(request);
            std::push_heap(queue_.begin(), queue_.end(), &Engine::runsLater);
        }
    }
    submitted_.fetch_add(1, std::memory_order_relaxed);
    if (synchronous) return runInline(*request, true);

    static std::once_flag workersStarted;
    std::call_once(workersStarted, [this] { startWorkers(); });
    PostQueuedCompletionStatus(port_, 0, reinterpret_cast<ULONG_PTR>(this), nullptr);
    return G64_STREAM_QUEUED;
}

bool Engine::suspendedLocked(const void* group) const {
    return std::any_of(suspended_.begin(), suspended_.end(), [group](const void* held) { return held == nullptr || held == group; });
}

void Engine::startNext() {
    Request* request = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // At the limit the request stays queued; the end of a running one starts it (releaseSlot).
        while (!queue_.empty() && running_ < kMaxRunning) {
            std::pop_heap(queue_.begin(), queue_.end(), &Engine::runsLater);
            Request* top = queue_.back();
            queue_.pop_back();
            if (suspendedLocked(top->group_)) parked_.push_back(top);   // resume() puts it back and posts its token again
            else {
                request = top;
                ++running_;
                break;
            }
        }
    }
    if (!request) return;
    if (!request->claimed_.exchange(true)) {
        request->holdsSlot_ = true;
        start(*request);
    } else {
        releaseSlot();   // somebody ran or aborted it already
    }
    request->release();   // the queue's reference
}

// Called when a request that a worker started has ended: the next queued one takes its place.
void Engine::releaseSlot() {
    bool more;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        --running_;
        more = !queue_.empty();
    }
    if (more) PostQueuedCompletionStatus(port_, 0, reinterpret_cast<ULONG_PTR>(this), nullptr);
}

void Engine::recordStart(Request& request) {
    const uint64_t waited = static_cast<uint64_t>(now() - request.submittedTicks_);
    const int cls = request.cls_;
    started_[cls].fetch_add(1, std::memory_order_relaxed);
    waitTicks_[cls].fetch_add(waited, std::memory_order_relaxed);
    uint64_t seen = waitMaxTicks_[cls].load(std::memory_order_relaxed);
    while (waited > seen && !waitMaxTicks_[cls].compare_exchange_weak(seen, waited, std::memory_order_relaxed)) {
    }
}

// ---------------------------------------------------------------------------------------------
// Running a request

void Engine::start(Request& request) {
    recordStart(request);
    if (request.run_) return static_cast<void>(finish(request, runTask(request), false));
    bool needsRead = false;
    const int prepared = prepare(request, needsRead);
    if (prepared != G64_STREAM_OK) return static_cast<void>(finish(request, prepared, false));
    if (!needsRead) {
        request.bytesDone_ = request.preloadLength_;
        return static_cast<void>(finish(request, G64_STREAM_OK, false));
    }
    issueRead(request);
}

int Engine::runTask(Request& request) {
    request.status_.store(G64_STREAM_RUNNING);
    uint64_t bytes = 0;
    const int result = request.run_(request.ctx_, &bytes);
    request.bytesDone_ = bytes;
    return result;
}

void Engine::issueRead(Request& request) {
    // RUNNING first, then the abort test: a Cancel that misses this test sees RUNNING and cancels the read.
    request.status_.store(G64_STREAM_RUNNING);
    if (request.abortRequested_.load()) return static_cast<void>(finish(request, G64_STREAM_ABORTED, false));

    void* const destination = static_cast<char*>(request.buffer_) + request.preloadLength_;
    const uint32_t inFlight = readsInFlight_.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t peak = readsPeak_.load(std::memory_order_relaxed);
    while (inFlight > peak && !readsPeak_.compare_exchange_weak(peak, inFlight, std::memory_order_relaxed)) {
    }
    if (ring_) return ring_->read(request.readFile_->handle, destination, static_cast<uint32_t>(request.readLength_), request.readOffset_, &request);

    request.Internal = request.InternalHigh = 0;
    request.Offset = static_cast<DWORD>(request.readOffset_);
    request.OffsetHigh = static_cast<DWORD>(request.readOffset_ >> 32);
    request.hEvent = nullptr;
    const bool started = ReadFile(request.readFile_->handle, destination, static_cast<DWORD>(request.readLength_), nullptr, &request) != FALSE;
    if (!started && GetLastError() != ERROR_IO_PENDING) {
        readsInFlight_.fetch_sub(1, std::memory_order_relaxed);
        finish(request, G64_STREAM_READ_ERROR, false);
    }
}

// A read issued for readLength_ > 0 bytes that returns none (ERROR_HANDLE_EOF included) means the file is shorter than
// its size said, as for a pack whose chunk file was cut: that is a read error.
void Engine::completeRead(Request& request, DWORD bytes, DWORD error) {
    readsInFlight_.fetch_sub(1, std::memory_order_relaxed);
    int result = G64_STREAM_OK;
    if (error == ERROR_OPERATION_ABORTED || (error != 0 && request.abortRequested_.load())) result = G64_STREAM_ABORTED;
    else if ((error != 0 && error != ERROR_HANDLE_EOF) || bytes == 0) result = G64_STREAM_READ_ERROR;
    const DWORD got = error == 0 ? bytes : 0;
    request.bytesDone_ = request.preloadLength_ + got;
    bytesRead_.fetch_add(got, std::memory_order_relaxed);
    finish(request, result, false);
}

// Resolves the name, allocates the buffer and copies what the file system keeps in memory. OK with `needsRead` false means
// the request is complete.
int Engine::prepare(Request& request, bool& needsRead) {
    needsRead = false;
    G64StreamSource& source = request.source_;
    const bool existsOnly = (request.flags_ & G64_STREAM_EXISTS_ONLY) != 0;
    if (request.file_) {
        source = {};
        source.file = reinterpret_cast<G64StreamFile*>(request.file_);
        source.size = request.file_->size;
    } else {
        if (!request.resolver_->Resolve(request.resolver_->ctx, request.path_.c_str(), request.hasPathId_ ? request.pathId_.c_str() : nullptr,
                                        existsOnly, &source))
            return G64_STREAM_NOT_FOUND;
        request.hasSource_ = true;
    }
    if (existsOnly) return G64_STREAM_OK;

    const uint64_t offset = request.offset_;
    const uint64_t available = offset < source.size ? source.size - offset : 0;
    const uint64_t wantedBytes = request.bytes_ > 0 ? std::min(request.bytes_, available) : available;
    // The byte count goes back to callers as an int and one ReadFile takes a DWORD.
    if (wantedBytes >= INT_MAX) return G64_STREAM_FAILED;
    const size_t wanted = static_cast<size_t>(wantedBytes);
    const size_t terminator = (request.flags_ & G64_STREAM_NULL_TERMINATE) ? 1 : 0;

    if (request.dest_) {
        request.buffer_ = request.dest_;
    } else if (request.alloc_) {
        request.buffer_ = request.alloc_(request.ctx_, wanted + terminator);
    } else {
        request.buffer_ = allocateBuffer(wanted + terminator);
        request.ownBuffer_ = request.buffer_ != nullptr;
    }
    if (!request.buffer_) return G64_STREAM_NO_MEMORY;

    const uint64_t preloadSize = source.preloadBytes;
    request.preloadLength_ = offset < preloadSize ? static_cast<size_t>(std::min<uint64_t>(wanted, preloadSize - offset)) : 0;
    if (request.preloadLength_) std::memcpy(request.buffer_, static_cast<const uint8_t*>(source.preload) + offset, request.preloadLength_);
    request.readLength_ = wanted - request.preloadLength_;
    if (request.readLength_) {
        if (source.file) {
            // A reference of the request's own: Cancel reads the handle until the request is destroyed, after ReleaseSource.
            request.ownedFile_ = reinterpret_cast<File*>(source.file);
            addRefFile(request.ownedFile_);
            request.readFile_ = request.ownedFile_;
        } else {
            if (!source.osPath) return G64_STREAM_NOT_FOUND;
            request.ownedFile_ = openFile(source.osPath);
            if (!request.ownedFile_) return G64_STREAM_NOT_FOUND;
            request.readFile_ = request.ownedFile_;
        }
        request.readOffset_ = source.fileOffset + (offset + request.preloadLength_ - preloadSize);
    }
    needsRead = request.readLength_ != 0;
    return G64_STREAM_OK;
}

// Runs the request on the calling thread: a synchronous submission, or a request that Wait found nobody had started.
int Engine::runInline(Request& request, bool inlineDecode) {
    recordStart(request);
    int result;
    if (request.run_) {
        result = runTask(request);
    } else {
        bool needsRead = false;
        result = prepare(request, needsRead);
        request.status_.store(G64_STREAM_RUNNING);
        request.bytesDone_ = request.preloadLength_;
        if (result == G64_STREAM_OK && needsRead) {
            const size_t got = readAt(*request.readFile_, request.readOffset_, static_cast<char*>(request.buffer_) + request.preloadLength_,
                                      request.readLength_);
            request.bytesDone_ += got;
            bytesRead_.fetch_add(got, std::memory_order_relaxed);
            if (got == 0) result = G64_STREAM_READ_ERROR;
        }
    }
    finish(request, result, inlineDecode);
    return result;
}

// The request has ended with `result`: the final status is stored before Decode and Done so they, and any thread they hand
// the result to, read it. Wait sleeps until Done has returned.
void Engine::finish(Request& request, int result, bool inlineDecode) {
    if (result == G64_STREAM_OK && (request.flags_ & G64_STREAM_NULL_TERMINATE) && request.buffer_)
        static_cast<char*>(request.buffer_)[request.bytesDone_] = '\0';
    request.status_.store(result);
    if (request.holdsSlot_) releaseSlot();
    if (result == G64_STREAM_ABORTED) aborted_.fetch_add(1, std::memory_order_relaxed);
    else if (result != G64_STREAM_OK) failed_.fetch_add(1, std::memory_order_relaxed);

    if (!request.decode_ || inlineDecode || !core_) {
        request.readEnded_.store(true);
        request.readEnded_.notify_all();
        if (request.decode_) request.decode_(reinterpret_cast<G64StreamRequest*>(&request), request.ctx_);
        return afterDecode(request);
    }
    G64Counter* const counter = acquireCounter();
    request.decodeCounter_.store(counter);
    // The decode job can run and drop the last reference before Submit returns; this thread holds none of its own.
    request.addRef();
    core_->Submit(&Engine::decodeJob, &request, request.decodeCls_, counter);
    request.readEnded_.store(true);
    request.readEnded_.notify_all();
    request.release();
}

void Engine::decodeJob(void* context) {
    Request& request = *static_cast<Request*>(context);
    request.decode_(reinterpret_cast<G64StreamRequest*>(&request), request.ctx_);
    request.engine_.afterDecode(request);
}

void Engine::afterDecode(Request& request) {
    if (request.done_) request.done_(reinterpret_cast<G64StreamRequest*>(&request), request.ctx_);
    if (request.hasSource_) {
        request.resolver_->ReleaseSource(request.resolver_->ctx, request.source_.keepAlive);
        request.hasSource_ = false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        live_.erase(&request);
    }
    finished_.fetch_add(1, std::memory_order_relaxed);
    request.finished_.store(true);
    request.finished_.notify_all();
    request.release();   // the reference of the thread that ran the request
}

// A decode job's counter is written by the core after the job returns, so a counter is never freed: it goes back to the
// pool when its request is destroyed and is handed out again only once it reads zero.
G64Counter* Engine::acquireCounter() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto idle = std::find_if(counters_.begin(), counters_.end(), [](const G64Counter* c) { return c->pending == 0; });
        if (idle != counters_.end()) {
            G64Counter* counter = *idle;
            counters_.erase(idle);
            return counter;
        }
    }
    return new G64Counter{};
}

void Engine::recycleCounter(G64Counter* counter) {
    std::lock_guard<std::mutex> lock(mutex_);
    counters_.push_back(counter);
}

// ---------------------------------------------------------------------------------------------
// The caller's side

int Engine::wait(Request& request, G64Priority help) {
    if (!request.claimed_.exchange(true)) runInline(request, false);
    request.readEnded_.wait(false);
    if (G64Counter* counter = request.decodeCounter_.load(); counter && core_) core_->Wait(counter, help);
    request.finished_.wait(false);
    return request.status_.load();
}

void Engine::cancel(Request& request) {
    if (!request.claimed_.exchange(true)) {
        finish(request, G64_STREAM_ABORTED, true);
        return;
    }
    request.abortRequested_.store(true);
    if (!ring_ && request.status_.load() == G64_STREAM_RUNNING && request.readFile_) CancelIoEx(request.readFile_->handle, &request);
}

void Engine::setPriority(Request& request, G64Priority cls, int rank) {
    if (cls < G64_FRAME || cls >= G64_PRIORITIES) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (request.claimed_.load()) return;   // a started request keeps going in its class (recordStart reads it unlocked)
    request.cls_ = cls;
    request.rank_ = rank;
    std::make_heap(queue_.begin(), queue_.end(), &Engine::runsLater);
}

void Engine::waitAll(void* group, G64Priority cls, int rank) {
    std::vector<Request*> pending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (Request* request : live_) {
            const bool urgent = request->cls_ < cls || (request->cls_ == cls && request->rank_ >= rank);
            if (!urgent || (group && request->group_ != group)) continue;
            request->addRef();
            pending.push_back(request);
        }
    }
    for (Request* request : pending) {
        wait(*request, G64_FRAME);
        request->release();
    }
}

void Engine::cancelAll(void* group) {
    std::vector<Request*> pending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (Request* request : live_) {
            if (group && request->group_ != group) continue;
            request->addRef();
            pending.push_back(request);
        }
    }
    for (Request* request : pending) {
        cancel(*request);
        wait(*request, G64_FRAME);
        request->release();
    }
}

void Engine::suspend(void* group) {
    std::lock_guard<std::mutex> lock(mutex_);
    suspended_.push_back(group);
}

void Engine::resume(void* group) {
    size_t returned = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        suspended_.erase(std::remove(suspended_.begin(), suspended_.end(), group), suspended_.end());
        const auto stillParked = std::stable_partition(parked_.begin(), parked_.end(), [this](const Request* r) { return suspendedLocked(r->group_); });
        for (auto it = stillParked; it != parked_.end(); ++it) {
            queue_.push_back(*it);
            std::push_heap(queue_.begin(), queue_.end(), &Engine::runsLater);
            ++returned;
        }
        parked_.erase(stillParked, parked_.end());
    }
    for (size_t i = 0; i < returned; ++i) PostQueuedCompletionStatus(port_, 0, reinterpret_cast<ULONG_PTR>(this), nullptr);
}

void Engine::stats(G64StreamStats& out) {
    out = {};
    out.size = sizeof out;
    out.backend = backend_;
    out.submitted = submitted_.load();
    out.finished = finished_.load();
    out.aborted = aborted_.load();
    out.failed = failed_.load();
    out.bytesRead = bytesRead_.load();
    out.readsInFlight = readsInFlight_.load();
    out.readsInFlightPeak = readsPeak_.load();
    for (int cls = 0; cls < G64_PRIORITIES; ++cls) {
        out.started[cls] = started_[cls].load();
        out.queueWaitMs[cls] = ticksToMs(waitTicks_[cls].load());
        out.queueWaitMaxMs[cls] = ticksToMs(waitMaxTicks_[cls].load());
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto waiting = [](const Request* r) { return !r->claimed_.load(); };
    out.queued = static_cast<uint32_t>(std::count_if(queue_.begin(), queue_.end(), waiting) + std::count_if(parked_.begin(), parked_.end(), waiting));
}

}   // namespace g64stream
