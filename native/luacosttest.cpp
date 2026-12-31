// Tests of the Lua cost recorder (luacost.h) on the new VM, without the game.
//   luacosttest.exe            accuracy, attribution, states apart, invisibility, names of C functions, resting
//   luacosttest.exe overhead   what recording costs (needs a quiet machine)
//   luacosttest.exe share      only: exact times in a share of the frames
//   luacosttest.exe long       ten times the samples for the accuracy
//   luacosttest.exe rows       prints the rows of the accuracy run
// The truth comes from two C functions, enter(id) and leave(), that the test's Lua calls at the start
// and the end of what is measured; they keep exact exclusive and inclusive times.
#define NOMINMAX
#include "luacost.h"
#include "luavm.h"
#include "obj/luajit/src/lj_gmodapi.h"
#include <intrin.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <vector>

using luacost::Kind;
using luacost::Realm;
using luacost::Row;

static int g_failed;
static void Check(bool ok, const char* what)
{
    printf("%s  %s\n", ok ? "ok    " : "FAILED", what);
    g_failed += !ok;
}

// ---- the truth ---------------------------------------------------------------------------
struct Truth { uint64_t exclusive, inclusive, calls; };
static std::map<std::string, Truth> g_truth;
struct Mark { Truth* t; uint64_t start, nested, collector; };
static Mark g_marks[256];
static int g_markDepth;

static int LuaEnter(lua_State* L)
{
    Mark& m = g_marks[g_markDepth++];
    m = { &g_truth[lua_tostring(L, 1)], 0, 0, 0 };
    m.start = __rdtsc();
    return 0;
}
static int LuaLeave(lua_State*)
{
    const uint64_t now = __rdtsc();
    const Mark& m = g_marks[--g_markDepth];
    const uint64_t t = now - m.start;
    m.t->inclusive += t - m.collector;
    m.t->exclusive += t - m.nested;
    m.t->calls++;
    if (g_markDepth)
    {
        g_marks[g_markDepth - 1].nested += t;
        g_marks[g_markDepth - 1].collector += m.collector;
    }
    return 0;
}

// The recorder keeps the collector's time apart from the functions it ran in; so does the truth.
static void OnCollector(lua_State*, int phase, uint64_t ticks)
{
    if ((phase == GMOD_GCT_STEP || phase == GMOD_GCT_FULLGC) && g_markDepth) g_marks[g_markDepth - 1].nested += ticks, g_marks[g_markDepth - 1].collector += ticks;
}

static double g_ticksPerUs;
static void Spin(double us)
{
    const uint64_t end = __rdtsc() + static_cast<uint64_t>(us * g_ticksPerUs);
    while (__rdtsc() < end) _mm_pause();
}
static uint64_t g_slowTicks;     // what SlowC really took: on a busy computer it is longer than it spins
static int SlowC(lua_State* L)
{
    const uint64_t t = __rdtsc();
    Spin(luaL_checknumber(L, 1));
    g_slowTicks += __rdtsc() - t;
    return 0;
}
static int QuickC(lua_State* L) { lua_pushnumber(L, lua_tonumber(L, 1) + 1); return 1; }
static int CallBack(lua_State* L) { lua_pushvalue(L, 1); lua_call(L, 0, 0); return 0; }   // a C function that calls Lua

static const char HookLibrary[] = R"(
local Hooks = {}
hook = {}
function hook.Add(event, name, fn) Hooks[event] = Hooks[event] or {} Hooks[event][name] = fn end
function hook.Run(name, ...) return hook.Call(name, GAMEMODE, ...) end
function hook.Call(name, gm, ...)
    local HookTable = Hooks[name]
    if HookTable ~= nil then
        local a, b, c, d, e, f
        for k, v in pairs(HookTable) do
            if isstring(k) then
                a, b, c, d, e, f = v(...)
            elseif IsValid(k) then
                a, b, c, d, e, f = v(k, ...)
            else
                HookTable[k] = nil
            end
            if a ~= nil then return a, b, c, d, e, f end
        end
    end
    if not gm then return end
    local GamemodeFunction = gm[name]
    if GamemodeFunction == nil then return end
    return GamemodeFunction(gm, ...)
end
)";
static const char ValidLibrary[] = "function IsValid(o) if not o then return false end local v = o.IsValid if not v then return false end return v(o) end";

// Compiled loops, light and heavy.
static const char Alpha[] = R"(
local t = {}
for i = 1, 200 do t[i] = i end
hook.Add("Think", "alpha", function()
    enter("alpha.Think")
    local s = 0
    for r = 1, 12 do for i = 1, 200 do s = s + t[i] * r end end
    leave()
end)
hook.Add("HUDPaint", "alpha", function()
    enter("alpha.HUDPaint")
    local s = 0
    for r = 1, 90 do for i = 1, 200 do s = s + t[i] % r end end
    leave()
end)
)";
// Interpreted: closures and vararg calls end traces; and a function with the compiler off.
static const char Beta[] = R"(
local function work(n) local s = 0 for i = 1, n do local f = function() return i end s = s + f() end return s end
jit.off(work)
hook.Add("Think", "beta", function() enter("beta.Think") work(150) leave() end)
hook.Add("HUDPaint", {IsValid = function() return true end}, function(self)
    enter("beta.HUDPaint")
    local co = coroutine.wrap(function() for i = 1, 3 do work(60) coroutine.yield(i) end end)
    for i = 1, 3 do co() end
    leave()
end)
)";
// Expensive C functions, one from a compiled loop; errors through pcall; tail calls; Lua called from C.
static const char Gamma[] = R"(
local function fails(n) local s = 0 for i = 1, n do s = s + i % 7 end error("text") end
local function tail(n) if n == 0 then util.SlowC(5) return end return tail(n - 1) end
hook.Add("Think", "gamma", function()
    enter("gamma.Think")
    for i = 1, 3 do util.SlowC(12) end
    for i = 1, 40 do util.QuickC(i) end
    leave()
end)
hook.Add("Tick", "gamma", function()
    enter("gamma.Tick")
    pcall(fails, 3000)
    tail(20)
    callback(function() local s = 0 for i = 1, 2000 do s = s + i % 3 end end)
    hook.Run("Nested", 1)
    leave()
end)
hook.Add("Nested", "gamma", function() enter("gamma.Nested") util.SlowC(20) leave() end)
local function inner() util.SlowC(10) coroutine.yield() util.SlowC(10) end
local function middle() enter("gamma.middle") local co = coroutine.wrap(inner) co() callback(co) leave() end
hook.Add("CreateMove", "gamma", function() enter("gamma.CreateMove") coroutine.wrap(middle)() leave() end)
)";
static const char Gamemode[] = R"(
GAMEMODE = {}
function GAMEMODE:Think() enter("gm.Think") util.SlowC(15) leave() end
net = {}
local receivers = { MyMessage = function(len) enter("net.MyMessage") util.SlowC(25) leave() end }
function net.Incoming(len, client)
    local i = QuickC(1)
    local strName = i and "MyMessage"
    local func = receivers[strName]
    func(len, client)
end
function Paint(self, w, h) enter("panel.Paint") util.SlowC(18) leave() end
)";

// What the engine's calls of these exports do in the game (newvm.cpp).
static void GetField(lua_State* L, int index, const char* key) { luacost::g_on ? gmod_cost_getfield(L, index, key) : lua_getfield(L, index, key); }

// ---- a VM that runs the same every time: addresses, seeds and with them the choice of traces
struct FixedHeap
{
    static constexpr size_t Size = 256u << 20;
    static inline char* const Base = reinterpret_cast<char*>(0x100000000000);
    size_t used = 0;
    std::map<size_t, std::vector<void*>> free;
    FixedHeap() { if (VirtualAlloc(Base, Size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) != Base) { printf("no memory at the fixed address\n"); exit(2); } }
    ~FixedHeap() { VirtualFree(Base, 0, MEM_RELEASE); }
    static void* Alloc(void* self, void* p, size_t oldSize, size_t size)
    {
        auto& heap = *static_cast<FixedHeap*>(self);
        const auto rounded = [](size_t n) { return (n + 15) & ~size_t(15); };
        void* q = nullptr;
        if (size)
        {
            if (p && rounded(size) == rounded(oldSize)) return p;
            auto& list = heap.free[rounded(size)];
            if (!list.empty()) { q = list.back(); list.pop_back(); }
            else if (heap.used + rounded(size) <= Size) { q = Base + heap.used; heap.used += rounded(size); }
            else return nullptr;
            if (p) memcpy(q, p, std::min(oldSize, size));
        }
        if (p) heap.free[rounded(oldSize)].push_back(p);
        return q;
    }
};
static BOOLEAN (NTAPI* g_random)(void*, ULONG);
static bool g_sameRandom;
static BOOLEAN NTAPI Random(void* p, ULONG n)
{
    if (!g_sameRandom) return g_random(p, n);
    for (ULONG i = 0; i < n; i++) static_cast<unsigned char*>(p)[i] = static_cast<unsigned char>(i * 37 + 11);
    return TRUE;
}
// The VM asks GetProcAddress for the generator of its seeds, once, before the first state.
static FARPROC (WINAPI* volatile g_realProcAddress)(HMODULE, const char*);    // read before the import is changed
static FARPROC WINAPI ProcAddress(HMODULE m, const char* name)
{
    FARPROC f = g_realProcAddress(m, name);
    if (reinterpret_cast<uintptr_t>(name) <= 0xFFFF || strcmp(name, "SystemFunction036")) return f;
    g_random = reinterpret_cast<BOOLEAN (NTAPI*)(void*, ULONG)>(f);
    return reinterpret_cast<FARPROC>(&Random);
}
static void TakeRandom()
{
    g_realProcAddress = GetProcAddress;
    auto base = reinterpret_cast<char*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto import = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
    for (; import->Name; import++)
        for (auto to = reinterpret_cast<IMAGE_THUNK_DATA*>(base + import->FirstThunk); to->u1.Function; to++)
        {
            if (to->u1.Function != reinterpret_cast<uintptr_t>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetProcAddress"))) continue;
            DWORD old;
            VirtualProtect(&to->u1.Function, 8, PAGE_READWRITE, &old);
            to->u1.Function = reinterpret_cast<uintptr_t>(&ProcAddress);
            VirtualProtect(&to->u1.Function, 8, old, &old);
            return;
        }
}

struct Vm
{
    std::unique_ptr<FixedHeap> heap;
    lua_State* L;
    explicit Vm(bool jit, bool same = false)
    {
        g_sameRandom = same;
        if (same) heap = std::make_unique<FixedHeap>();
        L = same ? lua_newstate(FixedHeap::Alloc, heap.get()) : luaL_newstate();
        luaL_openlibs(L);
        lua_CFunction isString = [](lua_State* S) { lua_pushboolean(S, lua_type(S, 1) == LUA_TSTRING); return 1; };
        lua_register(L, "isstring", isString);
        lua_register(L, "enter", LuaEnter);
        lua_register(L, "leave", LuaLeave);
        lua_register(L, "callback", CallBack);
        lua_register(L, "QuickC", QuickC);
        lua_newtable(L);
        lua_pushcfunction(L, SlowC); lua_setfield(L, -2, "SlowC");
        lua_pushcfunction(L, QuickC); lua_setfield(L, -2, "QuickC");
        lua_setglobal(L, "util");
        if (!jit) Run("jit.off()", "=off");
        Run(HookLibrary, "@lua/includes/modules/hook.lua");
        Run(ValidLibrary, "@lua/includes/util.lua");
    }
    ~Vm() { lua_close(L); }
    void Run(const char* code, const char* chunk)
    {
        if (luaL_loadbuffer(L, code, strlen(code), chunk) || lua_pcall(L, 0, 0, 0)) { printf("%s: %s\n", chunk, lua_tostring(L, -1)); exit(2); }
    }
    void Addons() { Run(Gamemode, "@gamemodes/x/init.lua"); Run(Alpha, "@addons/alpha/a.lua"); Run(Beta, "@addons/beta/b.lua"); Run(Gamma, "@addons/gamma/c.lua"); }
    void Pcall(int nargs)
    {
        const int status = luacost::g_on ? luacost::Pcall(L, nargs, 0, 0, _AddressOfReturnAddress()) : lua_pcall(L, nargs, 0, 0);
        if (status) { printf("error: %s\n", lua_tostring(L, -1)); exit(2); }
    }
    void Hook(const char* event)      // as CLuaGamemode::Call
    {
        lua_getglobal(L, "hook");
        GetField(L, -1, "Call");
        lua_remove(L, -2);
        lua_pushstring(L, event);
        lua_getglobal(L, "GAMEMODE");
        if (lua_isnil(L, -1)) { lua_pop(L, 1); lua_newtable(L); }
        Pcall(2);
    }
    void Panel()
    {
        GetField(L, LUA_GLOBALSINDEX, "Paint");
        struct { void* object; unsigned char type; } panel = { nullptr, 22 };
        memcpy(lua_newuserdata(L, sizeof panel), &panel, sizeof panel);
        lua_pushnumber(L, 10);
        Pcall(2);
    }
    void Net()
    {
        lua_getglobal(L, "net");
        GetField(L, -1, "Incoming");
        lua_remove(L, -2);
        lua_pushnumber(L, 8);
        Pcall(1);
    }
};

static lua_State* g_realm[static_cast<size_t>(Realm::Count)];
static lua_State* StateOf(Realm r) { return g_realm[static_cast<size_t>(r)]; }

static std::vector<Row> Rows()
{
    std::vector<Row> rows(luacost::MaxRows);
    rows.resize(luacost::Snapshot(rows.data(), luacost::MaxRows, false));
    return rows;
}
static const Row* Find(const std::vector<Row>& rows, Realm realm, Kind kind, const char* name, const char* source, int line = 0)
{
    for (const Row& r : rows)
        if (r.realm == realm && r.kind == kind && (!name || !strcmp(r.name, name)) && (!source || !strcmp(r.source, source)) && (!line || r.line == line)) return &r;
    return nullptr;
}
static const char* const KindName[] = { "Hook", "Handler", "NetMessage", "Timer", "Panel", "Entity", "Other", "CFunction", "Function", "File", "Collector", "Compiler" };
static_assert(_countof(KindName) == static_cast<size_t>(Kind::Count));
static void Print(const std::vector<Row>& rows)
{
    for (const Row& r : rows)
        printf("%-10s %d %-22s %-34s %4d  calls %7llu  incl %9.3f  excl %9.3f ms  worst %6.3f  interp %8.3f  %6u samples  %8llu KB  abort %d\n", KindName[static_cast<size_t>(r.kind)],
               static_cast<int>(r.realm), r.name, r.source, r.line, r.calls, r.inclusiveNs / 1e6, r.exclusiveNs / 1e6, r.worstNs / 1e6, r.interpretedNs / 1e6, r.samples, r.allocBytes >> 10, r.lastAbort);
}

static uint32_t g_intervalMs = 2;
static bool g_everyFrame = true;        // exact times in every frame, or as in the game in a share of them
static void ExactTimes(bool everyFrame) { luacost::TimeEveryFrame(g_everyFrame = everyFrame); }
// Every call is counted, or those of a share of the frames stand for all: at most two rounds of frames off.
static bool Counted(uint64_t calls, uint64_t truth, uint64_t perFrame)
{
    const uint64_t off = calls > truth ? calls - truth : truth - calls;
    return off <= (g_everyFrame ? 0 : 2 * luacost::ExactTimesOneFrameIn * perFrame);
}
// Sampled time against the truth: within four standard errors and 3 %.
static void Compare(const Row* row, uint64_t trueTicks, bool exclusive, const char* what)
{
    char line[200];
    static const Row neverSampled = {};
    if (!row) row = &neverSampled;      // fails below when samples were to be expected
    const double truth = trueTicks / g_ticksPerUs / 1000, got = (exclusive ? row->exclusiveNs : row->inclusiveNs) / 1e6;
    const double part = row->counted && !row->samples ? 0.03 : 0.03 + 4 / std::sqrt(std::max(1.0, truth / g_intervalMs));
    snprintf(line, sizeof line, "%-34s truth %9.2f ms, recorded %9.2f ms (%+.1f %%, allowed %.1f)", what, truth, got, 100 * (got - truth) / truth, 100 * part);
    Check(std::fabs(got - truth) <= part * truth, line);
}

static void RunFrames(Vm& vm, int frames)
{
    for (int i = 0; i < frames; i++)
    {
        vm.Hook("Think");
        vm.Hook("Tick");
        vm.Hook("HUDPaint");
        vm.Hook("CreateMove");
        vm.Panel();
        vm.Net();
        luacost::EndFrame();
    }
}

static void Accuracy(bool jit, bool print, int frames)
{
    printf("-- accuracy, compiler %s, exact times in %s\n", jit ? "on" : "off", g_everyFrame ? "every frame" : "a share of the frames");
    Vm vm(jit);
    vm.Addons();
    g_realm[0] = vm.L;
    Check(luacost::Start(), "recording starts");
    g_truth.clear();
    g_slowTicks = 0;
    RunFrames(vm, frames);
    auto rows = Rows();
    luacost::Stop();
    if (print) Print(rows);

    const char* hookLua = "@lua/includes/modules/hook.lua";
    const char* a = "@addons/alpha/a.lua", *b = "@addons/beta/b.lua", *c = "@addons/gamma/c.lua", *gm = "@gamemodes/x/init.lua";
    // what ran before a name could be shown is in a row "other names" of the same function
    static Row whole;
    auto withOthers = [&](Kind kind, const char* name, const char* source) -> const Row*
    {
        whole = {};
        for (const Row& r : rows)
            if (r.kind == kind && !strcmp(r.source, source) && (!strcmp(r.name, name) || !strcmp(r.name, "other names"))) whole.inclusiveNs += r.inclusiveNs;
        return &whole;
    };
    auto handler = [&](const char* event, const char* source, int line = 0) { return Find(rows, Realm::Client, Kind::Handler, event, source, line); };
    Compare(handler("Think", a), g_truth["alpha.Think"].inclusive, false, "handler Think of alpha");
    Compare(handler("HUDPaint", a), g_truth["alpha.HUDPaint"].inclusive, false, "handler HUDPaint of alpha");
    Compare(handler("Think", b), g_truth["beta.Think"].inclusive, false, "handler Think of beta");
    Compare(handler("HUDPaint", b), g_truth["beta.HUDPaint"].inclusive, false, "handler HUDPaint of beta (coroutine)");
    Compare(handler("Think", c), g_truth["gamma.Think"].inclusive, false, "handler Think of gamma");
    Compare(handler("Tick", c), g_truth["gamma.Tick"].inclusive, false, "handler Tick of gamma");
    Compare(handler("Tick", c), g_truth["gamma.Tick"].exclusive, true, "handler Tick of gamma, own");
    Compare(withOthers(Kind::Handler, "Nested", c), g_truth["gamma.Nested"].inclusive, false, "handler Nested of gamma");
    Compare(handler("CreateMove", c), g_truth["gamma.CreateMove"].inclusive, false, "handler with a coroutine in another");
    Compare(Find(rows, Realm::Client, Kind::Function, nullptr, c, 20), g_truth["gamma.middle"].inclusive, false, "function of the outer coroutine");
    Compare(handler("Think", gm), g_truth["gm.Think"].inclusive, false, "gamemode's Think (tail call)");
    Compare(withOthers(Kind::NetMessage, "MyMessage", gm), g_truth["net.MyMessage"].inclusive, false, "net message MyMessage");
    const Row* panel = Find(rows, Realm::Client, Kind::Panel, "Paint", gm);
    Compare(panel, g_truth["panel.Paint"].inclusive, false, "panel function (exact)");
    Check(panel && Counted(panel->calls, frames, 1) && panel->counted, "panel function: every call counted");
    const Row* slowC = Find(rows, Realm::Client, Kind::CFunction, "util.SlowC", nullptr);
    Compare(slowC, g_slowTicks, true, "C function util.SlowC");
    Check(slowC && slowC->counted && slowC->calls > frames * 10u * 9 / 10 && (slowC->calls <= frames * 10u || Counted(slowC->calls, frames * 10u, 10)), "util.SlowC: its calls are counted");
    const Row* quick = Find(rows, Realm::Client, Kind::CFunction, "util.QuickC", nullptr);
    Check(!quick || !quick->counted, "util.QuickC is too cheap to count");
    const Row* think = Find(rows, Realm::Client, Kind::Hook, "Think", "");
    Check(think && think->inclusiveNs / 1e3 * g_ticksPerUs > g_truth["alpha.Think"].inclusive + g_truth["beta.Think"].inclusive + g_truth["gamma.Think"].inclusive + g_truth["gm.Think"].inclusive,
          "hook Think (exact): more than its handlers");
    Check(think && Counted(think->calls, frames, 1), "hook Think: every call counted");
    bool stray = false;
    for (const Row& r : rows) stray |= r.kind == Kind::Handler && (!strcmp(r.source, "@lua/includes/util.lua") || !strcmp(r.source, hookLua) || !strcmp(r.name, "?"));
    Check(!stray, "no handler row for the hook library's own calls, none without its event");
    const Row* work = Find(rows, Realm::Client, Kind::Function, nullptr, b, 2);
    Check(work && work->interpretedNs > work->exclusiveNs / 2, "function with the compiler off: mostly interpreted (the closure on its line is compiled)");
    Check(work && work->allocBytes > 0, "function that makes closures: allocations seen");
    const Row* alpha = Find(rows, Realm::Client, Kind::File, nullptr, a);
    if (alpha) printf("  alpha: %.2f ms, interpreted %.2f ms\n", alpha->exclusiveNs / 1e6, alpha->interpretedNs / 1e6);
    Check(alpha && (jit ? alpha->interpretedNs < alpha->exclusiveNs / 10 : alpha->interpretedNs > alpha->exclusiveNs * 99 / 100), jit ? "alpha's loops: compiled" : "alpha's loops: interpreted");
    uint64_t engine = 0, functions = 0;
    for (const Row& r : rows)
    {
        if (r.kind == Kind::Hook || r.kind == Kind::Panel || r.kind == Kind::Other) engine += r.exclusiveNs;
        if (r.kind == Kind::Function || r.kind == Kind::CFunction || r.kind == Kind::Collector || r.kind == Kind::Compiler) functions += r.exclusiveNs;
    }
    char line[160];
    snprintf(line, sizeof line, "both splits give the same total: %.1f and %.1f ms", engine / 1e6, functions / 1e6);
    Check(std::fabs(static_cast<double>(engine) - static_cast<double>(functions)) < 0.03 * std::sqrt(g_intervalMs / 2.0) * engine, line);
}

static void Frames()
{
    printf("-- frames and states\n");
    auto client = std::make_unique<Vm>(true);
    Vm server(true);
    client->Addons();
    server.Addons();
    g_realm[0] = client->L;
    g_realm[1] = server.L;
    luacost::Start();
    for (int i = 0; i < 600; i++) { client->Hook("Think"); server.Hook("Tick"); luacost::EndFrame(); }
    server.Hook("Tick");
    luacost::EndFrame();
    Row frame[64];
    uint32_t n = luacost::FrameRows(frame, 64), hooks = 0;
    bool only = n > 0;
    for (uint32_t i = 0; i < n; i++)
    {
        only &= frame[i].realm == Realm::Server;
        if (frame[i].kind == Kind::Hook) { hooks++; only &= frame[i].calls == 1 && !strcmp(frame[i].name, "Tick"); }
        if (i) only &= frame[i].exclusiveNs <= frame[i - 1].exclusiveNs;
    }
    Check(only && hooks == 1, "a frame's rows are of that frame alone, largest first");
    luacost::EndFrame();
    Check(luacost::FrameRows(frame, 64) == 0, "an empty frame has no rows");
    auto rows = Rows();
    Check(Find(rows, Realm::Client, Kind::Hook, "Think", "") && !Find(rows, Realm::Client, Kind::Hook, "Tick", "") && Find(rows, Realm::Server, Kind::Hook, "Tick", "") &&
          !Find(rows, Realm::Server, Kind::Hook, "Think", ""), "client and server are kept apart");
    server.Run("function Spy() util.SlowC(3000) end hook.Add('Hello Bob', 'x', Spy) hook.Add('MyAddonThink', 'x', Spy)", "@run by Bob");
    auto shown = [&](const char* text) { for (const Row& r : Rows()) if (strstr(r.name, text) || strstr(r.source, text)) return true; return false; };
    for (int i = 0; i < 20; i++) server.Hook("Hello Bob");
    for (int i = 0; i < 500; i++) { server.Hook("MyAddonThink"); luacost::EndFrame(); }
    Check(!shown("Bob") && shown("other names") && shown("[code from a string]"), "a name seen in 20 calls is not shown, nor the name of code from a string");
    Check(shown("MyAddonThink"), "a name seen for a second is shown");
    Check(luacost::AllocatedBytes() > 0, "bytes asked for are counted");
    const uint32_t generation = luacost::Generation();
    g_realm[0] = nullptr;
    client.reset();
    Check(luacost::Generation() != generation, "a closed state begins a new generation");
    client = std::make_unique<Vm>(true);
    client->Addons();
    g_realm[0] = client->L;
    RunFrames(*client, 300);
    rows = Rows();
    const Row* think = Find(rows, Realm::Client, Kind::Hook, "Think", "");
    Check(think && think->calls == 300, "a state made again is recorded from zero");
    luacost::Stop();
    RunFrames(*client, 50);
    luacost::Start();
    RunFrames(*client, 300);
    rows = Rows();
    think = Find(rows, Realm::Client, Kind::Hook, "Think", "");
    const Row* slow = Find(rows, Realm::Client, Kind::CFunction, "util.SlowC", nullptr);
    Check(think && think->calls == 300 && slow && slow->samples > 0, "recording off and on again");
    luacost::Stop();
    g_realm[0] = g_realm[1] = nullptr;
}

// ---- can Lua tell? -----------------------------------------------------------------------
// Everything a script can ask about itself, the VM and the collector; run as handlers under load.
static const char Probe[] = R"(
local out = {}
local function put(...) local t = {...} for i = 1, select("#", ...) do t[i] = tostring(t[i]):gsub("0x%x+", "PTR"):gsub("builtin#%d+", "BUILTIN") end out[#out + 1] = table.concat(t, " ") end
local function info(f)
    if f == nil then return "none" end
    local i = type(f) == "table" and f or debug.getinfo(f, "nSluf")
    return table.concat({tostring(i.name), i.namewhat, i.what, i.short_src, i.linedefined, i.lastlinedefined, i.currentline, i.nups, tostring(i.isvararg), tostring(i.nparams)}, ",")
end
local function sorted(t) local k = {} for n in pairs(t) do k[#k + 1] = tostring(n) end table.sort(k) return table.concat(k, ",") end
local function funcs(f)
    local i = jit.util.funcinfo(f)
    local k = {}
    for n, v in pairs(i) do if n ~= "addr" and n ~= "proto" then k[#k + 1] = n .. "=" .. tostring(v):gsub("0x%x+", "PTR") end end
    table.sort(k)
    return table.concat(k, ",") .. " addr same " .. tostring(i.addr == jit.util.funcinfo(f).addr)
end
local function depth() local n = 1 while debug.getinfo(n, "l") do n = n + 1 end return n end
local function deep(n) return 1 + deep(n + 1) end
local finals = {}
local order = 0
local frames = 0
hook.Add("Think", "probe", function()
    frames = frames + 1
    for i = 1, 5 do local t = {} for j = 1, 50 do t[j] = {j} end util.SlowC(4) end
    local id = frames
    local p = newproxy(true)
    getmetatable(p).__gc = function() order = order + 1 if #finals < 400 then finals[#finals + 1] = id .. ":" .. frames end end
    p = nil
    if frames % 40 ~= 0 then return end
    put("hook", debug.gethook())
    put("depth", depth())
    for l = 0, 6 do put("level", l, info(debug.getinfo(l, "nSluf"))) end
    put("trace", debug.traceback("m"))
    local co = coroutine.create(function(a) coroutine.yield(debug.traceback("inside")) util.SlowC(3) error("co " .. a) end)
    put(coroutine.resume(co, 5)) put(debug.traceback(co)) put(coroutine.resume(co)) put(coroutine.status(co))
    put("cfunc", info(util.SlowC), funcs(util.SlowC), info(util.QuickC), funcs(util.QuickC), info(hook.Call), funcs(hook.Call))
    put("jit", jit.status()) put(jit.version, jit.os, jit.arch, sorted(jit), sorted(jit.util), sorted(debug))
    put("dump", #string.dump(hook.Call), string.dump(hook.Call) == string.dump(hook.Call), pcall(string.dump, util.SlowC))
    put("errors", pcall(util.SlowC)) put(pcall(util.SlowC, {})) put(pcall(error, {}, 2)) put(xpcall(function() local x = nil; x.y = 1 end, debug.traceback))
    put("overflow", select(2, pcall(deep, 1)))
    for i = 1, 10 do put("upvalue", i, (debug.getupvalue(hook.Call, i))) end
    for i = 1, 8 do put("local", i, (debug.getlocal(1, i))) end
    put("registry", sorted(debug.getregistry()), #debug.getregistry())
    put("globals", sorted(_G))
    put("env", getfenv(hook.Call) == _G, getfenv(util.SlowC) == _G, debug.getmetatable(util.SlowC), debug.getmetatable(""))
    put("tostring", tostring(util.SlowC), tostring(print))
    put("finals", order, table.concat(finals, ","))
    put("count", COUNT and collectgarbage("count") or "")
end)
function Result() return table.concat(out, "\n") end
)";

// What the compiler did and in which frame, as the VM itself tells it: jit.attach is switched off in this VM, so a script
// cannot hear of it, but when a trace is made is still something recording must not change.
static std::vector<std::string> g_compilerEvents;
static int g_probeFrame;
static void OnCompilerEvent(const GmodJitEvent* e)
{
    char line[320];
    snprintf(line, sizeof line, "event %d %d %d %.200s:%d op %d function %d frame %d", e->kind, e->reason, e->aux, e->chunk ? e->chunk : "", e->line, e->op, e->ffid, g_probeFrame);
    g_compilerEvents.push_back(line);
}

static std::string ProbeRun(bool jit, bool record)
{
    Vm vm(jit, true);
    vm.Addons();
    vm.Run("COUNT = true", "=what");
    vm.Run(Probe, "@addons/probe/p.lua");
    g_realm[0] = vm.L;
    g_compilerEvents.clear();
    gmod_set_jitevent(OnCompilerEvent);
    if (record) luacost::Start();
    for (g_probeFrame = 1; g_probeFrame <= 800; g_probeFrame++)
    {
        vm.Hook("Think");
        vm.Hook("Tick");
        luacost::EndFrame();
        if (lua_gettop(vm.L)) return "values left on the stack";
    }
    gmod_set_jitevent(nullptr);
    if (record)
    {
        const Row* slow = nullptr;
        auto rows = Rows();
        slow = Find(rows, Realm::Client, Kind::CFunction, "util.SlowC", nullptr);
        Check(slow && slow->counted, "while probed: samples were taken and util.SlowC counted");
        luacost::Stop();
    }
    g_realm[0] = nullptr;
    lua_getglobal(vm.L, "Result");
    if (lua_pcall(vm.L, 0, 1, 0)) return std::string("error: ") + lua_tostring(vm.L, -1);
    std::string result = lua_tostring(vm.L, -1);
    for (const std::string& event : g_compilerEvents) result += "\n" + event;
    return result;
}

static std::vector<std::string> Lines(const std::string& s)
{
    std::vector<std::string> lines;
    for (size_t at = 0; at < s.size();)
    {
        size_t end = s.find('\n', at);
        if (end == std::string::npos) end = s.size();
        lines.push_back(s.substr(at, end - at));
        at = end + 1;
    }
    return lines;
}
static void Same(const std::string& off, const std::string& on, const char* what)
{
    auto a = Lines(off), b = Lines(on);
    size_t i = 0;
    while (i < a.size() && i < b.size() && a[i] == b[i]) i++;
    const bool same = i == a.size() && i == b.size();
    if (!same) printf("  first difference, line %zu of %zu/%zu:\n    %.300s\n    %.300s\n", i, a.size(), b.size(), i < a.size() ? a[i].c_str() : "", i < b.size() ? b[i].c_str() : "");
    Check(same && !a.empty(), what);
}
static size_t LinesWith(const std::string& s, const char* start)
{
    size_t n = 0;
    for (const std::string& line : Lines(s)) n += line.starts_with(start);
    return n;
}

static void Invisible()
{
    printf("-- what a script can see: every answer, the memory count, which finalizer ran in which frame; and every trace the compiler made, in its frame\n");
    for (bool jit : { false, true })
    {
        const std::string off = ProbeRun(jit, false), offAgain = ProbeRun(jit, false), on = ProbeRun(jit, true), onAgain = ProbeRun(jit, true);
        printf("  compiler %s: %zu bytes of answers, %zu memory counts, %zu events of the compiler\n", jit ? "on" : "off", off.size(), LinesWith(off, "count "), LinesWith(off, "event "));
        Same(off, offAgain, "two runs without recording are the same, so a difference would show");
        Same(off, on, "the same with recording");
        Same(off, onAgain, "and once more");
        if (jit) Check(LinesWith(off, "event ") > 10, "the compiler was at work");
    }
}

// ---- names of C functions ----------------------------------------------------------------
static int HeldC(lua_State* L) { Spin(luaL_checknumber(L, 1)); return 0; }
static int NowhereC(lua_State* L) { Spin(luaL_checknumber(L, 1)); return 0; }

// Three C functions that samples find: one of a Lua library, which the library numbers as its own and not as a plain C function;
// one that an addon's function holds after taking its place; one that no table has. The compiler is off, so each is called as
// a function and not made part of a trace.
static void Names()
{
    printf("-- names of C functions\n");
    Vm vm(false);
    lua_register(vm.L, "HeldC", HeldC);
    lua_register(vm.L, "NowhereC", NowhereC);
    vm.Run(R"(
        local held, nowhere = HeldC, NowhereC
        HeldC, NowhereC = nil, nil
        function util.Wrapped(us) return held(us) end
        local words = {} for i = 1, 2000 do words[i] = "abcdefgh" end
        hook.Add("Think", "names", function() util.Wrapped(300) nowhere(300) for i = 1, 20 do table.concat(words) end end)
    )", "@addons/names/n.lua");
    g_realm[0] = vm.L;
    luacost::Start();
    for (int i = 0; i < 400; i++) { vm.Hook("Think"); luacost::EndFrame(); }
    const std::vector<Row> rows = Rows();
    luacost::Stop();
    g_realm[0] = nullptr;
    const Row* library = Find(rows, Realm::Client, Kind::CFunction, "table.concat", nullptr);
    Check(library && !library->namedByPlace, "a C function of a Lua library has its name");
    const Row* held = Find(rows, Realm::Client, Kind::CFunction, "held by util.Wrapped", nullptr);
    Check(held && !held->namedByPlace, "one that only a library's Lua function holds is named after that function");
    const Row* nowhere = nullptr;
    for (const Row& r : rows) if (r.kind == Kind::CFunction && r.namedByPlace) nowhere = &r;
    Check(nowhere && strstr(nowhere->name, ".exe+"), "one that no table has is named by its place in its module, and marked so");
}

// ---- resting -----------------------------------------------------------------------------
static uint64_t SamplesOfFiles()
{
    uint64_t samples = 0;
    for (const Row& r : Rows()) if (r.kind == Kind::File) samples += r.samples;
    return samples;
}
static void Rests()
{
    printf("-- resting\n");
    Vm vm(true);
    vm.Run(R"(hook.Add("Think", "rest", function() util.SlowC(500) end))", "@addons/rest/r.lua");
    g_realm[0] = vm.L;
    luacost::Start();
    const auto frames = [&] { for (int i = 0; i < 200; i++) { vm.Hook("Think"); luacost::EndFrame(); } return SamplesOfFiles(); };
    const uint64_t awake = frames();
    luacost::Rest(true);
    Sleep(50);              // a sample that was on its way has arrived,
    vm.Hook("Think");       // and the next call has taken it
    luacost::EndFrame();
    const uint64_t before = SamplesOfFiles(), resting = frames();
    luacost::Rest(false);
    Sleep(250);             // the timer looks for the end of the rest ten times a second
    const uint64_t after = frames();
    const std::vector<Row> rows = Rows();
    const Row* think = Find(rows, Realm::Client, Kind::Hook, "Think", nullptr);
    luacost::Stop();
    g_realm[0] = nullptr;
    char line[160];
    snprintf(line, sizeof line, "no samples while resting, and again after it (%llu, %llu, %llu); calls counted all along (%llu)", awake, resting - before, after - resting,
             think ? think->calls : 0);
    // A round of 100 ms is sampled some fifty times, or a dozen times where the thread has to be stopped for a sample, and less often
    // on a computer that is busy with other work. After the rest the samples come as before it: at least a quarter as many.
    constexpr uint64_t Least = 4;       // samples of a round that show the timer at work
    Check(awake > Least && resting == before && after - resting > awake / 4 && think && think->calls == 601, line);
}

// Calls so short that only some are timed, some of them long now and then.
static void ShortCalls()
{
    printf("-- short calls\n");
    Vm vm(true);
    lua_State* L = vm.L;
    vm.Run("function Paint(self, w) local s = 0 for i = 1, w do s = s + i % 3 end if w == 41 then util.SlowC(30) end return s end jit.off(Paint)", "@addons/x/short.lua");
    struct { void* object; unsigned char type; } panel = { nullptr, 22 };
    memcpy(lua_newuserdata(L, sizeof panel), &panel, sizeof panel);
    constexpr int Frames = 1000, Calls = 300;
    auto run = [&]
    {
        uint64_t inside = 0;
        for (int f = 0, n = 0; f < Frames; f++)
        {
            for (int i = 0; i < Calls; i++, n++)
            {
                GetField(L, LUA_GLOBALSINDEX, "Paint");
                lua_pushvalue(L, 1);
                lua_pushnumber(L, n % 211 == 0 ? 41 : 40);
                const uint64_t t = __rdtsc();
                vm.Pcall(2);
                inside += __rdtsc() - t;
            }
            luacost::EndFrame();
        }
        return inside / g_ticksPerUs / 1000;
    };
    run();
    const double before = run();
    g_realm[0] = L;
    luacost::Start();
    const double during = run();
    auto rows = Rows();
    const Row* row = Find(rows, Realm::Client, Kind::Panel, "Paint", "@addons/x/short.lua");
    const Row r = row ? *row : Row{};
    luacost::Stop();
    g_realm[0] = nullptr;
    const double truth = (before + run()) / 2, got = r.inclusiveNs / 1e6;
    char line[160];
    Check(Counted(r.calls, uint64_t(Frames) * Calls, Calls), "every call counted");
    snprintf(line, sizeof line, "time of %d calls: truth %.1f ms without and %.1f ms with the recorder's own time, recorded %.1f ms (%+.1f %%)", Frames * Calls, truth, during, got, 100 * (got - truth) / truth);
    const double part = g_everyFrame ? 0.1 : 0.1 + 4 / std::sqrt(truth / g_intervalMs);
    Check(got > (1 - part) * std::min(truth, during) && got < (1 + part) * std::max(truth, during), line);
}

// ---- the APC never meets the engine's code ------------------------------------------------
// Exact times in a share of the frames: calls far longer than the ring of samples lasts, what a single frame shows, and frames
// that end inside a call, as while a map loads.
static int EndFrames(lua_State* L)
{
    for (int i = static_cast<int>(lua_tonumber(L, 1)); i > 0; i--) { Spin(1000); luacost::EndFrame(); }
    return 0;
}
static int StartAgain(lua_State*)
{
    luacost::Stop();
    luacost::Start();
    return 0;
}
static void ShareOfFrames()
{
    printf("-- exact times in a share of the frames\n");
    Vm vm(true);
    lua_register(vm.L, "EndFrames", EndFrames);
    lua_register(vm.L, "StartAgain", StartAgain);
    vm.Run(R"(hook.Add("Think", "long", function() util.SlowC(300000) end)
              hook.Add("Tick", "loads", function() EndFrames(40) end)
              hook.Add("PostRender", "again", function() StartAgain() end)
              hook.Add("HUDPaint", "usual", function() util.SlowC(20000) end))", "@addons/long/l.lua");
    g_realm[0] = vm.L;
    luacost::Start();
    constexpr int Long = 20, Loads = 40, Usual = 100;
    char line[200];
    auto milliseconds = [&](const char* event) { const auto rows = Rows(); const Row* row = Find(rows, Realm::Client, Kind::Hook, event, nullptr); return row ? row->inclusiveNs / 1e6 : 0; };
    // the calls' own times: on a busy computer they take longer than they spin
    auto timed = [&](const char* event) { const uint64_t t = __rdtsc(); vm.Hook(event); return (__rdtsc() - t) / g_ticksPerUs / 1000; };
    double all = 0, longest = 0;
    for (int i = 0; i < Long; i++)
    {
        const double ms = timed("Think");
        all += ms;
        longest = std::max(longest, ms);
        luacost::EndFrame();
    }
    {
        const auto rows = Rows();
        const Row* hook = Find(rows, Realm::Client, Kind::Hook, "Think", nullptr), *slow = Find(rows, Realm::Client, Kind::CFunction, "util.SlowC", nullptr);
        const double ofHook = hook ? hook->inclusiveNs / 1e6 : 0, ofFunction = slow ? slow->exclusiveNs / 1e6 : 0, worst = hook ? hook->worstNs / 1e6 : 0;
        snprintf(line, sizeof line, "%d calls of %.0f ms in all, the longest %.1f ms: hook %.0f ms, C function %.0f ms, the longest %.1f ms", Long, all, longest, ofHook, ofFunction, worst);
        Check(std::fabs(ofHook - all) < all * 0.05 && std::fabs(ofFunction - all) < all * 0.05 && std::fabs(worst - longest) < longest * 0.05, line);
    }
    int shown = 0, exact = 0;
    for (int i = 0; i < Usual; i++)
    {
        const double ms = timed("HUDPaint");
        luacost::EndFrame();
        Row rows[16];
        for (uint32_t k = luacost::FrameRows(rows, 16); k-- > 0;)
        {
            if (rows[k].kind != Kind::Hook || strcmp(rows[k].name, "HUDPaint")) continue;
            shown += std::fabs(rows[k].inclusiveNs / 1e6 - ms) < 3.0 * g_intervalMs;
            exact += rows[k].calls == 1 && !rows[k].samples;
        }
    }
    snprintf(line, sizeof line, "a frame with a call of 20 ms shows it: %d of %d, %d of them with an exact time", shown, Usual, exact);
    Check(shown >= Usual * 9 / 10 && exact >= Usual / 8 - 3 && exact <= Usual / 8 + 3, line);
    const double before = milliseconds("Tick");
    double truth = 0;
    for (int i = 0; i < Loads; i++) { truth += timed("Tick"); luacost::EndFrame(); }
    const double loads = milliseconds("Tick") - before;
    snprintf(line, sizeof line, "%d calls with 40 frames inside each: %.0f ms, truth %.0f ms", Loads, loads, truth);
    Check(std::fabs(loads - truth) < truth * 0.15, line);
    for (int i = 0; i < 16; i++) { vm.Hook("PostRender"); luacost::EndFrame(); }
    const double again = timed("HUDPaint"), shownAgain = milliseconds("HUDPaint");
    luacost::EndFrame();
    snprintf(line, sizeof line, "after recordings stopped and started inside calls: %.1f ms, truth %.1f ms", milliseconds("HUDPaint") - shownAgain, again);
    Check(std::fabs(milliseconds("HUDPaint") - shownAgain - again) < 3.0 * g_intervalMs, line);
    luacost::Stop();
    g_realm[0] = nullptr;
}

static int g_waitFrames = 4000;
static uint64_t g_waits, g_waitsCut;
static void Alertable(DWORD ms) { g_waits++; g_waitsCut += SleepEx(ms, TRUE) == WAIT_IO_COMPLETION; }
static int Wait(lua_State* L) { Alertable(static_cast<DWORD>(lua_tonumber(L, 1))); return 0; }
static int WaitAfterLua(lua_State* L)      // every way for a C function to have Lua run and to go on
{
    lua_pushvalue(L, 1); lua_call(L, 0, 0); Alertable(0);
    lua_pushvalue(L, 2); lua_pcall(L, 0, 0, 0); lua_settop(L, 5); Alertable(0);        // it errors
    lua_getfield(L, 3, "x"); lua_pop(L, 1); Alertable(0);                              // __index
    lua_pushvalue(L, 4); lua_call(L, 0, 0); Alertable(0);                              // coroutine.wrap, yields
    lua_pushvalue(L, 5); lua_pushvalue(L, 1); lua_call(L, 1, 0); Alertable(0);         // pcall itself
    lua_State* co = lua_newthread(L);
    lua_pushvalue(L, 1); lua_xmove(L, co, 1); lua_resume(co, 0); lua_pop(L, 1); Alertable(0);
    return 0;
}
static void Waits()
{
    printf("-- alertable waits in C functions\n");
    for (bool jit : { true, false })
    {
        Vm vm(jit);
        lua_register(vm.L, "Wait", Wait);
        lua_register(vm.L, "WaitAfterLua", WaitAfterLua);
        vm.Run(R"(
            GAMEMODE = {}
            local function spin(n) local s = 0 for i = 1, n do s = s + i % 7 end return s end
            local function f() spin(300) end
            local function fails() spin(300) error("x") end
            local t = setmetatable({}, {__index = function() spin(300) return 1 end})
            local w = coroutine.wrap(function() while true do spin(300) coroutine.yield() end end)
            hook.Add("Think", "w", function() for i = 1, 40 do spin(i * 10) Wait(0) WaitAfterLua(f, fails, t, w, pcall) end Wait(1) spin(500) end))", "@w.lua");
        g_realm[0] = vm.L;
        g_waits = g_waitsCut = 0;
        luacost::Start();
        const uint32_t before = gmod_cost_head;
        for (int i = 0; i < g_waitFrames; i++) { vm.Hook("Think"); Alertable(0); luacost::EndFrame(); Alertable(0); }
        const uint32_t samples = gmod_cost_head - before;
        luacost::Stop();
        g_realm[0] = nullptr;
        printf("  compiler %s: %u samples, %llu waits, %llu ended early\n", jit ? "on" : "off", samples, g_waits, g_waitsCut);
        Check(samples > 1000 && !g_waitsCut, "no wait was ended by a sample");
    }
}

static int Compile(lua_State* L) { size_t n; const char* s = lua_tolstring(L, 1, &n); if (luaL_loadbuffer(L, s, n, "@addons/load/panel.lua")) lua_error(L); return 1; }
static int Work(lua_State* L)      // the same amount of work every time, unlike SlowC
{
    volatile uint32_t x = 1;
    for (int i = static_cast<int>(lua_tonumber(L, 1)); i > 0; i--) x = x * 1664525 + 1013904223;
    return 0;
}

// On against off in turns. A recording runs a while before it counts: names are read and calls tried in its first frames.
template <typename F> static void Turns(const char* what, int unitsPerBlock, F&& unit)
{
    auto block = [&]
    {
        const uint64_t t0 = __rdtsc();
        for (int i = 0; i < unitsPerBlock; i++) unit();
        return static_cast<double>(__rdtsc() - t0);
    };
    auto median = [&](int n)
    {
        std::vector<double> t;
        for (int i = 0; i < n; i++) t.push_back(block());
        std::sort(t.begin(), t.end());
        return t[n / 2];
    };
    median(9);
    std::vector<double> ratio, base;
    for (int i = 0; i < 25; i++)
    {
        const double before = median(5);
        luacost::Start();
        median(15);
        const double on = median(5);
        luacost::Stop();
        median(2);
        const double after = median(5);
        ratio.push_back(2 * on / (before + after));
        base.push_back(before);
    }
    std::sort(ratio.begin(), ratio.end());
    std::sort(base.begin(), base.end());
    printf("%-34s %9.2f us each, recording: median %+.2f %%, quartiles %+.2f to %+.2f %%\n", what, base[12] / unitsPerBlock / g_ticksPerUs, 100 * (ratio[12] - 1), 100 * (ratio[6] - 1), 100 * (ratio[18] - 1));
}

// Frames with many small calls: two in three are panels' functions, 200 different ones, the others hooks.
static void CallsPerFrame(Vm& vm, int calls)
{
    lua_State* L = vm.L;
    struct { void* object; unsigned char type; } panel = { nullptr, 22 };
    memcpy(lua_newuserdata(L, sizeof panel), &panel, sizeof panel);
    lua_getglobal(L, "panels");
    auto frame = [&]
    {
        for (int i = 0; i < calls; i++)
        {
            if (i % 3 == 2) { vm.Hook("Think"); continue; }
            lua_rawgeti(L, -1, i % 200 + 1);
            GetField(L, -1, "Paint");
            lua_pushvalue(L, -4);
            lua_pushnumber(L, 10);
            lua_pushnumber(L, 10);
            vm.Pcall(3);
            lua_pop(L, 1);
        }
        luacost::EndFrame();
    };
    auto median = [&](int n)
    {
        std::vector<double> t;
        for (int i = 0; i < n; i++) { const uint64_t t0 = __rdtsc(); frame(); t.push_back((__rdtsc() - t0) / g_ticksPerUs); }
        std::sort(t.begin(), t.end());
        return t[n / 2];
    };
    std::vector<double> added;
    double off = 0;
    median(50);
    for (int i = 0; i < 15; i++)
    {
        const double before = median(61);
        luacost::Start();
        median(20);
        const double on = median(61);
        luacost::Stop();
        off = (before + median(61)) / 2;
        added.push_back(on - off);
    }
    std::sort(added.begin(), added.end());
    printf("  %5d calls a frame: %7.1f us, recording adds %6.1f us (%.1f ns a call, %.2f %% of a 5 ms frame)\n", calls, off, added[7], added[7] * 1000 / calls, added[7] / 50);
    lua_pop(L, 2);
}

static void Overhead()
{
    printf("-- overhead\n");
    for (bool jit : { true, false })
    {
        Vm vm(jit);
        lua_register(vm.L, "Work", Work);
        lua_register(vm.L, "CompileString", Compile);
        // handlers without the test's marks and spins: Lua as addons write it, with many small calls
        vm.Run(R"(
            GAMEMODE = {}
            local ents = {} for i = 1, 300 do ents[i] = {pos = {i, i * 2, 0}, hp = i, name = "e" .. i} end
            local function dist(a, b) local x, y = a[1] - b[1], a[2] - b[2] return x * x + y * y end
            local function valid(e) return e and e.hp > 0 end
            for h = 1, 12 do hook.Add("Tick", "h" .. h, function()
                local n = 0
                for i, e in ipairs(ents) do if valid(e) and dist(e.pos, ents[1].pos) > h * 10 then n = n + util.QuickC(i) end end
                local s = {} for i = 1, 40 do s[#s + 1] = ents[i].name .. n end
                return nil
            end) end
            hook.Add("HUDPaint", "w", function() Work(500000) end)
            hook.Add("Think", "s", function() end)
            panels = {} for i = 1, 200 do panels[i] = {Paint = CompileString(("\n"):rep(i) .. "return function(self, w, h) end")()} end)", "@addons/load/l.lua");
        g_realm[0] = vm.L;
        printf("compiler %s\n", jit ? "on" : "off");
        Turns("  Lua of an addon, 12 handlers", 200, [&] { vm.Hook("Tick"); });
        Turns("  C function (the timer alone)", 20, [&] { vm.Hook("HUDPaint"); });
        Turns("  hook call with an empty handler", 20000, [&] { vm.Hook("Think"); });
        for (int calls : { 1000, 3000, 10000 }) CallsPerFrame(vm, calls);
        g_realm[0] = nullptr;
    }
}

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    uint64_t t0 = __rdtsc();
    Sleep(200);
    QueryPerformanceCounter(&b);
    g_ticksPerUs = static_cast<double>(__rdtsc() - t0) / (static_cast<double>(b.QuadPart - a.QuadPart) * 1e6 / static_cast<double>(f.QuadPart));
    TakeRandom();
    luacost::SetStates(StateOf);
    if (argc > 1 && !strcmp(argv[1], "overhead")) { Overhead(); return 0; }
    if (argc > 1 && !strcmp(argv[1], "share")) 
    {
        gmod_set_gctimer(OnCollector);
        ExactTimes(false);
        for (bool jit : { true, false }) Accuracy(jit, false, 9000);
        ShortCalls();
        ShareOfFrames();
        return g_failed != 0;
    }
    ExactTimes(true);
    gmod_set_gctimer(OnCollector);
    const bool print = argc > 1 && !strcmp(argv[1], "rows");
    const int frames = argc > 1 && !strcmp(argv[1], "long") ? 90000 : 9000;
    if (argc > 1 && !strcmp(argv[1], "waits")) { g_waitFrames = 20000; Waits(); return g_failed != 0; }
    if (argc > 1 && !strcmp(argv[1], "invisible")) { Invisible(); return g_failed != 0; }
    Accuracy(true, print, frames);
    Accuracy(false, print, frames);
    printf("-- as on Windows 10: by suspending\n");
    luacost::SampleBySuspending(true);
    g_intervalMs = 8;
    Accuracy(true, print, frames);
    luacost::SampleBySuspending(false);
    g_intervalMs = 2;
    ShortCalls();
    Waits();
    Frames();
    Names();
    Rests();
    ExactTimes(false);
    Accuracy(true, print, frames);
    Accuracy(false, print, frames);
    ShortCalls();
    Waits();
    ShareOfFrames();
    if (!g_random) { printf("the VM's seed was not found\n"); return 2; }
    Invisible();
    ExactTimes(true);
    Invisible();
    printf(g_failed ? "%d checks failed\n" : "all checks passed\n", g_failed);
    return g_failed != 0;
}
