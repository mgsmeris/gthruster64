// Makes a session file with the figures of a busy role-play server, to look at the report without the game:
//   sessionexample.exe <empty folder> <game folder> [seconds]
// The recorder, the profiler's worker, the sampler and the marker are the real ones, in real time; the game is made up: each part of a
// frame spins for as long as such a part takes, the render thread's records and the Lua rows are written to fit, and a sampled stack is
// one that part would show. engine.dll and client.dll are only mapped from the game folder, so that their addresses can be named.
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "../vprofrec.h"
#include "frametree.h"
#include "recorder.h"

namespace
{
double g_ticksPerMs;
session::Recorder* g_recorder;
std::mt19937 g_random(7);

double Around(double ms, double spread = 0.12) { return ms * std::lognormal_distribution<double>(0, spread)(g_random); }
bool Chance(double each) { return std::uniform_real_distribution<double>(0, 1)(g_random) < each; }
uint64_t Ticks(double ms) { return uint64_t(ms * g_ticksPerMs); }
void Spin(double ms) { for (const uint64_t end = __rdtsc() + Ticks(ms); __rdtsc() < end;) _mm_pause(); }

// ---- what the sampler sees

struct Code { bool client; uint32_t rva; };
std::atomic<const std::vector<Code>*> g_inside{ nullptr };      // of the part the game thread is in, innermost first
uint64_t g_engine, g_client;
unsigned long g_gameThread;

int StackOf(void* thread, uint64_t* out, int capacity, uint64_t* stoppedTicks)
{
    *stoppedTicks = 0;      // the stacks are made up: nobody is stopped for them
    static const std::vector<Code> frame = { { false, 0x1CC9A4 }, { false, 0x1CAB91 }, { false, 0x1DD6B2 }, { false, 0x22C31A } }, idle = { { false, 0x101F20 } };
    const std::vector<Code>* const inside = GetThreadId(thread) == g_gameThread ? g_inside.load() : &idle;
    int n = 0;
    for (const std::vector<Code>* part : { inside, &frame })
        if (part) for (const Code& c : *part) if (n < capacity) out[n++] = (c.client ? g_client : g_engine) + c.rva;
    return n;
}

struct Part
{
    explicit Part(const char* scope, const std::vector<Code>* code = nullptr) : before_(g_inside.load()), open_(vprofrec::OwnEnter(scope)) { if (code) g_inside = code; }
    ~Part() { if (open_) vprofrec::OwnExit(); g_inside = before_; }
    Part(const Part&) = delete;
    Part& operator=(const Part&) = delete;

private:
    const std::vector<Code>* const before_;
    const bool open_;
};

// ---- Lua: rows that share out the time the frame spent in it

struct Script { luacost::Kind kind; const char *name, *source; int line; double share, own; uint32_t calls; };
const Script Scripts[] = {
    { luacost::Kind::Hook, "HUDPaint", "", 0, 0.46, 0.02, 1 }, { luacost::Kind::Hook, "Think", "", 0, 0.24, 0.02, 1 },
    { luacost::Kind::Hook, "PostDrawTranslucentRenderables", "", 0, 0.18, 0.02, 2 }, { luacost::Kind::NetMessage, "rp_inventory_sync", "@addons/rp_inventory/lua/inventory/cl_sync.lua", 41, 0.04, 0.04, 0 },
    { luacost::Kind::Function, "", "@addons/rp_hud/lua/autorun/client/cl_hud.lua", 212, 0.2, 0.14, 0 }, { luacost::Kind::Function, "", "@addons/rp_hud/lua/autorun/client/cl_hud.lua", 88, 0.1, 0.09, 0 },
    { luacost::Kind::Function, "", "@addons/overhead_names/lua/autorun/client/names.lua", 17, 0.18, 0.12, 0 }, { luacost::Kind::Function, "", "@addons/rp_doors/lua/doors/cl_doors.lua", 140, 0.12, 0.08, 0 },
    { luacost::Kind::Function, "", "@lua/includes/modules/hook.lua", 85, 0.9, 0.03, 0 }, { luacost::Kind::CFunction, "surface.DrawText", "", 0, 0.09, 0.09, 74 },
    { luacost::Kind::CFunction, "ents.FindInSphere", "", 0, 0.08, 0.08, 6 }, { luacost::Kind::CFunction, "util.TraceLine", "", 0, 0.05, 0.05, 31 }, { luacost::Kind::Collector, "", "", 0, 0, 0, 0 } };
constexpr size_t SlowScript = 7, CollectorRow = std::size(Scripts) - 1;
struct LuaSoFar { uint64_t calls, inclusive, exclusive, worst, samples, bytes; } g_lua[std::size(Scripts)], g_luaOfFrame[std::size(Scripts)];

uint32_t Rows(const LuaSoFar (&from)[std::size(Scripts)], luacost::Row* out, uint32_t capacity)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < std::size(Scripts) && n < capacity; i++)
    {
        const Script& s = Scripts[i];
        const bool counted = s.calls != 0;
        if (from[i].inclusive) out[n++] = { s.name, s.source, s.line, i + 1, s.kind, luacost::Realm::Client, counted, 0, uint32_t(counted ? 0 : from[i].samples), counted ? from[i].calls : 0,
                                            from[i].inclusive, from[i].exclusive, counted ? from[i].worst : 0, 0, from[i].bytes };
    }
    std::sort(out, out + n, [](const luacost::Row& a, const luacost::Row& b) { return a.exclusiveNs > b.exclusiveNs; });
    return n;
}
void ShareOutLua(double luaMs, double slowMs, double gcMs)
{
    for (size_t i = 0; i < std::size(Scripts); i++)
    {
        const Script& s = Scripts[i];
        const double extra = i == SlowScript || s.kind == luacost::Kind::Hook && i == 1 ? slowMs : 0, gc = i == CollectorRow ? gcMs : 0;
        const LuaSoFar f = { s.calls, uint64_t((luaMs * s.share + extra + gc) * 1e6), uint64_t((luaMs * s.own + (i == SlowScript ? extra : 0) + gc) * 1e6),
                             uint64_t((luaMs * s.share + extra) * 1e6), uint64_t(luaMs * s.share / 2 + extra / 2 + 0.5), uint64_t(luaMs * s.own * 40000) };
        g_luaOfFrame[i] = f;
        LuaSoFar& all = g_lua[i];
        all = { all.calls + f.calls, all.inclusive + f.inclusive, all.exclusive + f.exclusive, (std::max)(all.worst, f.worst), all.samples + f.samples, all.bytes + f.bytes };
    }
}

// ---- the game

session::FrameTotals g_totals{};
session::PlayState g_state = session::PlayState::Loading;
double g_seconds;       // played
std::vector<G64PresentRecord> g_presents;
G64GpuPasses g_passes{ 5, { "world", "models", "shadows", "translucents", "interface" }, {}, 0 };
SRWLOCK g_lock = SRWLOCK_INIT;

uint32_t TakePresents(G64PresentRecord* out, uint32_t capacity, uint64_t* dropped)
{
    AcquireSRWLockExclusive(&g_lock);
    const auto n = uint32_t((std::min)(g_presents.size(), size_t(capacity)));
    std::copy_n(g_presents.begin(), n, out);
    g_presents.erase(g_presents.begin(), g_presents.begin() + n);
    ReleaseSRWLockExclusive(&g_lock);
    *dropped = 0;
    return n;
}
bool TakePasses(G64GpuPasses* out)
{
    AcquireSRWLockExclusive(&g_lock);
    *out = g_passes;
    ReleaseSRWLockExclusive(&g_lock);
    return out->frames != 0;
}

void Presented(uint32_t number, double frameMs, double renderMs, double gpuMs, double pipelineMs)
{
    const auto ns = [](double ms) { return uint32_t((std::max)(0.0, ms) * 1e6); };
    G64PresentRecord p{};
    p.end = __rdtsc(); p.queueFrame = number; p.present = number; p.gpuPresent = number - 2; p.gpuNs = ns(gpuMs); p.wallNs = ns(frameMs);
    const double busy = (std::min)(frameMs, renderMs + pipelineMs), waits = (std::max)(0.0, (std::min)(frameMs - busy, gpuMs - busy));
    p.gpuWaitNs = ns(waits); p.starvedNs = ns(frameMs - busy - waits);
    p.drawNs = ns(renderMs * 0.62); p.commitNs = ns(renderMs * 0.05); p.passNs = ns(renderMs * 0.06); p.texturesNs = ns(renderMs * 0.14); p.recordNs = ns(renderMs * 0.27);
    p.pipelinesNs = ns(pipelineMs); p.presentNs = ns(renderMs * 0.12); p.swapCallNs = ns(0.12);
    p.draws = uint32_t(Around(2100)); p.drawCalls = p.draws + 300; p.passes = 420; p.pipelinesMade = pipelineMs > 0 ? 2 : 0; p.shadersCompiled = pipelineMs > 0 ? 3 : 0;
    p.uploads = uint32_t(Around(14)); p.uploadBytes = p.uploads * 21000; p.constantBytes = 900000; p.submits = 3; p.ownNs = 180; p.threaded = 1;
    AcquireSRWLockExclusive(&g_lock);
    g_presents.push_back(p);
    const double parts[] = { 0.34, 0.29, 0.13, 0.15, 0.09 };
    for (size_t i = 0; i < std::size(parts); i++) g_passes.ms[i] += gpuMs * parts[i];
    g_passes.frames++;
    ReleaseSRWLockExclusive(&g_lock);
}

void Frame(uint32_t number)
{
    static const std::vector<Code> updates = { { false, 0x98412 }, { false, 0x218275 } }, bones = { { true, 0x1A6390 }, { true, 0x1A7604 } }, view = { { false, 0x101EF3 } }, client = { { false, 0x9C1D0 } },
        packets = { { false, 0x1B0377 }, { false, 0x1CD6E2 } }, stringTables = { { false, 0x9B9D8 }, { false, 0x1CD6E2 } };
    static uint64_t frameBegan = __rdtsc();
    const double crowd = 1 + 0.25 * std::sin(g_seconds / 17), renderMs = Around(5.4 * crowd, 0.08), gpuMs = Around(4.6, 0.06);
    const bool playing = g_state == session::PlayState::Playing;
    const bool collects = playing && Chance(1 / 900.0), slowLua = playing && Chance(1 / 1500.0), burst = playing && Chance(1 / 2500.0), reads = playing && Chance(1 / 4000.0),
               lost = playing && Chance(1 / 5000.0);
    const double pipelineMs = playing && Chance(1 / 3500.0) ? Around(34, 0.3) : 0, slowMs = slowLua ? Around(24, 0.3) : 0, gcMs = collects ? Around(15, 0.2) : Around(0.12);
    const double think = Around(0.55 * crowd), hud = Around(1.05), names = Around(0.42 * crowd), smallUpdate = number % 5 == 0 ? Around(1.1 * crowd) : 0;

    { const Part p(session::ScopeBetweenFrames); Spin(Around(0.05)); }
    { const Part p(session::ScopeFrameStart); Spin(Around(0.02)); }
    {
        const Part whole("CEngine::Frame");
        { const Part p("_Host_RunFrame_Input"); Spin(Around(0.07)); }
        g_inside = &packets; Spin(Around(0.12)); g_inside = nullptr;
        {
            const Part p("NET_ProcessSocket");
            Spin(Around(0.1));
            if (smallUpdate > 0 || burst) { const Part u(session::ScopeEntityUpdates, &updates); Spin(smallUpdate + (burst ? Around(17, 0.2) : 0)); }
        }
        { const Part p("Client SimulateEntities"); Spin(Around(0.42 * crowd)); }
        { const Part p("UpdateClientSideAnimations"); Spin(Around(0.2)); const Part b("C_BaseAnimating::SetupBones", &bones); Spin(Around(0.35 * crowd)); }
        { const Part p("CLuaInterface::CallFunctionProtected"); Spin(think + slowMs + gcMs); }
        { const Part p("CParticleMSG::UpdateNewEffects"); Spin(Around(0.09)); }
        g_inside = &client; Spin(Around(0.14)); g_inside = nullptr;
        {
            const Part p("CViewRender::Render", &view);
            Spin(Around(0.22));
            { const Part w("BuildWorldRenderLists"); Spin(Around(0.14)); }
            { const Part w("DrawWorld"); Spin(Around(0.28)); if (reads) { const Part r("CBaseFileSystem::Read"); Spin(12); } }
            {
                const Part w("CViewRender::DrawOpaqueRenderables");
                for (int i = 0; i < 240; i++) { const Part m("C_BaseAnimating::DrawModel"); Spin(Around(0.0027 * crowd)); const Part b("C_BaseAnimating::SetupBones", &bones); Spin(Around(0.0011)); }
                const Part s("CStaticPropMgr::DrawStaticProps"); Spin(Around(0.24));
            }
            { const Part w("CViewRender::DrawTranslucentRenderables"); Spin(Around(0.2)); const Part l("CLuaInterface::CallFunctionProtected"); Spin(names); }
            { const Part h("VGui_DrawHud"); const Part v("CEngineVGui::Paint"); Spin(Around(0.12)); const Part l("CLuaInterface::CallFunctionProtected"); Spin(hud); }
        }
        if (lost) { g_inside = &stringTables; Spin(Around(19)); g_inside = nullptr; }
        { const Part p("CEngineVGui::Simulate"); Spin(Around(0.09)); }
        { const Part p("_Host_RunFrame_Sound"); Spin(Around(0.08)); }
        const Part p(session::ScopeEndFrame);
        Spin(Around(0.05));
        const double soFar = double(__rdtsc() - frameBegan) / g_ticksPerMs, longest = (std::max)(renderMs, gpuMs) + pipelineMs;
        if (longest > soFar) { const Part w(session::ScopeRenderWait); Spin(longest - soFar); }
    }
    const uint64_t now = __rdtsc();
    const double frameMs = double(now - frameBegan) / g_ticksPerMs;
    frameBegan = now;

    ShareOutLua(think + hud + names, slowMs, gcMs);
    g_totals.gcStep += Ticks(gcMs); g_totals.gcMark += Ticks(gcMs * 0.6); g_totals.gcSweep += Ticks(gcMs * 0.35);
    g_totals.luaBytes += uint64_t(Around(90000, 0.3));
    if (reads) { g_totals.fileOps += 9; g_totals.fileBytes += 3 << 20; LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_totals.fileTicks += uint64_t(double(f.QuadPart) * 0.0115); }
    g_totals.netIn += uint64_t(smallUpdate > 0 ? Around(2600, 0.3) : 60) + (burst ? 41000 : 0); g_totals.netOut += 45;
    if (smallUpdate > 0) { g_totals.entityPackets++; g_totals.entityUpdates += uint64_t(Around(85, 0.2)) + (burst ? 900 : 0); }
    g_totals.queueFrames = number; g_totals.queueKnown = g_totals.limiterKnown = true;
    Presented(number, frameMs, renderMs, gpuMs, pipelineMs);

    using namespace vprofrec;
    g_w.ring[g_w.at++ & (RingSize - 1)] = now | WordFrame;
    Publish();
    session::EndOfFrame(*g_recorder, number, now);
}

void Logged(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    printf("\n");
    va_end(args);
}
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 3) { printf("sessionexample.exe <empty folder> <game folder> [seconds]\n"); return 2; }
    const double seconds = argc > 3 ? _wtof(argv[3]) : 120;
    const std::wstring game = std::wstring(argv[2]) + L"\\";
    g_engine = reinterpret_cast<uint64_t>(LoadLibraryExW((game + L"bin\\win64\\engine.dll").c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES));
    g_client = reinterpret_cast<uint64_t>(LoadLibraryExW((game + L"garrysmod\\bin\\win64\\client.dll").c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES));
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    const uint64_t t = __rdtsc();
    Sleep(200);
    QueryPerformanceCounter(&b);
    g_ticksPerMs = double(__rdtsc() - t) / (double(b.QuadPart - a.QuadPart) * 1000 / double(f.QuadPart));
    g_gameThread = GetCurrentThreadId();
    const HANDLE over = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread render([over] { WaitForSingleObject(over, INFINITE); });       // for the sampler: a thread that is there

    session::Settings s;
    s.folder = std::wstring(argv[1]) + L"\\";
    s.gameRoot = game;
    s.info = "version=example (made-up game)\ncpu=" + std::to_string(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)) + " logical processors\noption.engine_frame=1\noption.lua_vm=1\noption.session_recording=1\n";
    s.ticksPerMs = g_ticksPerMs;
    s.game.totals = [](session::FrameTotals& out) { out = g_totals; };
    s.game.state = [](char (&map)[64]) { strcpy_s(map, "rp_example"); return g_state; };
    s.game.surroundings = [](session::Surroundings& out)
    {
        out.pingMs = uint32_t(Around(38)); out.players = uint32_t(19 + 8 * std::sin(g_seconds / 17)); out.maxPlayers = 128;
        out.entities = uint32_t(Around(1450, 0.03)); out.npcs = 6; out.props = 640; out.place[0] = int32_t(g_seconds / 6); out.place[1] = -7;
        out.luaHeapBytes = (310ull + uint64_t(g_seconds) % 40) << 20;
        strcpy_s(out.address, "192.0.2.1:27015");
    };
    s.lua = { [] {}, [](luacost::Row* out, uint32_t n) { return Rows(g_luaOfFrame, out, n); },
              [](luacost::Row* out, uint32_t n, bool resetWorst) { const uint32_t got = Rows(g_lua, out, n); if (resetWorst) for (LuaSoFar& l : g_lua) l.worst = 0; return got; }, [] { return 1u; } };
    s.stackOf = StackOf;
    s.log = Logged;
    const session::RecorderPtr recorder = session::StartRecorder(s);
    g_recorder = recorder.get();
    session::SetRenderer(*recorder, { TakePresents, TakePasses });
    session::Refuse(*recorder, session::Source::TickRate, "the client's clock is not the one of the known build");      // to show how a report says so
    g_totals.renderThread = GetThreadId(render.native_handle());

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

    constexpr double LoadingSeconds = 4, MenuFrom = 40, MenuTo = 44;
    const uint64_t begun = __rdtsc();
    int marks = 0;
    for (uint32_t n = 1; g_seconds < seconds; n++)
    {
        g_seconds = double(__rdtsc() - begun) / g_ticksPerMs / 1000;
        g_state = g_seconds < LoadingSeconds ? session::PlayState::Loading : session::PlayState::Playing;
        g_totals.menuOpen = g_seconds > MenuFrom && g_seconds < MenuTo;
        if (g_seconds > (marks + 1) * seconds / 3 && marks < 2) { marks++; session::Mark(*recorder); }
        Frame(n);
    }
    vprofrec::StopWorker();
    SetEvent(over);
    render.join();
    return 0;
}
