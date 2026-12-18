// Offline tests of the engine load (engine/load.h): the patch sites against the real engine.dll on
// disk, the graph against a fake scheduler, and the lump cache against a fake file.
#include <windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "load.h"
#include "lightprep.h"
#include "prefetch.h"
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
            if (job.done) InterlockedDecrement(&job.done->pending);
        }
    }
};

FakeCore* g_fake;

void FakeSubmit(G64JobFn fn, void* ctx, G64Priority, G64Counter* done)
{
    if (done) InterlockedIncrement(&done->pending);   // as the core: a job may have no counter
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
    append(9, { 'L', 'Z', 'M', 'A', 0, 0, 0, 0 }, 0);       // the table says plain, the data says packed: the engine would unpack it
    memcpy(bsp.bytes.data(), &header, sizeof header);

    load::LumpCacheLimits limits;
    limits.lumpBytes = 100 << 10;
    load::LumpCache cache(limits);
    cache.Begin(&bsp, FakeRead, FakeUnpack);
    Check(cache.ReadHeader(), "the header of a BSP is read");
    for (int lump : { 3, 8, 9, 12, 20 }) cache.Fetch(lump);
    Check(cache.Fetched() == 2, "two lumps held; an empty, an oversized and a plain one that starts with LZMA are not");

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

// ---- the material pass: search path signature ------------------------------------------------

std::string g_paths;
int g_pathReturn = -1;    // -1: the length plus one like the stock, else this value (0 = unreadable)

int FakeGetSearchPath(void*, const char* pathId, bool, char* dest, int max)
{
    if (strcmp(pathId, "GAME")) return 0;
    if (g_pathReturn >= 0) return g_pathReturn;
    if (max > 0) strncpy_s(dest, max, g_paths.c_str(), _TRUNCATE);
    return static_cast<int>(g_paths.size()) + 1;
}

void TestSearchSignature()
{
    g_paths = "c:\\game\\garrysmod\\;c:\\game\\garrysmod\\garrysmod_dir;c:\\game\\hl2\\hl2_misc";
    const uint64_t base = load::SearchPathSignature(FakeGetSearchPath, nullptr, "GAME");
    Check(base != 0 && base == load::SearchPathSignature(FakeGetSearchPath, nullptr, "GAME"), "the same search paths give the same signature");

    g_paths += ";c:\\game\\garrysmod\\download\\";
    const uint64_t added = load::SearchPathSignature(FakeGetSearchPath, nullptr, "GAME");
    Check(added != base, "a mounted path changes the signature");

    g_paths = "c:\\game\\garrysmod\\garrysmod_dir;c:\\game\\garrysmod\\;c:\\game\\hl2\\hl2_misc";
    const uint64_t reordered = load::SearchPathSignature(FakeGetSearchPath, nullptr, "GAME");
    Check(reordered != base, "the same paths in another order give another signature (the first match wins)");

    g_paths = "c:\\game\\garrysmod\\;c:\\game\\garrysmod\\garrysmod_dir;c:\\game\\hl2\\hl2_misc";
    Check(load::SearchPathSignature(FakeGetSearchPath, nullptr, "GAME") == base, "putting the order back gives the old signature");

    g_paths.clear();
    for (int i = 0; i < 900; i++) g_paths += "c:\\addons\\workshop_" + std::to_string(i) + "\\;";
    const uint64_t longList = load::SearchPathSignature(FakeGetSearchPath, nullptr, "GAME");
    Check(g_paths.size() > 4096 && longList != 0 && longList == load::SearchPathSignature(FakeGetSearchPath, nullptr, "GAME"), "a list longer than the first buffer is read whole");
    g_paths += "x";
    Check(load::SearchPathSignature(FakeGetSearchPath, nullptr, "GAME") != longList, "a change at the end of a long list is seen");

    g_pathReturn = 0;
    Check(load::SearchPathSignature(FakeGetSearchPath, nullptr, "GAME") == 0, "an unreadable list gives 0, which means: reload");
    g_pathReturn = -1;
}

// ---- the load's steps: progress that only rises -----------------------------------------------

void TestJourney()
{
    FakeCore fake(1);
    g_fake = &fake;
    G64Core core = MakeCore();
    std::mt19937 rng(21);
    bool rises = true, endsAtOne = true;
    for (int round = 0; round < 200; round++)
    {
        load::Journey journey(core, IsGameThread, Clock);
        const int steps = 1 + rng() % 40;
        std::vector<uint64_t> keys(steps);
        std::vector<float> ends(steps);
        float t = 0;
        for (int i = 0; i < steps; i++) { keys[i] = 1000 + i; t += 1 + rng() % 3000; ends[i] = t; }
        journey.Plan(keys.data(), ends.data(), steps, t + rng() % 5000);
        double clock = 0;
        float last = journey.Progress(clock);
        // steps come mostly in order; some are skipped, some repeat, some are unknown
        for (int k = 0; k < steps * 2; k++)
        {
            clock += rng() % 2000;
            const int pick = rng() % 4 ? (std::min)(steps - 1, k / 2) : static_cast<int>(rng() % steps);
            journey.Reached(rng() % 11 == 0 ? 99999 : keys[pick], clock);
            const float p = journey.Progress(clock);
            if (p < last || p < 0 || p > 1) rises = false;
            last = p;
            if (round == 3 && k == steps) journey.Plan(keys.data(), ends.data(), steps, t + 100);   // a new plan in the middle of the load
        }
        const float before = journey.Progress(clock + 100000);
        journey.Complete(clock);
        const float after = journey.Progress(clock + 100000);
        if (after != 1.0f || after < before) endsAtOne = false;
        if (journey.Progress(clock + 1) < after) rises = false;
    }
    Check(rises, "the progress of 200 random loads, with skipped, repeated and unknown steps and a new plan, never falls and stays in 0 to 1");
    Check(endsAtOne, "a completed load shows 1");

    load::Journey journey(core, IsGameThread, Clock);
    const uint64_t keys[3] = { 1, 2, 3 };
    const float ends[3] = { 1000, 4000, 10000 };
    journey.Plan(keys, ends, 3, 10000);
    journey.Reached(1, 1000);
    journey.Reached(2, 4000);
    Check(std::fabs(journey.Progress(4000) - 0.4f) < 0.001f, "after steps of 1 s and 3 s of a 10 s plan the value is 40%");
    journey.Reached(3, 6000);
    Check(journey.Progress(6000) >= 0.999f, "the last step of the plan counts its weight");
}

void TestSignalNodes()
{
    FakeCore fake(2);
    g_fake = &fake;
    G64Core core = MakeCore();
    load::Graph graph(core, IsGameThread, Clock);
    std::atomic<int> sequence{ 0 };
    Probe worker{ &sequence };
    const auto a = graph.Add("worker", load::Where::Worker, 1, RunProbe, &worker);
    const auto s1 = graph.Add("signal 1", load::Where::Signal, 2, nullptr, nullptr);
    const auto s2 = graph.Add("signal 2", load::Where::Signal, 3, nullptr, nullptr);
    graph.After(s1, a);
    graph.After(s2, s1);
    graph.Signal(s2);       // before its dependencies: stays pending
    graph.Start();
    while (worker.ranAt.load() < 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    graph.Signal(s1);
    graph.Signal(s1);       // twice
    Check(graph.Done() && graph.Finished() == 3, "a signal that came early waits for its dependencies; a node finishes once");
    Check(std::fabs(graph.Progress() - 1.0f) < 1e-6f, "the weights of signal nodes are counted once each");
}

// ---- the lighting pre-pass ------------------------------------------------------------------

struct SyntheticMap
{
    std::vector<uint8_t> planes, nodes, leafs, models, vis, lights, game;
    std::vector<std::vector<uint8_t>> rows;     // the real rows, per cluster
};

void Put32(std::vector<uint8_t>& v, int32_t x) { const uint8_t* p = reinterpret_cast<const uint8_t*>(&x); v.insert(v.end(), p, p + 4); }
void PutF(std::vector<uint8_t>& v, float x) { const uint8_t* p = reinterpret_cast<const uint8_t*>(&x); v.insert(v.end(), p, p + 4); }
void Put16(std::vector<uint8_t>& v, uint16_t x) { const uint8_t* p = reinterpret_cast<const uint8_t*>(&x); v.insert(v.end(), p, p + 2); }

// A chain of `leaves` slabs along x, 100 units wide; leaf i is in cluster i % clusters. Visibility rows are random and stored
// run length encoded as the map tools do.
SyntheticMap MakeMap(std::mt19937& rng, int leaves, int clusters, int lightCount, int props)
{
    SyntheticMap m;
    for (int i = 0; i < leaves - 1; i++)
    {
        PutF(m.planes, 1); PutF(m.planes, 0); PutF(m.planes, 0); PutF(m.planes, 100.0f * (i + 1)); Put32(m.planes, 0);
        Put32(m.nodes, i);
        Put32(m.nodes, i + 1 < leaves - 1 ? i + 1 : -1 - (leaves - 1));    // in front: the next slab
        Put32(m.nodes, -1 - i);                                           // behind: this leaf
        for (int k = 0; k < 10; k++) Put16(m.nodes, 0);                    // bounds, faces, area, padding: 20 bytes
    }
    for (int i = 0; i < leaves; i++)
    {
        Put32(m.leafs, 1);
        Put16(m.leafs, static_cast<uint16_t>(i % clusters));
        for (int k = 0; k < 13; k++) Put16(m.leafs, 0);                  // to 32 bytes (version 1)
    }
    for (int k = 0; k < 9; k++) Put32(m.models, 0);
    Put32(m.models, 0);                                                  // headnode
    Put32(m.models, 0); Put32(m.models, 0);

    const int rowBytes = (clusters + 7) / 8;
    std::vector<std::vector<uint8_t>> encoded;
    for (int c = 0; c < clusters; c++)
    {
        std::vector<uint8_t> row(rowBytes);
        for (auto& b : row) b = rng() % 3 ? 0 : static_cast<uint8_t>(rng());
        m.rows.push_back(row);
        std::vector<uint8_t> enc;
        for (int i = 0; i < rowBytes;)
        {
            if (row[i]) { enc.push_back(row[i++]); continue; }
            int run = 0;
            while (i < rowBytes && !row[i] && run < 255) { run++; i++; }
            enc.push_back(0); enc.push_back(static_cast<uint8_t>(run));
        }
        encoded.push_back(enc);
    }
    Put32(m.vis, clusters);
    int offset = 4 + clusters * 8;
    for (int c = 0; c < clusters; c++) { Put32(m.vis, offset); Put32(m.vis, offset); offset += static_cast<int>(encoded[c].size()); }
    for (auto& e : encoded) m.vis.insert(m.vis.end(), e.begin(), e.end());

    m.lights.assign(size_t(lightCount) * lightcache::WlSize, 0);
    for (int i = 0; i < lightCount; i++)
    {
        uint8_t* wl = m.lights.data() + size_t(i) * lightcache::WlSize;
        const int32_t cluster = rng() % 20 == 0 ? -1 : static_cast<int32_t>(rng() % clusters);
        const int32_t type = rng() % 15 == 0 ? lightcache::EmitSkylight : static_cast<int32_t>(rng() % 3);
        const int32_t style = rng() % 12 == 0 ? static_cast<int32_t>(1 + rng() % 30) : 0;
        memcpy(wl + lightcache::WlCluster, &cluster, 4);
        memcpy(wl + lightcache::WlType, &type, 4);
        memcpy(wl + lightcache::WlStyle, &style, 4);
    }

    // the game lump 'sprp': two models, a leaf list, props at random places
    Put32(m.game, 2);
    for (const char* name : { "models/props/a.mdl", "models/props/b.mdl" })
    {
        char buf[128]{};
        strcpy_s(buf, name);
        m.game.insert(m.game.end(), buf, buf + 128);
    }
    Put32(m.game, leaves);
    for (int i = 0; i < leaves; i++) Put16(m.game, static_cast<uint16_t>(i));
    Put32(m.game, props);
    for (int p = 0; p < props; p++)
    {
        const int leaf = rng() % leaves;
        PutF(m.game, 100.0f * leaf + 50); PutF(m.game, 5); PutF(m.game, 5);         // origin
        for (int k = 0; k < 3; k++) PutF(m.game, 0);                               // angles
        Put16(m.game, static_cast<uint16_t>(rng() % 2));                           // model
        Put16(m.game, static_cast<uint16_t>((std::max)(0, leaf - 1)));               // first leaf
        Put16(m.game, 2);                                                          // leaf count
        for (int k = 0; k < 20; k++) m.game.push_back(0);                          // the rest of a later version's record
    }
    return m;
}

lightprep::Span SpanOf(const std::vector<uint8_t>& v) { return { v.data(), static_cast<uint32_t>(v.size()) }; }

lightprep::BspView ViewOf(const SyntheticMap& m)
{
    lightprep::BspView view;
    view.planes = SpanOf(m.planes); view.nodes = SpanOf(m.nodes); view.leafs = SpanOf(m.leafs); view.models = SpanOf(m.models); view.visibility = SpanOf(m.vis);
    view.leafVersion = 1;
    return view;
}

// What the entry itself selects for a row.
std::vector<int> SerialList(const lightcache::Index& index, const uint8_t* row)
{
    std::vector<uint64_t> bits;
    std::vector<int> list;
    lightcache::SelectLights(index, row, bits);
    lightcache::ListLights(bits, list);
    return list;
}

void TestLightPrepSynthetic()
{
    std::mt19937 rng(5);
    bool geometry = true, same = true, outsiders = true, allHits = true;
    size_t listsChecked = 0;
    for (int round = 0; round < 30; round++)
    {
        const int leaves = 5 + rng() % 120, clusters = 3 + rng() % 90, lights = 1 + rng() % 400, props = 1 + rng() % 200;
        SyntheticMap m = MakeMap(rng, leaves, clusters, lights, props);
        const lightprep::BspView view = ViewOf(m);
        if (!view.Valid()) { geometry = false; continue; }
        for (int c = 0; c < clusters; c++)
        {
            std::vector<uint8_t> row(view.RowBytes());
            if (!view.Row(c, row.data()) || row != m.rows[c]) geometry = false;
        }
        for (int leaf = 0; leaf < leaves; leaf++)
        {
            const float p[3] = { 100.0f * leaf + 50, 0, 0 };
            if (view.PointLeaf(p) != leaf || view.LeafCluster(leaf) != leaf % clusters) geometry = false;
        }

        lightprep::StaticProps sp;
        if (!lightprep::ParseStaticProps(m.game.data(), static_cast<uint32_t>(m.game.size()), sp) || sp.Count() != static_cast<size_t>(props)) { geometry = false; continue; }
        const std::vector<int> touched = lightprep::ClustersOfProps(view, sp);
        const auto serialIndex = std::unique_ptr<lightcache::Index>(lightcache::BuildIndex(reinterpret_cast<const char*>(m.lights.data()), lights));

        // the engine's own copy of the lights: a separate array with the same records
        const std::vector<uint8_t> engineLights = m.lights;
        lightprep::Prepared prepared;
        if (!prepared.Setup(view, {}, m.lights.data(), static_cast<uint32_t>(m.lights.size()), touched, 1ull << 30)) { geometry = false; continue; }
        const unsigned jobs = 1 + rng() % 5;
        std::vector<std::thread> threads;
        for (unsigned j = 0; j < jobs; j++) threads.emplace_back([&, j] { prepared.Fill(j, jobs); });
        for (auto& t : threads) t.join();
        prepared.Publish();

        const char* engine = reinterpret_cast<const char*>(engineLights.data());
        for (int c : touched)
        {
            int count = 0;
            const int* got = prepared.Find(engine, lights, m.rows[c].data(), count);
            listsChecked++;
            if (!got || std::vector<int>(got, got + count) != SerialList(*serialIndex, m.rows[c].data())) same = false;
        }
        // a row nobody prepared finds nothing
        std::vector<uint8_t> odd(view.RowBytes(), 0xA5);
        bool oddIsPrepared = false;
        for (int c : touched) oddIsPrepared |= m.rows[c] == odd;
        int count = 0;
        if (!oddIsPrepared && prepared.Find(engine, lights, odd.data(), count)) outsiders = false;
        if (prepared.Hits() < touched.size()) allHits = false;
    }
    Check(geometry, "synthetic maps: rows, leaves, clusters and props are read back as built (30 maps)");
    printf("      %zu lists compared\n", listsChecked);
    Check(same && listsChecked > 100, "every prepared list is the one the entry selects itself, built on 1 to 5 threads");
    Check(outsiders, "a row nobody prepared finds nothing");
    Check(allHits, "every prepared cluster is a hit");

    // the engine's light array differs: nothing is used
    std::mt19937 rng2(8);
    SyntheticMap m = MakeMap(rng2, 20, 10, 50, 30);
    const lightprep::BspView view = ViewOf(m);
    lightprep::Prepared prepared;
    prepared.Setup(view, {}, m.lights.data(), static_cast<uint32_t>(m.lights.size()), { 0, 1, 2 }, 1ull << 30);
    prepared.Fill(0, 1);
    prepared.Publish();
    std::vector<uint8_t> changed = m.lights;
    changed[lightcache::WlCluster] ^= 1;
    int count = 0;
    Check(!prepared.Find(reinterpret_cast<const char*>(changed.data()), 50, m.rows[0].data(), count) && prepared.Rejected(), "lights that differ from the lump's get no prepared list");

    // damaged data is refused, not read past its end
    lightprep::BspView broken = view;
    broken.visibility.size = 10;
    std::vector<uint8_t> row(8);
    Check(!broken.Valid() && !broken.Row(0, row.data()), "a cut off visibility lump is refused");
}

// ---- names from the lumps, the material text, the prefetcher ------------------------------------

void TestVmtParse()
{
    const char* text = "\"LightmappedGeneric\"\n{\n\t// a comment $basetexture nothing\n\t\"$basetexture\" \"Brick\\BrickWall001A\"\n\t$bumpmap brick/brickwall001a_normal.vtf\n"
                       "\t\"$envmap\" \"env_cubemap\"\n\t\"$surfaceprop\" \"brick\"\n\t\"$detail\" \"detail/noise_detail_01\"\n\t\"$basetexture2\" \"_rt_Fullframe\"\n"
                       "\t\"Proxies\" { \"Sine\" { \"resultVar\" \"$alpha\" } }\n}\n";
    std::vector<std::string> out;
    prefetch::TextureNamesFromVmt(text, strlen(text), out);
    const std::vector<std::string> want = { "materials/brick/brickwall001a.vtf", "materials/brick/brickwall001a_normal.vtf", "materials/detail/noise_detail_01.vtf" };
    Check(out == want, "texture names are found in a material file: quoted and bare values, comments, cubemap and render targets left out");
}

struct FakeFiles
{
    std::mutex lock;
    std::set<std::string> asked;
    std::map<std::string, std::string> content;
    std::set<std::string> refuse;
    std::atomic<int> inFlight{ 0 }, maxInFlight{ 0 };
    std::condition_variable wake;
    std::deque<std::function<void()>> pending;
    std::thread thread;
    bool stop = false;

    FakeFiles()
    {
        thread = std::thread([this]
        {
            for (;;)
            {
                std::function<void()> work;
                {
                    std::unique_lock<std::mutex> l(lock);
                    wake.wait(l, [this] { return stop || !pending.empty(); });
                    if (pending.empty()) return;
                    work = std::move(pending.front());
                    pending.pop_front();
                }
                std::this_thread::yield();
                work();
            }
        });
    }
    ~FakeFiles()
    {
        { std::lock_guard<std::mutex> l(lock); stop = true; }
        wake.notify_all();
        thread.join();
    }
};

bool FakeAsyncRead(void* files, const char* path, prefetch::ReadDone done, void* ctx)
{
    auto& f = *static_cast<FakeFiles*>(files);
    std::string name = path;
    {
        std::lock_guard<std::mutex> l(f.lock);
        if (f.refuse.count(name)) return false;
        f.asked.insert(name);
    }
    const int now = ++f.inFlight;
    int seen = f.maxInFlight.load();
    while (now > seen && !f.maxInFlight.compare_exchange_weak(seen, now)) {}
    {
        std::lock_guard<std::mutex> l(f.lock);
        f.pending.push_back([&f, name, done, ctx]
        {
            auto it = f.content.find(name);
            const bool found = it != f.content.end();
            done(ctx, found ? reinterpret_cast<const uint8_t*>(it->second.data()) : nullptr, found ? static_cast<int>(it->second.size()) : 0, found);
            --f.inFlight;
        });
    }
    f.wake.notify_one();
    return true;
}

void TestPrefetcher()
{
    FakeCore fake(3);
    g_fake = &fake;
    G64Core core = MakeCore();
    prefetch::Limits limits;
    limits.window = 8;
    {
        FakeFiles files;
        std::vector<std::string> materials, models;
        for (int i = 0; i < 300; i++) materials.push_back("materials/m/mat" + std::to_string(i) + ".vmt");
        for (int i = 0; i < 100; i++) models.push_back("models/p/prop" + std::to_string(i));
        for (int i = 0; i < 300; i += 3) files.content[materials[i]] = "\"LightmappedGeneric\" { \"$basetexture\" \"m/tex" + std::to_string(i % 30) + "\" }";
        prefetch::Prefetcher pf(core, &files, FakeAsyncRead, limits);
        pf.AddMaterials(materials);
        pf.AddModels(models);
        pf.Start();
        const bool idle = pf.WaitIdle(10000);
        const prefetch::Stats st = pf.Snapshot();
        if (!idle) printf("      stuck: %u issued, %zu asked, in flight %d\n", st.issued, files.asked.size(), files.inFlight.load());
        Check(idle, "the prefetcher finishes its list");
        bool all = true;
        for (auto& m : materials) all &= files.asked.count(m) != 0;
        for (auto& m : models) for (const char* ext : { ".mdl", ".vvd", ".dx90.vtx", ".phy" }) all &= files.asked.count(m + ext) != 0;
        Check(all, "every material file and the four files of every model are asked for");
        int textures = 0;
        for (int i = 0; i < 30; i++) textures += files.asked.count("materials/m/tex" + std::to_string(i) + ".vtf") ? 1 : 0;
        Check(textures == 10 && st.textures == 10, "the textures named by the material files that were read are asked for, once each");
        Check(files.maxInFlight.load() <= static_cast<int>(limits.window) + 4, "no more reads are in flight than the window (a model's four files count together)");
        Check(st.issued == files.asked.size(), "each name is issued once");
    }

    // A2 and B2 take names: those are not read
    prefetch::g_datacache.prefetchModel = [](const char* mdl) { return strstr(mdl, "prop1") != nullptr; };
    prefetch::g_renderer.prefetchMaterial = [](const char* vmt) { return strstr(vmt, "mat5.vmt") != nullptr; };
    {
        FakeFiles other;
        prefetch::Prefetcher pf(core, &other, FakeAsyncRead, limits);
        pf.AddMaterials({ "materials/a/mat5.vmt", "materials/a/mat6.vmt" });
        pf.AddModels({ "models/p/prop1", "models/p/prop2" });
        pf.Start();
        pf.WaitIdle(10000);
        Check(!other.asked.count("materials/a/mat5.vmt") && other.asked.count("materials/a/mat6.vmt") && !other.asked.count("models/p/prop1.mdl") &&
                  other.asked.count("models/p/prop2.mdl") && pf.Snapshot().taken == 2,
              "a name the renderer or datacache takes is not read, the others are");
    }
    prefetch::g_datacache = {};
    prefetch::g_renderer = {};
    Check(!prefetch::B2PrefetchModel("models/x.mdl") && !prefetch::A2PrefetchMaterial("materials/x.vmt") && !prefetch::A2PrefetchTexture("materials/x.vtf"),
          "the A2 and B2 hooks answer false until those modules are there");

    // a cancel stops new reads
    {
        FakeFiles other;
        prefetch::Prefetcher pf(core, &other, FakeAsyncRead, limits);
        std::vector<std::string> many;
        for (int i = 0; i < 3000; i++) many.push_back("materials/r/m" + std::to_string(i) + ".vmt");
        pf.AddMaterials(many);
        pf.Start();
        pf.Cancel();
        pf.WaitIdle(10000);
        Check(pf.Snapshot().issued < 3000, "a cancelled prefetcher stops asking for files");
    }
}

// ---- real maps -------------------------------------------------------------------------------------

bool ReadWide(void* src, uint64_t off, uint32_t len, uint8_t* dst)
{
    HANDLE f = CreateFileW(static_cast<const wchar_t*>(src), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(off);
    at.OffsetHigh = static_cast<DWORD>(off >> 32);
    DWORD got = 0;
    const bool ok = ReadFile(f, dst, len, &got, &at) && got == len;
    CloseHandle(f);
    return ok;
}

void TestRealMapNames(const char* mapsDir)
{
    std::string pattern = std::string(mapsDir) + "*.bsp";
    WIN32_FIND_DATAA found;
    HANDLE find = FindFirstFileA(pattern.c_str(), &found);
    if (find == INVALID_HANDLE_VALUE) { printf("skip  no maps in %s\n", mapsDir); return; }
    int maps = 0, withProps = 0;
    bool geometry = true, listsOk = true, namesOk = true, issuedOk = true;
    size_t totalProps = 0, totalModels = 0, totalMaterials = 0, totalLists = 0;
    do
    {
        if (found.nFileSizeLow > (150u << 20) || maps >= 8) continue;
        const std::string path = std::string(mapsDir) + found.cFileName;
        std::wstring wide(path.begin(), path.end());
        load::LumpCache cache;
        cache.Begin(const_cast<wchar_t*>(wide.c_str()), ReadWide, load::UnpackLzmaLump, ~0ull);
        if (!cache.ReadHeader() || cache.Header().version < 19) continue;
        maps++;
        for (int lump : { 1, 4, 5, 10, 14, 15, 35, 43, 44, 54 }) cache.Fetch(lump);
        const load::BspHeader& h = cache.Header();

        // game lump -> static props
        uint32_t dirSize = 0;
        auto dir = cache.Pinned(35, dirSize);
        lightprep::GameLumpEntry entry;
        if (!dir || h.lumps[35].uncompressedLength || !lightprep::FindGameLump(dir.get(), dirSize, lightprep::GameLumpStaticProps, entry) || !entry.fileLength) continue;
        std::vector<uint8_t> raw(entry.fileLength);
        if (!cache.ReadRange(entry.fileOffset, entry.fileLength, raw.data())) { geometry = false; continue; }
        std::vector<uint8_t> sprp = raw;
        if (entry.flags & 1)
        {
            uint32_t actual;
            memcpy(&actual, raw.data() + 4, 4);
            sprp.resize(actual);
            if (!load::UnpackLzmaLump(raw.data(), entry.fileLength, sprp.data(), actual)) { geometry = false; continue; }
        }
        lightprep::StaticProps props;
        if (!lightprep::ParseStaticProps(sprp.data(), static_cast<uint32_t>(sprp.size()), props)) { geometry = false; continue; }
        withProps++;
        totalProps += props.Count();

        std::vector<std::shared_ptr<const uint8_t[]>> keep;
        lightprep::BspView view;
        auto take = [&](int lump, lightprep::Span& s) { auto b = cache.Pinned(lump, s.size); s.data = b.get(); if (b) keep.push_back(b); return b != nullptr; };
        lightprep::Span lights;
        const int lightLump = h.lumps[54].fileLength ? 54 : 15;
        view.leafVersion = h.lumps[10].version;
        if (!take(1, view.planes) || !take(5, view.nodes) || !take(10, view.leafs) || !take(14, view.models) || !take(4, view.visibility) || !take(lightLump, lights) || !view.Valid())
        {
            geometry = false;
            printf("      %s: geometry lumps unusable\n", found.cFileName);
            continue;
        }
        // most props lie in a leaf with a cluster that exists (a prop inside solid space has cluster -1)
        size_t inCluster = 0;
        for (size_t i = 0; i < props.Count(); i++)
        {
            const int c = view.LeafCluster(view.PointLeaf(&props.origins[i * 3]));
            if (c >= view.ClusterCount()) geometry = false;
            if (c >= 0) inCluster++;
        }
        if (props.Count() && inCluster * 10 < props.Count() * 7) { geometry = false; printf("      %s: only %zu of %zu props in a cluster\n", found.cFileName, inCluster, props.Count()); }

        const std::vector<int> clusters = lightprep::ClustersOfProps(view, props);
        const std::vector<uint8_t> engineLights(lights.data, lights.data + lights.size);
        lightprep::Prepared prepared;
        if (!prepared.Setup(view, keep, lights.data, lights.size, clusters, 1ull << 30)) { listsOk = false; continue; }
        std::vector<std::thread> threads;
        for (unsigned j = 0; j < 4; j++) threads.emplace_back([&, j] { prepared.Fill(j, 4); });
        for (auto& t : threads) t.join();
        prepared.Publish();
        const int lightCount = static_cast<int>(lights.size / lightcache::WlSize);
        const auto index = std::unique_ptr<lightcache::Index>(lightcache::BuildIndex(reinterpret_cast<const char*>(engineLights.data()), lightCount));
        std::vector<uint8_t> row(view.RowBytes());
        for (int c : clusters)
        {
            if (!view.Row(c, row.data())) { listsOk = false; continue; }
            int count = 0;
            const int* got = prepared.Find(reinterpret_cast<const char*>(engineLights.data()), lightCount, row.data(), count);
            totalLists++;
            if (!got || std::vector<int>(got, got + count) != SerialList(*index, row.data())) listsOk = false;
        }

        // names
        uint32_t dsz = 0, tsz = 0;
        auto data = cache.Pinned(43, dsz);
        auto table = cache.Pinned(44, tsz);
        const std::vector<std::string> models = prefetch::ModelBases(sprp.data(), static_cast<uint32_t>(sprp.size()));
        const std::vector<std::string> materials = data && table ? prefetch::MaterialPaths(data.get(), dsz, table.get(), tsz) : std::vector<std::string>{};
        totalModels += models.size();
        totalMaterials += materials.size();
        for (auto& m : models) namesOk &= m.compare(0, 7, "models/") == 0 && m.find(".mdl") == std::string::npos;
        for (auto& m : materials) namesOk &= m.compare(0, 10, "materials/") == 0 && m.size() > 14 && m.compare(m.size() - 4, 4, ".vmt") == 0;
        namesOk &= !materials.empty();

        // what the prefetcher asks the file system for
        FakeCore fake(2);
        g_fake = &fake;
        G64Core core = MakeCore();
        FakeFiles files;
        {
            prefetch::Prefetcher pf(core, &files, FakeAsyncRead);
            pf.AddMaterials(materials);
            pf.AddModels(models);
            pf.Start();
            pf.WaitIdle(30000);
        }
        std::set<std::string> want(materials.begin(), materials.end());
        for (auto& m : models) for (const char* ext : { ".mdl", ".vvd", ".dx90.vtx", ".phy" }) want.insert(m + ext);
        issuedOk &= files.asked == want;
    } while (FindNextFileA(find, &found));
    FindClose(find);
    printf("      %d maps, %d with static props (%zu props, %zu models, %zu materials, %zu light lists)\n", maps, withProps, totalProps, totalModels, totalMaterials, totalLists);
    Check(maps > 0 && withProps > 0, "real maps with static props were found");
    Check(geometry, "real maps: the BSP tree puts props in leaves with clusters, the game lump parses");
    Check(listsOk && totalLists > 0, "real maps: every prepared light list is the one the entry selects itself");
    Check(namesOk, "real maps: model and material names come out as paths");
    Check(issuedOk, "real maps: the prefetcher asks for exactly the materials, and the four files of each model");
}
}   // namespace

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);   // a crashing case still shows the cases before it
    g_gameThread = std::this_thread::get_id();
    TestOrderAndThreads();
    TestCancel();
    TestProgressWeights();
    TestLumpCache();
    TestLzmaRoundTrip();
    TestSearchSignature();
    TestJourney();
    TestSignalNodes();
    TestLightPrepSynthetic();
    TestVmtParse();
    TestPrefetcher();
    TestRealEngine(argc > 1 ? argv[1] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll");
    TestRealLzma(argc > 2 ? argv[2] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\maps\\");
    TestRealMapNames(argc > 2 ? argv[2] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\maps\\");
    printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
