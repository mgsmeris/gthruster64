// engine.dll side of the frame loop (frame.h): the byte checks, the hook on CEngine::Frame and the
// Stages that call the engine's own functions. Layout and addresses: docs/engine-frame.md.
#include "frame.h"
#include "patch.h"
#include <windows.h>
#include <atomic>
#include <cstring>
#include <initializer_list>
#include <new>

namespace engineframe
{
namespace
{
// engine.dll rvas, Dec 2026 build (sha256 f65f5e99...)
constexpr size_t RvaFrame = 0x22BF70, FrameSize = 0x488;
constexpr size_t RvaFrameAfterHead = RvaFrame + 5;          // the hook replaces the 5-byte "mov [rsp+20h],rbx"
constexpr size_t RvaFilterTime = 0x22BC80, RvaEndProfileFrame = 0x232E20, RvaDeviceFrameCall = 0x7D1A0,
                 RvaMarkProfileFrame = 0x232D70, RvaHostState = 0x1DCD80;
constexpr size_t RvaDedicated = 0x821958, RvaNegativeFrameTime = 0x8ACFF8, RvaFsDiagnosticGate = 0xD9D048;
// The gate is the m_pParent field (offset 38h) of the static ConVar "async_serialize" at D9D010 ("Force async reads to
// serialize for profiling", default "0"; its constructor is called from 19CE0 and sets m_pParent = this).
constexpr size_t RvaGateConVar = 0xD9D010, RvaGateName = 0x3F1620, OffConVarParent = 0x38;
const char GateName[] = "async_serialize";
constexpr size_t RvaPlatFloatTime = 0x398CB0, RvaEtwRenderFrameMark = 0x3989D0, RvaProfile = 0x398C58,
                 RvaProfileEnter = 0x398C68, RvaProfileExit = 0x398C60;
constexpr size_t RvaScopeName = 0x3F1758, RvaScopeGroup = 0x3F1748, RvaSlackFloat = 0x3F1768, RvaThousandFloat = 0x39EA5C;
constexpr size_t OffClock = 0x18, OffState = 0xC, OffNextState = 0x10, SlotStateChange = 0x48 / 8, OffProfileDepth = 0x100C;
constexpr uint64_t FrameHash = 0x488F31EDFDBE8547;        // FNV-1a over the Frame function's 488h bytes

// The functions the loop calls, each proved by all its bytes.
const enginepatch::FunctionSite Callees[] = {
    { RvaFilterTime,       740,  0xA24A6932EEAA0CFB },
    { RvaEndProfileFrame,  1819, 0xFEEFEE39D8F4F201 },
    { RvaDeviceFrameCall,  25,   0x32E4AA8169C1EE5D },
    { RvaMarkProfileFrame, 169,  0x376DE771290FD9A3 },
    { RvaHostState,        15,   0x8389B517228E951D },
    // under HostState_Frame: the state switch, the run state and the host frame, whose layout the loop's state change and the render wait depend on
    { 0x1DC760,            1484, 0x34CCB4D5A924FC15 },   // CHostState::FrameUpdate
    { 0x1DD610,            473,  0x626AD4D58D3E6719 },   // state 4: clamps the frame time, calls Host_RunFrame
    { 0x1CAB50,            471,  0xC82C0C9B6AAC28A0 },   // Host_RunFrame
    { 0x1CC720,            3715, 0xC6C25D1D1B5E38FC },   // _Host_RunFrame
};
const unsigned char FrameHead[5] = { 0x48, 0x89, 0x5C, 0x24, 0x20 };   // mov [rsp+20h],rbx

float ReadFloat(const unsigned char* at) { float f; memcpy(&f, at, sizeof f); return f; }

using FrameFn = void (*)(void* engine);
using FilterTimeFn = bool (*)(void* engine, float frameTime);
using FrameTimeFn = void (*)(float frameTime);
using DeviceFrameCallFn = void (*)(int arg);
using MarkFn = void (*)();
using EtwMarkFn = void (*)(unsigned char dedicated);
using ProfileScopeFn = void (*)(void* profile, const char* name, int detail, const char* group, bool assertAccounted, int flags);
using ProfileExitFn = void (*)(void* profile);
using StateChangeFn = void (*)(void* engine, int newState);

// Everything the stages call, resolved once at install.
struct EngineCalls
{
    unsigned char* base;
    unsigned char* engine;                 // the CEngine object, from the first frame
    double (*now)();
    FilterTimeFn filterTime;
    FrameTimeFn endProfileFrame, hostState;
    DeviceFrameCallFn deviceFrameCall;
    MarkFn markProfileFrame;
    EtwMarkFn etwRenderFrameMark;
    ProfileScopeFn profileEnter;
    ProfileExitFn profileExit;
    void* profile;
    bool inProfiledScope;                  // between BeginFrame and the end of RunStages
};

EngineCalls g_calls;
FrameFn g_original;                        // trampoline: the frame as the engine ships it
unsigned char* g_site;                     // where the hook sits, null when not installed
const G64Core* g_core;
Pacer* g_pacer;
FrameJobs* g_jobs;
IdleWindow* g_idle;
FrameLoop* g_loop;
alignas(Pacer) unsigned char g_pacerStorage[sizeof(Pacer)];
alignas(FrameJobs) unsigned char g_jobsStorage[sizeof(FrameJobs)];
alignas(IdleWindow) unsigned char g_idleStorage[sizeof(IdleWindow)];
alignas(FrameLoop) unsigned char g_loopStorage[sizeof(FrameLoop)];
HANDLE g_timer;
void (*g_partObserver)(FramePart part, bool begins);   // game thread
uint64_t g_engineFrames;                   // frames left to the engine's own function
std::atomic<unsigned long> g_frameThread;  // the Windows id of the thread that runs CEngine::Frame

// The wait on a high-resolution timer, so the sleep ends when asked (Sleep rounds up to the
// system tick). Falls back to Sleep where the timer is unavailable.
void SleepMs(unsigned ms)
{
    if (g_timer)
    {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>(ms) * 10000;
        if (SetWaitableTimer(g_timer, &due, 0, nullptr, nullptr, FALSE) && WaitForSingleObject(g_timer, INFINITE) == WAIT_OBJECT_0) return;
    }
    Sleep(ms);
}

void Part(FramePart part, bool begins) { if (g_partObserver) g_partObserver(part, begins); }

double StagesNow(void*) { return g_calls.now(); }
bool StagesFrameDue(void*, float frameTime) { return g_calls.filterTime(g_calls.engine, frameTime); }
float StagesNegativeFrameTime(void*) { return static_cast<float>(*reinterpret_cast<double*>(g_calls.base + RvaNegativeFrameTime)); }

// CEngine::Frame after the limiter, up to the host frame: the engine's profiler frame end, the
// device call, the profiler mark, the ETW mark; then its "CEngine::Frame" profiler scope opens.
void StagesBeginFrame(void*, float frameTime)
{
    EngineCalls& c = g_calls;
    Part(FramePart::Start, true);
    c.endProfileFrame(frameTime);
    c.deviceFrameCall(0);
    Part(FramePart::Start, false);      // before the mark: the profiler drops a scope that spans two frames
    c.markProfileFrame();
    c.etwRenderFrameMark(0);
    c.inProfiledScope = *reinterpret_cast<int*>(static_cast<unsigned char*>(c.profile) + OffProfileDepth) != 0;
    if (c.inProfiledScope)
        c.profileEnter(c.profile, reinterpret_cast<const char*>(c.base + RvaScopeName), 0, reinterpret_cast<const char*>(c.base + RvaScopeGroup), false, 4);
}

// The host frame while the engine is running (states 1 to 3), then a pending state change, as
// CEngine::Frame does it; the render thread has finished the previous frame once the host frame
// returns, because the material system's end of frame waits for it.
void StagesRunStages(void*, uint64_t frame, float frameTime)
{
    EngineCalls& c = g_calls;
    auto* state = reinterpret_cast<int*>(c.engine + OffState);
    const bool team = G64HasTeam(g_core);
    if (team) g_core->TeamFrameBegin();
    if (*state >= 1 && *state <= 3) c.hostState(frameTime);
    const int next = *reinterpret_cast<int*>(c.engine + OffNextState);   // the host frame may have asked for a change
    if (next != *state)
    {
        *state = next;
        if (next == 2 || next == 3)
            reinterpret_cast<StateChangeFn>((*reinterpret_cast<void***>(c.engine))[SlotStateChange])(c.engine, next == 2 ? 1 : 2);
    }
    if (team) g_core->TeamFrameEnd();
    if (c.inProfiledScope) c.profileExit(c.profile);
    g_pacer->RenderDone(frame - 1);
}

void StagesPart(void*, FramePart part, bool begins) { Part(part, begins); }

// The hook's target, for every call of CEngine::Frame. The dedicated server keeps its own limiter.
void EngineFrame(void* engine)
{
    g_frameThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    if (!g_loop || *(g_calls.base + RvaDedicated)) { g_original(engine); return; }
    const auto gate = *reinterpret_cast<const unsigned char* const*>(g_calls.base + RvaFsDiagnosticGate);
    if (FileSystemDiagnosticOn(gate)) { g_engineFrames++; g_original(engine); return; }
    g_calls.engine = static_cast<unsigned char*>(engine);
    Part(FramePart::BetweenFrames, false);
    g_loop->Run(*reinterpret_cast<Clock*>(g_calls.engine + OffClock));
    Part(FramePart::BetweenFrames, true);
}

template <typename Fn> Fn Resolve(unsigned char* base, size_t rva) { return reinterpret_cast<Fn>(base + rva); }
template <typename Fn> Fn ImportAt(unsigned char* base, size_t rva) { return reinterpret_cast<Fn>(*reinterpret_cast<void**>(base + rva)); }
}   // namespace

const char* CheckSites(const unsigned char* engine)
{
    if (!engine) return "engine.dll not loaded";
    if (!memcmp(engine + RvaFrame, "\xE9", 1)) return "CEngine::Frame is already hooked";
    if (memcmp(engine + RvaFrame, FrameHead, sizeof FrameHead) || enginepatch::Fnv1a(engine + RvaFrame, FrameSize) != FrameHash)
        return "CEngine::Frame differs from the known build";
    for (const enginepatch::FunctionSite& f : Callees)
        if (!enginepatch::MatchesBuild(engine, f)) return "a function CEngine::Frame calls differs from the known build";
    if (ReadFloat(engine + RvaSlackFloat) != LimiterSlackMs || ReadFloat(engine + RvaThousandFloat) != 1000.0f)
        return "the limiter's constants differ from the known build";
    if (memcmp(engine + RvaGateName, GateName, sizeof GateName)) return "the file system diagnostic's gate is not the known convar";
    return nullptr;
}

const char* Install(unsigned char* engine, const G64Core* core, const IdleWork& idle)
{
    if (g_site) return "already installed";
    if (const char* why = CheckSites(engine)) return why;
    for (size_t slot : { RvaPlatFloatTime, RvaEtwRenderFrameMark, RvaProfile, RvaProfileEnter, RvaProfileExit })
        if (!*reinterpret_cast<void**>(engine + slot)) return "an engine import is not resolved";
    const auto* parent = *reinterpret_cast<const unsigned char* const*>(engine + RvaFsDiagnosticGate);   // null until the static convar is constructed
    if (parent && parent != engine + RvaGateConVar) return "the file system diagnostic's gate does not point to its convar";
    unsigned char* block = enginepatch::AllocateNear(engine, 64);
    if (!block) return "no memory near engine.dll";

    g_core = core;
    g_calls = {};
    g_calls.base = engine;
    g_calls.now = ImportAt<double (*)()>(engine, RvaPlatFloatTime);
    g_calls.filterTime = Resolve<FilterTimeFn>(engine, RvaFilterTime);
    g_calls.endProfileFrame = Resolve<FrameTimeFn>(engine, RvaEndProfileFrame);
    g_calls.hostState = Resolve<FrameTimeFn>(engine, RvaHostState);
    g_calls.deviceFrameCall = Resolve<DeviceFrameCallFn>(engine, RvaDeviceFrameCall);
    g_calls.markProfileFrame = Resolve<MarkFn>(engine, RvaMarkProfileFrame);
    g_calls.etwRenderFrameMark = ImportAt<EtwMarkFn>(engine, RvaEtwRenderFrameMark);
    g_calls.profileEnter = ImportAt<ProfileScopeFn>(engine, RvaProfileEnter);
    g_calls.profileExit = ImportAt<ProfileExitFn>(engine, RvaProfileExit);
    g_calls.profile = *reinterpret_cast<void**>(engine + RvaProfile);

    if (!g_timer) g_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const Stages stages{ nullptr, StagesNow, StagesFrameDue, StagesNegativeFrameTime, StagesBeginFrame, StagesRunStages, StagesPart };
    g_pacer = new (g_pacerStorage) Pacer();      // a fresh one: Remove closed the last
    g_jobs = new (g_jobsStorage) FrameJobs(*core);
    g_idle = new (g_idleStorage) IdleWindow(*core, idle, SleepMs);
    g_loop = new (g_loopStorage) FrameLoop(stages, *g_pacer, *g_idle, *g_jobs);

    // trampoline: the replaced instruction, then back into the function after it
    unsigned char* stub = block;
    unsigned char* trampoline = block + 16;
    enginepatch::WriteAbsoluteJump(stub, reinterpret_cast<const void*>(&EngineFrame));
    memcpy(trampoline, FrameHead, sizeof FrameHead);
    enginepatch::WriteAbsoluteJump(trampoline + sizeof FrameHead, engine + RvaFrameAfterHead);
    g_original = reinterpret_cast<FrameFn>(trampoline);

    unsigned char jmp[5] = { 0xE9 };
    const int rel = static_cast<int>(stub - (engine + RvaFrame + sizeof jmp));
    memcpy(jmp + 1, &rel, sizeof rel);
    if (!enginepatch::WriteCode(engine + RvaFrame, jmp, sizeof jmp))
    {
        g_loop = nullptr;
        VirtualFree(block, 0, MEM_RELEASE);     // nothing jumps to it yet
        return "could not write the hook";
    }
    g_site = engine + RvaFrame;
    return nullptr;
}

void Remove()
{
    if (!g_site) return;
    enginepatch::WriteCode(g_site, FrameHead, sizeof FrameHead);
    g_site = nullptr;
    if (g_loop) g_loop->Shutdown();
    // the stub block stays: a thread may be inside EngineFrame or the trampoline
}

unsigned long FrameThreadId() { return g_frameThread.load(std::memory_order_relaxed); }

Stats ReadStats()
{
    if (!g_pacer) return { 0, 0, 0, 0, g_engineFrames };
    return { g_pacer->Started(), g_idle->Waits(), g_idle->Offers(), g_pacer->Stalls(), g_engineFrames };
}

void SetPartObserver(void (*part)(FramePart part, bool begins)) { g_partObserver = part; }

IdleWindow* Idle() { return g_site ? g_idle : nullptr; }
}
