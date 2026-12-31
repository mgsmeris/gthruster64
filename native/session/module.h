// The in-game module's side of the session recorder: what it reads from the game, and the switches. Included by gthruster64_dll.cpp
// below everything it uses (the log, the options, the GC call sites, the stack walk). Everything runs on the game thread unless said
// otherwise.
#pragma once
#include "engineprobe.h"
#include "frametree.h"
#include "markerkey.h"
#include "recorder.h"
#include "stop.h"
#include "../luacost.h"

namespace sessionmodule
{
static session::RecorderPtr g_recorder;
static std::atomic<session::Recorder*> g_recorderNow{ nullptr };       // for the threads that may ask before there is one
static void Refuse(session::Source source, const char* reason);
static void Updating(bool begins);
static session::EngineProbe g_probe{ Refuse, Updating };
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

// ---- what stands in a source's way

static void Refuse(session::Source source, const char* reason) { if (g_recorder) session::Refuse(*g_recorder, source, reason); }
static void RefuseAll(std::initializer_list<session::Source> sources, const char* reason) { for (const session::Source s : sources) Refuse(s, reason); }

// ---- the game thread's own parts of a frame, as scopes in the profiler's records

// They nest, and any of them may have begun before the recording did. Lua calls nest as deep as scripts let them: past Deepest
// open ones a part is only counted, and gets no scope.
class OwnScopes
{
public:
    void Begin(const char* name)
    {
        if (depth_++ < Deepest) open_ = open_ << 1 | uint64_t(vprofrec::OwnEnter(name));
    }
    void BeginWithoutScope()
    {
        if (depth_++ < Deepest) open_ <<= 1;
    }
    void End()
    {
        if (!depth_ || --depth_ >= Deepest) return;     // it began before the recording, or too deep for a scope
        if (open_ & 1) vprofrec::OwnExit();
        open_ >>= 1;
    }

private:
    static constexpr uint32_t Deepest = 64;     // the bits of `open_`
    uint64_t open_ = 0;     // a bit for each that has begun, the innermost lowest: whether it has a scope
    uint32_t depth_ = 0;    // how many have begun and not ended
};
static OwnScopes g_ownScopes;

// The two waits are also added up apart from the profiler, which may not be ours to use.
struct Waited
{
    uint64_t ticks = 0, since = 0;
    void At(bool begins)
    {
        const uint64_t now = __rdtsc();
        if (begins) since = now;
        else if (since) { ticks += now - since; since = 0; }
    }
};
static Waited g_waitedForRender, g_waitedForLimiter;

static void Scope(const char* name, bool begins)
{
    if (begins) g_ownScopes.Begin(name);
    else g_ownScopes.End();
}
static void EnginePart(engineframe::FramePart part, bool begins)
{
    static constexpr const char* names[] = { session::ScopeLimiter, session::ScopeRenderWait, session::ScopeFrameStart, session::ScopeFrameJobs, session::ScopeBetweenFrames };
    static_assert(std::size(names) == size_t(engineframe::FramePart::Count));
    if (part == engineframe::FramePart::LimiterWait) g_waitedForLimiter.At(begins);
    if (part == engineframe::FramePart::RenderWait) g_waitedForRender.At(begins);
    Scope(names[size_t(part)], begins);
}
static void RenderPart(G64GamePart part, bool begins)
{
    static constexpr const char* names[] = { session::ScopeRenderWait, session::ScopeBeginFrame, session::ScopeEndFrame, session::ScopeSwap };
    static_assert(std::size(names) == size_t(G64GamePart::Count));
    if (part == G64GamePart::RenderWait) g_waitedForRender.At(begins);
    Scope(names[size_t(part)], begins);
}
static void Updating(bool begins) { Scope(session::ScopeEntityUpdates, begins); }

// lua_pcall as the engine calls it, any thread. Most calls come out of the engine's own scope for them; the others get one of ours.
static void LuaCall(bool begins)
{
    if (vprofrec::g_ownThread != GetCurrentThreadId()) return;
    if (!begins) { g_ownScopes.End(); return; }
    static const char* engineScope = nullptr;       // its name, compared by address as the profiler does
    const char* const around = vprofrec::JustEntered();
    if (around && around != engineScope && !strcmp(around, "CLuaInterface::CallFunctionProtected")) engineScope = around;
    if (around && around == engineScope) g_ownScopes.BeginWithoutScope();
    else g_ownScopes.Begin(session::ScopeLuaCall);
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
    if (!record || !source.takeFrames || !source.gpuPasses || !g_closedFrames)
    {
        RefuseAll({ session::Source::Presents, session::Source::GpuTime, session::Source::GpuPasses, session::Source::RenderWait }, "g64render.dll is of another version");
        return;
    }
    session::SetRenderer(*g_recorder, source);
    record(true, RenderPart);
    g_recordFrames = record;
    RefuseAll({ session::Source::Presents, session::Source::GpuTime, session::Source::GpuPasses }, nullptr);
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
    t.luaBytes = luacost::AllocatedBytes();
    if (const G64Core* core = g_core.load(std::memory_order_acquire))
    {
        static bool named = false;
        if (!named) { core->SetGameThread(GetCurrentThreadId()); named = true; }
        G64FileReads reads;
        core->GameReads(&reads);
        t.fileOps = reads.reads; t.fileBytes = reads.bytes; t.fileTicks = reads.ticks;
    }
    t.queueKnown = g_closedFrames && g_closedFrames(&t.queueFrames, &t.renderThread);
    t.waitedForRender = g_waitedForRender.ticks; t.waitedForLimiter = g_waitedForLimiter.ticks;
    t.limiterKnown = engineframe::Idle() != nullptr;
    // what stood in the limiter's way is over with the frame that first has its wait, not at the next look around
    static bool limiterKnown = false;
    if (t.limiterKnown && !limiterKnown) Refuse(session::Source::LimiterWait, nullptr);
    limiterKnown = t.limiterKnown;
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
static constexpr char NoNewVm[] = "the new Lua VM is not in use (lua_vm=0, or it was refused)";
// Why the limiter's wait has no scope of its own, so that its time is among the unnamed; null when it has one.
static const char* WhyNoLimiterWait()
{
    if (engineframe::Idle()) return nullptr;
    if (!OptionOn("engine_frame")) return "engine_frame is off, so its wait is among the unnamed time";
    if (!g_engineFrameTried) return "waiting for the engine frame, which goes in when the map's Lua state exists";
    static char refused[256];       // written once, then only read
    if (!*refused)
        snprintf(refused, sizeof refused, "engine_frame was refused (%s), so its wait is among the unnamed time", g_engineFrameWhyNot ? g_engineFrameWhyNot : "it was taken out again");
    return refused;
}
static std::atomic<uint64_t> g_luaHeapBytes{ 0 };      // read where the Lua state is known to live (NoteLuaHeap)
static void ReadSurroundings(session::Surroundings& s)
{
    g_probe.Around(s);
    using session::Source;
    // what may change while the game runs
    if (g_closedFrames)
    {
        uint64_t frames;
        unsigned long thread;
        Refuse(Source::RenderWait, g_closedFrames(&frames, &thread) ? nullptr : "another material system draws");
    }
    Refuse(Source::LimiterWait, WhyNoLimiterWait());
    Refuse(Source::Collector, g_newVm ? nullptr : NoNewVm);
    Refuse(Source::LuaMemory, g_newVm ? nullptr : NoNewVm);
    Refuse(Source::FileReads, g_core.load(std::memory_order_acquire) ? nullptr : "gthruster64_core.dll is not loaded");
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
static uint64_t NextMoment() { return session::NextMoment(*g_recorder); }
static void ScopeAt(uint64_t moment, const vprofrec::Node* open)
{
    const session::OpenScope scope = session::OpenScopeOf(open);
    session::ScopeAt(*g_recorder, moment, scope.name, scope.stage);
}

static void FrameEnded(uint32_t number, uint64_t time)
{
    static bool begun = false;
    if (!begun)
    {
        begun = true;
        if (!session::MarkerKey::Install(Records, [] { session::Mark(*g_recorder); })) Refuse(session::Source::MarkerKey, "Windows refused the keyboard hook");
    }
    session::EndOfFrame(*g_recorder, number, time);
}
// A frame's end: the profiler's mark between two frames, outside every Lua call, or without our recording behind the profiler the
// first Lua call of the next frame, where the module's handover stops the Lua cost recorder as well. Once the file has failed
// nothing is recorded for this start of the game, and the Lua cost recorder, which costs the game the most, is taken out here.
static void FrameMarked(uint32_t number, uint64_t time)
{
    FrameEnded(number, time);
    if (session::Failed(*g_recorder)) luacost::Stop();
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

static int StackOf(void* thread, uint64_t* out, int capacity, uint64_t* stoppedTicks)      // the sampler's thread
{
    static session::StoppedStack stack;
    static_assert(sizeof(DWORD64) == sizeof(uint64_t));
    return stack.Take(thread, reinterpret_cast<DWORD64*>(out), capacity, *stoppedTicks);
}

// Before the engine profiler is looked at (VprofStart): its recording then reports every frame here.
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
    const bool luaRows = luacost::Start();
    if (luaRows) s.info += "lua_exact_one_frame_in=" + std::to_string(luacost::ExactTimesOneFrameIn) + "\n";     // for the report
    if (luaRows) s.lua = { luacost::EndFrame, luacost::FrameRows, luacost::Snapshot, luacost::Generation, luacost::Rest };
    s.inFront = GameWindowInFront;
    s.stackOf = StackOf;
    s.log = Log;
    g_recorder = session::StartRecorder(s);
    if (!g_recorder) { Log("session: the recorder could not start (error %lu)", GetLastError()); return; }
    g_recorderNow.store(g_recorder.get(), std::memory_order_release);
    using session::Source;
    RefuseAll({ Source::Presents, Source::GpuTime, Source::GpuPasses, Source::RenderWait }, "g64render.dll is not loaded: another renderer draws");
    for (const Source part : session::EngineProbe::Sources) Refuse(part, "engine.dll and client.dll were not looked at yet");
    if (!luaRows) Refuse(Source::LuaRows, NoNewVm);
    vprofrec::g_observer = { session::ClassifyScope, TreeOfFrame, FrameMarked, NextMoment, ScopeAt };
    engineframe::SetPartObserver(EnginePart);
    if (g_newVm) NewVmObserveCalls(LuaCall);
}
// After InstallVprofRec. Null: every frame comes with its scopes.
static void StagesRefused(const char* why) { Refuse(session::Source::Stages, why); }

// Without our own recording behind the profiler (tier0 differs from the known build) frames are still counted, from the first Lua call
// of each; their stages are missing.
static uint32_t g_framesWithoutScopes = 0;
static void FrameWithoutScopes()
{
    if (g_recorder && !g_vpRec) FrameMarked(++g_framesWithoutScopes, __rdtsc());
}
// From every Lua call while there is no profiler at all: a frame is new when our frame loop or our render queue says so.
static void FrameWithoutProfiler()
{
    if (!g_recorder) return;
    uint64_t closed = 0;
    unsigned long renderThread;
    if (g_closedFrames) g_closedFrames(&closed, &renderThread);
    else ConnectRenderer();
    const uint64_t begun = engineframe::ReadStats().frames;
    static uint64_t lastBegun = 0, lastClosed = 0;
    if (begun ? begun == lastBegun : closed == lastClosed) return;
    lastBegun = begun;
    lastClosed = closed;
    FrameWithoutScopes();
    NoteLuaHeap(g_L.load());
}

// The module hands over to a newer one: after the profiler is off, so nothing reports any more.
static void Stop()
{
    if (!g_recorder) return;
    vprofrec::g_observer = {};
    engineframe::SetPartObserver(nullptr);
    NewVmObserveCalls(nullptr);
    if (g_recordFrames) g_recordFrames(false, nullptr);
    session::MarkerKey::Remove();
    g_probe.Remove();
    luacost::Stop();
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
