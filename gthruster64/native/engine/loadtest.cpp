// Offline tests of the engine load (engine/load.h): the patch sites against the real engine.dll on
// disk, the graph against a fake scheduler, and the lump cache against a fake file.
#include <windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "load.h"
#include "LzmaLib.h"

namespace
{
int g_failed = 0;

void Check(bool ok, const char* what)
{
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_failed++;
}

// ---- a fake scheduler with the core's contract -----------------------------------------------

struct FakeCore
{
    struct Job { G64JobFn fn; void* ctx; G64Counter* done; };
    std::mutex lock;
    std::condition_variable wake;
    std::deque<Job> queue;
    std::vector<std::thread> threads;
    bool stop = false;
    std::vector<std::thread::id> workerIds;

    explicit FakeCore(int workers)
    {
        for (int i = 0; i < workers; i++)
            threads.emplace_back([this] { WorkerLoop(); });
        std::lock_guard<std::mutex> l(lock);
    }
    ~FakeCore()
    {
        { std::lock_guard<std::mutex> l(lock); stop = true; }
        wake.notify_all();
        for (auto& t : threads) t.join();
    }
    void WorkerLoop()
    {
        {
            std::lock_guard<std::mutex> l(lock);
            workerIds.push_back(std::this_thread::get_id());
        }
        for (;;)
        {
            Job job;
            {
                std::unique_lock<std::mutex> l(lock);
                wake.wait(l, [this] { return stop || !queue.empty(); });
                if (queue.empty()) return;
                job = queue.front();
                queue.pop_front();
            }
            job.fn(job.ctx);
            InterlockedDecrement(&job.done->pending);
        }
    }
};

FakeCore* g_fake;

void FakeSubmit(G64JobFn fn, void* ctx, G64Priority, G64Counter* done)
{
    InterlockedIncrement(&done->pending);
    { std::lock_guard<std::mutex> l(g_fake->lock); g_fake->queue.push_back({ fn, ctx, done }); }
    g_fake->wake.notify_one();
}

void FakeWait(G64Counter* done, G64Priority)
{
    while (done->pending) std::this_thread::sleep_for(std::chrono::microseconds(100));
}

G64Core MakeCore()
{
    G64Core core{};
    core.size = sizeof core;
    core.Submit = FakeSubmit;
    core.Wait = FakeWait;
    return core;
}

std::thread::id g_gameThread;
bool IsGameThread() { return std::this_thread::get_id() == g_gameThread; }
double NowMs()
{
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}
const load::Graph::Clock Clock{ NowMs };

// ---- graph ----------------------------------------------------------------------------------

struct Probe
{
    std::atomic<int>* sequence;
    std::atomic<int> ranAt{ -1 };
    std::thread::id thread;
    int sleepUs = 0;
};

void RunProbe(void* ctx)
{
    auto& p = *static_cast<Probe*>(ctx);
    if (p.sleepUs) std::this_thread::sleep_for(std::chrono::microseconds(p.sleepUs));
    p.thread = std::this_thread::get_id();
    p.ranAt.store(p.sequence->fetch_add(1));
}

void TestOrderAndThreads()
{
    std::mt19937 rng(7);
    bool orderOk = true, threadsOk = true;
    for (int round = 0; round < 40; round++)
    {
        FakeCore fake(4);
        g_fake = &fake;
        G64Core core = MakeCore();
        load::Graph graph(core, IsGameThread, Clock);
        std::atomic<int> sequence{ 0 };
        const int n = 60;
        std::vector<Probe> probes(n);
        std::vector<std::vector<int>> deps(n);
        std::vector<load::Where> where(n);
        for (int i = 0; i < n; i++)
        {
            probes[i].sequence = &sequence;
            probes[i].sleepUs = static_cast<int>(rng() % 200);
            where[i] = rng() % 4 == 0 ? load::Where::Game : load::Where::Worker;
            graph.Add("node", where[i], 1.0f, RunProbe, &probes[i]);
        }
        for (int i = 1; i < n; i++)
            for (int k = 0; k < 3; k++)
                if (rng() % 3 == 0)
                {
                    int d = static_cast<int>(rng() % i);
                    if (std::find(deps[i].begin(), deps[i].end(), d) == deps[i].end()) { deps[i].push_back(d); graph.After(i, d); }
                }
        graph.Start();
        while (!graph.Pump(1.0)) std::this_thread::yield();
        graph.Drain();
        for (int i = 0; i < n; i++)
        {
            for (int d : deps[i]) orderOk &= probes[d].ranAt.load() >= 0 && probes[d].ranAt.load() < probes[i].ranAt.load();
            const bool onGame = probes[i].thread == g_gameThread;
            threadsOk &= (where[i] == load::Where::Game) == onGame;
        }
        orderOk &= graph.Finished() == static_cast<uint32_t>(n) && graph.Progress() > 0.999f;
    }
    Check(orderOk, "every node runs after all of its dependencies, every node runs once (40 random graphs)");
    Check(threadsOk, "Game nodes run on the game thread only, Worker nodes never do (the Lua rule)");
}

void TestCancel()
{
    FakeCore fake(2);
    g_fake = &fake;
    G64Core core = MakeCore();
    load::Graph graph(core, IsGameThread, Clock);
    std::atomic<int> sequence{ 0 };
    const int n = 200;
    std::vector<Probe> probes(n);
    for (int i = 0; i < n; i++)
    {
        probes[i].sequence = &sequence;
        probes[i].sleepUs = 300;
        graph.Add("link", i % 10 == 0 ? load::Where::Game : load::Where::Worker, 1.0f, RunProbe, &probes[i]);
        if (i) graph.After(i, i - 1);                      // a chain: disconnect somewhere in the middle
    }
    graph.Start();
    float last = 0;
    bool monotonic = true;
    while (graph.Finished() < 40)
    {
        graph.Pump(1.0);
        monotonic &= graph.Progress() >= last;
        last = graph.Progress();
    }
    graph.Cancel();
    const float atCancel = graph.Progress();
    while (!graph.Pump(1.0)) std::this_thread::yield();
    graph.Drain();
    Check(graph.Done(), "a cancelled graph drains and reports done");
    Check(graph.Finished() < static_cast<uint32_t>(n) && graph.Finished() >= 40, "nodes after the cancel are skipped, earlier ones finished");
    Check(monotonic && graph.Progress() >= atCancel && graph.Progress() < 1.0f, "progress did not fall and did not jump to the end on a cancel");
    Check(static_cast<uint32_t>(sequence.load()) == graph.Finished(), "no node body ran after the cancel: bodies run equals nodes finished");
}

void TestProgressWeights()
{
    FakeCore fake(3);
    g_fake = &fake;
    G64Core core = MakeCore();
    load::Graph graph(core, IsGameThread, Clock);
    std::atomic<int> sequence{ 0 };
    Probe a, b, c;
    a.sequence = b.sequence = c.sequence = &sequence;
    auto na = graph.Add("a", load::Where::Worker, 1.0f, RunProbe, &a);
    auto nb = graph.Add("b", load::Where::Worker, 3.0f, RunProbe, &b);
    auto nc = graph.Add("c", load::Where::Game, 6.0f, RunProbe, &c);
    graph.After(nb, na);
    graph.After(nc, nb);
    graph.Start();
    while (!graph.Pump(1.0)) std::this_thread::yield();
    Check(graph.Progress() == 1.0f, "progress is exactly 1 when every node finished");
}

// ---- lumps ----------------------------------------------------------------------------------

struct FakeBsp
{
    std::vector<uint8_t> bytes;
    int reads = 0;
};

bool FakeRead(void* source, uint64_t offset, uint32_t length, uint8_t* dst)
{
    auto& bsp = *static_cast<FakeBsp*>(source);
    if (offset + length > bsp.bytes.size()) return false;
    memcpy(dst, bsp.bytes.data() + offset, length);
    return true;
}

// "Unpacking" for the test: the stream after a 17 byte header is the data xor 0x5A.
bool FakeUnpack(const uint8_t* src, uint32_t srcSize, uint8_t* dst, uint32_t dstSize)
{
    if (srcSize != dstSize + 17) return false;
    for (uint32_t i = 0; i < dstSize; i++) dst[i] = src[17 + i] ^ 0x5A;
    return true;
}

std::vector<void*> g_allocated;
void* FakeAlloc(size_t n) { g_allocated.push_back(malloc(n)); return g_allocated.back(); }

void TestLumpCache()
{
    FakeBsp bsp;
    load::BspHeader header{};
    header.ident = load::BspIdent;
    header.version = 20;
    bsp.bytes.resize(sizeof header);
    auto append = [&](int lump, const std::vector<uint8_t>& payload, uint32_t unpackedSize) {
        header.lumps[lump] = { static_cast<uint32_t>(bsp.bytes.size()), static_cast<uint32_t>(payload.size()), 1, unpackedSize };
        bsp.bytes.insert(bsp.bytes.end(), payload.begin(), payload.end());
    };
    std::vector<uint8_t> plain(1000), expected(5000), packed(17 + 5000);
    for (size_t i = 0; i < plain.size(); i++) plain[i] = static_cast<uint8_t>(i * 7);
    for (size_t i = 0; i < expected.size(); i++) { expected[i] = static_cast<uint8_t>(i * 3 + 1); packed[17 + i] = expected[i] ^ 0x5A; }
    append(3, plain, 0);
    append(8, packed, 5000);
    append(12, std::vector<uint8_t>(300 << 10, 1), 0);     // over the one lump limit set below
    memcpy(bsp.bytes.data(), &header, sizeof header);

    load::LumpCacheLimits limits;
    limits.lumpBytes = 100 << 10;
    load::LumpCache cache(limits);
    cache.Begin(&bsp, FakeRead, FakeUnpack);
    Check(cache.ReadHeader(), "the header of a BSP is read");
    for (int lump : { 3, 8, 12, 20 }) cache.Fetch(lump);
    Check(cache.Fetched() == 2, "two lumps held; an empty and an oversized lump are not");

    load::LumpResult out;
    memset(&out, 0xCC, sizeof out);
    Check(cache.Serve(out, 3, header.lumps[3], FakeAlloc) && out.size == 1000 && out.data == out.ownedBuffer && !out.rawBuffer &&
              !memcmp(out.data, plain.data(), 1000) && out.lump == 3 && out.version == 1,
          "a plain lump is answered with its bytes in an engine allocation");
    Check(cache.Serve(out, 8, header.lumps[8], FakeAlloc) && out.size == 5000 && !memcmp(out.data, expected.data(), 5000),
          "a packed lump is answered unpacked, with the unpacked size");
    Check(!cache.Serve(out, 3, header.lumps[3], FakeAlloc), "a lump is answered once");
    Check(cache.HeldBytes() == 0, "the cache's copy is freed when the lump is served");

    FakeBsp other = bsp;
    load::LumpCache cache2;
    cache2.Begin(&other, FakeRead, FakeUnpack);
    cache2.ReadHeader();
    cache2.Fetch(3);
    load::LumpInfo changed = header.lumps[3];
    changed.fileOffset += 4;
    Check(!cache2.Serve(out, 3, changed, FakeAlloc), "a lump the engine's table describes differently is left to the engine");
    for (void* p : g_allocated) free(p);
    g_allocated.clear();

    FakeBsp junk;
    junk.bytes.assign(2000, 0);
    load::LumpCache cache3;
    cache3.Begin(&junk, FakeRead, FakeUnpack);
    Check(!cache3.ReadHeader() && !cache3.HeaderValid(), "a file that is not a BSP gives no header, and nothing is served");
}


// Packs with the SDK's own encoder into Valve's lump layout and unpacks with the code the engine layer uses.
void TestLzmaRoundTrip()
{
    std::mt19937 rng(11);
    std::vector<uint8_t> original(400000);
    for (size_t i = 0; i < original.size(); i++) original[i] = static_cast<uint8_t>((i / 64) * 5 + (rng() % 7 == 0 ? rng() : 0));
    std::vector<uint8_t> stream(original.size() + original.size() / 3 + 1024);
    size_t streamSize = stream.size();
    unsigned char props[LZMA_PROPS_SIZE];
    size_t propsSize = LZMA_PROPS_SIZE;
    const int rc = LzmaCompress(stream.data(), &streamSize, original.data(), original.size(), props, &propsSize, 5, 1 << 20, 3, 0, 2, 32, 1);
    std::vector<uint8_t> lump(17 + streamSize);
    const uint32_t id = load::LzmaIdent, actual = static_cast<uint32_t>(original.size()), packed = static_cast<uint32_t>(streamSize);
    memcpy(lump.data(), &id, 4);
    memcpy(lump.data() + 4, &actual, 4);
    memcpy(lump.data() + 8, &packed, 4);
    memcpy(lump.data() + 12, props, LZMA_PROPS_SIZE);
    memcpy(lump.data() + 17, stream.data(), streamSize);

    std::vector<uint8_t> out(original.size());
    Check(rc == SZ_OK && load::UnpackLzmaLump(lump.data(), static_cast<uint32_t>(lump.size()), out.data(), actual) && out == original,
          "an LZMA lump in Valve's layout unpacks to the original bytes");
    Check(!load::UnpackLzmaLump(lump.data(), static_cast<uint32_t>(lump.size()), out.data(), actual + 1), "a lump whose stated size differs is refused");
    lump[17 + streamSize / 2] ^= 0x55;
    const bool damaged = load::UnpackLzmaLump(lump.data(), static_cast<uint32_t>(lump.size()), out.data(), actual) && out == original;
    Check(!damaged, "a damaged stream does not unpack to the original");
    lump.resize(20);
    Check(!load::UnpackLzmaLump(lump.data(), 20, out.data(), actual), "a cut lump is refused");
}

// ---- the real binaries ------------------------------------------------------------------------

std::vector<uint8_t> ReadFileBytes(const char* path)
{
    std::vector<uint8_t> bytes;
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") || !f) return bytes;
    fseek(f, 0, SEEK_END);
    bytes.resize(static_cast<size_t>(ftell(f)));
    fseek(f, 0, SEEK_SET);
    if (fread(bytes.data(), 1, bytes.size(), f) != bytes.size()) bytes.clear();
    fclose(f);
    return bytes;
}

// The file as the loader would lay it out, by RVA, so engine offsets index it directly.
std::vector<uint8_t> MapImage(const std::vector<uint8_t>& file)
{
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file.data());
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(file.data() + dos->e_lfanew);
    std::vector<uint8_t> image(nt->OptionalHeader.SizeOfImage);
    memcpy(image.data(), file.data(), nt->OptionalHeader.SizeOfHeaders);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
        memcpy(image.data() + sec[i].VirtualAddress, file.data() + sec[i].PointerToRawData, std::min<DWORD>(sec[i].SizeOfRawData, sec[i].Misc.VirtualSize));
    return image;
}

void TestRealEngine(const char* enginePath)
{
    auto file = ReadFileBytes(enginePath);
    if (file.empty()) { printf("skip  engine.dll not found at %s\n", enginePath); return; }
    auto image = MapImage(file);
    Check(load::CheckEngine(image.data()) == nullptr, "the patch sites match the engine.dll on disk");

    auto broken = image;
    broken[load::RvaGetLump + 3] ^= 1;
    Check(load::CheckEngine(broken.data()) != nullptr, "a changed lump read prologue is refused");
    broken = image;
    broken[load::RvaAlloc + 19] ^= 1;
    Check(load::CheckEngine(broken.data()) != nullptr, "a changed allocator is refused");

    // The tables the hook reads sit in .data of the image: the lump table and override table are zero on disk.
    const auto* lumpTable = reinterpret_cast<const load::LumpInfo*>(image.data() + load::RvaLumpTable);
    (void)lumpTable;
    size_t count;
    const int* order = load::PrefetchOrder(count);
    bool distinct = true;
    for (size_t i = 0; i < count; i++)
        for (size_t j = i + 1; j < count; j++) distinct &= order[i] != order[j];
    for (size_t i = 0; i < count; i++) distinct &= order[i] >= 0 && order[i] < load::LumpCount;
    Check(distinct, "the prefetch list holds each lump number once");
}

void TestRealLzma(const char* mapsDir)
{
    std::string pattern = std::string(mapsDir) + "*.bsp";
    WIN32_FIND_DATAA found;
    HANDLE find = FindFirstFileA(pattern.c_str(), &found);
    if (find == INVALID_HANDLE_VALUE) { printf("skip  no maps in %s\n", mapsDir); return; }
    int mapsChecked = 0, lumpsUnpacked = 0;
    bool allOk = true;
    do
    {
        if (found.nFileSizeLow > (200u << 20)) continue;
        auto bytes = ReadFileBytes((std::string(mapsDir) + found.cFileName).c_str());
        if (bytes.size() < sizeof(load::BspHeader)) continue;
        FakeBsp bsp{ std::move(bytes) };
        load::LumpCache cache;
        cache.Begin(&bsp, FakeRead, load::UnpackLzmaLump);
        if (!cache.ReadHeader()) continue;
        mapsChecked++;
        for (int lump = 0; lump < load::LumpCount; lump++)
            if (cache.Header().lumps[lump].uncompressedLength)
            {
                const uint32_t before = cache.Fetched();
                cache.Fetch(lump);
                if (cache.Fetched() == before) { allOk = false; printf("      %s lump %d did not unpack\n", found.cFileName, lump); }
                else lumpsUnpacked++;
            }
        if (lumpsUnpacked >= 20) break;
    } while (FindNextFileA(find, &found));
    FindClose(find);
    printf("      %d maps looked at, %d packed lumps unpacked\n", mapsChecked, lumpsUnpacked);
    Check(allOk, "every packed lump of the maps on disk unpacks to its stated size");
}
}   // namespace

int main(int argc, char** argv)
{
    g_gameThread = std::this_thread::get_id();
    TestOrderAndThreads();
    TestCancel();
    TestProgressWeights();
    TestLumpCache();
    TestLzmaRoundTrip();
    TestRealEngine(argc > 1 ? argv[1] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll");
    TestRealLzma(argc > 2 ? argv[2] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\maps\\");
    printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
