// Offline test of the frame loop (engine/frame.h, frame.cpp): engineframetest.exe
//  1. the installed engine.dll, read from disk and never loaded: the site checks accept the known
//     build and refuse a changed byte; the hook goes into a private copy of the image and comes out
//     again; the limiter arithmetic matches the engine's instructions;
//     The same for the sites the render-thread wait (vstdlib.dll, materialsystem.dll) and the bone
//     passes (client.dll) hook;
//  2. the loop against a fake engine and a fake scheduler: stage order, the limiter's wait,
//     Lua entered by one thread at a time (the collector's real handover protocol), the
//     two-frames-ahead limit, jobs finished within their frame, and shutdown.
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <tuple>
#include <string>
#include <initializer_list>
#include <vector>
#include "frame.h"
#include "passjobs.h"
#include "renderwait.h"
#include "testteam.h"

struct lua_State;
#include "../gcworker.h"

using namespace engineframe;

static int g_fail;
static void Check(bool ok, const char* what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) g_fail++; }

// ---- 1. engine.dll on disk ------------------------------------------------------------------
static const wchar_t* const EnginePath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";

// The file's sections laid out at their rvas in one writable block (never executed).
static unsigned char* MapImage(const wchar_t* path)
{
    std::ifstream f(path, std::ios::binary);
    std::vector<unsigned char> file((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (file.size() < 0x1000) return nullptr;
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(file.data() + reinterpret_cast<const IMAGE_DOS_HEADER*>(file.data())->e_lfanew);
    auto image = static_cast<unsigned char*>(VirtualAlloc(nullptr, nt->OptionalHeader.SizeOfImage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!image) return nullptr;
    memcpy(image, file.data(), nt->OptionalHeader.SizeOfHeaders);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++)
        memcpy(image + sec[i].VirtualAddress, file.data() + sec[i].PointerToRawData, min(sec[i].SizeOfRawData, sec[i].Misc.VirtualSize));
    return image;
}

static void TestRenderWaitSites(unsigned char* engineImage);

static void TestEngineSites()
{
    printf("engine.dll sites\n");
    unsigned char* image = MapImage(EnginePath);
    Check(image != nullptr, "engine.dll read from disk");
    if (!image) return;
    constexpr size_t Frame = 0x22BF70;
    Check(CheckSites(image) == nullptr, "the known build is accepted");

    // the frame, the functions it calls, the state switch and host frames under HostState_Frame, the limiter's constant, the gate convar's name
    for (size_t at : { Frame + 3, Frame + 0x200, Frame + 0x487, size_t(0x22BC80), size_t(0x1DCD80), size_t(0x3F1768),
                       size_t(0x1DC760), size_t(0x1DC760) + 1483, size_t(0x1DD610) + 200, size_t(0x1CAB50) + 470, size_t(0x1CC720) + 1000, size_t(0x1CC720) + 3714,
                       size_t(0x3F1620), size_t(0x3F1620) + 14 })
    {
        image[at] ^= 0x10;
        Check(CheckSites(image) != nullptr, "a changed byte is refused");
        image[at] ^= 0x10;
    }
    Check(CheckSites(image) == nullptr, "and accepted again once restored");

    static unsigned char original[5];
    memcpy(original, image + Frame, sizeof original);
    DWORD old;
    VirtualProtect(image, 0x1000, PAGE_EXECUTE_READWRITE, &old);
    G64Core core{};
    // the gate: D9D048 is the m_pParent of the static convar at D9D010; null before it is built, itself afterwards, anything else is refused
    constexpr size_t Gate = 0xD9D048, GateConVar = 0xD9D010;
    const unsigned char* none = nullptr;
    Check(!memcmp(&none, image + Gate, sizeof none), "the gate pointer is empty in the file (the engine builds the convar at load)");
    const unsigned char* other = image + 0x1000;
    memcpy(image + Gate, &other, sizeof other);
    Check(Install(image, &core, IdleWork{}) != nullptr, "a gate that points elsewhere than its convar is refused");
    const unsigned char* self = image + GateConVar;
    memcpy(image + Gate, &self, sizeof self);
    const char* why = Install(image, &core, IdleWork{});
    Check(why == nullptr, why ? why : "the hook goes into the private copy (gate pointing to its convar)");
    if (!why)
    {
        Check(image[Frame] == 0xE9, "CEngine::Frame starts with a relative jump");
        int rel; memcpy(&rel, image + Frame + 1, 4);
        const unsigned char* stub = image + Frame + 5 + rel;
        Check(stub[0] == 0xFF && stub[1] == 0x25, "to a stub that jumps through its own address");
        const unsigned char* trampoline = stub + 16;
        Check(!memcmp(trampoline, original, sizeof original) && trampoline[5] == 0xFF && trampoline[6] == 0x25, "the trampoline holds the replaced instruction");
        const unsigned char* back; memcpy(&back, trampoline + 5 + 6, 8);
        Check(back == image + Frame + 5, "and returns into the function after it");
        Check(CheckSites(image) != nullptr, "a hooked frame is not hooked twice");
        Check(Install(image, &core, IdleWork{}) != nullptr, "Install refuses a second time");
        Remove();
        Check(!memcmp(image + Frame, original, sizeof original) && CheckSites(image) == nullptr, "Remove restores the original bytes");
    }
    memcpy(image + Gate, &none, sizeof none);
    TestRenderWaitSites(image);
    VirtualFree(image, 0, MEM_RELEASE);
}

static const wchar_t* const GameBin = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";
static std::wstring GamePath(const wchar_t* relative) { return std::wstring(GameBin) + relative; }

// vstdlib.dll's thread pool (a fake object whose vtable is the image's) and materialsystem.dll's EndFrame.
static void TestRenderWaitSites(unsigned char* engineImage)
{
    printf("render wait sites\n");
    constexpr size_t PoolVtable = 0x37268, YieldWait = 0x89F0, YieldWaitEvents = 0x87B0, EndFrame = 0x1ACE0, QueueFlush = 0x1C820, HostRunFrame = 0x1CC720, Slot = 11;
    constexpr unsigned All = renderwait::EndFrame | renderwait::QueueFlush | renderwait::AsyncServer;
    unsigned char* vstdlib = MapImage(GamePath(L"bin\\win64\\vstdlib.dll").c_str());
    unsigned char* matsys = MapImage(GamePath(L"bin\\win64\\materialsystem.dll").c_str());
    Check(vstdlib && matsys, "vstdlib.dll and materialsystem.dll read from disk");
    if (!vstdlib || !matsys) return;
    auto vtable = reinterpret_cast<void**>(vstdlib + PoolVtable);
    vtable[Slot] = vstdlib + YieldWait;          // the file holds the preferred-base address; a loaded module holds this one
    struct PoolObject { void** vtable; } object{ vtable };
    auto check = [&](unsigned sites) { return renderwait::CheckSites(vstdlib, matsys, engineImage, &object, sites); };

    Check(check(All) == nullptr, "the known builds are accepted, all three places");
    Check(check(0) != nullptr, "no place is refused");
    for (size_t at : { YieldWait + 1, YieldWait + 0x40, YieldWait + 187, YieldWaitEvents + 1, YieldWaitEvents + 300, YieldWaitEvents + 564 })
    {
        vstdlib[at] ^= 0x10;
        Check(check(All) != nullptr && check(renderwait::EndFrame) != nullptr, "a changed byte in YieldWait or the wait it calls is refused");
        vstdlib[at] ^= 0x10;
    }
    for (size_t at : { EndFrame, EndFrame + 0x300, EndFrame + 0x6FF })
    {
        matsys[at] ^= 0x10;
        Check(check(All) != nullptr && check(renderwait::EndFrame) != nullptr, "a changed byte in EndFrame is refused");
        Check(check(renderwait::QueueFlush | renderwait::AsyncServer) == nullptr, "and does not matter for the places that do not use it");
        matsys[at] ^= 0x10;
    }
    for (size_t at : { QueueFlush, QueueFlush + 0x60, QueueFlush + 235 })
    {
        matsys[at] ^= 0x10;
        Check(check(All) != nullptr && check(renderwait::QueueFlush) != nullptr, "a changed byte in the queue flush is refused");
        Check(check(renderwait::EndFrame) == nullptr, "and does not matter for the end of the frame");
        matsys[at] ^= 0x10;
    }
    for (size_t at : { HostRunFrame, HostRunFrame + 0x6D0, HostRunFrame + 3714 })
    {
        engineImage[at] ^= 0x10;
        Check(check(All) != nullptr && check(renderwait::AsyncServer) != nullptr, "a changed byte in _Host_RunFrame is refused");
        Check(check(renderwait::EndFrame | renderwait::QueueFlush) == nullptr, "and does not matter for the other places");
        engineImage[at] ^= 0x10;
    }
    Check(renderwait::CheckSites(vstdlib, matsys, nullptr, &object, renderwait::AsyncServer) != nullptr, "the async server place without engine.dll is refused");
    Check(renderwait::CheckSites(vstdlib, matsys, nullptr, &object, renderwait::EndFrame | renderwait::QueueFlush) == nullptr, "the others do not need it");
    vtable[Slot] = vstdlib + 0x8730;
    Check(check(All) != nullptr, "another function in the slot is refused");
    vtable[Slot] = vstdlib + YieldWait;
    PoolObject otherPool{ reinterpret_cast<void**>(vstdlib + 0x37330) };
    Check(renderwait::CheckSites(vstdlib, matsys, engineImage, &otherPool, All) != nullptr, "a pool of another class is refused");
    Check(renderwait::CheckSites(vstdlib, matsys, engineImage, nullptr, All) != nullptr, "no pool is refused");

    // the hook needs the frame loop's window: refused without it, goes in and comes out with it
    Check(renderwait::Install(vstdlib, matsys, engineImage, &object, GetCurrentThreadId(), All) != nullptr, "without the frame loop nothing is hooked");
    G64Core core{};
    DWORD old;
    VirtualProtect(engineImage, 0x1000, PAGE_EXECUTE_READWRITE, &old);
    const char* why = Install(engineImage, &core, IdleWork{});
    Check(why == nullptr, why ? why : "the frame loop goes in");
    if (!why)
    {
        Check(renderwait::Install(vstdlib, matsys, engineImage, &object, GetCurrentThreadId(), All) == nullptr && vtable[Slot] != vstdlib + YieldWait,
              "the slot points to the hook");
        Check(renderwait::Install(vstdlib, matsys, engineImage, &object, GetCurrentThreadId(), All) != nullptr, "a second install is refused");
        renderwait::Remove();
        Check(vtable[Slot] == vstdlib + YieldWait, "Remove puts the original back");
        Check(renderwait::Install(vstdlib, matsys, engineImage, &object, GetCurrentThreadId(), renderwait::QueueFlush) == nullptr, "one place alone goes in");
        renderwait::Remove();
        Remove();
    }
    VirtualFree(vstdlib, 0, MEM_RELEASE);
    VirtualFree(matsys, 0, MEM_RELEASE);
}

static void TestPassSites()
{
    printf("client.dll bone pass site\n");
    constexpr size_t ParallelProcess = 0x1A51B0;
    unsigned char* client = MapImage(GamePath(L"garrysmod\\bin\\win64\\client.dll").c_str());
    Check(client != nullptr, "client.dll read from disk");
    if (!client) return;
    Check(passjobs::CheckSites(client) == nullptr, "the known build is accepted");
    for (size_t at : { ParallelProcess, ParallelProcess + 0x100, ParallelProcess + 549 })
    {
        client[at] ^= 0x10;
        Check(passjobs::CheckSites(client) != nullptr, "a changed byte is refused");
        client[at] ^= 0x10;
    }
    // the engine's own loop, the begin and end of the model cache lock, the shadow worker, and the three calls that build the processors
    for (size_t at : { size_t(0x19BB00), size_t(0x19BB00) + 117, size_t(0x1A4390), size_t(0x1A4390) + 16, size_t(0x1A41F0), size_t(0x1A41F0) + 10,
                       size_t(0x223400), size_t(0x223400) + 54, size_t(0x1A762B) + 1, size_t(0x21C210) + 2, size_t(0x21C282) + 4 })
    {
        client[at] ^= 0x10;
        Check(passjobs::CheckSites(client) != nullptr, "a changed byte in a function or call the passes depend on is refused");
        client[at] ^= 0x10;
    }
    Check(passjobs::CheckSites(client) == nullptr, "and the build is accepted again once restored");
    DWORD old;
    VirtualProtect(client, 0x1000, PAGE_EXECUTE_READWRITE, &old);
    G64Core core{};
    core.size = offsetof(G64Core, TeamThreads); core.Workers = [] { return 2; };
    core.Submit = [](G64JobFn, void*, G64Priority, G64Counter*) {}; core.Wait = [](G64Counter*, G64Priority) {};
    unsigned char original[5]; memcpy(original, client + ParallelProcess, sizeof original);
    const char* why = passjobs::Install(client, &core);
    Check(why == nullptr, why ? why : "the hook goes into the private copy");
    if (!why)
    {
        Check(client[ParallelProcess] == 0xE9, "the function starts with a relative jump");
        Check(passjobs::Install(client, &core) != nullptr, "a second install is refused");
        passjobs::Remove(passjobs::Bones);
        Check(!memcmp(client + ParallelProcess, original, sizeof original) && passjobs::CheckSites(client) == nullptr, "Remove restores the original bytes");
    }
    VirtualFree(client, 0, MEM_RELEASE);
}

// The two passes of particle_jobs: the known build is taken, any other refused, and the hook goes in and out.
static void TestEventFreePass(const char* name, const wchar_t* file, const char* (*check)(const unsigned char*), const char* (*install)(unsigned char*, const G64Core*),
                              passjobs::PassKind kind, size_t pass, std::initializer_list<size_t> dependsOn)
{
    printf("%s\n", name);
    unsigned char* module = MapImage(GamePath(file).c_str());
    Check(module != nullptr, "read from disk");
    if (!module) return;
    Check(check(module) == nullptr, "the known build is accepted");
    for (size_t at : dependsOn)
    {
        module[at] ^= 0x10;
        Check(check(module) != nullptr, "a changed byte is refused");
        module[at] ^= 0x10;
    }
    DWORD old;
    VirtualProtect(module, 0x1000, PAGE_EXECUTE_READWRITE, &old);
    G64Core core{};
    core.size = offsetof(G64Core, TeamThreads); core.Workers = [] { return 2; };
    core.Submit = [](G64JobFn, void*, G64Priority, G64Counter*) {}; core.Wait = [](G64Counter*, G64Priority) {};
    const char* why = install(module, &core);
    Check(!why && module[pass] == 0xE9, why ? why : "the function starts with a relative jump");
    Check(install(module, &core) != nullptr, "a second install is refused");
    passjobs::Remove(kind);
    Check(check(module) == nullptr, "Remove restores the original bytes");
    VirtualFree(module, 0, MEM_RELEASE);
}

static void TestDiagnosticGate()
{
    printf("file system diagnostic gate\n");
    alignas(8) unsigned char convar[0x100] = {};
    Check(!FileSystemDiagnosticOn(convar), "value 0, no override: off");
    int one = 1; memcpy(convar + 0x58, &one, 4);
    Check(FileSystemDiagnosticOn(convar), "value 1: on");
    memset(convar + 0x58, 0, 4);
    const unsigned char empty[] = "", text[] = "1";
    const unsigned char* p = empty; memcpy(convar + 0x78, &p, sizeof p);
    Check(!FileSystemDiagnosticOn(convar), "an empty override reads the int value");
    p = text; memcpy(convar + 0x78, &p, sizeof p);
    Check(FileSystemDiagnosticOn(convar), "a string override counts as on");
    Check(FileSystemDiagnosticOn(nullptr), "no convar yet counts as on");
}

static void TestLimiterArithmetic()
{
    printf("limiter\n");
    Check(LimiterSleepMs(1.0f / 60, 0.0f) == 14, "60 fps, nothing spent: 14 ms (16.67 less 2.25, truncated)");
    Check(LimiterSleepMs(1.0f / 60, 0.0160f) == 0, "within the slack: spin");
    Check(LimiterSleepMs(1.0f / 60, 0.020f) == 0, "late: no sleep");
    Check(LimiterSleepMs(1.0f, 0.0f) == MaxLimiterSleepMs, "never more than 200 ms at once");
    Check(LimiterSleepMs(0.0f, 0.0f) == 0, "no limit: no sleep");
}

// ---- 2. the loop against a fake engine ------------------------------------------------------
// A scheduler of two threads. Wait runs queued jobs while it waits, like the core's.
namespace fakecore
{
static std::mutex g_lock;
static std::deque<std::pair<G64JobFn, void*>> g_queue;      // the counter of a job is in its ctx's pair below
static std::deque<G64Counter*> g_counters;
static std::atomic<bool> g_stop;
static std::vector<std::thread> g_threads;

static bool RunOne()
{
    G64JobFn fn; void* ctx; G64Counter* done;
    {
        std::lock_guard<std::mutex> l(g_lock);
        if (g_queue.empty()) return false;
        std::tie(fn, ctx) = g_queue.front(); g_queue.pop_front();
        done = g_counters.front(); g_counters.pop_front();
    }
    fn(ctx);
    InterlockedDecrement(&done->pending);
    return true;
}
static void Submit(G64JobFn fn, void* ctx, G64Priority, G64Counter* done)
{
    InterlockedIncrement(&done->pending);
    std::lock_guard<std::mutex> l(g_lock);
    g_queue.emplace_back(fn, ctx);
    g_counters.push_back(done);
}
static void Wait(G64Counter* done, G64Priority)
{
    while (done->pending) if (!RunOne()) std::this_thread::yield();
}
static void Start()
{
    g_stop = false;
    for (int i = 0; i < 2; i++)
        g_threads.emplace_back([] { while (!g_stop) if (!RunOne()) std::this_thread::yield(); });   // polling: a sleep would round up to the system tick
}
static void Stop() { g_stop = true; for (auto& t : g_threads) t.join(); g_threads.clear(); }
static const G64Core& Table()
{
    static G64Core core{};
    core.size = offsetof(G64Core, TeamThreads); core.Workers = [] { return 2; }; core.Submit = Submit; core.Wait = Wait;
    return core;
}
}

// Busy time. Sleeping would round up to the system tick, and the test needs times of a few hundred microseconds.
static void Spin(int microseconds)
{
    LARGE_INTEGER f, t0, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    do QueryPerformanceCounter(&t); while ((t.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart < microseconds);
}

// The fake engine: a clock that moves only by the loop's sleeps (and a hair per read), a limiter,
// and stages that record what ran.
struct FakeEngine
{
    double now = 100.0;
    float target = 0.010f;                       // the limiter's target frame time
    std::vector<int> events;                     // game thread only
    enum { Due = 1, Begin, Stages, JobDone };
    std::atomic<int> jobsDone{ 0 };
    int jobsPerFrame = 3;
    FrameJobs* jobs = nullptr;
    Pacer* pacer = nullptr;
    bool autoRender = false;                     // the host frame ends with the previous frame rendered, as in the engine
    std::atomic<int> gameInLua{ 0 }, luaOverlaps{ 0 };
    uint64_t lastFrame = 0;
    std::atomic<uint64_t> rendered{ 0 };
    uint64_t maxAhead = 0;
    IdleWindow* idle = nullptr;                  // the render-thread wait goes through it
    std::atomic<int> passItems{ 0 }, passOverlaps{ 0 }, passBegins{ 0 };
    int passItemsPerFrame = 0;
    bool passResultsComplete = true;
    uint64_t renderWaits = 0;
    bool waitInLua = false;                      // a wait inside the Lua section: a full render queue that a draw call flushes
    uint64_t waitsInLua = 0, offersAfter = 0;
    int limiterWaits = 0, limiterEnds = 0;       // Stages::Part
    FramePart partOpen = FramePart::Count;
    int partsWrong = 0;                          // begun inside another, or ended without a beginning
    bool waitOutsideLua = false;                 // a wait between Lua and the pass: the listen server's job
};

// The collector's real handover, with a step that checks nobody else is in Lua.
namespace fakelua
{
static FakeEngine* g_engine;
static std::atomic<int> g_steps, g_inStep;
static lua_State* State() { return reinterpret_cast<lua_State*>(16); }
static int Ready(lua_State*) { return g_engine->gameInLua.load() == 0; }    // outside Lua only, as gmod_gcoff_ready says
static int Step(lua_State*)
{
    g_inStep++;
    if (g_engine->gameInLua.load()) g_engine->luaOverlaps++;     // a step while the game thread runs its stages
    g_steps++;
    YieldProcessor();
    g_inStep--;
    return 1;
}
}

static double FakeNow(void* c) { auto e = static_cast<FakeEngine*>(c); e->now += 0.00001; return e->now; }
static bool FakeDue(void* c, float frameTime) { auto e = static_cast<FakeEngine*>(c); e->events.push_back(FakeEngine::Due); return frameTime >= e->target; }
static float FakeNegative(void*) { return 0.01f; }
static void FakeBegin(void* c, float) { static_cast<FakeEngine*>(c)->events.push_back(FakeEngine::Begin); }
static void FakeJob(void* c) { Spin(200); static_cast<FakeEngine*>(c)->jobsDone++; }
// A bone pass: items run on the scheduler's workers and the game thread; the results are read after the join.
static void FakePassWork(void* item)
{
    auto e = *static_cast<FakeEngine**>(item);
    if (fakelua::g_inStep.load()) e->passOverlaps++;             // a collector step while a pass runs
    Spin(20);
    e->passItems++;
}
static void FakePassBegin() { fakelua::g_engine->passBegins++; }
static void FakePass(FakeEngine* e)
{
    static std::vector<void*> items;
    items.assign(e->passItemsPerFrame, e);
    const int before = e->passItems;
    static const passjobs::Processor processor{ FakePassWork, FakePassBegin, nullptr };
    passjobs::RunPass(fakecore::Table(), 2, processor, items.data(), sizeof(void*), static_cast<uint32_t>(items.size()), 0x7FFFFFFF);
    e->passResultsComplete &= e->passItems - before == e->passItemsPerFrame;     // joined before the results are read
}
static void FakeStages(void* c, uint64_t frame, float)
{
    auto e = static_cast<FakeEngine*>(c);
    e->events.push_back(FakeEngine::Stages);
    e->lastFrame = frame;
    e->maxAhead = max(e->maxAhead, frame - e->rendered.load());
    e->gameInLua++;                                              // simulation and Lua
    if (fakelua::g_inStep.load()) e->luaOverlaps++;              // a step still running as the game thread enters Lua
    for (int i = 0; i < e->jobsPerFrame; i++) e->jobs->Submit(FakeJob, e);
    Spin(300);
    if (e->idle && e->waitInLua)
    {
        const uint64_t before = e->idle->Offers();
        e->idle->Around(1.0, [] { Spin(150); return 0; });
        e->waitsInLua++;
        e->offersAfter += e->idle->Offers() - before;     // must stay 0: Lua is running
    }
    e->gameInLua--;
    if (e->idle && e->waitOutsideLua) e->idle->Around(1.0, [] { Spin(150); return 0; });
    if (e->passItemsPerFrame) FakePass(e);
    if (e->idle) { e->renderWaits++; e->idle->Around(2.0, [] { Spin(600); return 0; }); }   // the render thread finishing the previous frame
    if (e->autoRender && frame > 1) { e->rendered = frame - 1; e->pacer->RenderDone(frame - 1); }
}
static void FakePart(void* c, FramePart part, bool begins)
{
    auto e = static_cast<FakeEngine*>(c);
    if (part == FramePart::LimiterWait) begins ? e->limiterWaits++ : e->limiterEnds++;
    if (begins ? e->partOpen != FramePart::Count : e->partOpen != part) e->partsWrong++;
    e->partOpen = begins ? part : FramePart::Count;
}
static Stages FakeStagesFor(FakeEngine& e) { return { &e, FakeNow, FakeDue, FakeNegative, FakeBegin, FakeStages, FakePart }; }

static FakeEngine* g_sleeper;                 // the engine whose clock the limiter's sleeps move
static void FakeSleep(unsigned ms)
{
    Spin(1000);
    g_sleeper->now += ms / 1000.0;
}

static void TestLoop()
{
    printf("frame loop against a fake engine\n");
    fakecore::Start();
    const G64Core& core = fakecore::Table();
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);

    // order, limiter, jobs, Lua rule
    {
        FakeEngine e; Pacer pacer; FrameJobs jobs(core);
        e.jobs = &jobs; e.pacer = &pacer; e.autoRender = true;
        g_sleeper = &e; fakelua::g_engine = &e;
        gcworker::g_turn = gcworker::Game; gcworker::g_offers = 0;
        gcworker::StartAsJob({ fakelua::State, fakelua::Ready, fakelua::Step }, 3e6);
        IdleWork gc{ gcworker::Offer, gcworker::RunTurn, gcworker::TakeBack };
        IdleWindow idle(core, gc, FakeSleep);
        FrameLoop loop(FakeStagesFor(e), pacer, idle, jobs);
        e.idle = &idle; e.passItemsPerFrame = 24;            // a bone pass and the render-thread wait in every frame
        e.waitInLua = true; e.waitOutsideLua = true;         // and a flush wait inside Lua, a server wait outside it
        Clock clock{ 0, 0, 0, e.target };
        constexpr int Frames = 40;
        bool jobsComplete = true, turnBack = true;
        for (int i = 0; i < Frames; i++)
        {
            loop.Run(clock);
            jobsComplete &= e.jobsDone == (i + 1) * e.jobsPerFrame;
            turnBack &= gcworker::g_turn == gcworker::Game;
        }
        Check(pacer.Started() == Frames && e.lastFrame == Frames, "every call runs one frame, numbered from 1");

        bool ordered = true; int begins = 0, stages = 0; size_t lastDue = 0;
        for (size_t i = 0; i < e.events.size(); i++)
        {
            switch (e.events[i])
            {
            case FakeEngine::Due: lastDue = i; break;
            case FakeEngine::Begin: ordered &= lastDue + 1 == i && begins == stages; begins++; break;
            case FakeEngine::Stages: ordered &= e.events[i - 1] == FakeEngine::Begin && begins == stages + 1; stages++; break;
            }
        }
        Check(ordered && begins == Frames && stages == Frames, "per frame: limiter, begin, stages, in that order");
        Check(jobsComplete && e.jobsDone == Frames * e.jobsPerFrame, "the jobs a frame submitted are done when it ends");
        Check(idle.Waits() > 0 && clock.previous == clock.current, "the limiter waited, and the frame's time moved on");
        Check(e.limiterWaits > 0 && e.limiterWaits <= Frames && e.limiterWaits == e.limiterEnds, "whoever asked is told of the limiter's wait, once per frame at most");
        Check(!e.partsWrong && e.partOpen == FramePart::Count, "the parts of a frame follow each other, and each one ends");
        Check(idle.Offers() == idle.Waits() + e.renderWaits + Frames && static_cast<uint64_t>(gcworker::g_offers) == idle.Offers(),
              "every wait outside Lua, the limiter's, the render thread's and the server's, offered the idle work");
        Check(e.waitsInLua == Frames && e.offersAfter == 0, "a wait inside Lua (a queue flush from a draw call) offered nothing");
        Check(e.renderWaits == Frames, "the render-thread wait ran once per frame");
        Check(e.passItems == Frames * e.passItemsPerFrame && e.passResultsComplete, "every bone pass was done before its results were read");
        Check(e.passOverlaps == 0 && e.passBegins > 0, "no collector step ran while a pass was running");
        Check(fakelua::g_steps > 0, "and the idle work ran as jobs");
        Check(e.luaOverlaps == 0, "never inside Lua together with the game thread");
        Check(turnBack, "the turn was the game thread's after every wait");
        gcworker::Stop();

        // a clock that went backwards
        Clock back{ 0, e.now + 50.0, 0, 0.0f };
        e.target = 0.005f;
        loop.Run(back);
        Check(back.frameTime == 0.01f, "a clock that ran backwards uses the engine's fallback frame time");
    }

    // no idle work: the wait just sleeps and nothing is submitted
    {
        FakeEngine e; Pacer pacer; FrameJobs jobs(core);
        e.jobs = &jobs; e.pacer = &pacer; e.autoRender = true; g_sleeper = &e;
        IdleWindow idle(core, IdleWork{}, FakeSleep);
        FrameLoop loop(FakeStagesFor(e), pacer, idle, jobs);
        Clock clock{ 0, 0, 0, e.target };
        for (int i = 0; i < 5; i++) loop.Run(clock);
        Check(idle.Waits() > 0 && idle.Offers() == 0, "without idle work the limiter only sleeps");
    }

    // two frames ahead
    {
        FakeEngine e; Pacer pacer; FrameJobs jobs(core);
        e.jobs = &jobs; e.pacer = &pacer; e.target = 0.0f; e.jobsPerFrame = 0; g_sleeper = &e;
        IdleWindow idle(core, IdleWork{}, FakeSleep);
        FrameLoop loop(FakeStagesFor(e), pacer, idle, jobs);
        std::atomic<bool> quit{ false };
        std::thread render([&] {                                // draws each frame in 4 ms; the game needs under 1 ms
            uint64_t next = 1;
            while (!quit)
            {
                if (pacer.Started() >= next)
                {
                    Spin(4000);
                    e.rendered = next; pacer.RenderDone(next); next++;
                }
                else std::this_thread::yield();
            }
        });
        Clock clock{};
        for (int i = 0; i < 60; i++) loop.Run(clock);
        quit = true; render.join();
        Check(e.maxAhead <= MaxFramesAhead, "the game thread never started a frame more than two ahead of the render thread");
        Check(pacer.Stalls() > 0 && e.maxAhead == MaxFramesAhead, "it ran as far ahead as allowed and waited when the render thread was behind");
    }

    // shutdown while the game thread waits for the render thread, and afterwards
    {
        FakeEngine e; Pacer pacer; FrameJobs jobs(core);
        e.jobs = &jobs; e.pacer = &pacer; e.target = 0.0f; e.jobsPerFrame = 2;
        IdleWindow idle(core, IdleWork{}, FakeSleep);
        FrameLoop loop(FakeStagesFor(e), pacer, idle, jobs);
        std::atomic<bool> returned{ false };
        std::thread game([&] { Clock clock{}; for (int i = 0; i < 100; i++) loop.Run(clock); returned = true; });   // no render thread: stops at frame 3
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        Check(!returned && e.lastFrame == MaxFramesAhead, "with a render thread that never finishes, the game stops after two frames");
        loop.Shutdown();
        game.join();
        const size_t seen = e.events.size();
        Clock clock{};
        loop.Run(clock);
        Check(returned && e.jobsDone == e.jobsPerFrame * static_cast<int>(MaxFramesAhead), "shutdown wakes the waiting frame, whose jobs had finished");
        Check(e.events.size() == seen + 2 && e.lastFrame == MaxFramesAhead, "and no stage runs after it");
    }
    fakecore::Stop();
}

// RunPass on its own: every item once, begin and end around each share, the thread limit, edge counts.
namespace passtest
{
static std::atomic<int> g_begins, g_ends, g_active;
static std::atomic<int> g_maxActive;
static std::vector<std::atomic<int>>* g_counts;
static thread_local bool t_inShare;      // between this thread's begin and end
static std::atomic<int> g_outsideShare;  // items run by a thread that had not called begin
static void Work(void* item)
{
    if (!t_inShare) g_outsideShare++;
    const int now = ++g_active;
    int seen = g_maxActive.load();
    while (now > seen && !g_maxActive.compare_exchange_weak(seen, now)) {}
    (*g_counts)[*static_cast<const uintptr_t*>(item)]++;
    Spin(50);
    --g_active;
}
static void Begin() { g_begins++; t_inShare = true; Spin(30); }   // a lock that takes a moment, as the frame lock can
static void End() { g_ends++; t_inShare = false; }
}

static void TestPassJobs()
{
    printf("bone pass jobs\n");
    fakecore::Start();
    const G64Core& core = fakecore::Table();
    constexpr int Items = 200;
    std::vector<std::atomic<int>> counts(Items);
    passtest::g_counts = &counts;
    std::vector<void*> items(Items);
    for (int i = 0; i < Items; i++) items[i] = reinterpret_cast<void*>(static_cast<uintptr_t>(i));
    const passjobs::Processor processor{ passtest::Work, passtest::Begin, passtest::End };

    passjobs::RunPass(core, 2, processor, items.data(), sizeof(void*), Items, 0x7FFFFFFF);
    bool once = true;
    for (auto& c : counts) once &= c == 1;
    Check(once, "every item ran exactly once, and all before RunPass returned");
    Check(passtest::g_begins == passtest::g_ends && passtest::g_begins >= 1 && passtest::g_begins <= 3,
          "begin and end ran once per participating thread");
    Check(passtest::g_maxActive <= 3, "never more threads than the workers and the caller");
    Check(passtest::g_outsideShare == 0, "no item was claimed before its thread's begin ran");

    // a scheduler with many workers: the model cache has four frame locks, so a pass uses four threads at most, the caller among them
    {
        for (auto& c : counts) c = 0;
        const int jobs = passjobs::RunPass(core, 12, processor, items.data(), sizeof(void*), Items, 0x7FFFFFFF);
        bool all = true;
        for (auto& c : counts) all &= c == 1;
        Check(all && jobs == 3, "twelve workers: three helper jobs and the caller, one item each time");
        Check(passjobs::RunPass(core, 12, processor, items.data(), sizeof(void*), 3, 0x7FFFFFFF) == 2, "three items: two helpers");
        Check(passjobs::RunPass(core, 12, processor, items.data(), sizeof(void*), 200, 2) == 2, "a thread limit of 2 means two helpers");
        // the bone passes with our model cache: up to eight threads, but beyond four only with two items for each
        const auto helpers = [&](uint32_t count, int workers) {
            for (auto& c : counts) c = 0;
            const int submitted = passjobs::RunPass(core, workers, processor, items.data(), sizeof(void*), count, 0x7FFFFFFF, passjobs::BonePassThreads);
            for (uint32_t i = 0; i < Items; i++)
                if (counts[i] != (i < count ? 1 : 0)) return -1;
            return submitted;
        };
        Check(helpers(Items, 12) == 7 && helpers(16, 12) == 7, "eight threads allowed: seven helpers for sixteen items or more");
        Check(helpers(14, 12) == 6 && helpers(9, 12) == 3 && helpers(3, 12) == 2, "six helpers for fourteen items, three for nine, two for three");
        Check(helpers(Items, 5) == 5, "never more helpers than workers");
        for (size_t stride : { size_t(16), size_t(24) })
        {
            for (auto& c : counts) c = 0;
            std::vector<uintptr_t> wide(Items * stride / sizeof(uintptr_t), ~uintptr_t(0));
            for (int i = 0; i < Items; i++) wide[i * stride / sizeof(uintptr_t)] = static_cast<uintptr_t>(i);
            passjobs::RunPass(core, 3, processor, wide.data(), stride, Items, 0x7FFFFFFF);
            bool each = true;
            for (auto& c : counts) each &= c == 1;
            Check(each, stride == 16 ? "items of 16 bytes: each ran once" : "items of 24 bytes: each ran once");
        }
        for (auto& c : counts) c = 0;
    }

    passtest::g_maxActive = 0;
    for (auto& c : counts) c = 0;
    passjobs::RunPass(core, 2, processor, items.data(), sizeof(void*), Items, 0);
    once = true;
    for (auto& c : counts) once &= c == 1;
    Check(once && passtest::g_maxActive <= 1, "a limit of 0 helpers runs the pass on the calling thread alone");

    for (auto& c : counts) c = 0;
    passjobs::RunPass(core, 0, processor, items.data(), sizeof(void*), 1, 0x7FFFFFFF);
    Check(counts[0] == 1, "a single item runs");
    const int begins = passtest::g_begins;
    passjobs::RunPass(core, 2, processor, items.data(), sizeof(void*), 0, 0x7FFFFFFF);
    Check(passtest::g_begins == begins, "no items: no callbacks");
    fakecore::Stop();
}

// A pass of the game thread: on the frame helpers when enough of them are awake, else on the job workers, which begin with the caller.
static void TestPassOnHelpers()
{
    printf("bone pass on the frame helpers\n");
    G64Core core = *testteam::Start();
    core.Submit = fakecore::Submit; core.Wait = fakecore::Wait;
    const auto read = [&core] { G64TeamStats stats; core.TeamRead(&stats); return stats; };
    if (!read().helpers) { printf("  (this processor has no cores for frame helpers)\n"); return; }
    fakecore::Start();

    for (int i = 0; i < 2000 && read().asleep < read().helpers; i++) Sleep(1);
    static std::atomic<int> started, met;
    const passjobs::Processor meeting{ [](void*) {
        started++;
        for (int i = 0; i < 1000 && started < 2; i++) Spin(1000);
        met += started == 2;
    }, nullptr, nullptr };
    void* pair[2] = {};
    passjobs::RunPass(core, 2, meeting, pair, sizeof(void*), 2, 0x7FFFFFFF, passjobs::FrameLockThreads, true);
    Check(met == 2, "helpers asleep: two long items run side by side from the start");

    constexpr int Items = 200;
    std::vector<std::atomic<int>> counts(Items);
    passtest::g_counts = &counts;
    std::vector<void*> items(Items);
    for (int i = 0; i < Items; i++) items[i] = reinterpret_cast<void*>(static_cast<uintptr_t>(i));
    const passjobs::Processor processor{ passtest::Work, passtest::Begin, passtest::End };
    passtest::g_begins = passtest::g_ends = passtest::g_outsideShare = 0;
    bool shared = false, right = true;
    for (int i = 0; i < 50 && !shared; i++)
    {
        testteam::g_team.Begin();
        G64ShareLoop(&core, 8, 1, 4, -1, [](uint32_t, uint32_t, int) { Spin(50); });     // wakes them, and they stay awake in the next frame
        testteam::g_team.End();
        testteam::g_team.Begin();
        G64ShareLoop(&core, 8, 1, 4, -1, [](uint32_t, uint32_t, int) { Spin(50); });
        for (auto& c : counts) c = 0;
        const uint64_t loops = read().loops;
        const int helpers = passjobs::RunPass(core, 2, processor, items.data(), sizeof(void*), Items, 1, passjobs::FrameLockThreads, true);
        shared = helpers == 1 && read().loops == loops + 1;
        for (auto& c : counts) right &= c == 1;
        testteam::g_team.End();
    }
    Check(shared, "helpers awake: one of them takes a share of the pass");
    Check(right && passtest::g_begins == passtest::g_ends && passtest::g_outsideShare == 0, "every item ran once, between its thread's begin and end");
    fakecore::Stop();
}

int main()
{
    TestEngineSites();
    TestPassSites();
    TestEventFreePass("client.dll particle pass site", L"garrysmod\\bin\\win64\\client.dll", passjobs::CheckParticleSites, passjobs::InstallParticles, passjobs::Particles,
                      0x297AC0, { 0x297AC0 + 549, 0x294070 + 20, 0x296880 + 100, 0x29935E + 1 });
    TestEventFreePass("server.dll query pass site", L"garrysmod\\bin\\win64\\server.dll", passjobs::CheckQuerySites, passjobs::InstallQueries, passjobs::Queries,
                      0x42B3D0, { 0x42B3D0 + 549, 0x42AE20 + 20, 0x42B280 + 100, 0x42B90D + 1 });
    TestDiagnosticGate();
    TestLimiterArithmetic();
    TestLoop();
    TestPassJobs();
    TestPassOnHelpers();
    printf("%s\n", g_fail ? "FAILED" : "all passed");
    return g_fail ? 1 : 0;
}

