// What recording a session costs, all of it at once and without the game:
//   costtest.exe <empty folder> [seconds per round] [steps of the script per call] [1: a table in every step]
// A game thread with frames of about 3 ms (900 profiler scopes, 150 calls into a real script on the new VM, which calls a C function
// some 2,000 times a frame) and a render thread beside it do the same work with and without the recording, in turns. While it is
// on, everything runs that runs in the game: the profiler's notes and their worker, the session recorder with its sampler and the
// module's way of reading a stack, the Lua cost recorder, the render thread's record per Present. One frame in a hundred takes three
// times as long, so that its scopes, stacks and Lua rows are taken too.
//
// Compared are the processor cycles of the two threads themselves, which other programs do not add to, plus the time the game thread
// stood still for its stacks, measured around each stop. Not in it: reading the engine's figures (EngineProbe), which needs the engine.
#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>
#include "../luacost.h"
#include "../luavm.h"
#include "../obj/luajit/src/lj_gmodapi.h"
#include "../render/present_records.h"
#include "../vprofrec.h"
#include "frametree.h"
#include "recorder.h"
#include "stop.h"

namespace
{
constexpr int ScopesPerFrame = 900, LuaCallsPerFrame = 150, SlowEvery = 100, SlowTimes = 3;
enum class Parts { None, AllButLua, All };
constexpr double FrameMs = 3, RenderMs = 2.5;
// The middle round's cost of everything above, the Lua cost recorder included, in % of the game thread's 3 ms frame, 1.2 ms of which
// are Lua. With a script that called no C function it was 1.7 to 2.4 %, 0.1 to 1.0 of them for the Lua cost recorder; every call of
// a C function adds a few instructions on its way. The limit is about twice that: it leaves room for those calls and for another
// processor, and over it something became much more expensive.
constexpr double MostOnGameThread = 5, MostOnRenderThread = 1;

double g_ticksPerMs;
lua_State* g_client;
int g_itemsPerCall = 1500;       // so that a third of a frame is Lua, as on servers full of addons
session::Recorder* g_recorder;
g64render::PresentRecords g_presents;

lua_State* StateOf(luacost::Realm realm) { return realm == luacost::Realm::Client ? g_client : nullptr; }

double MeasureTicksPerMs()
{
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    const uint64_t begun = __rdtsc();
    Sleep(300);
    QueryPerformanceCounter(&b);
    return double(__rdtsc() - begun) / (double(b.QuadPart - a.QuadPart) * 1000 / double(f.QuadPart));
}

volatile uint64_t g_sink;
__declspec(noinline) void Work(uint64_t steps)
{
    uint64_t x = g_sink;
    for (uint64_t i = 0; i < steps; i++) x = x * 6364136223846793005ull + i;
    g_sink = x;
}
double StepsPerMs()
{
    double best = 0;
    for (int i = 0; i < 20; i++)
    {
        constexpr uint64_t Steps = 1000000;
        const uint64_t begun = __rdtsc();
        Work(Steps);
        best = (std::max)(best, double(Steps) / (double(__rdtsc() - begun) / g_ticksPerMs));
    }
    return best;
}

uint64_t CyclesOf(HANDLE thread)
{
    ULONG64 cycles = 0;
    QueryThreadCycleTime(thread, &cycles);
    return cycles;
}

// A table in every hundredth step: some 200 KB a frame. With one in every step the Lua cost recorder costs several times as much.
// A call of a C function in every hundredth step as well, some 2,000 a frame: while the recorder is on, each goes through its
// own way into C functions, which is part of what it costs.
constexpr char Script[] = R"(
local every = ...
local t = {}
local small = Small
local function item(i) t[i % 32] = i % every == 0 and { i, i * 2 } or i return #t end
function Hook(n) local s = 0 for i = 1, n do s = s + item(i) if i % 100 == 0 then s = s + small(i) end end return s end
)";
int Small(lua_State* L)
{
    lua_pushinteger(L, lua_tointeger(L, 1) & 7);
    return 1;
}
// The function is fetched as the engine fetches the ones it calls: by name or with the name on the stack, and while the recorder
// is on through what it lays over those two.
__declspec(noinline) void CallHook(bool recorded)
{
    static uint32_t calls = 0;
    if (++calls & 1)
    {
        if (recorded) gmod_cost_getfield(g_client, LUA_GLOBALSINDEX, "Hook");
        else lua_getfield(g_client, LUA_GLOBALSINDEX, "Hook");
    }
    else
    {
        lua_pushstring(g_client, "Hook");
        if (recorded) gmod_cost_rawget(g_client, LUA_GLOBALSINDEX);
        else lua_rawget(g_client, LUA_GLOBALSINDEX);
    }
    lua_pushinteger(g_client, g_itemsPerCall);
    if (recorded) luacost::Pcall(g_client, 1, 0, 0, _AddressOfReturnAddress());
    else lua_pcall(g_client, 1, 0, 0);
}

void PassFrameMark(uint32_t number)
{
    using namespace vprofrec;
    const uint64_t now = __rdtsc();
    g_w.ring[g_w.at++ & (RingSize - 1)] = now | WordFrame;
    Publish();
    session::EndOfFrame(*g_recorder, number, now);
}

void PlayFrame(uint32_t number, Parts parts, uint64_t stepsPerScope)
{
    const bool recorded = parts != Parts::None;
    static constexpr const char* names[] = { "_Host_RunFrame_Input", "CViewRender::Render", "DrawWorld", "C_BaseAnimating::DrawModel", "CEngineVGui::Paint", "CStaticProp::DrawModel",
        "BuildWorldRenderLists", "Client SimulateEntities", "CNewParticleEffect::DrawModel" };
    const uint64_t steps = stepsPerScope * (number % SlowEvery == 0 ? SlowTimes : 1);
    constexpr int InOne = 9, LuaEvery = ScopesPerFrame / LuaCallsPerFrame;
    for (int s = 0; s < ScopesPerFrame; s++)
    {
        // nine scopes inside a tenth, as deep as the engine's usually are
        if (s % InOne == 0 && recorded) vprofrec::OwnEnter("CEngine::Frame");
        if (recorded) vprofrec::OwnEnter(names[s % std::size(names)]);
        Work(steps);
        if (s % LuaEvery == 0) CallHook(parts == Parts::All);
        if (recorded) vprofrec::OwnExit();
        if (s % InOne == InOne - 1 && recorded) vprofrec::OwnExit();
    }
    if (recorded) PassFrameMark(number);
}

struct Cost { double game, render, gameHeld; uint32_t frames, presents; };

int StackOf(void* thread, uint64_t* out, int capacity, uint64_t* stoppedTicks)
{
    static session::StoppedStack stack;
    return stack.Take(thread, reinterpret_cast<DWORD64*>(out), capacity, *stoppedTicks);
}
void Quiet(const char*, ...) {}

// Cycles per frame of both threads.
Cost Play(Parts parts, double seconds, uint64_t stepsPerScope, uint64_t renderSteps, const std::wstring& folder)
{
    const bool recorded = parts != Parts::None;
    session::RecorderPtr recorder;
    if (recorded)
    {
        if (parts == Parts::All) luacost::Start();
        session::Settings s;
        s.folder = folder;
        s.info = "version=test\n";
        s.ticksPerMs = g_ticksPerMs;
        s.game.totals = [](session::FrameTotals& t) { t = {}; };
        s.game.state = [](char (&map)[64]) { strcpy_s(map, "gm_cost"); return session::PlayState::Playing; };
        s.game.surroundings = [](session::Surroundings&) {};
        if (parts == Parts::All) s.lua = { luacost::EndFrame, luacost::FrameRows, luacost::Snapshot, luacost::Generation };
        s.stackOf = StackOf;
        s.log = Quiet;
        recorder = session::StartRecorder(s);
        g_recorder = recorder.get();
        session::SetRenderer(*recorder, { [](G64PresentRecord* out, uint32_t n, uint64_t* dropped) { return g_presents.take(out, n, dropped); },
                                          [](G64GpuPasses* out) { return g_presents.gpuPasses(out); } });
        vprofrec::g_observer = { session::ClassifyScope,
            [](uint32_t number, uint64_t ticks, const vprofrec::Node* last)
            {
                session::TreeOfFrame(*g_recorder, session::StagesOf(number, ticks, last));
                if (ticks < session::SlowFromTicks(*g_recorder)) return;
                static session::ScopeTime scopes[session::MaxScopesOfFrame];
                session::ScopesOfFrame(*g_recorder, number, scopes, session::ScopesOf(number, ticks, last, scopes));
            },
            nullptr, [] { return session::NextMoment(*g_recorder); },
            [](uint64_t moment, const vprofrec::Node* open) { const auto scope = session::OpenScopeOf(open); session::ScopeAt(*g_recorder, moment, scope.name, scope.stage); } };
        vprofrec::StartWorker(g_ticksPerMs);
        vprofrec::g_w.own = 1;
    }

    std::atomic<bool> stop{ false };
    Cost cost{};
    std::thread render([&]
    {
        const uint64_t before = CyclesOf(GetCurrentThread());
        G64PresentTotals totals{};
        totals.gpuFrequency = 1000000;
        while (!stop.load(std::memory_order_relaxed))
        {
            Work(renderSteps);
            totals.presents++; totals.draws += 1200; totals.gpuFrames++; totals.gpu += 2400;
            if (recorded) g_presents.write(totals, { totals.presents, 0, true, 0 }, [](G64GpuPasses* out) { out->count = 1; out->names[0] = "world"; out->ms[0] += 2; out->frames += 1; });
            cost.presents++;
        }
        cost.render = double(CyclesOf(GetCurrentThread()) - before) / cost.presents;
    });
    const uint64_t before = CyclesOf(GetCurrentThread()), end = __rdtsc() + uint64_t(seconds * 1000 * g_ticksPerMs);
    while (__rdtsc() < end) PlayFrame(++cost.frames, parts, stepsPerScope);
    cost.game = double(CyclesOf(GetCurrentThread()) - before) / cost.frames;
    stop = true;
    render.join();
    if (recorded)
    {
        vprofrec::StopWorker();
        vprofrec::g_observer = {};
        cost.gameHeld = double(session::StoppedTicks(*recorder)) / cost.frames;
        g_recorder = nullptr;
        recorder.reset();
        if (parts == Parts::All) luacost::Stop();
    }
    return cost;
}

double Middle(std::vector<double> v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; }
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) { printf("costtest.exe <empty folder> [seconds per round] [steps per call] [1]\n"); return 2; }
    const std::wstring folder = std::wstring(argv[1]) + L"\\";
    const double seconds = argc > 2 ? _wtof(argv[2]) : 1.5;
    if (argc > 3) g_itemsPerCall = _wtoi(argv[3]);
    const int stepsPerTable = argc > 4 && _wtoi(argv[4]) == 1 ? 1 : 100;
    g_ticksPerMs = MeasureTicksPerMs();
    g_client = luaL_newstate();
    luaL_openlibs(g_client);
    lua_register(g_client, "Small", Small);
    if (luaL_loadbuffer(g_client, Script, sizeof Script - 1, "@addons/cost/lua/cost.lua")) { printf("FAIL: the script does not load\n"); return 1; }
    lua_pushinteger(g_client, stepsPerTable);
    if (lua_pcall(g_client, 1, 0, 0)) { printf("FAIL: the script does not run\n"); return 1; }
    luacost::SetStates(StateOf);

    const double stepsPerMs = StepsPerMs();
    const uint64_t begun = __rdtsc();
    constexpr int CallsTimed = 20000;
    for (int i = 0; i < CallsTimed; i++) CallHook(false);
    const double luaMs = double(__rdtsc() - begun) / g_ticksPerMs / CallsTimed * LuaCallsPerFrame;
    const auto perScope = uint64_t((std::max)(0.1, FrameMs - luaMs) / ScopesPerFrame * stepsPerMs);

    constexpr int Rounds = 21;
    std::vector<double> game, withoutLua, render, held;
    for (int r = 0; r < Rounds; r++)
    {
        const auto play = [&](Parts parts) { return Play(parts, seconds, perScope, uint64_t(RenderMs * stepsPerMs), folder); };
        const Cost off = play(Parts::None), most = play(Parts::AllButLua), on = play(Parts::All);
        game.push_back((on.game - off.game) / off.game * 100);
        withoutLua.push_back((most.game - off.game) / off.game * 100);
        held.push_back(on.gameHeld / off.game * 100);
        render.push_back((on.render - off.render) / off.render * 100);
        printf("        round %d: game thread %+.2f %% (%+.2f %% without the Lua cost recorder), held for its stack %.2f %%, render thread %+.2f %% (%u frames of %.2f ms, %.2f of them Lua)\n", r + 1, game.back(), withoutLua.back(), held.back(), render.back(),
               on.frames, off.game / g_ticksPerMs, luaMs);
    }
    lua_close(g_client);
    const double total = Middle(game) + Middle(held);
    printf("        middle round: game thread %.2f %% (%.2f %% without the Lua cost recorder) + held %.2f %% = %.2f %%; render thread %.2f %%\n", Middle(game), Middle(withoutLua), Middle(held), total, Middle(render));
    const bool ok = total < MostOnGameThread && Middle(render) < MostOnRenderThread;
    printf("%s  recording costs under %.0f %% of the game thread's frame and under %.0f %% of the render thread's\n", ok ? "PASS" : "FAIL", MostOnGameThread, MostOnRenderThread);
    return ok ? 0 : 1;
}
