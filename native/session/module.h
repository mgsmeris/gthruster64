// The in-game module's side of the session recorder: what it reads from the game, and the switches. Included by gthruster64_dll.cpp
// below everything it uses (the log, the options, the GC call sites, the stack walk). Everything runs on the game thread unless said
// otherwise.
#pragma once
#include "engineprobe.h"
#include "frametree.h"
#include "markerkey.h"
#include "recorder.h"
#if __has_include("../luacost.h")
#include "../luacost.h"
#define G64_LUA_COST 1
#endif

namespace sessionmodule
{
static session::RecorderPtr g_recorder;
static std::atomic<session::Recorder*> g_recorderNow{ nullptr };       // for the threads that may ask before there is one
static session::EngineProbe g_probe{ Log };
static sa12::EngineState g_engineState;
static G64RenderClosedFramesFn g_closedFrames;
static G64RenderRecordFramesFn g_recordFrames;

static bool Wanted() { return OptionOn("session_recording"); }
// Whether a file is being written: what it holds does not go to the log as well. Any thread.
static bool Records()
{
    const session::Recorder* r = g_recorderNow.load(std::memory_order_acquire);
    return r && session::Recording(*r);
}

// ---- the game thread's waits, as scopes in the profiler's records

template <const char* Name> static void WaitScope(bool begins)
{
    static bool open = false;
    if (begins) open = vprofrec::OwnEnter(Name);
    else if (open) { vprofrec::OwnExit(); open = false; }
}

// ---- what a frame's totals are read from

static void ConnectRenderer()
{
    static uint32_t asked = 0;
    constexpr uint32_t AskEveryFrames = 64;
    if (g_recordFrames || ++asked % AskEveryFrames != 1) return;
    const HMODULE render = GetModuleHandleW(L"g64render.dll");
    if (!render) return;
    const auto record = reinterpret_cast<G64RenderRecordFramesFn>(GetProcAddress(render, "G64RenderRecordFrames"));
    const session::RenderSource source{ reinterpret_cast<G64RenderTakeFramesFn>(GetProcAddress(render, "G64RenderTakeFrames")),
                                        reinterpret_cast<G64RenderGpuPassesFn>(GetProcAddress(render, "G64RenderGpuPasses")) };
    g_closedFrames = reinterpret_cast<G64RenderClosedFramesFn>(GetProcAddress(render, "G64RenderClosedFrames"));
    if (!record || !source.takeFrames || !source.gpuPasses || !g_closedFrames) return;
    session::SetRenderer(*g_recorder, source);
    record(true, WaitScope<session::ScopeRenderWait>);
    g_recordFrames = record;
}

static void ReadTotals(session::FrameTotals& t)
{
    ConnectRenderer();
    if (g_vmSite0 >= 0)
    {
        const auto ticks = [](int phase) { return g_sites[g_vmSite0 + phase].ticks.load(std::memory_order_relaxed); };
        t.gcStep = ticks(NvStep); t.gcFull = ticks(NvFullGc);
        t.gcMark = ticks(NvPropagate); t.gcSweep = ticks(NvSweepStr) + ticks(NvSweep); t.gcFinalize = ticks(NvFinalize);
    }
    if (g_newVm) t.luaBytes = NewVmAllocated();
    if (const G64Core* core = g_core.load(std::memory_order_acquire))
    {
        static bool named = false;
        if (!named) { core->SetGameThread(GetCurrentThreadId()); named = true; }
        G64FileReads reads;
        core->GameReads(&reads);
        t.fileOps = reads.reads; t.fileBytes = reads.bytes; t.fileTicks = reads.ticks;
    }
    t.queueKnown = g_closedFrames && g_closedFrames(&t.queueFrames, &t.renderThread);
    g_probe.Totals(t);
}
static session::PlayState ReadState(char (&map)[64])
{
    switch (g_engineState.Read(map))
    {
    case sa12::EngineState::Menu: return session::PlayState::Menu;
    case sa12::EngineState::Loading: return session::PlayState::Loading;
    case sa12::EngineState::InGame: return session::PlayState::Playing;
    default: return session::PlayState::Unknown;
    }
}
static std::atomic<uint64_t> g_luaHeapBytes{ 0 };      // read where the Lua state is known to live (NoteLuaHeap)
static void ReadSurroundings(session::Surroundings& s)
{
    g_probe.Around(s);
    s.luaHeapBytes = g_luaHeapBytes.load(std::memory_order_relaxed);
}
// From lua_pcall's entry, once per frame, with the client's state.
static void NoteLuaHeap(lua_State* L)
{
    if (!g_recorder || !g_newVm) return;
    NvGc gc;
    NewVmGcState(L, &gc, false);
    g_luaHeapBytes.store(gc.total, std::memory_order_relaxed);
}

// ---- the profiler's worker: the scopes of a frame

static void TreeOfFrame(uint32_t number, uint64_t ticks, const vprofrec::Node* lastUsed)
{
    session::TreeOfFrame(*g_recorder, session::StagesOf(number, ticks, lastUsed));
    if (ticks < session::SlowFromTicks(*g_recorder)) return;
    static session::ScopeTime scopes[session::MaxScopesOfFrame];
    session::ScopesOfFrame(*g_recorder, number, scopes, session::ScopesOf(number, ticks, lastUsed, scopes));
}

static void FrameEnded(uint32_t number, uint64_t time)
{
    static bool begun = false;
    if (!begun)
    {
        begun = true;
        if (!session::MarkerKey::Install(Records, [] { session::Mark(*g_recorder); })) Log("session: the marker key F9 does not work (error %lu)", GetLastError());
    }
    session::EndOfFrame(*g_recorder, number, time);
}

// ---- switching on and off

// "key=value" lines: the version and every switch of gthruster-options.txt with a plain number. Nothing else of the file is taken.
static std::string DescribeInstall()
{
    std::string info = std::string("version=") + (g_tm ? g_tm->header.moduleVersion : "") + "\ngame_build=" + (g_tm ? g_tm->header.gameBuild : "") + "\n";
    int cpu[12] = {};
    for (int i = 0; i < 3; i++) __cpuid(cpu + i * 4, int(0x80000002 + i));
    info += "cpu=" + std::string(reinterpret_cast<const char*>(cpu), strnlen(reinterpret_cast<const char*>(cpu), sizeof cpu)) + "\n";
    info += "logical_processors=" + std::to_string(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)) + "\n";
    const std::wstring path = std::wstring(g_dir) + L"gthruster-options.txt";
    FILE* f = nullptr;
    if (SafeMode() || _wfopen_s(&f, path.c_str(), L"r") || !f) return info;
    char line[256];
    while (fgets(line, sizeof line, f))
    {
        const size_t key = strspn(line, "abcdefghijklmnopqrstuvwxyz0123456789_");
        if (!key || line[key] != '=') continue;
        const size_t value = strspn(line + key + 1, "0123456789");
        constexpr size_t LongestValue = 4;
        const char after = line[key + 1 + value];
        if (value && value <= LongestValue && (after == '\n' || after == '\r' || after == ' ' || !after)) info += "option." + std::string(line, key + 1 + value) + "\n";
    }
    fclose(f);
    return info;
}

static int StackOf(void* thread, uint64_t* out, int capacity)      // the sampler's thread
{
    static const auto copy = std::make_unique<StackCopy>();
    static_assert(sizeof(DWORD64) == sizeof(uint64_t));
    return SampleThreadStack(thread, *copy, reinterpret_cast<DWORD64*>(out), capacity);
}

// Before the engine profiler is switched on (InstallVprofRec): its recording then reports every frame here.
static void Start()
{
    if (g_recorder || !Wanted()) return;
    if (g_tscMs == 0) g_tscMs = CalibrateTsc();
    session::Settings s;
    s.folder = std::wstring(g_dir) + L"sessions\\";
    s.gameRoot = std::wstring(g_dir, wcslen(g_dir) - 1);
    s.gameRoot.resize(s.gameRoot.find_last_of(L'\\') + 1);
    s.info = DescribeInstall();
    s.ticksPerMs = g_tscMs;
    s.game = { ReadTotals, ReadState, ReadSurroundings };
#if G64_LUA_COST
    if (luacost::Start()) s.lua = { luacost::EndFrame, luacost::FrameRows, luacost::Snapshot, luacost::Generation };
#endif
    s.inFront = GameWindowInFront;
    s.stackOf = StackOf;
    s.log = Log;
    g_recorder = session::StartRecorder(s);
    if (!g_recorder) { Log("session: the recorder could not start (error %lu)", GetLastError()); return; }
    g_recorderNow.store(g_recorder.get(), std::memory_order_release);
    vprofrec::g_observer = { session::ClassifyScope, TreeOfFrame, FrameEnded };
    engineframe::SetLimiterObserver(WaitScope<session::ScopeLimiter>);
}

// Without our own recording behind the profiler (tier0 differs from the known build) frames are still counted, from the first Lua call
// of each; their stages are missing.
static void FrameWithoutScopes()
{
    static uint32_t number = 0;
    if (g_recorder && !g_vpRec) FrameEnded(++number, __rdtsc());
}

// The module hands over to a newer one: after the profiler is off, so nothing reports any more.
static void Stop()
{
    if (!g_recorder) return;
    vprofrec::g_observer = {};
    engineframe::SetLimiterObserver(nullptr);
    if (g_recordFrames) g_recordFrames(false, nullptr);
    session::MarkerKey::Remove();
    g_probe.Remove();
#if G64_LUA_COST
    luacost::Stop();
#endif
    g_recorderNow.store(nullptr, std::memory_order_release);
    g_recorder.reset();
}

// Any thread, in an exception handler: the game may be about to end.
static void HurryUp()
{
    if (session::Recorder* r = g_recorderNow.load(std::memory_order_acquire)) session::HurryUp(*r);
}
// DLL_PROCESS_DETACH at process exit.
static void FinishAtExit()
{
    if (session::Recorder* r = g_recorderNow.exchange(nullptr)) session::FinishAtExit(*r);
    (void)g_recorder.release();     // its threads are gone: there is nothing left to stop
}
}
