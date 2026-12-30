// Offline tests of the engine load (engine/load.h): the patch sites against the real engine.dll on
// disk, the graph against a fake scheduler, and the lump cache against a fake file.
//
//   loadtest.exe [engine.dll] [folder of the maps] [--no-game]
//
// Exit code 0 when every check holds, 1 when one fails. A part that compares with the installed game says "skip" when the
// game is not found. The run then ends with 3, or with 0 when --no-game says that the game may be missing.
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
#include "errorlog.h"
#include "loadcommands.h"
#include "loadframes.h"
#include "loadsites.h"
#include "luafiles.h"
#include "../loadscreen.h"
#include "LzmaLib.h"

namespace
{
int g_failed = 0;
int g_skipped = 0;                 // parts left out because the installed game was not found
constexpr int ExitSkipped = 3;     // neither a pass nor a failed check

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
    core.Workers = [] { return static_cast<int>(g_fake->threads.size()); };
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

// A scheduler that has finished a job when Submit returns, which is what Start meets when the workers are faster than its
// walk over the nodes. The graph has the shape of a map load: the header, the lumps and a step the engine has reported
// already, then what needs all of them.
void TestStartWithFinishedJobs()
{
    G64Core core{};
    core.size = sizeof core;
    core.Submit = [](G64JobFn fn, void* ctx, G64Priority, G64Counter*) { fn(ctx); };
    core.Wait = [](G64Counter*, G64Priority) {};
    load::Graph graph(core, IsGameThread, Clock);
    std::atomic<int> sequence{ 0 };
    constexpr int Lumps = 30, Bodies = Lumps + 3;
    std::vector<Probe> probes(Bodies);
    for (Probe& probe : probes) probe.sequence = &sequence;
    Probe& header = probes[Lumps];
    Probe& plan = probes[Lumps + 1];
    Probe& tail = probes[Lumps + 2];
    const load::NodeId headerNode = graph.Add("header", load::Where::Worker, 1.0f, RunProbe, &header);
    const load::NodeId reported = graph.Add("reported", load::Where::Signal, 1.0f, nullptr, nullptr);
    const load::NodeId planNode = graph.Add("plan", load::Where::Worker, 1.0f, RunProbe, &plan);
    const load::NodeId tailNode = graph.Add("tail", load::Where::Game, 1.0f, RunProbe, &tail);
    graph.After(reported, headerNode);
    graph.After(planNode, reported);
    graph.After(tailNode, planNode);
    for (int i = 0; i < Lumps; i++)
    {
        const load::NodeId lump = graph.Add("lump", load::Where::Worker, 1.0f, RunProbe, &probes[i]);
        graph.After(lump, headerNode);
        graph.After(planNode, lump);
    }
    graph.Signal(reported);
    graph.Start();
    const bool done = graph.Pump(1.0);   // once: a graph with a node that ran twice never becomes done
    bool lumpsBetween = true;
    for (int i = 0; i < Lumps; i++) lumpsBetween &= probes[i].ranAt.load() > header.ranAt.load() && probes[i].ranAt.load() < plan.ranAt.load();
    Check(done && graph.Finished() == graph.Count(), "jobs that finish inside Submit: the graph is done after one pump, every node finished once");
    Check(sequence.load() == Bodies, "jobs that finish inside Submit: no node ran twice");
    Check(header.ranAt.load() == 0 && lumpsBetween && tail.ranAt.load() == Bodies - 1, "jobs that finish inside Submit: every node ran after its dependencies");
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
    if (file.empty()) { printf("skip  engine.dll not found at %s\n", enginePath); g_skipped++; return; }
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
    if (find == INVALID_HANDLE_VALUE) { printf("skip  no maps in %s\n", mapsDir); g_skipped++; return; }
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
    // Several jobs hand the materials over: each name once, those the renderer leaves are read.
    {
        static std::mutex handedLock;
        static std::map<std::string, int> handed;
        prefetch::g_renderer.prefetchMaterial = [](const char* vmt)
        {
            std::lock_guard<std::mutex> guard(handedLock);
            handed[vmt]++;
            return strstr(vmt, "0.vmt") == nullptr;
        };
        FakeFiles other;
        std::vector<std::string> many;
        for (int i = 0; i < 1000; i++) many.push_back("materials/h/m" + std::to_string(i) + ".vmt");
        prefetch::Prefetcher pf(core, &other, FakeAsyncRead, limits);
        pf.AddMaterials(many);
        pf.Start();
        const bool idle = pf.WaitIdle(10000);
        bool once = handed.size() == many.size();
        for (auto& [name, times] : handed) once &= times == 1;
        Check(idle && once && pf.Snapshot().taken == 900 && other.asked.size() == 100, "every material is handed to the renderer once, side by side");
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
    if (find == INVALID_HANDLE_VALUE) { printf("skip  no maps in %s\n", mapsDir); g_skipped++; return; }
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

// ---- the load screen as frames --------------------------------------------------------------------

// The pacer's policy on a virtual clock: the wait after a frame follows its cost.
double g_virtualNow;
double g_frameCost = 8;
std::vector<double> g_swaps;                 // virtual time of every window update
int g_stepOfSwap = 0;                        // the step running at the update (index into the run's steps)
std::vector<int> g_swapSteps;

double VirtualNow() { return g_virtualNow; }
bool VirtualCanDraw() { return true; }
bool VirtualDraw()
{
    g_virtualNow += g_frameCost;
    g_swaps.push_back(g_virtualNow);
    g_swapSteps.push_back(g_stepOfSwap);
    return true;
}
void VirtualPump() { g_virtualNow += 0.2; }
const loadframes::Env VirtualEnv{ VirtualNow, VirtualCanDraw, nullptr, VirtualDraw, VirtualPump };

void TestPacerPolicy()
{
    using loadframes::Pacer;
    // After a frame of `cost` ms, when is the next one due? Probe by moving the clock.
    auto nextDueAfter = [](const loadframes::Config& config, double cost)
    {
        g_virtualNow = 0;
        g_frameCost = cost;
        g_swaps.clear();
        g_swapSteps.clear();
        Pacer pacer(VirtualEnv, config);
        pacer.Begin(0);
        g_virtualNow = config.minWaitMs;           // first frame is due now
        pacer.Point();
        const double end = g_virtualNow;
        for (double t = end; t < end + 5000; t += 0.5)
        {
            g_virtualNow = t;
            const size_t before = g_swaps.size();
            pacer.Point();
            if (g_swaps.size() != before) return t - end;
        }
        return -1.0;
    };
    bool sparseOk = true;
    sparseOk &= std::fabs(nextDueAfter(loadframes::SparseConfig, 8) - 200) < 1;
    sparseOk &= std::fabs(nextDueAfter(loadframes::SparseConfig, 30) - 600) < 5;
    sparseOk &= std::fabs(nextDueAfter(loadframes::SparseConfig, 100) - 1000) < 1;
    Check(sparseOk, "the sparse policy waits 200 ms, 20 times a frame's cost, at most 1 s (what the load screen did before)");
    bool framesOk = true;
    framesOk &= std::fabs(nextDueAfter(loadframes::FrameConfig, 8) - 40) < 1;
    framesOk &= std::fabs(nextDueAfter(loadframes::FrameConfig, 30) - 40) < 1;
    framesOk &= std::fabs(nextDueAfter(loadframes::FrameConfig, 45) - 45) < 1;
    framesOk &= std::fabs(nextDueAfter(loadframes::FrameConfig, 100) - 60) < 1;
    Check(framesOk, "the frame policy waits 40 ms, the frame's own cost when that is more, at most 60 ms");

    // A frame the renderer cannot take is tried again at the next point, not skipped.
    static bool canDraw;
    canDraw = false;
    loadframes::Env env = VirtualEnv;
    env.canDraw = [] { return canDraw; };
    g_virtualNow = 1000;
    g_swaps.clear();
    Pacer pacer(env, loadframes::FrameConfig);
    pacer.Begin(0);
    pacer.Point();
    const bool notYet = g_swaps.empty();
    canDraw = true;
    pacer.Point();
    Check(notYet && g_swaps.size() == 1, "inside a material system frame a due frame waits for the next point");
}

// A step of the simulated join: what it costs, how long an item is between two points of the load, and which
// points exist in it.
enum class Points
{
    Hooked,        // the module's own points reach the loop at every item (log lines, Lua files, materials, surfaces)
    CallSites,     // only the call sites of engine/loadsites.h (load_frames)
    None,          // one item the module cannot split
};
struct SimStep
{
    const char* name;
    double totalMs;
    double itemMs;          // mean cost of an item
    double maxItemMs;       // longest item
    Points points;
    bool engineRepaints;    // the engine draws by itself every table wait (the string tables)
};

// The join of 16 Dec 2026, rp_paralake_city_v6 on a server, 23 s (gthruster64-dll.log of that day): PrecacheLighting 5.8 s,
// materials 2.2 s, displacements 0.9 s, cubemaps 0.6 s, 594 Lua files in 0.6 s, 3661 models, 6 material reloads. Steps the log
// does not time (the many small Mod_Load steps, the string tables) are filled in to the total; their longest item is an
// assumption, 30 ms (the log lists no step between 0.6 s and the small ones). "Lua hooks" is the time after the material reload up to the
// next log line (0.6 to 0.7 s in every load of that day): Lua running the gamemode's and addons' hooks in single calls.
const SimStep JoinSteps[] = {
    { "signon: server info, string tables, downloads",       3600, 4,    30,   Points::Hooked, true },
    { "model precache (3661 models)",                         4200, 1.1,  30,   Points::Hooked, false },
    { "Map_LoadModel: about 30 Mod_Load steps",               1500, 25,   30,   Points::Hooked, false },
    { "CollisionBSPData_LoadDispInfo",                         920, 0.4,  3,    Points::CallSites, false },
    { "Mod_LoadCubemapSamples",                                650, 3,    20,   Points::CallSites, false },
    { "RecomputeSurfaceFlags",                                1200, 0.5,  25,   Points::Hooked, false },
    { "CStaticPropMgr::PrecacheLighting",                     5800, 1.9,  30,   Points::CallSites, false },
    { "materials: load all in use",                           2300, 0.6,  30,   Points::Hooked, false },
    { "client Lua (594 files)",                                600, 1.0,  30,   Points::Hooked, false },
    { "Lua hooks after the material load",                     700, 700,  700,  Points::None, false },
};
constexpr int LuaHooksStep = 9;

struct SimResult
{
    double totalMs = 0, frameMs = 0, longestGap = 0, longestGapOutsideLuaHooks = 0, tableGapMs = 0;
    int longestGapStep = 0;
    uint32_t frames = 0;
    std::vector<float> progress;      // the load graph's value at every frame
    bool progressRises = true;
};

SimResult RunJoin(const loadframes::Config& config, bool callSites, double frameCost, double tableWaitMs, bool withProgress)
{
    g_virtualNow = 0;
    g_frameCost = frameCost;
    g_swaps.clear();
    g_swapSteps.clear();
    loadframes::Pacer pacer(VirtualEnv, config);
    pacer.Begin(0);

    FakeCore fake(1);
    g_fake = &fake;
    G64Core core = MakeCore();
    load::Journey journey(core, IsGameThread, Clock);
    std::vector<uint64_t> keys;
    std::vector<float> ends;
    float planned = 0;
    for (const SimStep& s : JoinSteps) { planned += static_cast<float>(s.totalMs); keys.push_back(keys.size() + 1); ends.push_back(planned); }
    if (withProgress) journey.Plan(keys.data(), ends.data(), keys.size(), planned);

    std::mt19937 rng(42);
    std::lognormal_distribution<double> spread(0.0, 0.7);
    SimResult result;
    float lastProgress = 0;
    double lastEngineRepaint = 0;
    auto note = [&]
    {
        if (!withProgress) return;
        const float p = journey.Progress(g_virtualNow);
        result.progress.push_back(p);
        if (p < lastProgress) result.progressRises = false;
        lastProgress = p;
    };
    int stepIndex = 0;
    for (const SimStep& step : JoinSteps)
    {
        g_stepOfSwap = stepIndex;
        const bool point = step.points == Points::Hooked || (step.points == Points::CallSites && callSites);
        std::vector<double> items;
        double sum = 0;
        for (double left = step.totalMs; left > 0;)
        {
            double cost = (std::min)(step.itemMs * spread(rng), step.maxItemMs);
            if (cost <= 0) cost = 0.01;
            cost = (std::min)(cost, left);
            items.push_back(cost);
            left -= cost;
            sum += cost;
        }
        for (double cost : items)
        {
            g_virtualNow += cost;
            if (step.engineRepaints && g_virtualNow - lastEngineRepaint >= tableWaitMs)
            {
                g_virtualNow += frameCost;                   // the engine's own repaint between string table entries
                g_swaps.push_back(g_virtualNow);
                g_swapSteps.push_back(stepIndex);
                lastEngineRepaint = g_virtualNow;
            }
            if (point && pacer.Point()) note();
        }
        if (pacer.Point()) note();                           // the log line that begins the next step
        if (withProgress) journey.Reached(keys[stepIndex], g_virtualNow);
        stepIndex++;
    }
    pacer.Point();
    if (withProgress) journey.Complete(g_virtualNow);
    note();
    result.totalMs = g_virtualNow;
    result.frames = pacer.GetStats().frames;
    result.frameMs = pacer.GetStats().frameMs;

    double previous = 0;
    for (size_t i = 0; i < g_swaps.size(); i++)
    {
        const double gap = g_swaps[i] - previous;
        previous = g_swaps[i];
        if (gap > result.longestGap) { result.longestGap = gap; result.longestGapStep = g_swapSteps[i]; }
        if (g_swapSteps[i] != LuaHooksStep && gap > result.longestGapOutsideLuaHooks) result.longestGapOutsideLuaHooks = gap;
    }
    const double tail = g_virtualNow - previous;
    if (tail > result.longestGap) { result.longestGap = tail; result.longestGapStep = static_cast<int>(std::size(JoinSteps)) - 1; }
    return result;
}

void TestJoinFrameGaps()
{
    const SimResult stock = RunJoin(loadframes::SparseConfig, false, 8, 200, false);
    const SimResult framesOnly = RunJoin(loadframes::FrameConfig, false, 8, 50, false);
    const SimResult withSites = RunJoin(loadframes::FrameConfig, true, 8, 50, true);
    printf("      longest time between window updates over the simulated 23 s join (frame cost 8 ms):\n");
    printf("        points as before (every 200 ms):          %6.0f ms in \"%s\", %u frames\n", stock.longestGap, JoinSteps[stock.longestGapStep].name, stock.frames);
    printf("        every 40 ms, existing points only:        %6.0f ms in \"%s\"\n", framesOnly.longestGap, JoinSteps[framesOnly.longestGapStep].name);
    printf("        every 40 ms, with the call sites:         %6.0f ms in \"%s\"; outside the Lua hooks %.0f ms, %u frames, %.1f%% of the load in frames\n",
           withSites.longestGap, JoinSteps[withSites.longestGapStep].name, withSites.longestGapOutsideLuaHooks, withSites.frames, 100 * withSites.frameMs / withSites.totalMs);
    Check(stock.longestGap > 5000 && std::strstr(JoinSteps[stock.longestGapStep].name, "PrecacheLighting"), "the simulation reproduces the load log: the longest time without a window update is PrecacheLighting, over 5 s");
    Check(framesOnly.longestGap > 5000, "frames every 40 ms at the existing points alone still leave PrecacheLighting without one");
    Check(withSites.longestGapOutsideLuaHooks < 100, "with the call sites, no gap between two window updates reaches 100 ms outside the single Lua calls after the material reload");
    Check(withSites.longestGapStep == LuaHooksStep && withSites.longestGap > 600 && withSites.longestGap < 800,
          "what stays: the 0.7 s of Lua hooks after the material reload is one step of Lua calls, the longest gap that is left");
    Check(withSites.frames > 300 && withSites.frameMs / withSites.totalMs < 0.30, "the frames take under 30% of a load whose frame costs 8 ms");

    bool underHundred = true;
    for (double cost : { 4.0, 8.0, 16.0, 24.0 })
    {
        const SimResult r = RunJoin(loadframes::FrameConfig, true, cost, 50, false);
        underHundred &= r.longestGapOutsideLuaHooks < 100;
    }
    Check(underHundred, "the same holds for frames that cost 4, 8, 16 and 24 ms (the browser's picture raised it to 30 ms in one measurement)");
    const SimResult heavy = RunJoin(loadframes::FrameConfig, true, 40, 50, false);
    printf("        frame cost 40 ms (all of the browser's picture): %.0f ms outside the Lua hooks, %.1f%% of the load in frames\n",
           heavy.longestGapOutsideLuaHooks, 100 * heavy.frameMs / heavy.totalMs);
    Check(heavy.longestGapOutsideLuaHooks < 150 && heavy.frameMs / heavy.totalMs < 0.55, "a frame of 40 ms is held to half of the load and a gap under 150 ms");

    const SimResult same = RunJoin(loadframes::FrameConfig, true, 8, 50, true);
    Check(same.longestGap == withSites.longestGap && same.frames == withSites.frames, "the simulation is deterministic");
    bool grew = withSites.progressRises && withSites.progress.size() >= 300 && withSites.progress.back() == 1.0f;
    Check(grew, "the bar's value from the load's steps never falls over the 300 or more frames of the join and ends at 1");
    int distinct = 0;
    for (size_t i = 1; i < withSites.progress.size(); i++) distinct += withSites.progress[i] > withSites.progress[i - 1];
    Check(distinct > 100, "the value moves from frame to frame inside the long steps, not only at their ends");
}

// ---- no frame inside a frame ----------------------------------------------------------------------

struct WindowCounts
{
    int close = 0, system = 0, caption = 0, paint = 0, keys = 0, mouse = 0, refusedNested = 0, depth = 0, maxDepth = 0;
};
WindowCounts g_window;
loadframes::Pacer* g_windowPacer;

LRESULT CALLBACK CountingProc(HWND wnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto nested = [&]
    {
        g_window.depth++;
        g_window.maxDepth = (std::max)(g_window.maxDepth, g_window.depth);
        if (g_windowPacer && !g_windowPacer->Point()) g_window.refusedNested++;   // the engine's window procedure leads to a point of the load
        g_window.depth--;
    };
    switch (msg)
    {
    case WM_CLOSE: g_window.close++; nested(); return 0;
    case WM_SYSCOMMAND: g_window.system++; nested(); return 0;
    case WM_NCMOUSEMOVE: g_window.caption++; nested(); return 0;
    case WM_PAINT: { g_window.paint++; nested(); PAINTSTRUCT ps; BeginPaint(wnd, &ps); EndPaint(wnd, &ps); return 0; }
    case WM_KEYDOWN: case WM_CHAR: g_window.keys++; return 0;
    case WM_MOUSEMOVE: g_window.mouse++; return 0;
    }
    return DefWindowProcW(wnd, msg, wParam, lParam);
}

HWND MakeWindow(const wchar_t* className)
{
    WNDCLASSW c{};
    c.lpfnWndProc = CountingProc;
    c.lpszClassName = className;
    c.hInstance = GetModuleHandleW(nullptr);
    RegisterClassW(&c);
    return CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, className, L"", WS_POPUP, 0, 0, 8, 8, nullptr, nullptr, c.hInstance, nullptr);
}

void DrainQueue()
{
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {}
}

bool g_dispatch = true;
int g_drawn;
bool CountingDraw() { g_drawn++; return true; }
void WindowPump() { loadframes::PumpWindowMessages(g_dispatch); }

void TestPumpAndReentrancy()
{
    DrainQueue();
    HWND wnd = MakeWindow(L"gtFramesA");
    g_window = {};
    g_drawn = 0;
    loadframes::Env env{ NowMs, [] { return true; }, nullptr, CountingDraw, WindowPump };
    loadframes::Pacer pacer(env, loadframes::Config{ 0, 0, 0.5 });
    g_windowPacer = &pacer;
    pacer.Begin(NowMs());
    g_dispatch = true;
    PostMessageW(wnd, WM_CLOSE, 0, 0);
    PostMessageW(wnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
    PostMessageW(wnd, WM_NCMOUSEMOVE, HTCAPTION, 0);
    // DefWindowProc's modal loops (a caption drag, the system menu) would hold the load: neither reaches the window
    // procedure, and a release over the close button becomes SC_CLOSE, which waits for the engine's loop.
    PostMessageW(wnd, WM_SYSCOMMAND, SC_MOVE, 0);
    PostMessageW(wnd, WM_SYSCOMMAND, SC_MOUSEMENU, 0);
    PostMessageW(wnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
    PostMessageW(wnd, WM_NCLBUTTONUP, HTCLOSE, 0);
    PostMessageW(wnd, WM_KEYDOWN, 'A', 0);
    PostMessageW(wnd, WM_CHAR, 'a', 0);
    PostMessageW(wnd, WM_MOUSEMOVE, 0, 0);
    PostQuitMessage(7);
    InvalidateRect(wnd, nullptr, FALSE);
    ShowWindow(wnd, SW_SHOWNOACTIVATE);
    const bool drawn = pacer.Point();
    g_windowPacer = nullptr;
    Check(drawn && g_drawn == 1, "one frame is drawn for a point whose pump dispatches several messages");
    Check(g_window.close == 1 && g_window.system == 1 && g_window.caption == 1,
          "the pump dispatches close, minimise and caption moves, never a modal loop and never the close button's command");
    Check(g_window.keys == 0 && g_window.mouse == 0, "keys and the mouse inside the window stay in the queue for the engine's loop");
    MSG m;
    Check(PeekMessageW(&m, wnd, WM_KEYDOWN, WM_KEYDOWN, PM_NOREMOVE) && PeekMessageW(&m, wnd, WM_CHAR, WM_CHAR, PM_NOREMOVE) &&
              PeekMessageW(&m, wnd, WM_MOUSEMOVE, WM_MOUSEMOVE, PM_NOREMOVE),
          "the keys, the character and the mouse move are still waiting");
    Check(PeekMessageW(&m, wnd, WM_SYSCOMMAND, WM_SYSCOMMAND, PM_REMOVE) && m.wParam == SC_CLOSE && !PeekMessageW(&m, wnd, WM_SYSCOMMAND, WM_SYSCOMMAND, PM_NOREMOVE),
          "the close button's command waits in the queue, once: the engine answers it with \"quit\" in the command buffer");
    bool quitWaits = false;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) quitWaits |= m.message == WM_QUIT && m.wParam == 7;   // after the keys: WM_QUIT comes last
    Check(quitWaits, "the quit request is not taken either");
    Check(g_window.refusedNested == g_window.close + g_window.system + g_window.caption + g_window.paint && g_window.maxDepth == 1 &&
              pacer.GetStats().refused == static_cast<uint32_t>(g_window.refusedNested) && pacer.GetStats().frames == 1,
          "a point reached from a message the pump dispatched is refused: no frame inside a frame");
    Check(!pacer.InFrame(), "the pacer is free again after the frame");

    // With dispatch off the queue is only looked at.
    g_window = {};
    PostMessageW(wnd, WM_CLOSE, 0, 0);
    g_dispatch = false;
    pacer.Begin(NowMs());
    pacer.Point();
    Check(g_window.close == 0 && PeekMessageW(&m, wnd, WM_CLOSE, WM_CLOSE, PM_NOREMOVE), "without dispatch the close request is left alone");
    DestroyWindow(wnd);
    DrainQueue();
    UnregisterClassW(L"gtFramesA", GetModuleHandleW(nullptr));
}

// ---- commands from another process ----------------------------------------------------------------

std::string g_commandBuffer;
bool g_loadFrameRuns;

LRESULT CALLBACK CommandProc(HWND wnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg != WM_COPYDATA) return DefWindowProcW(wnd, msg, wParam, lParam);
    loadcommands::Append(static_cast<const char*>(reinterpret_cast<const COPYDATASTRUCT*>(lParam)->lpData));   // as the engine's: the text, a newline
    loadcommands::Append("\n");
    return 1;
}

// Another process's SendMessage; the calling thread looks at its queue the way `look` does until the message has arrived.
LRESULT SendCommand(HWND wnd, const char* text, void (*look)())
{
    std::atomic<bool> done{ false };
    LRESULT answer = 0;
    std::thread sender([&]
    {
        COPYDATASTRUCT data{ 0, static_cast<DWORD>(strlen(text) + 1), const_cast<char*>(text) };
        answer = SendMessageW(wnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data));
        done = true;
    });
    while (!done) { look(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    sender.join();
    return answer;
}

void LoadFrame()
{
    g_loadFrameRuns = true;
    loadframes::PumpWindowMessages(true);
    g_loadFrameRuns = false;
}

void EngineLoop()                // engine.dll 22B2BC
{
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
}

void EngineLoopUntilAppended()
{
    for (int i = 0; i < 2000 && loadcommands::g_timer; i++) { EngineLoop(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
}

void TestCommandsWait()
{
    DrainQueue();
    WNDCLASSW c{};
    c.lpfnWndProc = CommandProc;
    c.lpszClassName = L"gtFramesCommands";
    c.hInstance = GetModuleHandleW(nullptr);
    RegisterClassW(&c);
    HWND wnd = CreateWindowExW(0, c.lpszClassName, L"", WS_POPUP, 0, 0, 8, 8, nullptr, nullptr, c.hInstance, nullptr);
    loadcommands::g_addText = [](const char* text) { g_commandBuffer += text; };
    loadcommands::g_inFrame = [] { return g_loadFrameRuns; };

    Check(SendCommand(wnd, "map gm_construct", LoadFrame) == 1, "the sender of a command gets the engine's answer from a load frame");
    std::this_thread::sleep_for(std::chrono::milliseconds(30));          // the timer is due
    for (int i = 0; i < 3; i++) LoadFrame();
    Check(g_commandBuffer.empty(), "a command that arrives in a load frame is not in the buffer the server executes inside its load");
    SendCommand(wnd, "say 1", LoadFrame);
    g_loadFrameRuns = true;
    EngineLoop();                                                         // another part of the frame that takes every message
    g_loadFrameRuns = false;
    Check(g_commandBuffer.empty(), "nor when the timer's message is dispatched inside a frame");
    EngineLoopUntilAppended();
    Check(g_commandBuffer == "map gm_construct\nsay 1\n" && loadcommands::g_held.empty() && !loadcommands::g_timer,
          "the engine's own message loop appends the held commands, in their order");

    g_commandBuffer.clear();
    SendCommand(wnd, "first", LoadFrame);
    SendCommand(wnd, "second", EngineLoop);
    Check(g_commandBuffer == "first\nsecond\n", "a command that arrives between two frames comes after the held ones");
    g_commandBuffer.clear();
    SendCommand(wnd, "third", EngineLoop);
    Check(g_commandBuffer == "third\n" && !loadcommands::g_timer, "outside a load frame a command is appended at once");
    DestroyWindow(wnd);
    DrainQueue();
    UnregisterClassW(c.lpszClassName, c.hInstance);
}

// ---- fatal errors in the log, with the game's tier0.dll --------------------------------------------

std::string g_errorOrder;
int EngineSpew(int type, const char* text)
{
    g_errorOrder += "engine " + std::to_string(type) + " " + text + "|";
    return 0;                                                  // SPEW_DEBUGGER ends nothing for a message
}

// A child process runs Error() itself: the process must end as it does without the log, with the text written before.
int FatalErrorChild(const char* tier0Path, const char* logPath, bool logged)
{
    static const char* path;
    path = logPath;
    HMODULE t0 = LoadLibraryExA(tier0Path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!t0) return 3;
    const errorlog::Tier0 tier0{ reinterpret_cast<errorlog::SpewFn (*)()>(GetProcAddress(t0, "GetSpewOutputFunc")),
                                 reinterpret_cast<void (*)(errorlog::SpewFn)>(GetProcAddress(t0, "SpewOutputFunc")) };
    const auto error = reinterpret_cast<void (*)(const char*, ...)>(GetProcAddress(t0, "Error"));
    if (!tier0.get || !tier0.set || !error) return 4;
    tier0.set([](int type, const char*) { return type == errorlog::SpewError ? 2 : 1; });   // SPEW_ABORT, SPEW_CONTINUE
    if (logged && !errorlog::Install(tier0, [](errorlog::SpewFn) { return true; }, [](const char* text, int length)
    {
        FILE* f = nullptr;
        if (fopen_s(&f, path, "wb") || !f) return;
        fprintf(f, "%.*s", length, text);
        fclose(f);
    })) return 5;
    error("Map %s: %d\n", "has no collision data", 7);
    return 6;                                                  // Error does not return
}

void TestErrorLog(const std::string& binDir)
{
    static errorlog::SpewFn current;
    const errorlog::Tier0 tier0{ [] { return current; }, [](errorlog::SpewFn f) { current = f; } };
    const auto write = [](const char* text, int length) { g_errorOrder += "log " + std::string(text, length) + "|"; };
    current = nullptr;
    Check(!errorlog::Install(tier0, [](errorlog::SpewFn f) { return f == &EngineSpew; }, write) && !current, "the error log waits until the engine has set its output function");
    current = &EngineSpew;
    Check(errorlog::Install(tier0, [](errorlog::SpewFn f) { return f == &EngineSpew; }, write) && current == &errorlog::Spew, "then it stands in front of it");
    current(0, "hello\n");
    current(errorlog::SpewError, "broken\r\n");
    Check(g_errorOrder == "engine 0 hello\n|log broken|engine 3 broken\r\n|", "a message is passed on; an error is written first and passed on with its text unchanged");
    errorlog::Remove(tier0);
    Check(current == &EngineSpew, "removing it puts the engine's function back");

    char self[MAX_PATH], folder[MAX_PATH], file[MAX_PATH];
    GetModuleFileNameA(nullptr, self, MAX_PATH);
    GetTempPathA(MAX_PATH, folder);
    GetTempFileNameA(folder, "gte", 0, file);
    DWORD exits[2]{ 99, 99 };
    std::string text[2];
    for (int logged = 0; logged < 2; logged++)
    {
        std::string line = std::string("\"") + self + "\" fatal-error \"" + binDir + "tier0.dll\" \"" + file + "\" " + (logged ? "1" : "0");
        STARTUPINFOA start{ sizeof start };
        PROCESS_INFORMATION child{};
        if (!CreateProcessA(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &start, &child)) continue;
        if (WaitForSingleObject(child.hProcess, 20000) != WAIT_OBJECT_0) TerminateProcess(child.hProcess, 98);
        GetExitCodeProcess(child.hProcess, &exits[logged]);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        const auto bytes = ReadFileBytes(file);
        text[logged].assign(bytes.begin(), bytes.end());
    }
    DeleteFileA(file);
    if (exits[0] == 3) { printf("skip  the game's tier0.dll could not be loaded\n"); g_skipped++; return; }
    printf("      exit codes %lu without, %lu with the log\n", exits[0], exits[1]);
    Check(exits[0] == exits[1] && exits[0] != 6 && exits[0] < 90 && text[0].empty() && text[1] == "Map has no collision data: 7",
          "tier0's Error ends the process with the same exit code, and the text is on disk before it does");
}

// A thread with a window that is never asked for its messages is "not responding" after 5 s; with the pump called
// between frames it is not. Both run side by side so the test takes one wait.
struct HungProbe
{
    std::atomic<HWND> wnd{ nullptr };
    std::atomic<bool> stop{ false };
    bool pumping = false;
    const wchar_t* name = L"";
};

void HungWindowThread(HungProbe* p)
{
    HWND wnd = MakeWindow(p->name);
    ShowWindow(wnd, SW_SHOWNOACTIVATE);
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    p->wnd = wnd;
    while (!p->stop)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(90));     // a frame of a long load: the thread is busy between points
        if (p->pumping) loadframes::PumpWindowMessages(true);
    }
    DestroyWindow(wnd);
    UnregisterClassW(p->name, GetModuleHandleW(nullptr));
}

void TestNotResponding()
{
    HungProbe silent, pumped;
    silent.name = L"gtFramesSilent";
    pumped.name = L"gtFramesPumped";
    pumped.pumping = true;
    std::thread a(HungWindowThread, &silent), b(HungWindowThread, &pumped);
    bool silentHung = false, pumpedHung = false;
    for (int i = 0; i < 70; i++)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (silent.wnd && IsHungAppWindow(silent.wnd)) silentHung = true;
        if (pumped.wnd && IsHungAppWindow(pumped.wnd)) pumpedHung = true;
    }
    silent.stop = pumped.stop = true;
    a.join();
    b.join();
    Check(silentHung, "a window whose thread never looks at its queue is marked \"not responding\" within 7 s (the test can tell)");
    Check(!pumpedHung, "a thread that pumps every 90 ms is never marked \"not responding\" over 7 s");
}

// ---- the Lua rule, cancel and disconnect ----------------------------------------------------------

struct LuaState
{
    std::atomic<int> inside{ 0 };
    std::atomic<int> most{ 0 };
    std::atomic<bool> otherThread{ false };
    void Enter()
    {
        if (!IsGameThread()) otherThread = true;
        const int now = ++inside;
        int seen = most.load();
        while (now > seen && !most.compare_exchange_weak(seen, now)) {}
    }
    void Leave() { --inside; }
};
LuaState g_lua;
std::atomic<int> g_luaFiles{ 0 }, g_workerJobs{ 0 };
std::atomic<int> g_framesInLua{ 0 };

void WorkerJob(void*) { std::this_thread::sleep_for(std::chrono::microseconds(300)); g_workerJobs++; }
void LuaFileNode(void*)
{
    g_lua.Enter();
    std::this_thread::sleep_for(std::chrono::microseconds(400));
    g_luaFiles++;
    g_lua.Leave();
}

load::Graph* g_frameGraph;
std::atomic<int> g_framesDrawn{ 0 }, g_framesOffThread{ 0 };
void PumpFrameGraph() { g_frameGraph->Pump(1.0); }
bool RecordingDraw()
{
    if (!IsGameThread()) g_framesOffThread++;
    if (g_lua.inside.load()) g_framesInLua++;
    g_framesDrawn++;
    return true;
}
const loadframes::Env GraphEnv{ NowMs, [] { return true; }, PumpFrameGraph, RecordingDraw, nullptr };
const loadframes::Config EveryPoint{ 0, 0, 0.5 };

void ResetLuaCounters()
{
    g_lua.inside = 0;
    g_lua.most = 0;
    g_lua.otherThread = false;
    g_luaFiles = g_workerJobs = g_framesInLua = g_framesDrawn = g_framesOffThread = 0;
}

void TestLuaRule()
{
    ResetLuaCounters();
    FakeCore fake(4);
    g_fake = &fake;
    G64Core core = MakeCore();
    load::Graph graph(core, IsGameThread, Clock);
    g_frameGraph = &graph;
    constexpr int Files = 40;
    std::vector<load::NodeId> reads, files;
    for (int i = 0; i < Files; i++) reads.push_back(graph.Add("file read", load::Where::Worker, 1, WorkerJob, nullptr));
    for (int i = 0; i < Files; i++)
    {
        files.push_back(graph.Add("Lua file", load::Where::Game, 1, LuaFileNode, nullptr));
        graph.After(files[i], reads[i]);
        if (i) graph.After(files[i], files[i - 1]);
    }
    loadframes::Pacer pacer(GraphEnv, EveryPoint);
    pacer.Begin(NowMs());
    graph.Start();
    const double giveUp = NowMs() + 10000;
    while (!graph.Done() && NowMs() < giveUp)
    {
        pacer.Point();
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    graph.Drain();
    Check(graph.Done() && g_luaFiles == Files && g_workerJobs == Files, "the frames' steps run the whole graph: every file read on workers, every Lua file on the game thread");
    Check(g_lua.most == 1 && !g_lua.otherThread, "never two threads in Lua, and no worker enters it (40 files read on 4 workers while frames are drawn)");
    Check(g_framesOffThread == 0 && g_framesDrawn > 10 && g_framesInLua == 0, "every frame is on the game thread, and none starts while a Lua file of the graph runs");

    // The hook between Lua files of the engine's own loader: a point reached by the game thread while it is inside Lua.
    ResetLuaCounters();
    loadframes::Pacer hooked(loadframes::Env{ NowMs, [] { return true; }, nullptr, RecordingDraw, nullptr }, EveryPoint);
    hooked.Begin(NowMs());
    std::atomic<bool> stop{ false };
    std::thread background([&]
    {
        while (!stop)
        {
            WorkerJob(nullptr);                            // worker threads of the load keep running
        }
    });
    for (int i = 0; i < 60; i++)
    {
        g_lua.Enter();                                     // FindAndRunScript, then include() of a file inside it
        hooked.Point();
        g_lua.Leave();
        hooked.Point();                                    // between two files
    }
    stop = true;
    background.join();
    Check(g_framesDrawn >= 100 && g_framesInLua >= 50 && g_framesOffThread == 0 && g_lua.most == 1 && !g_lua.otherThread,
          "frames at the points of the loader's own hook (inside Lua on the game thread, and between files) stay on that one thread");
}

void TestCancelDuringFrames()
{
    std::mt19937 rng(5);
    bool clean = true, noHang = true, valueKept = true;
    for (int trial = 0; trial < 30; trial++)
    {
        ResetLuaCounters();
        FakeCore fake(3);
        g_fake = &fake;
        G64Core core = MakeCore();
        load::Graph graph(core, IsGameThread, Clock);
        g_frameGraph = &graph;
        std::vector<load::NodeId> nodes;
        for (int i = 0; i < 50; i++)
        {
            const bool lua = i % 3 == 0;
            nodes.push_back(graph.Add("node", lua ? load::Where::Game : load::Where::Worker, 1, lua ? LuaFileNode : WorkerJob, nullptr));
            if (i && rng() % 2) graph.After(nodes[i], nodes[rng() % i]);
        }
        loadframes::Pacer pacer(GraphEnv, EveryPoint);
        pacer.Begin(NowMs());
        graph.Start();
        const int cancelAt = static_cast<int>(rng() % 40);
        int iteration = 0;
        bool disconnected = false;
        float before = 0;
        const double giveUp = NowMs() + 5000;
        while (!graph.Done())
        {
            if (NowMs() > giveUp) { noHang = false; break; }
            pacer.Point();
            if (!disconnected && iteration++ == cancelAt)
            {
                before = graph.Progress();
                if (trial % 2) graph.Cancel();                                     // the game thread's own disconnect
                else std::thread([&graph] { graph.Cancel(); }).join();            // the network thread's
                disconnected = true;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        graph.Drain();
        clean &= graph.Done() && !pacer.InFrame() && g_lua.inside == 0 && g_lua.most <= 1 && !g_lua.otherThread && g_framesOffThread == 0;
        valueKept &= graph.Progress() >= before && graph.Progress() <= 1.0f;
        pacer.Point();                                                              // a stray point after the end still works
        clean &= !pacer.InFrame();
    }
    Check(noHang, "a disconnect at a random frame (30 loads, from the game thread and from another thread) lets the graph drain: no hang");
    Check(clean, "after a disconnect no job is running, the pacer is free, no thread is in Lua, every frame was on the game thread");
    Check(valueKept, "the progress value does not fall or pass 1 on a disconnect");
}

// ---- the call sites: a tick in front of a call, nothing else changed ---------------------------------

int g_siteTicks;
double g_siteClobber;
void SiteTick(ticksite::Site* site)
{
    site->reached++;
    g_siteTicks++;
    volatile double a = 1, b = 2, c = 3, d = 4, e = 5, f = 6;     // the tick may use every volatile register
    for (int i = 0; i < 50; i++) { a = a * b + c; b = b * d - e; c = c + f / (a + 1.5); d = d + e * f; e = e - 0.25; f = f * 1.01; }
    g_siteClobber = a + b + c + d + e + f;
    char buffer[512];
    memset(buffer, 0x5A, sizeof buffer);
}

// Machine code of a small fake engine, checked with a disassembler:
//   Target: rax = a + b + stack argument + int(xmm2) + 100 * int(xmm3)
//   Direct: copies the stack argument and calls Target (the call is the site)
//   Virtual: mov rax, [rcx]; call [rax+0D0h] (the site); VirtualTarget: rax = rcx + 1234h
const unsigned char TargetCode[] = { 0x48, 0x8D, 0x04, 0x11, 0x48, 0x03, 0x44, 0x24, 0x28, 0xF2, 0x4C, 0x0F, 0x2C, 0xD2, 0x4C, 0x01, 0xD0,
                                     0xF2, 0x4C, 0x0F, 0x2C, 0xD3, 0x4D, 0x6B, 0xD2, 0x64, 0x4C, 0x01, 0xD0, 0xC3 };
const unsigned char DirectCode[] = { 0x48, 0x83, 0xEC, 0x38, 0x4C, 0x8B, 0x54, 0x24, 0x60, 0x4C, 0x89, 0x54, 0x24, 0x20, 0xE8, 0, 0, 0, 0,
                                     0x48, 0x83, 0xC4, 0x38, 0xC3 };
const unsigned char VirtualCode[] = { 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0xD0, 0x00, 0x00, 0x00, 0x48, 0x83, 0xC4, 0x28, 0xC3 };
const unsigned char VirtualTargetCode[] = { 0x48, 0x8D, 0x81, 0x34, 0x12, 0x00, 0x00, 0xC3 };
constexpr size_t TargetRva = 0x100, VirtualTargetRva = 0x200, VirtualRva = 0x300, DirectRva = 0x400;
constexpr size_t VirtualSite = VirtualRva + 7, DirectSite = DirectRva + 14;

using DirectFn = long long (*)(long long, long long, double, double, long long);
using VirtualFn = long long (*)(void*);

void TestTickSites()
{
    unsigned char* module = static_cast<unsigned char*>(VirtualAlloc(nullptr, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!module) { Check(false, "memory for the fake module"); return; }
    memcpy(module + TargetRva, TargetCode, sizeof TargetCode);
    memcpy(module + VirtualTargetRva, VirtualTargetCode, sizeof VirtualTargetCode);
    memcpy(module + VirtualRva, VirtualCode, sizeof VirtualCode);
    memcpy(module + DirectRva, DirectCode, sizeof DirectCode);
    const int32_t rel = static_cast<int32_t>(TargetRva) - static_cast<int32_t>(DirectSite + 5);
    memcpy(module + DirectSite + 1, &rel, sizeof rel);
    void* vtable[0x100 / 8]{};
    vtable[0xD0 / 8] = module + VirtualTargetRva;
    void* objectBody = vtable;
    void* object = &objectBody;                      // an object whose first word is its vtable

    const ticksite::CallSite sites[2] = {
        { "virtual", VirtualSite, ticksite::Kind::VirtualCall, 0xD0, 0, { VirtualRva, sizeof VirtualCode, enginepatch::Fnv1a(module + VirtualRva, sizeof VirtualCode) } },
        { "direct", DirectSite, ticksite::Kind::Call, 0, TargetRva, { DirectRva, sizeof DirectCode, enginepatch::Fnv1a(module + DirectRva, sizeof DirectCode) } },
    };
    auto direct = reinterpret_cast<DirectFn>(module + DirectRva);
    auto virt = reinterpret_cast<VirtualFn>(module + VirtualRva);
    const long long wantDirect = 3 + 4 + 10 + 1 + 200, wantVirtual = reinterpret_cast<long long>(object) + 0x1234;
    Check(direct(3, 4, 1.5, 2.5, 10) == wantDirect && virt(object) == wantVirtual && g_siteTicks == 0, "the fake engine functions work before they are patched");
    Check(!ticksite::CheckSite(module, sites[0]) && !ticksite::CheckSite(module, sites[1]), "both call shapes are recognised");

    unsigned char before[0x500];
    memcpy(before, module, sizeof before);
    ticksite::CallSite wrongHash = sites[0];
    wrongHash.function.hash ^= 1;
    ticksite::CallSite wrongShape = sites[0];
    wrongShape.kind = ticksite::Kind::Call;
    wrongShape.targetRva = VirtualTargetRva;
    ticksite::Patches refused;
    Check(refused.Apply(module, &wrongHash, 1, SiteTick) && refused.Apply(module, &wrongShape, 1, SiteTick) && !memcmp(before, module, sizeof before) && !refused.Count(),
          "a site whose function hash or shape differs is refused and nothing is written");

    ticksite::Patches patches;
    const char* why = patches.Apply(module, sites, 2, SiteTick);
    Check(!why && patches.Count() == 2 && patches.Apply(module, sites, 2, SiteTick), "the sites are patched once");
    Check(module[VirtualSite] == 0xE8 && module[VirtualSite + 5] == 0x90 && module[DirectSite] == 0xE8, "the virtual call becomes a call and a nop, the direct call keeps its opcode");
    const long long gotDirect = direct(3, 4, 1.5, 2.5, 10), gotVirtual = virt(object);
    Check(gotDirect == wantDirect, "a patched direct call passes both integer registers, both xmm arguments and the stack argument, and returns the same");
    Check(gotVirtual == wantVirtual, "a patched virtual call reaches the same function through the same vtable slot with the same object");
    Check(g_siteTicks == 2 && patches.Reached(0) == 1 && patches.Reached(1) == 1, "each call ran its tick once, in front of the call");
    bool repeat = true;
    for (int i = 0; i < 1000; i++) repeat &= direct(i, 2 * i, i * 0.5, 3.5, i + 7) == i + 2 * i + i + 7 + static_cast<long long>(i * 0.5) + 300 && virt(object) == wantVirtual;
    Check(repeat && g_siteTicks == 2002, "a thousand calls with different arguments give the same results as the engine's code");

    patches.Revert();
    Check(!memcmp(before, module, sizeof before) && !patches.Count(), "reverting puts back every original byte");
    const int ticks = g_siteTicks;
    Check(direct(3, 4, 1.5, 2.5, 10) == wantDirect && virt(object) == wantVirtual && g_siteTicks == ticks, "after the revert the calls run without a tick");
    VirtualFree(module, 0, MEM_RELEASE);
}

// ---- the real binaries: sites ---------------------------------------------------------------------

// Applies the base relocations so the vtables of a module read from disk hold addresses of the copy.
void Relocate(std::vector<uint8_t>& image)
{
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image.data());
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image.data() + dos->e_lfanew);
    const int64_t delta = reinterpret_cast<int64_t>(image.data()) - static_cast<int64_t>(nt->OptionalHeader.ImageBase);
    const IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    for (DWORD at = 0; at + sizeof(IMAGE_BASE_RELOCATION) <= dir.Size;)
    {
        auto block = reinterpret_cast<const IMAGE_BASE_RELOCATION*>(image.data() + dir.VirtualAddress + at);
        if (block->SizeOfBlock < sizeof *block) break;
        auto entry = reinterpret_cast<const uint16_t*>(block + 1);
        for (DWORD i = 0; i < (block->SizeOfBlock - sizeof *block) / 2; i++)
            if ((entry[i] >> 12) == IMAGE_REL_BASED_DIR64)
                *reinterpret_cast<int64_t*>(image.data() + block->VirtualAddress + (entry[i] & 0xFFF)) += delta;
        at += block->SizeOfBlock;
    }
}

std::vector<uint8_t> LoadRelocated(const std::string& path)
{
    auto file = ReadFileBytes(path.c_str());
    if (file.empty()) return file;
    auto image = MapImage(file);
    Relocate(image);
    return image;
}

bool ContainsRva(const enginepatch::FunctionSite& f, size_t rva) { return rva >= f.rva && rva < f.rva + f.size; }

void TestRealSites(const std::string& binDir, const std::string& gameBinDir)
{
    auto engine = LoadRelocated(binDir + "engine.dll");
    auto materials = LoadRelocated(binDir + "materialsystem.dll");
    auto luaShared = LoadRelocated(gameBinDir + "lua_shared.dll");
    auto client = LoadRelocated(gameBinDir + "client.dll");
    if (engine.empty() || materials.empty() || luaShared.empty() || client.empty())
    {
        printf("skip  the game's modules were not found in %s\n", binDir.c_str());
        g_skipped++;
        return;
    }

    // the call sites of the long loops
    bool sitesOk = true, inside = true, distinct = true;
    for (const auto& site : loadsites::Sites)
    {
        const char* why = ticksite::CheckSite(engine.data(), site);
        if (why) printf("      %s: %s\n", site.name, why);
        sitesOk &= !why;
        inside &= ContainsRva(site.function, site.rva);
    }
    for (size_t i = 0; i < loadsites::SiteCount; i++)
        for (size_t j = i + 1; j < loadsites::SiteCount; j++) distinct &= loadsites::Sites[i].rva != loadsites::Sites[j].rva;
    Check(sitesOk, "the call sites of the long loops match engine.dll on disk (whole function hashes, call shapes)");
    Check(inside && distinct, "each call is inside the function that was hashed, and the sites differ");
    bool refused = true;
    for (size_t i = 0; i < loadsites::SiteCount; i++)
    {
        auto changed = engine;
        changed[loadsites::Sites[i].function.rva + loadsites::Sites[i].function.size / 2] ^= 4;
        refused &= ticksite::CheckSite(changed.data(), loadsites::Sites[i]) != nullptr;
    }
    Check(refused, "a changed byte anywhere in one of those functions refuses its site");

    // the client's functions that name the cached Lua files
    {
        bool refusedAll = luafiles::KnownClient(client.data());
        Check(refusedAll, "the client's reading of the cached Lua files matches client.dll on disk");
        for (const auto& site : luafiles::ClientCode)
        {
            client[site.rva + site.size / 2] ^= 4;
            refusedAll &= !luafiles::KnownClient(client.data());
            client[site.rva + site.size / 2] ^= 4;
        }
        Check(refusedAll, "a changed byte in one of those functions is noticed");
    }

    // the window procedure's appends to the command buffer
    {
        auto patched = engine;
        const char* why = loadcommands::Install(patched.data(), [] { return false; });
        if (why) printf("      window commands: %s\n", why);
        size_t changed = 0;
        for (size_t i = 0; i < engine.size(); i++) changed += engine[i] != patched[i];
        const void* target = nullptr;
        if (loadcommands::g_stub) memcpy(&target, loadcommands::g_stub + 6, sizeof target);
        const size_t stub = static_cast<size_t>(loadcommands::g_stub - patched.data());
        Check(!why && changed && changed <= 8 && target == reinterpret_cast<const void*>(&loadcommands::Append) &&
                  enginepatch::CallsFunction(patched.data(), loadcommands::Calls[0], stub) && enginepatch::CallsFunction(patched.data(), loadcommands::Calls[1], stub),
              "engine.dll's window procedure is the known one; its two appends to the command buffer go to the hold, nothing else changes");
        loadcommands::Remove();
        Check(patched == engine, "and removing it restores every byte");
        patched[loadcommands::WindowProc.rva + 100] ^= 1;
        Check(loadcommands::Check(patched.data()) != nullptr, "a changed window procedure is refused");
        // Why it matters: the server executes the buffer inside its load.
        Check(engine[0x175FE0] == 0xE9 && *reinterpret_cast<const int32_t*>(&engine[0x175FE1]) == 0x185D80 - 0x175FE5 &&
                  *reinterpret_cast<const uint64_t*>(&engine[0x3D8E58 + 0x128]) == reinterpret_cast<uint64_t>(engine.data() + 0x175FE0),
              "IVEngineServer's slot 128h (ServerExecute) is a jump to the function that executes the command buffer");
    }

    // the stub of every site fits in the code the patch replaces: the call was 5 or 6 bytes and the next instruction starts after it
    bool lengths = true;
    for (const auto& site : loadsites::Sites)
    {
        unsigned char patched[6];
        const size_t n = ticksite::PatchedCall(site, engine.data() + site.rva, engine.data() + site.rva + 0x1000, patched);
        lengths &= n == (site.kind == ticksite::Kind::Call ? 5u : 6u) && patched[0] == 0xE8;
    }
    Check(lengths, "a patched call replaces exactly the bytes of the engine's call (5 for a direct call, 6 for a virtual one)");

    // the engine's other load points, as before, now against the files on disk
    unsigned char* en = engine.data();
    void* stockLog = *reinterpret_cast<void**>(en + loadscreen::RvaLogSlot);
    const char* why = loadscreen::Check(en, materials.data(), luaShared.data(), stockLog);
    if (why) printf("      load screen: %s\n", why);
    Check(!why, "the load screen's hook points (step log, repaint, material loops, Lua loader) match engine.dll, materialsystem.dll and lua_shared.dll on disk");
    auto brokenEngine = engine;
    brokenEngine[loadscreen::RvaRenderVGuiOnly + 5] ^= 1;
    Check(loadscreen::Check(brokenEngine.data(), materials.data(), luaShared.data(), stockLog) != nullptr, "a changed repaint function is refused");
    auto brokenLua = luaShared;
    reinterpret_cast<uint64_t*>(brokenLua.data() + loadscreen::RvaLuaVt)[97] ^= 0x10;
    Check(loadscreen::Check(en, materials.data(), brokenLua.data(), stockLog) != nullptr, "a lua_shared whose loader slot points elsewhere is refused");

    // the functions of the join that the map in docs/engine-load.md names (read only; nothing patches them)
    const enginepatch::FunctionSite join[] = {
        { 0xB2950, 0x370, 0x526d5022aa6be26eull },       // CClientState::SetSignonState
        { 0x11D600, 0xF2B, 0x999ddb295a8911b4ull },      // Map_LoadModel
        { 0x118740, 0xE6, 0xb8cf6b26ac9d9a1cull },       // the lump read
        { 0x224CA0, 0x329, 0x0191264dd0e9e712ull },      // CStaticPropMgr::PrecacheLighting
    };
    bool joinOk = true;
    for (const auto& f : join) joinOk &= enginepatch::MatchesBuild(engine.data(), f);
    Check(joinOk, "engine.dll: SetSignonState, Map_LoadModel, the lump read and PrecacheLighting are the functions the join map describes");
    // The signon jump table: states 0 to 6 at B2CA4, 4 = prespawn (LevelInitPreEntity), 5 = spawn
    const int32_t* table = reinterpret_cast<const int32_t*>(en + 0xB2CA4);
    Check(table[2] == 0xB2A52 && table[4] == 0xB2AC8 && table[5] == 0xB2B69 && table[6] == 0xB2BD7, "engine.dll: the signon state table sends 2, 4, 5 and 6 to the code the map names");

    // client.dll: the Lua startup and the per-file loops, and the material reload
    const unsigned char* cl = client.data();
    const enginepatch::FunctionSite clientFns[] = {
        { 0x7E839, 0x390, 0x3137593dbddc2d8aull },       // the Lua startup: includes/init.lua, derma, autorun, postprocess, vgui, matproxy, skins
        { 0x7E0C0, 0x59A, 0x3447a9ac02e267c3ull },       // run every file of a folder
        { 0x7DE10, 0x12, 0x5e1e56da4940fd3full },        // reload all materials (called from a console command at 9D290)
    };
    bool clientOk = true;
    for (const auto& f : clientFns) clientOk &= enginepatch::MatchesBuild(cl, f);
    Check(clientOk, "client.dll: the Lua startup, the folder loop and the material reload are the functions the join map describes");
    auto callSlot = [&](size_t rva, bool rex, int32_t slot)
    {
        const unsigned char* at = cl + rva;
        int32_t disp;
        memcpy(&disp, at + (rex ? 3 : 2), 4);
        return (rex ? at[0] == 0x41 : true) && at[rex ? 1 : 0] == 0xFF && disp == slot;
    };
    Check(callSlot(0x7EA0A, false, 0x308) && callSlot(0x7E489, true, 0x308) && enginepatch::CallsFunction(cl, 0x7DE14, 0xF5A80),
          "client.dll: the startup and the folder loop run files through the Lua interface's slot 97 (the one the module hooks); the reload calls F5A80");
    Check(reinterpret_cast<const unsigned char* const*>(luaShared.data() + loadscreen::RvaLuaVt)[97] == luaShared.data() + loadscreen::RvaFindAndRun &&
              enginepatch::MatchesBuild(luaShared.data(), { 0x98F0, 0x5BB, 0xd76e7c2649c75d02ull }),
          "lua_shared.dll: slot 97 is FindAndRunScript, the function every file of the Lua startup goes through");
}
}   // namespace

// ---- the names of the server's Lua files (luafiles.h) ------------------------------------------

struct FakeStringTable
{
    void** vtable;
    struct Row { std::string name; std::vector<unsigned char> data; };
    std::vector<Row> rows;
};

int FakeTableCount(FakeStringTable* t) { return static_cast<int>(t->rows.size()); }
const char* FakeTableName(FakeStringTable* t, int i) { return t->rows[i].name.c_str(); }
const unsigned char* FakeTableData(FakeStringTable* t, int i, int* length)
{
    *length = static_cast<int>(t->rows[i].data.size());
    return t->rows[i].data.empty() ? nullptr : t->rows[i].data.data();
}

void TestLuaFileNames()
{
    void* vtable[12]{};
    vtable[3] = reinterpret_cast<void*>(&FakeTableCount);
    vtable[9] = reinterpret_cast<void*>(&FakeTableName);
    vtable[11] = reinterpret_cast<void*>(&FakeTableData);
    std::vector<unsigned char> hash(32);
    for (size_t i = 0; i < hash.size(); i++) hash[i] = static_cast<unsigned char>(i * 17 + 9);
    FakeStringTable table{ vtable, { { "paths", hash }, { "lua/a.lua", hash }, { "lua/none.lua", {} }, { "lua/short.lua", { 1, 2, 3 } }, { "lua/../b.lua", hash } } };
    const auto entries = luafiles::Entries({ &table });
    Check(entries.size() == 2, "Lua files: the first entry and those without a whole hash name no file");
    Check(entries.size() == 2 && entries[0].cached == "cache/lua/091a2b3c4d5e6f8091a2b3c4d5e6f708192a3b4c.lua" && entries[0].own == "lua/a.lua",
          "Lua files: the first 20 bytes of the hash in small hex digits, and the entry's own name");
    Check(entries.size() == 2 && entries[1].own.empty(), "Lua files: a name with .. is not opened by itself");
    FakeStringTable empty{ vtable, {} };
    Check(luafiles::Entries({ &empty }).empty(), "Lua files: an empty table names no file");
}

int main(int argc, char** argv)
{
    if (argc == 5 && !strcmp(argv[1], "fatal-error")) return FatalErrorChild(argv[2], argv[3], argv[4][0] == '1');
    setvbuf(stdout, nullptr, _IONBF, 0);   // a crashing case still shows the cases before it
    bool gameMayBeMissing = false;
    std::vector<const char*> named;        // engine.dll, then the folder of the maps
    for (int i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "--no-game")) gameMayBeMissing = true;
        else named.push_back(argv[i]);
    }
    g_gameThread = std::this_thread::get_id();
    TestOrderAndThreads();
    TestCancel();
    TestProgressWeights();
    TestStartWithFinishedJobs();
    TestLumpCache();
    TestLzmaRoundTrip();
    TestSearchSignature();
    TestJourney();
    TestSignalNodes();
    TestLuaFileNames();
    TestLightPrepSynthetic();
    TestVmtParse();
    TestPrefetcher();
    TestPacerPolicy();
    TestJoinFrameGaps();
    TestPumpAndReentrancy();
    TestCommandsWait();
    TestLuaRule();
    TestCancelDuringFrames();
    TestTickSites();
    TestNotResponding();
    const std::string enginePath = !named.empty() ? named[0] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";
    const char* const mapsDir = named.size() > 1 ? named[1] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\maps\\";
    const std::string binDir = enginePath.substr(0, enginePath.find_last_of("\\/") + 1);
    TestErrorLog(binDir);
    TestRealSites(binDir, binDir + "..\\..\\garrysmod\\bin\\win64\\");
    TestRealEngine(enginePath.c_str());
    TestRealLzma(mapsDir);
    TestRealMapNames(mapsDir);
    if (g_failed) { printf("%d FAILED\n", g_failed); return 1; }
    if (!g_skipped) { printf("all passed\n"); return 0; }
    printf("%d parts that need the installed game were SKIPPED\n", g_skipped);
    return gameMayBeMissing ? 0 : ExitSkipped;
}
