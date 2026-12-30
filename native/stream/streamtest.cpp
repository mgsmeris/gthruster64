// streamtest.exe: offline test of g64stream.dll through its exported table, the way its users call it.
//
//   streamtest [--quick]
//
// 1. Reads: by file and by name through a resolver (with preload bytes, an offset, a terminator, existence only),
//    buffers (own, caller's, allocated by the caller, kept), refusals and errors; files opened with a sharing of the caller's.
// 2. Order: class, rank, submission order, SetPriority, suspended groups, Wait taking a request nobody started.
// 3. Cancellation: queued, running, after the end, CancelAll.
// 4. The decode stage on core workers: order of Decode and Done, status visible, class of the decode job.
// 5. A stress run: threads submit, cancel, re-prioritise and wait at random; every request ends exactly once and every
//    byte that arrives is the byte of the file.
// 6. Throughput and latency.
#include "g64stream_client.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool condition, const char* format, ...) {
    ++g_checks;
    if (condition) return;
    ++g_failures;
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    std::printf("  FAIL: %s\n", text);
}

void section(const char* title) { std::printf("%s\n", title); }

const G64Stream* g_stream = nullptr;
const G64Core* g_core = nullptr;

// The byte at `position` of every test file.
uint8_t patternByte(uint64_t position) { return static_cast<uint8_t>((position * 2654435761u) >> 13 ^ position >> 9); }

bool matchesPattern(const void* data, uint64_t start, uint64_t length) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (uint64_t i = 0; i < length; ++i)
        if (bytes[i] != patternByte(start + i)) return false;
    return true;
}

void writePatternFile(const fs::path& path, uint64_t size) {
    FILE* file = std::fopen(path.string().c_str(), "wb");
    std::vector<uint8_t> block(1 << 20);
    for (uint64_t position = 0; position < size; position += block.size()) {
        const size_t count = static_cast<size_t>(std::min<uint64_t>(block.size(), size - position));
        for (size_t i = 0; i < count; ++i) block[i] = patternByte(position + i);
        std::fwrite(block.data(), 1, count, file);
    }
    std::fclose(file);
}

// A file system for the tests: names map to a file, a range of it, and bytes that are "in memory".
struct FakeEntry {
    std::string osPath;            // a plain file
    G64StreamFile* file = nullptr; // or a pack file
    uint64_t fileOffset = 0;
    uint64_t size = 0;
    std::vector<uint8_t> preload;
};

class FakeFileSystem {
public:
    FakeFileSystem() {
        resolver_.ctx = this;
        resolver_.Resolve = &FakeFileSystem::resolve;
        resolver_.ReleaseSource = &FakeFileSystem::releaseSource;
    }
    const G64StreamResolver* resolver() const { return &resolver_; }
    void add(const std::string& name, FakeEntry entry) { entries_[name] = std::move(entry); }
    int resolved() const { return resolved_.load(); }
    int released() const { return released_.load(); }

private:
    static bool resolve(void* ctx, const char* path, const char*, bool existsOnly, G64StreamSource* out) {
        auto& self = *static_cast<FakeFileSystem*>(ctx);
        const auto found = self.entries_.find(path);
        if (found == self.entries_.end()) return false;
        const FakeEntry& entry = found->second;
        *out = {};
        out->size = entry.size;
        if (!existsOnly) {
            out->file = entry.file;
            out->fileOffset = entry.fileOffset;
            out->preload = entry.preload.data();
            out->preloadBytes = static_cast<uint32_t>(entry.preload.size());
            out->osPath = entry.osPath.empty() ? nullptr : entry.osPath.c_str();
        }
        out->keepAlive = &self;
        self.resolved_.fetch_add(1);
        return true;
    }
    static void releaseSource(void* ctx, void* keepAlive) {
        auto& self = *static_cast<FakeFileSystem*>(ctx);
        if (keepAlive == &self) self.released_.fetch_add(1);
    }

    G64StreamResolver resolver_ = {};
    std::unordered_map<std::string, FakeEntry> entries_;
    std::atomic<int> resolved_{0};
    std::atomic<int> released_{0};
};

// One request and what happened to it.
struct Probe {
    std::atomic<int> decodes{0};
    std::atomic<int> dones{0};
    std::atomic<int> decodeStatus{-1};
    std::atomic<int> doneStatus{-1};
    std::atomic<bool> decodeBeforeDone{true};
    std::atomic<std::thread::id> decodeThread{};
    std::atomic<std::thread::id> doneThread{};
    std::atomic<uint64_t> doneBytes{0};
    G64StreamRequest* request = nullptr;
};

void probeDecode(G64StreamRequest* request, void* ctx) {
    auto& probe = *static_cast<Probe*>(ctx);
    probe.decodeStatus = g_stream->Status(request);
    probe.decodeThread = std::this_thread::get_id();
    if (probe.dones.load() != 0) probe.decodeBeforeDone = false;
    probe.decodes.fetch_add(1);
}

void probeDone(G64StreamRequest* request, void* ctx) {
    auto& probe = *static_cast<Probe*>(ctx);
    uint64_t bytes = 0;
    probe.doneStatus = g_stream->Result(request, nullptr, &bytes);
    probe.doneBytes = bytes;
    probe.doneThread = std::this_thread::get_id();
    probe.dones.fetch_add(1);
}

G64StreamReadDesc readDesc() {
    G64StreamReadDesc desc = {};
    desc.size = sizeof desc;
    desc.cls = G64_LOAD;
    desc.decodeCls = G64_LOAD;
    return desc;
}

std::string uniqueTemp() {
    const char* temp = std::getenv("TMP");
    return (fs::path(temp ? temp : ".") / "g64stream-test").string();
}

constexpr uint64_t kBigFileSize = 64u << 20;
fs::path g_bigFile;
fs::path g_smallFile;
G64StreamFile* g_big = nullptr;

// Whether another program could open the file for writing now.
bool writerCanOpen(const std::string& path) {
    const HANDLE writer = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (writer == INVALID_HANDLE_VALUE) return false;
    CloseHandle(writer);
    return true;
}

// ---------------------------------------------------------------------------------------------

void testSharing() {
    section("files opened with a sharing of the caller's");
    expect(g_stream->size >= offsetof(G64Stream, OpenFileShared) + sizeof g_stream->OpenFileShared, "the table has OpenFileShared");
    const std::string path = (fs::path(uniqueTemp()) / "shared.bin").string();
    writePatternFile(path, 8192);

    G64StreamFile* reader = g_stream->OpenFileShared(path.c_str(), FILE_SHARE_READ);
    expect(reader != nullptr, "a file nobody has open opens for readers only");
    if (!reader) return;
    uint8_t bytes[4096];
    expect(g_stream->FileSize(reader) == 8192 && g_stream->ReadAt(reader, 4096, bytes, sizeof bytes) == sizeof bytes && matchesPattern(bytes, 4096, sizeof bytes),
           "it reads like any other stream file");
    expect(!writerCanOpen(path), "no writer gets in while it is open");
    expect(!DeleteFileA(path.c_str()) && GetLastError() == ERROR_SHARING_VIOLATION, "and it cannot be deleted");
    G64StreamFile* second = g_stream->OpenFileShared(path.c_str(), FILE_SHARE_READ);
    expect(second != nullptr, "a second reader opens beside it");
    if (second) g_stream->ReleaseFile(second);
    g_stream->ReleaseFile(reader);

    const HANDLE writer = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    expect(writer != INVALID_HANDLE_VALUE, "a writer opens the file once the reader is gone");
    expect(g_stream->OpenFileShared(path.c_str(), FILE_SHARE_READ) == nullptr, "a file being written does not open for readers only");
    reader = g_stream->OpenFileShared(path.c_str(), FILE_SHARE_READ | FILE_SHARE_WRITE);
    expect(reader != nullptr, "it opens when writers are allowed");
    CloseHandle(writer);   // the writer keeps the file from being deleted too: the reader alone is asked
    expect(!DeleteFileA(path.c_str()), "which still keeps it from being deleted");
    if (reader) g_stream->ReleaseFile(reader);

    reader = g_stream->OpenFile(path.c_str());
    expect(reader != nullptr && writerCanOpen(path) && DeleteFileA(path.c_str()), "OpenFile lets others write and delete the file");
    if (reader) g_stream->ReleaseFile(reader);
}

void testReads() {
    section("reads: by file, by name, buffers, errors");
    // by file, the engine allocates
    {
        Probe probe;
        G64StreamReadDesc desc = readDesc();
        desc.file = g_big;
        desc.offset = 12345;
        desc.bytes = 100000;
        desc.Done = probeDone;
        desc.ctx = &probe;
        G64StreamRequest* request = nullptr;
        const int started = g_stream->SubmitRead(&desc, &request);
        expect(started == G64_STREAM_QUEUED && request, "an async submit answers QUEUED and hands out the request");
        expect(g_stream->Wait(request, G64_FRAME) == G64_STREAM_OK, "Wait returns OK");
        void* data = nullptr;
        uint64_t bytes = 0;
        expect(g_stream->Result(request, &data, &bytes) == G64_STREAM_OK && bytes == 100000 && data && matchesPattern(data, 12345, 100000),
               "the bytes are the file's");
        expect(probe.dones == 1 && probe.doneBytes == 100000, "Done ran once, with the byte count");
        expect(reinterpret_cast<uintptr_t>(data) % 4096 == 0, "the engine's buffer is aligned for unbuffered reads");
        g_stream->Release(request);
    }
    // bytes 0 reads to the end; a range past the end is clamped; the terminator
    {
        FakeFileSystem files;
        std::vector<uint8_t> text(1000);
        for (size_t i = 0; i < text.size(); ++i) text[i] = patternByte(i);
        FILE* f = std::fopen(g_smallFile.string().c_str(), "wb");
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
        FakeEntry plain;
        plain.osPath = g_smallFile.string();
        plain.size = text.size();
        files.add("plain", plain);

        G64StreamReadDesc desc = readDesc();
        desc.resolver = files.resolver();
        desc.path = "plain";
        desc.offset = 900;
        desc.bytes = 0;
        desc.flags = G64_STREAM_NULL_TERMINATE | G64_STREAM_SYNC;
        G64StreamRequest* request = nullptr;
        expect(g_stream->SubmitRead(&desc, &request) == G64_STREAM_OK, "a synchronous read finishes before the call returns");
        void* data = nullptr;
        uint64_t bytes = 0;
        g_stream->Result(request, &data, &bytes);
        expect(bytes == 100 && matchesPattern(data, 900, 100) && static_cast<char*>(data)[100] == 0, "to the end of the file, then a zero byte");
        g_stream->Release(request);

        desc.offset = 2000;
        desc.flags = G64_STREAM_SYNC;
        expect(g_stream->SubmitRead(&desc, &request) == G64_STREAM_OK, "an offset past the end reads nothing and succeeds");
        g_stream->Result(request, &data, &bytes);
        expect(bytes == 0, "with no bytes");
        g_stream->Release(request);

        desc.offset = 0;
        desc.bytes = 5000;
        expect(g_stream->SubmitRead(&desc, &request) == G64_STREAM_OK, "a count past the end is clamped");
        g_stream->Result(request, &data, &bytes);
        expect(bytes == 1000, "to 1000 bytes");
        g_stream->Release(request);

        desc.path = "missing";
        expect(g_stream->SubmitRead(&desc, &request) == G64_STREAM_NOT_FOUND, "an unknown name is NOT_FOUND");
        g_stream->Release(request);

        desc.path = "plain";
        desc.flags = G64_STREAM_SYNC | G64_STREAM_EXISTS_ONLY;
        const int before = files.resolved();
        expect(g_stream->SubmitRead(&desc, &request) == G64_STREAM_OK, "an existence test succeeds");
        g_stream->Result(request, &data, &bytes);
        expect(!data && bytes == 0, "and reads nothing");
        g_stream->Release(request);
        expect(files.resolved() == before + 1, "after one lookup");

        // a pack entry: 300 bytes in memory, the rest at an offset of the big file
        FakeEntry pack;
        pack.file = g_big;
        pack.fileOffset = 5000;
        pack.size = 1000;
        pack.preload.resize(300);
        for (size_t i = 0; i < pack.preload.size(); ++i) pack.preload[i] = patternByte(7777 + i);
        files.add("pack", pack);
        desc = readDesc();
        desc.resolver = files.resolver();
        desc.path = "pack";
        desc.flags = G64_STREAM_SYNC;
        desc.offset = 100;
        desc.bytes = 500;
        expect(g_stream->SubmitRead(&desc, &request) == G64_STREAM_OK, "a read across the preload and the file");
        g_stream->Result(request, &data, &bytes);
        const bool joined = bytes == 500 && matchesPattern(static_cast<char*>(data), 7777 + 100, 200) &&
                            matchesPattern(static_cast<char*>(data) + 200, 5000, 300);
        expect(joined, "from the preload (200 bytes) and then the file at its offset (300)");
        g_stream->Release(request);
        expect(files.released() == files.resolved(), "every resolved source was released (%d of %d)", files.released(), files.resolved());
    }
    // buffers
    {
        std::vector<uint8_t> mine(4096 + 1, 0xEE);
        G64StreamReadDesc desc = readDesc();
        desc.file = g_big;
        desc.offset = 4096;
        desc.bytes = 4096;
        desc.dest = mine.data();
        desc.flags = G64_STREAM_SYNC;
        G64StreamRequest* request = nullptr;
        g_stream->SubmitRead(&desc, &request);
        void* data = nullptr;
        uint64_t bytes = 0;
        g_stream->Result(request, &data, &bytes);
        expect(data == mine.data() && matchesPattern(mine.data(), 4096, 4096) && mine[4096] == 0xEE, "a caller's buffer is filled and not overrun");
        g_stream->Release(request);

        std::pair<int, uint64_t> seen = {0, 0};
        struct Hook {
            static void* alloc(void* ctx, uint64_t bytes) {
                auto* state = static_cast<std::pair<int, uint64_t>*>(ctx);
                ++state->first;
                state->second = bytes;
                return nullptr;
            }
        };
        desc = readDesc();
        desc.file = g_big;
        desc.bytes = 1000;
        desc.Alloc = &Hook::alloc;
        desc.ctx = &seen;
        desc.flags = G64_STREAM_SYNC | G64_STREAM_NULL_TERMINATE;
        expect(g_stream->SubmitRead(&desc, &request) == G64_STREAM_NO_MEMORY && seen.first == 1 && seen.second == 1001,
               "an allocation callback that returns null ends in NO_MEMORY (asked for the bytes and the terminator)");
        g_stream->Release(request);

        desc = readDesc();
        desc.file = g_big;
        desc.bytes = 1 << 20;
        desc.flags = G64_STREAM_SYNC | G64_STREAM_KEEP_BUFFER;
        g_stream->SubmitRead(&desc, &request);
        g_stream->Result(request, &data, &bytes);
        g_stream->Release(request);
        expect(matchesPattern(data, 0, 4096), "a kept buffer outlives its request");
        g_stream->FreeBuffer(data);

    }
    // refusals
    {
        G64StreamReadDesc desc = readDesc();
        expect(g_stream->SubmitRead(&desc, nullptr) == G64_STREAM_FAILED, "no file and no name is refused");
        desc.file = g_big;
        desc.cls = G64_PRIORITIES;
        expect(g_stream->SubmitRead(&desc, nullptr) == G64_STREAM_FAILED, "a class out of range is refused");
        expect(g_stream->OpenFile((fs::path(uniqueTemp()) / "nothing.bin").string().c_str()) == nullptr, "a missing file does not open");
        expect(g_stream->OpenFile(uniqueTemp().c_str()) == nullptr, "a directory does not open");
        char buffer[16];
        expect(g_stream->ReadAt(g_big, kBigFileSize - 4, buffer, 16) == 4 && matchesPattern(buffer, kBigFileSize - 4, 4), "ReadAt stops at the end of the file");
    }
    // a file read in two overlapping requests from two threads
    {
        std::atomic<int> good{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t)
            threads.emplace_back([&, t] {
                std::vector<uint8_t> out(1 << 16);
                for (int i = 0; i < 200; ++i) {
                    const uint64_t at = (static_cast<uint64_t>(t) * 977 + i * 4099) % (kBigFileSize - out.size());
                    if (g_stream->ReadAt(g_big, at, out.data(), out.size()) == out.size() && matchesPattern(out.data(), at, out.size())) ++good;
                }
            });
        for (auto& thread : threads) thread.join();
        expect(good == 800, "800 blocking reads from 4 threads on one file are right (%d)", good.load());
    }
}

// ---------------------------------------------------------------------------------------------
// Order. Four tasks hold every worker; the requests under test queue behind them; opening the gate lets the workers
// take them in turn. Workers take them concurrently, so the order is judged with the slack of the worker count.

constexpr int kWorkers = 4;
constexpr int kWindow = 64;   // requests in flight in the throughput runs

class Gate {
public:
    void open() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            open_ = true;
        }
        changed_.notify_all();
    }
    void waitOpen() {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait(lock, [this] { return open_; });
    }
    void enter() { ++held_; }
    int held() const { return held_.load(); }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool open_ = false;
    std::atomic<int> held_{0};
};

struct OrderLog {
    std::mutex mutex;
    std::vector<int> started;
};

struct OrderTask {
    int id;
    OrderLog* log;
    Gate* gate;   // a holder waits on it
};

int orderRun(void* ctx, uint64_t* bytes) {
    auto& task = *static_cast<OrderTask*>(ctx);
    if (task.gate) {
        task.gate->enter();
        task.gate->waitOpen();
        return G64_STREAM_OK;
    }
    {
        std::lock_guard<std::mutex> lock(task.log->mutex);
        task.log->started.push_back(task.id);
    }
    // A task that takes a moment makes the next start a worker's own pop and not a late recording of an earlier one.
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    *bytes = 1;
    return G64_STREAM_OK;
}

G64StreamTaskDesc taskDesc(OrderTask* task, G64Priority cls, int rank, void* group = nullptr) {
    G64StreamTaskDesc desc = {};
    desc.size = sizeof desc;
    desc.Run = &orderRun;
    desc.cls = cls;
    desc.rank = rank;
    desc.group = group;
    desc.ctx = task;
    return desc;
}

void waitUntil(const std::function<bool()>& condition, int milliseconds = 10000) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(milliseconds);
    while (!condition() && Clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

// Holds every worker; returns the requests that hold them.
std::vector<G64StreamRequest*> holdWorkers(Gate& gate) {
    std::vector<G64StreamRequest*> holders;
    static OrderTask holder = {-1, nullptr, nullptr};
    holder.gate = &gate;
    for (int i = 0; i < kWorkers; ++i) {
        G64StreamTaskDesc desc = taskDesc(&holder, G64_FRAME, 1000);
        G64StreamRequest* request = nullptr;
        g_stream->SubmitTask(&desc, &request);
        holders.push_back(request);
    }
    waitUntil([&] { return gate.held() == kWorkers; });
    return holders;
}

// Waits for requests to end without Wait, which would run the ones no worker has started on this thread.
void finishQueued(std::vector<G64StreamRequest*>& requests) {
    for (G64StreamRequest* request : requests) {
        waitUntil([&] { return g_stream->Status(request) >= G64_STREAM_OK; });
        g_stream->Release(request);
    }
}

void releaseWorkers(Gate& gate, std::vector<G64StreamRequest*>& holders) {
    gate.open();
    for (G64StreamRequest* holder : holders) {
        g_stream->Wait(holder, G64_FRAME);
        g_stream->Release(holder);
    }
    holders.clear();
}

// For each pair where `before` is more urgent than `after`, `before` must not start more than the worker count later.
bool orderedWithin(const std::vector<int>& started, const std::vector<std::pair<int, int>>& pairs) {
    for (const auto& [before, after] : pairs) {
        const auto b = std::find(started.begin(), started.end(), before);
        const auto a = std::find(started.begin(), started.end(), after);
        if (b == started.end() || a == started.end()) return false;
        if (b - started.begin() > (a - started.begin()) + (kWorkers - 1)) return false;
    }
    return true;
}

void testOrder() {
    section("order: class, rank, submission, SetPriority, groups, Wait");
    {
        Gate gate;
        auto holders = holdWorkers(gate);
        OrderLog log;
        std::vector<OrderTask> tasks;
        tasks.reserve(64);
        std::vector<G64StreamRequest*> requests;
        struct Spec { G64Priority cls; int rank; };
        // ids: 0..7 stream class, 8..15 load class, 16..23 frame class; ranks 0..7 within each class, submitted in a mixed order
        std::mt19937 random(42);
        std::vector<int> ids(24);
        for (int i = 0; i < 24; ++i) ids[i] = i;
        std::shuffle(ids.begin(), ids.end(), random);
        for (int id : ids) {
            tasks.push_back({id, &log, nullptr});
            const G64Priority cls = static_cast<G64Priority>(2 - id / 8);
            G64StreamTaskDesc desc = taskDesc(&tasks.back(), cls, id % 8);
            G64StreamRequest* request = nullptr;
            g_stream->SubmitTask(&desc, &request);
            requests.push_back(request);
        }
        releaseWorkers(gate, holders);
        finishQueued(requests);
        std::vector<std::pair<int, int>> pairs;
        for (int more = 0; more < 24; ++more)
            for (int less = 0; less < 24; ++less) {
                const int classMore = 2 - more / 8, classLess = 2 - less / 8;
                const bool moreUrgent = classMore < classLess || (classMore == classLess && more % 8 > less % 8);
                if (moreUrgent) pairs.push_back({more, less});
            }
        expect(log.started.size() == 24, "all 24 tasks ran (%zu)", log.started.size());
        expect(orderedWithin(log.started, pairs), "tasks start by class, then by rank (slack: the %d workers)", kWorkers);
    }
    {
        Gate gate;
        auto holders = holdWorkers(gate);
        OrderLog log;
        std::vector<OrderTask> tasks;
        tasks.reserve(32);
        std::vector<G64StreamRequest*> requests;
        for (int i = 0; i < 16; ++i) {
            tasks.push_back({i, &log, nullptr});
            G64StreamTaskDesc desc = taskDesc(&tasks.back(), G64_LOAD, 5);
            G64StreamRequest* request = nullptr;
            g_stream->SubmitTask(&desc, &request);
            requests.push_back(request);
        }
        g_stream->SetPriority(requests[15], G64_FRAME, 0);
        g_stream->SetPriority(requests[14], G64_LOAD, 9);
        releaseWorkers(gate, holders);
        finishQueued(requests);
        std::vector<std::pair<int, int>> pairs = {{15, 14}, {14, 0}};
        for (int first = 0; first < 14; ++first)
            for (int second = first + 2 * kWorkers; second < 14; ++second) pairs.push_back({first, second});
        expect(log.started.size() == 16 && orderedWithin(log.started, pairs),
               "equal priority runs in submission order; SetPriority moves a queued request ahead");
    }
    {
        // a suspended group starts nothing; the others go on; resume lets it go
        Gate gate;
        OrderLog log;
        int groupMarker = 0;
        g_stream->Suspend(&groupMarker);
        OrderTask held = {1, &log, nullptr};
        OrderTask free = {2, &log, nullptr};
        G64StreamTaskDesc desc = taskDesc(&held, G64_FRAME, 0, &groupMarker);
        G64StreamRequest *heldRequest = nullptr, *freeRequest = nullptr;
        g_stream->SubmitTask(&desc, &heldRequest);
        desc = taskDesc(&free, G64_STREAM, 0);
        g_stream->SubmitTask(&desc, &freeRequest);
        g_stream->Wait(freeRequest, G64_FRAME);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        expect(g_stream->Status(heldRequest) == G64_STREAM_QUEUED, "a request of a suspended group stays queued while others run");
        g_stream->Resume(&groupMarker);
        waitUntil([&] { return g_stream->Status(heldRequest) >= G64_STREAM_OK; });
        expect(g_stream->Status(heldRequest) == G64_STREAM_OK, "and runs after Resume");
        g_stream->Release(heldRequest);
        g_stream->Release(freeRequest);

        // Wait takes a request nobody started, on the calling thread, even in a suspended group
        struct Where {
            static int run(void* ctx, uint64_t*) {
                *static_cast<std::thread::id*>(ctx) = std::this_thread::get_id();
                return G64_STREAM_OK;
            }
        };
        std::thread::id ranOn;
        G64StreamTaskDesc stolen = {};
        stolen.size = sizeof stolen;
        stolen.Run = &Where::run;
        stolen.cls = G64_STREAM;
        stolen.group = &groupMarker;
        stolen.ctx = &ranOn;
        g_stream->Suspend(&groupMarker);
        G64StreamRequest* request = nullptr;
        g_stream->SubmitTask(&stolen, &request);
        expect(g_stream->Wait(request, G64_FRAME) == G64_STREAM_OK && ranOn == std::this_thread::get_id(), "Wait runs a request no worker started on the calling thread");
        g_stream->Release(request);
        g_stream->Resume(&groupMarker);
    }
}

// ---------------------------------------------------------------------------------------------

void testCancellation() {
    section("cancellation");
    {
        Gate gate;
        auto holders = holdWorkers(gate);
        Probe probe;
        G64StreamReadDesc desc = readDesc();
        desc.file = g_big;
        desc.bytes = 1 << 20;
        desc.Done = probeDone;
        desc.Decode = probeDecode;
        desc.ctx = &probe;
        G64StreamRequest* request = nullptr;
        g_stream->SubmitRead(&desc, &request);
        g_stream->Cancel(request);
        expect(g_stream->Status(request) == G64_STREAM_ABORTED, "a queued request is aborted at once");
        expect(probe.dones == 1 && probe.doneStatus == G64_STREAM_ABORTED && probe.doneThread == std::this_thread::get_id(),
               "Done ran on the cancelling thread with ABORTED");
        g_stream->Wait(request, G64_FRAME);
        expect(probe.decodes == 1 && probe.decodeStatus == G64_STREAM_ABORTED, "and so did Decode (once, ABORTED)");
        void* data = nullptr;
        expect(g_stream->Result(request, &data, nullptr) == G64_STREAM_ABORTED && !data, "Result gives no data");
        g_stream->Cancel(request);
        expect(probe.dones == 1, "a second Cancel does nothing");
        g_stream->Release(request);
        releaseWorkers(gate, holders);
    }
    {
        // cancel while reading: the read ends ABORTED or, when it was first, OK with right data; Done runs once either way
        int aborted = 0, finished = 0;
        for (int round = 0; round < 40; ++round) {
            Probe probe;
            G64StreamReadDesc desc = readDesc();
            desc.file = g_big;
            desc.offset = static_cast<uint64_t>(round) * 4096;
            desc.bytes = 32u << 20;
            desc.Done = probeDone;
            desc.ctx = &probe;
            G64StreamRequest* request = nullptr;
            g_stream->SubmitRead(&desc, &request);
            std::this_thread::sleep_for(std::chrono::microseconds(100 * (round % 10)));
            g_stream->Cancel(request);
            const int status = g_stream->Wait(request, G64_FRAME);
            void* data = nullptr;
            g_stream->Result(request, &data, nullptr);
            if (status == G64_STREAM_ABORTED) ++aborted;
            else if (status == G64_STREAM_OK && data && matchesPattern(data, desc.offset, 65536)) ++finished;
            expect(probe.dones == 1, "round %d: Done ran once", round);
            g_stream->Release(request);
        }
        expect(aborted + finished == 40, "40 cancelled reads: %d aborted, %d finished first, none anything else", aborted, finished);
    }
    {
        Gate gate;
        auto holders = holdWorkers(gate);
        std::vector<G64StreamRequest*> requests;
        std::vector<Probe> probes(20);
        int group = 0;
        for (int i = 0; i < 20; ++i) {
            G64StreamReadDesc desc = readDesc();
            desc.file = g_big;
            desc.bytes = 4096;
            desc.Done = probeDone;
            desc.group = i % 2 ? &group : nullptr;
            desc.ctx = &probes[i];
            G64StreamRequest* request = nullptr;
            g_stream->SubmitRead(&desc, &request);
            requests.push_back(request);
        }
        std::thread canceller([&] { g_stream->CancelAll(&group); });
        waitUntil([&] { return g_stream->Status(requests[19]) == G64_STREAM_ABORTED; });
        expect(g_stream->Status(requests[19]) == G64_STREAM_ABORTED && g_stream->Status(requests[18]) == G64_STREAM_QUEUED,
               "CancelAll aborts the requests of its group and leaves the others");
        releaseWorkers(gate, holders);
        canceller.join();
        finishQueued(requests);
        int doneTwice = 0;
        for (const Probe& probe : probes) doneTwice += probe.dones != 1;
        expect(doneTwice == 0, "every request ended once");
    }
}

// ---------------------------------------------------------------------------------------------

void testDecode() {
    section("decode stage on the core");
    if (!g_core) {
        std::printf("  (gthruster64_core.dll not found: decode runs on the completing thread)\n");
    }
    Probe probe;
    G64StreamReadDesc desc = readDesc();
    desc.file = g_big;
    desc.offset = 1 << 20;
    desc.bytes = 1 << 20;
    desc.Decode = probeDecode;
    desc.Done = probeDone;
    desc.ctx = &probe;
    G64StreamRequest* request = nullptr;
    g_stream->SubmitRead(&desc, &request);
    expect(g_stream->Wait(request, G64_FRAME) == G64_STREAM_OK, "Wait returns after the decode");
    expect(probe.decodes == 1 && probe.dones == 1 && probe.decodeBeforeDone && probe.decodeStatus == G64_STREAM_OK,
           "Decode ran once, saw the final status, and Done came after it");
    if (g_core) expect(probe.decodeThread != std::this_thread::get_id(), "Decode ran on another thread");
    g_stream->Release(request);

    // a wait for a decode that is slow: Wait does not return before it ends
    struct Slow {
        static void decode(G64StreamRequest*, void* ctx) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            static_cast<std::atomic<bool>*>(ctx)->store(true);
        }
    };
    std::atomic<bool> decoded{false};
    desc.Decode = &Slow::decode;
    desc.Done = nullptr;
    desc.ctx = &decoded;
    g_stream->SubmitRead(&desc, &request);
    g_stream->Wait(request, G64_FRAME);
    expect(decoded.load(), "Wait covers a slow decode");
    g_stream->Release(request);

    // a synchronous request decodes on the calling thread
    Probe sync;
    desc = readDesc();
    desc.file = g_big;
    desc.bytes = 4096;
    desc.flags = G64_STREAM_SYNC;
    desc.Decode = probeDecode;
    desc.Done = probeDone;
    desc.ctx = &sync;
    g_stream->SubmitRead(&desc, nullptr);
    expect(sync.decodes == 1 && sync.dones == 1 && sync.decodeThread == std::this_thread::get_id(), "a synchronous request decodes and finishes on the calling thread");

    // a read that fails still decodes (the decode has to free what it owns)
    FakeFileSystem none;
    Probe failed;
    desc = readDesc();
    desc.resolver = none.resolver();
    desc.path = "nothing";
    desc.Decode = probeDecode;
    desc.Done = probeDone;
    desc.ctx = &failed;
    g_stream->SubmitRead(&desc, &request);
    g_stream->Wait(request, G64_FRAME);
    expect(failed.decodes == 1 && failed.decodeStatus == G64_STREAM_NOT_FOUND && failed.dones == 1, "a failed read still decodes once, with its status");
    g_stream->Release(request);
}

// ---------------------------------------------------------------------------------------------
// Stress

struct StressSlot {
    std::atomic<int> dones{0};
    std::atomic<int> decodes{0};
    uint64_t offset = 0;
    uint64_t bytes = 0;
    std::atomic<bool> badData{false};
    std::atomic<int> status{-1};
};

void stressDecode(G64StreamRequest* request, void* ctx) {
    auto& slot = *static_cast<StressSlot*>(ctx);
    slot.decodes.fetch_add(1);
    void* data = nullptr;
    uint64_t bytes = 0;
    const int status = g_stream->Result(request, &data, &bytes);
    slot.status = status;
    if (status == G64_STREAM_OK && !(data && bytes == slot.bytes && matchesPattern(data, slot.offset, bytes))) slot.badData = true;
}

void stressDone(G64StreamRequest*, void* ctx) { static_cast<StressSlot*>(ctx)->dones.fetch_add(1); }

void testStress(bool quick) {
    section("stress: submit, cancel, re-prioritise, wait from many threads");
    const int threadCount = 6;
    const int perThread = quick ? 800 : 6000;
    std::vector<std::vector<StressSlot>> slots(threadCount);
    for (auto& v : slots) v = std::vector<StressSlot>(perThread);
    std::atomic<int> cancelled{0};
    G64StreamStats before = {};
    g_stream->GetStats(&before);
    const auto started = Clock::now();
    std::vector<std::thread> threads;
    for (int t = 0; t < threadCount; ++t)
        threads.emplace_back([&, t] {
            std::mt19937_64 random(1000 + t);
            std::vector<G64StreamRequest*> mine;
            for (int i = 0; i < perThread; ++i) {
                StressSlot& slot = slots[t][i];
                slot.offset = random() % (kBigFileSize - (1 << 20));
                slot.bytes = 1 + random() % (random() % 8 == 0 ? (512 << 10) : 8192);
                G64StreamReadDesc desc = readDesc();
                desc.file = g_big;
                desc.offset = slot.offset;
                desc.bytes = slot.bytes;
                desc.cls = static_cast<G64Priority>(random() % G64_PRIORITIES);
                desc.rank = static_cast<int>(random() % 4);
                desc.decodeCls = static_cast<G64Priority>(random() % G64_PRIORITIES);
                desc.Decode = stressDecode;
                desc.Done = stressDone;
                desc.flags = (random() % 16 == 0) ? G64_STREAM_SYNC : 0;
                desc.ctx = &slot;
                G64StreamRequest* request = nullptr;
                g_stream->SubmitRead(&desc, &request);
                mine.push_back(request);
                const uint64_t action = random() % 10;
                if (action == 0) {
                    g_stream->Cancel(request);
                    ++cancelled;
                } else if (action == 1) {
                    g_stream->SetPriority(request, static_cast<G64Priority>(random() % G64_PRIORITIES), static_cast<int>(random() % 4));
                } else if (action == 2) {
                    g_stream->Wait(request, G64_FRAME);
                } else if (action == 3 && mine.size() > 3) {
                    g_stream->Cancel(mine[mine.size() - 3]);
                }
                if (mine.size() > 64) {   // keep a window of requests
                    g_stream->Wait(mine.front(), G64_STREAM);
                    g_stream->Release(mine.front());
                    mine.erase(mine.begin());
                }
            }
            for (G64StreamRequest* request : mine) {
                g_stream->Wait(request, G64_STREAM);
                g_stream->Release(request);
            }
        });
    for (auto& thread : threads) thread.join();
    const double seconds = std::chrono::duration<double>(Clock::now() - started).count();

    int notOnce = 0, bad = 0, okCount = 0, abortedCount = 0;
    for (auto& v : slots)
        for (StressSlot& slot : v) {
            notOnce += slot.dones != 1 || slot.decodes != 1;
            bad += slot.badData.load();
            okCount += slot.status == G64_STREAM_OK;
            abortedCount += slot.status == G64_STREAM_ABORTED;
        }
    G64StreamStats after = {};
    g_stream->GetStats(&after);
    const int total = threadCount * perThread;
    expect(notOnce == 0, "%d requests: every one decoded once and finished once (%d not)", total, notOnce);
    expect(bad == 0, "every byte that arrived is the file's (%d bad)", bad);
    expect(after.submitted - before.submitted == static_cast<uint64_t>(total) && after.finished - before.finished == static_cast<uint64_t>(total),
           "the engine counted %d submitted and finished (%llu, %llu)", total, static_cast<unsigned long long>(after.submitted - before.submitted),
           static_cast<unsigned long long>(after.finished - before.finished));
    expect(after.queued == 0 && after.readsInFlight == 0, "nothing is left queued or in flight");
    std::printf("  %d requests in %.2f s (%.0f/s): %d ok, %d aborted, %d cancel calls, reads in flight peaked at %u\n", total, seconds, total / seconds,
                okCount, abortedCount, cancelled.load(), after.readsInFlightPeak);
}

// ---------------------------------------------------------------------------------------------
// Numbers

double percentile(std::vector<double>& values, double fraction) {
    std::sort(values.begin(), values.end());
    return values[static_cast<size_t>(fraction * (values.size() - 1))];
}

struct LatencyProbe {
    Clock::time_point submitted;
    double doneMs = 0;
    std::atomic<bool> done{false};
};

void latencyDone(G64StreamRequest*, void* ctx) {
    auto& probe = *static_cast<LatencyProbe*>(ctx);
    probe.doneMs = std::chrono::duration<double, std::milli>(Clock::now() - probe.submitted).count();
    probe.done.store(true);
    probe.done.notify_all();
}

void testNumbers(bool quick) {
    section("numbers");

    // one request at a time: submit to Done
    {
        const int rounds = quick ? 2000 : 20000;
        std::vector<double> small, large;
        std::mt19937_64 random(7);
        for (const uint64_t size : {uint64_t{4096}, uint64_t{1} << 20}) {
            std::vector<double>& latencies = size == 4096 ? small : large;
            const int count = size == 4096 ? rounds : rounds / 20;
            for (int i = 0; i < count; ++i) {
                LatencyProbe probe;
                G64StreamReadDesc desc = readDesc();
                desc.file = g_big;
                desc.offset = (random() % (kBigFileSize / 4096 - 512)) * 4096;
                desc.bytes = size;
                desc.Done = latencyDone;
                desc.ctx = &probe;
                probe.submitted = Clock::now();
                G64StreamRequest* request = nullptr;
                g_stream->SubmitRead(&desc, &request);
                probe.done.wait(false);
                latencies.push_back(probe.doneMs * 1000.0);
                g_stream->Release(request);
            }
        }
        for (const auto& [label, latencies] : {std::pair<const char*, std::vector<double>*>{"4 KiB", &small}, {"1 MiB", &large}}) {
            std::sort(latencies->begin(), latencies->end());
            std::printf("  latency, one request in flight, %s read: median %.0f us, p99 %.0f us, max %.0f us (%zu reads)\n", label,
                        percentile(*latencies, 0.5), percentile(*latencies, 0.99), latencies->back(), latencies->size());
        }
    }
    // throughput: kWindow requests in flight
    for (const uint64_t size : {uint64_t{4096}, uint64_t{64} << 10, uint64_t{1} << 20}) {
        const int count = quick ? 4000 : (size == 4096 ? 60000 : size == (64u << 10) ? 20000 : 3000);
        std::mt19937_64 random(11);
        std::vector<LatencyProbe> probes(count);
        std::vector<void*> buffers(kWindow);
        std::vector<G64StreamRequest*> inFlight(kWindow, nullptr);
        for (auto& buffer : buffers) buffer = g_stream->AllocBuffer(size);
        const auto begin = Clock::now();
        for (int i = 0; i < count; ++i) {
            const size_t slot = static_cast<size_t>(i % kWindow);
            if (i >= kWindow) {   // the slot's buffer is free once its previous read is done
                probes[i - kWindow].done.wait(false);
                g_stream->Release(inFlight[slot]);
            }
            G64StreamReadDesc desc = readDesc();
            desc.file = g_big;
            desc.offset = (random() % (kBigFileSize / 4096 - 512 - size / 4096)) * 4096;
            desc.bytes = size;
            desc.dest = buffers[slot];
            desc.Done = latencyDone;
            desc.ctx = &probes[i];
            probes[i].submitted = Clock::now();
            g_stream->SubmitRead(&desc, &inFlight[slot]);
        }
        for (int i = std::max(0, count - kWindow); i < count; ++i) {
            probes[i].done.wait(false);
            g_stream->Release(inFlight[static_cast<size_t>(i % kWindow)]);
        }
        const double seconds = std::chrono::duration<double>(Clock::now() - begin).count();
        for (void* buffer : buffers) g_stream->FreeBuffer(buffer);
        std::vector<double> latencies;
        for (const LatencyProbe& probe : probes) latencies.push_back(probe.doneMs * 1000.0);
        std::printf("  throughput, %d in flight, %5llu KiB reads: %8.0f requests/s, %8.1f MiB/s, latency median %.0f us, p99 %.0f us\n",
                    kWindow, static_cast<unsigned long long>(size >> 10), count / seconds, count * (static_cast<double>(size) / (1 << 20)) / seconds,
                    percentile(latencies, 0.5), percentile(latencies, 0.99));
    }
    // a frame request behind a queue of streaming work
    {
        const int backlog = quick ? 500 : 3000;
        std::vector<LatencyProbe> probes(backlog + 1);
        std::vector<G64StreamRequest*> requests;
        std::vector<void*> buffers;
        for (int i = 0; i < backlog; ++i) {
            G64StreamReadDesc desc = readDesc();
            desc.file = g_big;
            desc.offset = static_cast<uint64_t>(i) * 8192;
            desc.bytes = 256 << 10;
            desc.cls = G64_STREAM;
            desc.Done = latencyDone;
            desc.ctx = &probes[i];
            probes[i].submitted = Clock::now();
            G64StreamRequest* request = nullptr;
            g_stream->SubmitRead(&desc, &request);
            requests.push_back(request);
        }
        G64StreamReadDesc desc = readDesc();
        desc.file = g_big;
        desc.bytes = 4096;
        desc.cls = G64_FRAME;
        desc.Done = latencyDone;
        desc.ctx = &probes[backlog];
        probes[backlog].submitted = Clock::now();
        G64StreamRequest* urgent = nullptr;
        g_stream->SubmitRead(&desc, &urgent);
        probes[backlog].done.wait(false);
        const double urgentUs = probes[backlog].doneMs * 1000.0;
        for (int i = 0; i < backlog; ++i) probes[i].done.wait(false);
        double lastMs = 0;
        for (int i = 0; i < backlog; ++i) lastMs = std::max(lastMs, probes[i].doneMs);
        std::printf("  a FRAME read behind %d queued STREAM reads of 256 KiB: %.0f us (the backlog took %.1f ms)\n", backlog, urgentUs, lastMs);
        expect(urgentUs / 1000.0 < lastMs * 0.5, "the urgent read does not wait for the backlog");
        for (G64StreamRequest* request : requests) g_stream->Release(request);
        g_stream->Release(urgent);
    }
    G64StreamStats stats = {};
    g_stream->GetStats(&stats);
    for (int cls = 0; cls < G64_PRIORITIES; ++cls)
        if (stats.started[cls])
            std::printf("  class %d: %llu requests started, queue wait average %.3f ms, max %.1f ms\n", cls, static_cast<unsigned long long>(stats.started[cls]),
                        stats.queueWaitMs[cls] / static_cast<double>(stats.started[cls]), stats.queueWaitMaxMs[cls]);
}

}   // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // a hang shows how far the run got
    const bool quick = argc > 1 && std::strcmp(argv[1], "--quick") == 0;
    g_stream = G64StreamLoad(reinterpret_cast<const void*>(&main));
    if (!g_stream) {
        std::printf("FAIL: g64stream.dll is not next to streamtest.exe\n");
        return 2;
    }
    HMODULE coreModule = LoadLibraryW(L"gthruster64_core.dll");
    const auto coreGet = coreModule ? reinterpret_cast<G64CoreGetFn>(GetProcAddress(coreModule, "G64CoreGet")) : nullptr;
    g_core = coreGet ? coreGet() : nullptr;

    const fs::path root = uniqueTemp();
    fs::create_directories(root);
    g_bigFile = root / "big.bin";
    g_smallFile = root / "small.bin";
    writePatternFile(g_bigFile, kBigFileSize);
    g_big = g_stream->OpenFile(g_bigFile.string().c_str());
    if (!g_big) {
        std::printf("FAIL: cannot open the test file\n");
        return 2;
    }

    testReads();
    testSharing();
    testOrder();
    testCancellation();
    testDecode();
    testStress(quick);
    testNumbers(quick);

    g_stream->ReleaseFile(g_big);
    std::error_code ignored;
    fs::remove_all(root, ignored);
    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
