// The IoRing backend (Windows 11): reads are queued by the workers, one thread submits them to the ring in batches and
// collects the completions, and each completion goes back to the engine's port as a packet for a worker, so a Done
// callback never blocks the ring.
//
// The functions are looked up at run time: the DLL must load on Windows 10, where there is no IoRing.
#include "engine.h"

#include <ioringapi.h>

#include <algorithm>
#include <mutex>
#include <thread>

namespace g64stream {
namespace {

constexpr UINT32 kSubmissionQueueSize = 256;
constexpr UINT32 kCompletionQueueSize = 512;
constexpr DWORD kSubmitRetryMs = 1;

struct RingApi {
    decltype(&QueryIoRingCapabilities) queryCapabilities;
    decltype(&CreateIoRing) create;
    decltype(&CloseIoRing) close;
    decltype(&SetIoRingCompletionEvent) setCompletionEvent;
    decltype(&BuildIoRingReadFile) buildReadFile;
    decltype(&SubmitIoRing) submit;
    decltype(&PopIoRingCompletion) popCompletion;
};

bool loadRingApi(RingApi& api) {
    const HMODULE kernel = GetModuleHandleW(L"kernelbase.dll");
    if (!kernel) return false;
    const auto lookup = [kernel](const char* name) { return reinterpret_cast<void*>(GetProcAddress(kernel, name)); };
    api.queryCapabilities = reinterpret_cast<decltype(api.queryCapabilities)>(lookup("QueryIoRingCapabilities"));
    api.create = reinterpret_cast<decltype(api.create)>(lookup("CreateIoRing"));
    api.close = reinterpret_cast<decltype(api.close)>(lookup("CloseIoRing"));
    api.setCompletionEvent = reinterpret_cast<decltype(api.setCompletionEvent)>(lookup("SetIoRingCompletionEvent"));
    api.buildReadFile = reinterpret_cast<decltype(api.buildReadFile)>(lookup("BuildIoRingReadFile"));
    api.submit = reinterpret_cast<decltype(api.submit)>(lookup("SubmitIoRing"));
    api.popCompletion = reinterpret_cast<decltype(api.popCompletion)>(lookup("PopIoRingCompletion"));
    return api.queryCapabilities && api.create && api.close && api.setCompletionEvent && api.buildReadFile && api.submit && api.popCompletion;
}

struct PendingRead {
    HANDLE file;
    void* destination;
    uint32_t length;
    uint64_t offset;
    OVERLAPPED* tag;
};

}   // namespace

struct RingBackend::Impl {
    RingApi api = {};
    HIORING ring = nullptr;
    HANDLE port = nullptr;
    HANDLE completionEvent = nullptr;   // the ring signals it when completions are waiting
    HANDLE wakeEvent = nullptr;         // a worker signals it when reads are waiting
    std::mutex mutex;
    std::vector<PendingRead> pending;   // guarded by mutex
    UINT32 inFlight = 0;                // the ring thread only
    bool submitFailed = false;          // the ring thread only: built reads wait in the submission queue for a retry

    // Packs the result of a read the way the workers expect it (kRingKeyFlag, HRESULT in the low bits).
    void post(OVERLAPPED* tag, HRESULT result, ULONG_PTR bytes) {
        PostQueuedCompletionStatus(port, static_cast<DWORD>(bytes), kRingKeyFlag | static_cast<uint32_t>(result), tag);
    }

    void run();
    void submitPending();
    void reapCompletions();
};

// Reads go in while the completion queue has room for their results, so it never overflows.
void RingBackend::Impl::submitPending() {
    std::vector<PendingRead> batch;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const size_t room = std::min<size_t>(kCompletionQueueSize - inFlight, kSubmissionQueueSize);
        const size_t take = std::min(room, pending.size());
        batch.assign(pending.begin(), pending.begin() + static_cast<ptrdiff_t>(take));
        pending.erase(pending.begin(), pending.begin() + static_cast<ptrdiff_t>(take));
    }
    UINT32 built = 0;
    for (const PendingRead& read : batch) {
        const HRESULT result = api.buildReadFile(ring, IoRingHandleRefFromHandle(read.file), IoRingBufferRefFromPointer(read.destination),
                                                 read.length, read.offset, reinterpret_cast<UINT_PTR>(read.tag), IOSQE_FLAGS_NONE);
        if (FAILED(result)) post(read.tag, result, 0);
        else ++built;
    }
    inFlight += built;
    if (built == 0 && !submitFailed) return;
    // Built entries stay in the submission queue when the submission fails, so they go in with the next attempt.
    UINT32 submitted = 0;
    submitFailed = FAILED(api.submit(ring, 0, 0, &submitted));
}

void RingBackend::Impl::reapCompletions() {
    IORING_CQE entry;
    while (api.popCompletion(ring, &entry) == S_OK) {
        --inFlight;
        post(reinterpret_cast<OVERLAPPED*>(entry.UserData), entry.ResultCode, static_cast<ULONG_PTR>(entry.Information));
    }
}

void RingBackend::Impl::run() {
    SetThreadDescription(GetCurrentThread(), L"g64stream ring");
    const HANDLE events[] = {wakeEvent, completionEvent};
    for (;;) {
        submitPending();
        reapCompletions();
        // Reads that wait for room are retried when a completion frees some; a failed submission after a short pause.
        WaitForMultipleObjects(2, events, FALSE, submitFailed ? kSubmitRetryMs : INFINITE);
    }
}

RingBackend::RingBackend(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
RingBackend::~RingBackend() = default;

std::unique_ptr<RingBackend> RingBackend::create(HANDLE port) {
    auto impl = std::make_unique<Impl>();
    if (!loadRingApi(impl->api)) return nullptr;
    IORING_CAPABILITIES capabilities = {};
    if (FAILED(impl->api.queryCapabilities(&capabilities)) || capabilities.MaxVersion < IORING_VERSION_1) return nullptr;
    const IORING_CREATE_FLAGS flags = {IORING_CREATE_REQUIRED_FLAGS_NONE, IORING_CREATE_ADVISORY_FLAGS_NONE};
    if (FAILED(impl->api.create(IORING_VERSION_1, flags, kSubmissionQueueSize, kCompletionQueueSize, &impl->ring))) return nullptr;
    impl->port = port;
    impl->completionEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    impl->wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!impl->completionEvent || !impl->wakeEvent || FAILED(impl->api.setCompletionEvent(impl->ring, impl->completionEvent))) {
        if (impl->completionEvent) CloseHandle(impl->completionEvent);
        if (impl->wakeEvent) CloseHandle(impl->wakeEvent);
        impl->api.close(impl->ring);
        return nullptr;
    }
    Impl* const raw = impl.get();
    std::thread([raw] { raw->run(); }).detach();   // the engine, and with it the ring, lives until the process ends
    return std::unique_ptr<RingBackend>(new RingBackend(std::move(impl)));
}

void RingBackend::read(HANDLE file, void* destination, uint32_t length, uint64_t offset, OVERLAPPED* tag) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->pending.push_back({file, destination, length, offset, tag});
    }
    SetEvent(impl_->wakeEvent);
}

}   // namespace g64stream
