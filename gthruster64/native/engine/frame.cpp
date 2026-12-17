// engine.dll side of the frame loop (frame.h): the byte checks, the hook on CEngine::Frame and the
// Stages that call the engine's own functions. Layout and addresses: docs/engine-frame.md.
#include "frame.h"
#include <windows.h>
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
constexpr size_t RvaDedicated = 0x821958, RvaNegativeFrameTime = 0x8ACFF8;
constexpr size_t RvaPlatFloatTime = 0x398CB0, RvaEtwRenderFrameMark = 0x3989D0, RvaProfile = 0x398C58,
                 RvaProfileEnter = 0x398C68, RvaProfileExit = 0x398C60;
constexpr size_t RvaScopeName = 0x3F1758, RvaScopeGroup = 0x3F1748, RvaSlackFloat = 0x3F1768, RvaThousandFloat = 0x39EA5C;
constexpr size_t OffClock = 0x18, OffState = 0xC, OffNextState = 0x10, SlotStateChange = 0x48 / 8, OffProfileDepth = 0x100C;
constexpr uint64_t FrameHash = 0x488F31EDFDBE8547;        // FNV-1a over the Frame function's 488h bytes

struct Prologue { size_t rva; unsigned char bytes[16]; };
const Prologue Callees[] = {
    { RvaFilterTime,       { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x60, 0x80, 0x3D, 0xCB, 0x5C, 0x5F, 0x00, 0x00, 0x48, 0x8B, 0xD9 } },
    { RvaEndProfileFrame,  { 0x41, 0x56, 0x48, 0x83, 0xEC, 0x70, 0x48, 0x8B, 0x05, 0xA3, 0xA6, 0xB6, 0x00, 0x45, 0x33, 0xF6 } },
    { RvaDeviceFrameCall,  { 0x8B, 0xD1, 0x48, 0x8B, 0x0D, 0x57, 0x4B, 0x59, 0x00, 0x48, 0x85, 0xC9, 0x74, 0x0A, 0x48, 0x8B } },
    { RvaMarkProfileFrame, { 0x48, 0x83, 0xEC, 0x38, 0x48, 0x8B, 0x05, 0xDD, 0x5E, 0x16, 0x00, 0x83, 0xB8, 0x0C, 0x10, 0x00 } },
    { RvaHostState,        { 0x0F, 0x28, 0xC8, 0x48, 0x8D, 0x0D, 0xC6, 0x33, 0x6D, 0x00, 0xE9, 0xD1, 0xF9, 0xFF, 0xFF, 0xCC } },
};
const unsigned char FrameHead[5] = { 0x48, 0x89, 0x5C, 0x24, 0x20 };   // mov [rsp+20h],rbx

uint64_t Fnv1a(const unsigned char* p, size_t n)
{
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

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
Pacer g_pacer;
FrameJobs* g_jobs;
IdleWindow* g_idle;
FrameLoop* g_loop;
alignas(FrameJobs) unsigned char g_jobsStorage[sizeof(FrameJobs)];
alignas(IdleWindow) unsigned char g_idleStorage[sizeof(IdleWindow)];
alignas(FrameLoop) unsigned char g_loopStorage[sizeof(FrameLoop)];
HANDLE g_timer;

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

double StagesNow(void*) { return g_calls.now(); }
bool StagesFrameDue(void*, float frameTime) { return g_calls.filterTime(g_calls.engine, frameTime); }
float StagesNegativeFrameTime(void*) { return static_cast<float>(*reinterpret_cast<double*>(g_calls.base + RvaNegativeFrameTime)); }

// CEngine::Frame after the limiter, up to the host frame: the engine's profiler frame end, the
// device call, the profiler mark, the ETW mark; then its "CEngine::Frame" profiler scope opens.
void StagesBeginFrame(void*, float frameTime)
{
    EngineCalls& c = g_calls;
    c.endProfileFrame(frameTime);
    c.deviceFrameCall(0);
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
    if (*state >= 1 && *state <= 3) c.hostState(frameTime);
    const int next = *reinterpret_cast<int*>(c.engine + OffNextState);   // the host frame may have asked for a change
    if (next != *state)
    {
        *state = next;
        if (next == 2 || next == 3)
            reinterpret_cast<StateChangeFn>((*reinterpret_cast<void***>(c.engine))[SlotStateChange])(c.engine, next == 2 ? 1 : 2);
    }
    if (c.inProfiledScope) c.profileExit(c.profile);
    g_pacer.RenderDone(frame - 1);
}

// The hook's target, for every call of CEngine::Frame. The dedicated server keeps its own limiter.
void EngineFrame(void* engine)
{
    if (!g_loop || *(g_calls.base + RvaDedicated)) { g_original(engine); return; }
    g_calls.engine = static_cast<unsigned char*>(engine);
    g_loop->Run(*reinterpret_cast<Clock*>(g_calls.engine + OffClock));
}

// A block within 2 GB of the module for the jump stub and the trampoline.
unsigned char* AllocateNear(const unsigned char* module)
{
    const uintptr_t home = reinterpret_cast<uintptr_t>(module) & ~uintptr_t(0xFFFF);
    for (uintptr_t d = 0x10000; d < 0x70000000; d += 0x10000)
    {
        void* p = VirtualAlloc(reinterpret_cast<void*>(home - d), 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (p) return static_cast<unsigned char*>(p);
    }
    return nullptr;
}

// jmp [rip+0] followed by the 8-byte target.
void WriteAbsoluteJump(unsigned char* at, const void* target)
{
    static const unsigned char op[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
    memcpy(at, op, sizeof op);
    memcpy(at + sizeof op, &target, sizeof target);
}

bool WriteCode(unsigned char* at, const void* bytes, size_t n)
{
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

template <typename Fn> Fn Resolve(unsigned char* base, size_t rva) { return reinterpret_cast<Fn>(base + rva); }
template <typename Fn> Fn ImportAt(unsigned char* base, size_t rva) { return reinterpret_cast<Fn>(*reinterpret_cast<void**>(base + rva)); }
}   // namespace

const char* CheckSites(const unsigned char* engine)
{
    if (!engine) return "engine.dll not loaded";
    if (!memcmp(engine + RvaFrame, "\xE9", 1)) return "CEngine::Frame is already hooked";
    if (memcmp(engine + RvaFrame, FrameHead, sizeof FrameHead) || Fnv1a(engine + RvaFrame, FrameSize) != FrameHash)
        return "CEngine::Frame differs from the known build";
    for (const Prologue& p : Callees)
        if (memcmp(engine + p.rva, p.bytes, sizeof p.bytes)) return "a function CEngine::Frame calls differs from the known build";
    if (ReadFloat(engine + RvaSlackFloat) != LimiterSlackMs || ReadFloat(engine + RvaThousandFloat) != 1000.0f)
        return "the limiter's constants differ from the known build";
    return nullptr;
}

const char* Install(unsigned char* engine, const G64Core* core, const IdleWork& idle)
{
    if (g_site) return "already installed";
    if (const char* why = CheckSites(engine)) return why;
    for (size_t slot : { RvaPlatFloatTime, RvaEtwRenderFrameMark, RvaProfile, RvaProfileEnter, RvaProfileExit })
        if (!*reinterpret_cast<void**>(engine + slot)) return "an engine import is not resolved";
    unsigned char* block = AllocateNear(engine);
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
    const Stages stages{ nullptr, StagesNow, StagesFrameDue, StagesNegativeFrameTime, StagesBeginFrame, StagesRunStages };
    g_jobs = new (g_jobsStorage) FrameJobs(*core);
    g_idle = new (g_idleStorage) IdleWindow(*core, idle, SleepMs);
    g_loop = new (g_loopStorage) FrameLoop(stages, g_pacer, *g_idle, *g_jobs);

    // trampoline: the replaced instruction, then back into the function after it
    unsigned char* stub = block;
    unsigned char* trampoline = block + 16;
    WriteAbsoluteJump(stub, reinterpret_cast<const void*>(&EngineFrame));
    memcpy(trampoline, FrameHead, sizeof FrameHead);
    WriteAbsoluteJump(trampoline + sizeof FrameHead, engine + RvaFrameAfterHead);
    g_original = reinterpret_cast<FrameFn>(trampoline);

    unsigned char jmp[5] = { 0xE9 };
    const int rel = static_cast<int>(stub - (engine + RvaFrame + sizeof jmp));
    memcpy(jmp + 1, &rel, sizeof rel);
    if (!WriteCode(engine + RvaFrame, jmp, sizeof jmp)) { g_loop = nullptr; return "could not write the hook"; }
    g_site = engine + RvaFrame;
    return nullptr;
}

void Remove()
{
    if (!g_site) return;
    WriteCode(g_site, FrameHead, sizeof FrameHead);
    g_site = nullptr;
    if (g_loop) g_loop->Shutdown();
    // the stub block stays: a thread may be inside EngineFrame or the trampoline
}

Stats ReadStats()
{
    return { g_pacer.Started(), g_idle ? g_idle->Waits() : 0, g_idle ? g_idle->Offers() : 0, g_pacer.Stalls() };
}
}
