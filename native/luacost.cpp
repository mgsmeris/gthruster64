// The tables and the timer of luacost.h. Everything but the timer thread runs on the game thread.
#define NOMINMAX
#include "luacost.h"
#include "luavm.h"
#include "obj/luajit/src/lj_gmodapi.h"
#include <intrin.h>
#include <algorithm>
#include <atomic>

namespace luacost
{
bool g_on;

namespace
{
// ---- strings: interned, kept until the process ends --------------------------------------
constexpr uint32_t TextBytes = 4u << 20, TextSlots = 32768;
constexpr uint32_t MaxText = 200;
char g_text[TextBytes];
uint32_t g_textUsed = 1;             // offset 0 is "" and marks a free slot
uint32_t g_textSlot[TextSlots];
uint32_t g_textCount;

uint64_t HashBytes(const char* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ static_cast<unsigned char>(p[i])) * 0x100000001b3ull;
    return h;
}

// Longer text keeps its end: a path's file name. "" when the store is full.
const char* Intern(const char* p, size_t n)
{
    if (n > MaxText) { p += n - MaxText; n = MaxText; }
    if (!n) return g_text;
    for (uint32_t i = static_cast<uint32_t>(HashBytes(p, n) >> 40);; i++)
    {
        uint32_t& slot = g_textSlot[i % TextSlots];
        if (!slot)
        {
            if (g_textUsed + n + 1 > TextBytes || g_textCount >= TextSlots / 4 * 3) return g_text;
            slot = g_textUsed;
            g_textCount++;
            memcpy(g_text + slot, p, n);
            g_textUsed += static_cast<uint32_t>(n) + 1;
            return g_text + slot;
        }
        const char* have = g_text + slot;
        if (!strncmp(have, p, n) && !have[n]) return have;
    }
}

// Addons put SteamIDs into names of events and of code they run: "STEAM_0:1:234", "[U:1:469]", 17 digits.
bool HoldsSteamId(const char* p, uint32_t n)
{
    uint32_t digits = 0;
    for (uint32_t i = 0; i < n; i++)
    {
        digits = p[i] >= '0' && p[i] <= '9' ? digits + 1 : 0;
        if (digits == 17 || (n - i >= 6 && !_strnicmp(p + i, "STEAM_", 6)) || (n - i >= 3 && !_strnicmp(p + i, "U:1", 3))) return true;
    }
    return false;
}

const char* InternChunk(const GmodCostFrame& f)
{
    if (!f.chunk) return g_text;
    // without a mark the chunk name is the code itself
    if (f.chunklen && (f.chunk[0] == '@' || f.chunk[0] == '=') && !HoldsSteamId(f.chunk, f.chunklen)) return Intern(f.chunk, f.chunklen);
    constexpr char fromText[] = "[code from a string]";
    return Intern(fromText, sizeof fromText - 1);
}

// A name of an event or a message; anything that does not look like one is not kept.
const char* InternName(const char* p, uint32_t n)
{
    constexpr char unknown[] = "?";
    bool fits = p && n && n <= 96;
    for (uint32_t i = 0; fits && i < n; i++) fits = static_cast<unsigned char>(p[i]) >= ' ' && static_cast<unsigned char>(p[i]) < 127;
    return fits && !HoldsSteamId(p, n) ? Intern(p, n) : Intern(unknown, 1);
}

// ---- rows --------------------------------------------------------------------------------
struct Cost
{
    uint64_t calls, inclusive, exclusive, worst, interpreted, bytes;   // times in TSC ticks
    uint32_t samples;
};

struct RowKey
{
    uint64_t kindRealmLine, what;    // what: string numbers of the VM or an address
    bool operator==(const RowKey&) const = default;
};

enum class Counting : uint8_t { No, Trial, Yes, TooCheap };

struct RowData
{
    RowKey key;
    const char* name;
    const char* source;
    int32_t line;
    Kind kind;
    Realm realm;
    uint8_t lastAbort;
    Counting counting;               // CFunction only
    bool unnamed;                    // CFunction: gets its name at the end of the frame
    uint32_t mark;                   // the last sample that counted it
    uint32_t frameNo[2];
    Cost total, frame[2];            // frame[g_side] is the one that runs, the other the one that ended
};

constexpr uint32_t RowSlots = 16384, NoRow = ~0u;
RowData g_rows[MaxRows];
uint32_t g_rowCount;
uint32_t g_rowSlot[RowSlots];        // row + 1
uint32_t g_frameNo = 1, g_side;
uint32_t g_touched[2][MaxRows], g_touchedCount[2];
uint32_t g_unnamed;
uint32_t g_generation;
uint32_t g_mark;

RowKey KeyOf(Realm realm, Kind kind, int32_t line, uint64_t what)
{
    return { static_cast<uint64_t>(kind) | static_cast<uint64_t>(realm) << 8 | static_cast<uint64_t>(static_cast<uint32_t>(line)) << 32, what };
}

uint32_t& SlotOf(const RowKey& key)
{
    uint64_t h = (key.kindRealmLine * 0x9E3779B97F4A7C15ull ^ key.what) * 0xD6E8FEB86659FD93ull;
    for (uint32_t i = static_cast<uint32_t>(h >> 48);; i++)
    {
        uint32_t& slot = g_rowSlot[i % RowSlots];
        if (!slot || g_rows[slot - 1].key == key) return slot;
    }
}

// The row of a key. A new one is made with name and source from the caller; NoRow when the table is full.
template <class Describe> uint32_t FindRow(const RowKey& key, Describe describe)
{
    uint32_t& slot = SlotOf(key);
    if (slot) return slot - 1;
    if (g_rowCount == MaxRows) return NoRow;
    RowData& r = g_rows[g_rowCount];
    r = {};
    r.key = key;
    r.kind = static_cast<Kind>(key.kindRealmLine & 0xFF);
    r.realm = static_cast<Realm>(key.kindRealmLine >> 8 & 0xFF);
    r.line = static_cast<int32_t>(key.kindRealmLine >> 32);
    r.name = r.source = g_text;
    describe(r);
    slot = ++g_rowCount;
    return slot - 1;
}

Cost& FrameCost(uint32_t row)
{
    RowData& r = g_rows[row];
    Cost& c = r.frame[g_side];
    if (r.frameNo[g_side] != g_frameNo)
    {
        r.frameNo[g_side] = g_frameNo;
        c = {};
        g_touched[g_side][g_touchedCount[g_side]++] = row;
    }
    return c;
}

template <class Add> void Charge(uint32_t row, Add add)
{
    if (row == NoRow) return;
    add(g_rows[row].total);
    add(FrameCost(row));
}

void ClearRows()
{
    memset(g_rowSlot, 0, sizeof g_rowSlot);
    g_rowCount = 0;
    g_touchedCount[0] = g_touchedCount[1] = 0;
    g_unnamed = 0;
    g_generation++;
}

// ---- states ------------------------------------------------------------------------------
lua_State* StateOfInterface(Realm realm)
{
    if (!luavm::g_mod) return nullptr;
    auto ifaces = reinterpret_cast<char* const*>(luavm::At(luavm::g_mod, luavm::SharedRva + luavm::SharedIfaces));
    const char* iface = ifaces[static_cast<size_t>(realm)];
    return iface ? *reinterpret_cast<lua_State* const*>(iface + 8) : nullptr;
}

struct FunctionId
{
    uint32_t sid;
    int32_t line;
    bool Is(const GmodCostFrame& f) const { return !f.func && line == f.line && sid == f.sid && sid; }
};

constexpr uint32_t Realms = static_cast<uint32_t>(Realm::Count);
struct State
{
    void* vm;                        // nullptr: not seen yet
    FunctionId hookCall[4];          // the engine's and Lua's; an addon may have replaced it
    uint32_t hookCalls;
    FunctionId netIncoming, isValid;
};
State g_states[Realms];
StateOfRealm g_stateOf = StateOfInterface;

void AddHookCall(State& s, const GmodCostFrame& f)
{
    if (f.func || !f.sid) return;
    for (const FunctionId& id : s.hookCall) if (id.Is(f)) return;
    s.hookCall[s.hookCalls++ % _countof(s.hookCall)] = { f.sid, f.line };
}

bool IsHookCall(const State& s, const GmodCostFrame& f)
{
    for (const FunctionId& id : s.hookCall) if (id.Is(f)) return true;
    return false;
}

// Addons replace library functions at any time, so this is looked up again now and then.
void FindLibraryFunctions(lua_State* L, State& s)
{
    GmodCostFrame f;
    if (gmod_cost_global(L, "hook", "Call", &f)) AddHookCall(s, f);
    if (gmod_cost_global(L, "net", "Incoming", &f) && !f.func) s.netIncoming = { f.sid, f.line };
    if (gmod_cost_global(L, nullptr, "IsValid", &f) && !f.func) s.isValid = { f.sid, f.line };
}

// The realm of a Lua state, or Count for one that is not GMod's.
Realm RealmOf(void* vm)
{
    for (uint32_t i = 0; i < Realms; i++) if (g_states[i].vm == vm) return static_cast<Realm>(i);
    for (uint32_t i = 0; i < Realms; i++)
    {
        lua_State* L = g_stateOf(static_cast<Realm>(i));
        if (!L || gmod_cost_state(L) != vm) continue;
        if (!gmod_cost_attach(L)) break;
        g_states[i] = {};
        g_states[i].vm = vm;
        return static_cast<Realm>(i);
    }
    return Realm::Count;
}

State& Of(Realm realm) { return g_states[static_cast<size_t>(realm)]; }

// ---- names of C functions ----------------------------------------------------------------
constexpr uint32_t NameSlots = 32768;
struct FunctionName { lua_CFunction f; const char* name; };
FunctionName g_names[NameSlots];
uint32_t g_nameCount;
uint64_t g_namesReadMs;

FunctionName& NameSlot(lua_CFunction f)
{
    uint64_t h = reinterpret_cast<uintptr_t>(f) * 0x9E3779B97F4A7C15ull;
    for (uint32_t i = static_cast<uint32_t>(h >> 48);; i++)
    {
        FunctionName& n = g_names[i % NameSlots];
        if (!n.f || n.f == f) return n;
    }
}

void AddName(void*, const char* lib, const char* name, lua_CFunction f)
{
    if (g_nameCount >= NameSlots / 4 * 3) return;
    FunctionName& n = NameSlot(f);
    if (n.f) return;
    char full[128];
    int len = lib ? snprintf(full, sizeof full, "%s.%s", lib, name) : snprintf(full, sizeof full, "%s", name);
    n = { f, Intern(full, std::min<size_t>(static_cast<size_t>(len), sizeof full - 1)) };
    g_nameCount++;
}

void ReadNames()
{
    g_namesReadMs = GetTickCount64();
    for (uint32_t i = 0; i < Realms; i++)
        if (lua_State* L = g_stateOf(static_cast<Realm>(i))) gmod_cost_names(L, AddName, nullptr);
}

const char* ModuleName(lua_CFunction f)
{
    HMODULE m = nullptr;
    char path[MAX_PATH], full[MAX_PATH + 16];
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<const char*>(f), &m) ||
        !GetModuleFileNameA(m, path, sizeof path)) return Intern("?", 1);
    const char* file = strrchr(path, '\\');
    int len = snprintf(full, sizeof full, "%s+%llX", file ? file + 1 : path, reinterpret_cast<unsigned long long>(f) - reinterpret_cast<unsigned long long>(m));
    return Intern(full, static_cast<size_t>(len));
}

// End of a frame: the C functions first seen in it get their names.
void NameFunctions()
{
    constexpr uint64_t readAgainMs = 10000;   // a pass over the global table takes 1 to 2 ms
    bool read = GetTickCount64() - g_namesReadMs < readAgainMs;
    for (uint32_t i = g_rowCount; i-- > 0 && g_unnamed;)
    {
        RowData& r = g_rows[i];
        if (!r.unnamed) continue;
        auto f = reinterpret_cast<lua_CFunction>(r.key.what);
        if (!read && !NameSlot(f).f) { ReadNames(); read = true; }
        const char* name = NameSlot(f).name;
        r.name = name ? name : ModuleName(f);
        r.unnamed = false;
        g_unnamed--;
    }
}

// ---- samples -----------------------------------------------------------------------------
uint32_t FunctionRow(Realm realm, const GmodCostFrame& f)
{
    if (f.func)
        return FindRow(KeyOf(realm, Kind::CFunction, 0, reinterpret_cast<uint64_t>(f.id)), [](RowData& r) { r.unnamed = true; g_unnamed++; });
    return FindRow(KeyOf(realm, Kind::Function, f.line, f.sid), [&](RowData& r) { r.source = InternChunk(f); });
}

uint32_t FileRow(Realm realm, const GmodCostFrame& f)
{
    return FindRow(KeyOf(realm, Kind::File, 0, f.sid), [&](RowData& r) { r.source = InternChunk(f); });
}

// A handler or a receiver: the function and the event or message it was called for.
uint32_t CalledForRow(Realm realm, Kind kind, const GmodCostFrame& f, uint32_t nameSid, const char* name, uint32_t nameLen)
{
    return FindRow(KeyOf(realm, kind, f.line, f.sid | static_cast<uint64_t>(nameSid) << 32), [&](RowData& r)
    {
        r.name = InternName(name, nameLen);
        r.source = InternChunk(f);
    });
}

// The engine's calls that go on now, outermost first.
struct Entry
{
    lua_State* L;
    ptrdiff_t slot;                  // of the called function in L's stack
    uint64_t start, nested;          // nested: time of the calls made during this one
    uint32_t row, generation;
    uint32_t eventSid;               // Hook: the event, else 0
};
constexpr uint32_t MaxDepth = 64;
Entry g_entries[MaxDepth];
std::atomic<uint32_t> g_depth;       // read by the timer thread

constexpr uint32_t CountFromSamples = 4;   // a C function with so many samples has its calls counted

void OnSample(const GmodCostSample* s)
{
    Realm realm = RealmOf(s->g);
    if (realm == Realm::Count) return;
    const State& state = Of(realm);
    const GmodCostFrame* f = s->frames;
    const int n = s->nframes;
    const uint64_t ticks = s->ticks, interpreted = s->compiled || f[0].func ? 0 : ticks;
    const uint32_t mark = ++g_mark, isSample = ticks != 0;

    // a row that is on the stack more than once is counted once
    auto addInclusive = [&](uint32_t row)
    {
        if (row == NoRow || g_rows[row].mark == mark) return;
        g_rows[row].mark = mark;
        Charge(row, [&](Cost& c) { c.inclusive += ticks; c.samples += isSample; });
    };
    auto addExclusive = [&](uint32_t row, uint64_t bytes)
    {
        Charge(row, [&](Cost& c) { c.exclusive += ticks; c.interpreted += interpreted; c.bytes += bytes; });
    };

    const uint32_t leaf = FunctionRow(realm, f[0]);
    Charge(leaf, [&](Cost& c) { c.exclusive += ticks; c.interpreted += interpreted; });
    if (f[0].func && leaf != NoRow)
    {
        RowData& r = g_rows[leaf];
        if (r.counting == Counting::No && r.total.samples >= CountFromSamples && gmod_cost_count(s->L, f[0].func)) r.counting = Counting::Trial;
    }

    bool luaSeen = false, handlerSeen = false, messageSeen = false;
    for (int i = 0; i < n; i++)
    {
        const uint32_t row = i ? FunctionRow(realm, f[i]) : leaf;
        addInclusive(row);
        if (f[i].func) continue;
        const uint32_t file = FileRow(realm, f[i]);
        addInclusive(file);
        if (!luaSeen)
        {
            luaSeen = true;
            addExclusive(file, s->bytes);
            Charge(row, [&](Cost& c) { c.bytes += s->bytes; });
        }

        // called by the hook library?
        uint32_t handler = NoRow;
        if (i + 1 < n && IsHookCall(state, f[i + 1]) && !state.isValid.Is(f[i]))
            handler = CalledForRow(realm, Kind::Handler, f[i], f[i + 1].argsid, f[i + 1].arg, f[i + 1].arglen);
        else if (f[i].base && !IsHookCall(state, f[i]))
        {
            // the hook library ends with a tail call of the gamemode's function, which then has its place
            for (uint32_t d = g_depth.load(std::memory_order_relaxed); d-- > 0;)
            {
                const Entry& e = g_entries[d];
                if (!e.eventSid || e.L != f[i].L || e.slot != f[i].slot || e.generation != g_generation || e.row == NoRow) continue;
                const char* event = g_rows[e.row].name;
                handler = CalledForRow(realm, Kind::Handler, f[i], e.eventSid, event, static_cast<uint32_t>(strlen(event)));
                break;
            }
        }
        if (handler != NoRow)
        {
            addInclusive(handler);
            if (!handlerSeen) { handlerSeen = true; addExclusive(handler, s->bytes); }
        }

        if (i + 1 < n && state.netIncoming.Is(f[i + 1]))
        {
            constexpr int NameSlotOfIncoming = 3;   // net.Incoming(len, client): i, strName
            GmodCostFrame message{};
            gmod_cost_slot(&f[i + 1], NameSlotOfIncoming, &message);
            const uint32_t receiver = CalledForRow(realm, Kind::NetMessage, f[i], message.argsid, message.arg, message.arglen);
            addInclusive(receiver);
            if (!messageSeen) { messageSeen = true; addExclusive(receiver, s->bytes); }
        }
    }
}

// ---- exact times -------------------------------------------------------------------------
void ChargeCall(uint32_t row, uint64_t inclusive, uint64_t exclusive, uint64_t longest, uint32_t calls)
{
    Charge(row, [&](Cost& c)
    {
        c.calls += calls;
        c.inclusive += inclusive;
        c.exclusive += exclusive;
        c.worst = std::max(c.worst, longest);
    });
}

void OnSpan(void* vm, int what, uint64_t ticks, int done)
{
    Realm realm = RealmOf(vm);
    if (realm == Realm::Count) return;
    const bool collector = what == GMOD_COST_GC;
    uint32_t row = FindRow(KeyOf(realm, collector ? Kind::Collector : Kind::Compiler, 0, 0), [&](RowData& r)
    {
        const char* name = collector ? "garbage collection" : "trace compiler";
        r.name = Intern(name, strlen(name));
    });
    ChargeCall(row, ticks, ticks, ticks, done ? 1 : 0);
}

// One call of a counted C function. Counting costs about 30 ns, so cheap functions are left out.
int OnCountedCall(void* vm, lua_CFunction f, uint64_t ticks)
{
    constexpr uint64_t trialCalls = 256;
    const Realm realm = RealmOf(vm);
    if (realm == Realm::Count) return 0;
    const uint32_t slot = SlotOf(KeyOf(realm, Kind::CFunction, 0, reinterpret_cast<uint64_t>(f)));
    if (!slot) return 0;             // recording began again
    RowData& r = g_rows[slot - 1];
    if (r.counting != Counting::Trial && r.counting != Counting::Yes) return 0;
    Charge(slot - 1, [&](Cost& c) { c.calls++; c.worst = std::max(c.worst, ticks); });
    if (r.counting == Counting::Yes) return 1;
    static uint64_t trialTicks[MaxRows];
    uint64_t& sum = trialTicks[slot - 1];
    if (r.total.calls == 1) sum = 0;
    sum += ticks;
    if (r.total.calls < trialCalls) return 1;
    const bool worthIt = sum / trialCalls > 6000;   // TSC ticks: 1.5 to 2 us
    r.counting = worthIt ? Counting::Yes : Counting::TooCheap;
    return worthIt;
}

// A trace that began in this function was given up; the reason of a blacklisting stays.
void OnAbort(const GmodJitAbort* a)
{
    const Realm realm = RealmOf(a->g);
    if (realm == Realm::Count) return;
    const uint32_t slot = SlotOf(KeyOf(realm, Kind::Function, a->firstline, a->sid));
    if (slot && (a->val == 0 || !g_rows[slot - 1].lastAbort)) g_rows[slot - 1].lastAbort = static_cast<uint8_t>(a->reason + 1);
}

void OnClosed(void* vm)
{
    for (State& s : g_states) if (s.vm == vm) { s = {}; ClearRows(); }
}

// ---- the engine's calls ------------------------------------------------------------------
// Where Timer::Cycle's two functions call a timer's function; checked against the bytes around it.
struct TimerSite { const wchar_t* module; uint32_t returnRva, hashFrom, hashTo; uint64_t hash; };
constexpr TimerSite TimerSites[] = {
    { L"client.dll", 0xE66D9, 0xE6680, 0xE674B, 0xa436e3545a124022ull },
    { L"client.dll", 0xE6CE4, 0xE6B2D, 0xE6E0D, 0x68010cb20caa059aull },
    { L"server.dll", 0x166E49, 0x166DF0, 0x166EBB, 0x4d57e0e44ff2cc38ull },
    { L"server.dll", 0x167454, 0x16729D, 0x16757D, 0xd02d0c6912200d12ull },
};
uintptr_t g_timerReturn[_countof(TimerSites)];
constexpr uint32_t ProtectedCallRva = 0x8891;       // CLuaInterface::CallFunctionProtected after its PCall
constexpr size_t ProtectedCallAt = 0x30 / 8;        // that return address, from lua_pcall's
constexpr size_t EngineReturnAt = 0xF0 / 8;         // and the one of CallFunctionProtected

void FindTimerSites()
{
    for (size_t i = 0; i < _countof(TimerSites); i++)
    {
        const TimerSite& t = TimerSites[i];
        const auto module = reinterpret_cast<uintptr_t>(GetModuleHandleW(t.module));
        const uintptr_t returnsTo = module ? module + t.returnRva : 0;
        if (g_timerReturn[i] == returnsTo) continue;
        const bool known = module && HashBytes(reinterpret_cast<const char*>(module + t.hashFrom), t.hashTo - t.hashFrom) == t.hash;
        g_timerReturn[i] = known ? returnsTo : 0;
    }
}

bool CalledByTimer(const void* returnSlot)
{
    if (!returnSlot || !luavm::g_mod) return false;
    auto stack = static_cast<const uintptr_t*>(returnSlot);
    if (stack[ProtectedCallAt] != reinterpret_cast<uintptr_t>(luavm::g_mod) + ProtectedCallRva) return false;
    return std::find(std::begin(g_timerReturn), std::end(g_timerReturn), stack[EngineReturnAt]) != std::end(g_timerReturn);
}

constexpr int TypeEntity = 9, TypePanel = 22;       // GMod's public type numbers (LuaBase.h)

uint32_t RowOfCall(Realm realm, const GmodCostCall& c, const void* returnSlot, uint32_t& eventSid)
{
    if (!c.fn.id) return NoRow;
    if (c.fn.arg && c.arg2table)     // hook.Call(event, gamemode, ...)
    {
        AddHookCall(Of(realm), c.fn);
        eventSid = c.fn.argsid;
        return FindRow(KeyOf(realm, Kind::Hook, 0, eventSid), [&](RowData& r) { r.name = InternName(c.fn.arg, c.fn.arglen); });
    }
    const Kind kind = c.udtype == TypePanel ? Kind::Panel : c.udtype == TypeEntity ? Kind::Entity : CalledByTimer(returnSlot) ? Kind::Timer : Kind::Other;
    const uint64_t what = c.fn.func ? reinterpret_cast<uint64_t>(c.fn.id) : c.fn.sid;
    return FindRow(KeyOf(realm, kind, c.fn.line, what), [&](RowData& r)
    {
        r.source = InternChunk(c.fn);
        if (kind != Kind::Timer) r.name = Intern(c.key, strlen(c.key));
    });
}

bool Enter(lua_State* L, int nargs, const void* returnSlot)
{
    const uint32_t depth = g_depth.load(std::memory_order_relaxed);
    if (depth == MaxDepth) return false;
    const Realm realm = RealmOf(gmod_cost_state(L));
    if (realm == Realm::Count) return false;
    GmodCostCall call;
    gmod_cost_call(L, nargs, &call);
    Entry& e = g_entries[depth];
    e = {};
    e.L = L;
    e.slot = call.slot;
    e.row = RowOfCall(realm, call, returnSlot, e.eventSid);
    e.generation = g_generation;
    g_depth.store(depth + 1, std::memory_order_relaxed);
    e.start = __rdtsc();
    return true;
}

void Leave(uint32_t depth)
{
    const uint64_t now = __rdtsc();
    g_depth.store(depth, std::memory_order_relaxed);
    const Entry& e = g_entries[depth];
    const uint64_t ticks = now - e.start;
    bool nestedInItself = false;
    for (uint32_t i = 0; i < depth; i++) nestedInItself |= g_entries[i].row == e.row;
    if (depth) g_entries[depth - 1].nested += ticks;
    gmod_cost_setentry(depth ? g_entries[depth - 1].L : nullptr);
    if (e.generation == g_generation) ChargeCall(e.row, nestedInItself ? 0 : ticks, ticks - std::min(ticks, e.nested), ticks, 1);
}

DWORD g_gameThread;
bool OnGameThread() { return GetCurrentThreadId() == g_gameThread; }

// ---- the timer thread --------------------------------------------------------------------
// It asks for samples only while the game thread is inside a call the engine made into Lua. Where the
// game thread is, it notes itself, in a special user APC (Windows 11). Such an APC ends no wait but an
// alertable one. Older Windows: the timer thread suspends the game thread. That costs the game thread
// 20 to 30 us each time, so it is done less often.
constexpr uint32_t IntervalUs = 2000, IntervalSuspendingUs = 8000;
using QueueUserAPC2Fn = BOOL(WINAPI*)(PAPCFUNC, HANDLE, ULONG_PTR, int);
constexpr int ApcSpecialWithContext = 0x1 | 0x10000;    // QUEUE_USER_APC_FLAGS_SPECIAL_USER_APC | _CALLBACK_DATA_CONTEXT
QueueUserAPC2Fn g_queueApc;
HANDLE g_thread, g_timerStop, g_gameHandle;
uintptr_t g_stackBase;

// On the game thread, or while it is suspended: no call that could wait for a lock it holds.
void NoteTick(const CONTEXT& ctx, uint64_t weight)
{
    const uint32_t head = gmod_cost_head;
    GmodCostTick& t = gmod_cost_ticks[head % GMOD_COST_TICKS];
    t.time = __rdtsc();
    t.weight = weight;
    t.pc = ctx.Rip;
    const uintptr_t lo = gmod_cost_mclo, hi = gmod_cost_mchi;
    uint32_t found = 0;
    if (ctx.Rip - lo >= hi - lo && lo < hi && ctx.Rsp < g_stackBase)
    {
        auto sp = reinterpret_cast<const uintptr_t*>(ctx.Rsp);
        const size_t words = std::min<size_t>(GMOD_COST_SCAN, (g_stackBase - ctx.Rsp) / sizeof *sp);
        for (size_t i = 0; i < words && found < GMOD_COST_RETS; i++)
            if (sp[i] - lo < hi - lo) t.ret[found++] = sp[i];
    }
    while (found < GMOD_COST_RETS) t.ret[found++] = 0;
    gmod_cost_head = head + 1;
    gmod_cost_pending = 1;
}

void CALLBACK OnApc(ULONG_PTR p)
{
    auto data = reinterpret_cast<const APC_CALLBACK_DATA*>(p);
    if (g_on && g_depth.load(std::memory_order_relaxed) && data->ContextRecord) NoteTick(*data->ContextRecord, data->Parameter);
}

void AskForSample(uint64_t weight)
{
    if (g_queueApc)
    {
        g_queueApc(OnApc, g_gameHandle, static_cast<ULONG_PTR>(weight), ApcSpecialWithContext);
        return;
    }
    CONTEXT ctx;
    ctx.ContextFlags = CONTEXT_CONTROL;
    if (SuspendThread(g_gameHandle) == ~0u) return;
    if (GetThreadContext(g_gameHandle, &ctx) && g_depth.load(std::memory_order_relaxed)) NoteTick(ctx, weight);
    ResumeThread(g_gameHandle);
}

DWORD WINAPI TimerThread(void*)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    if (!timer) return 1;
    const HANDLE waits[2] = { g_timerStop, timer };
    const uint32_t interval = g_queueApc ? IntervalUs : IntervalSuspendingUs;
    uint32_t random = 0x9E3779B9;
    uint64_t last = __rdtsc(), usual = 0;
    for (;;)
    {
        // 0.5 to 1.5 intervals: a fixed one could fall in step with the frames
        random ^= random << 13; random ^= random >> 17; random ^= random << 5;
        LARGE_INTEGER due;
        due.QuadPart = -10LL * (interval / 2 + random % interval);
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0) break;
        const uint64_t now = __rdtsc(), passed = now - last;
        last = now;
        usual = usual ? usual + (static_cast<int64_t>(passed) - static_cast<int64_t>(usual)) / 64 : passed;
        // a sample after a long pause of this thread does not stand for all of the pause
        if (g_depth.load(std::memory_order_relaxed)) AskForSample(std::min(passed, usual * 4));
    }
    CloseHandle(timer);
    return 0;
}

uint64_t g_tsc0;
LARGE_INTEGER g_qpc0;

double NsPerTick()
{
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    const uint64_t tsc = __rdtsc();
    QueryPerformanceFrequency(&frequency);
    const double ns = static_cast<double>(now.QuadPart - g_qpc0.QuadPart) * 1e9 / static_cast<double>(frequency.QuadPart);
    return tsc > g_tsc0 && ns > 0 ? ns / static_cast<double>(tsc - g_tsc0) : 0;
}

Row Describe(uint32_t index, const Cost& c, double ns)
{
    const RowData& r = g_rows[index];
    auto toNs = [ns](uint64_t ticks) { return static_cast<uint64_t>(static_cast<double>(ticks) * ns); };
    const bool sampled = r.kind == Kind::Handler || r.kind == Kind::NetMessage || r.kind == Kind::CFunction || r.kind == Kind::Function || r.kind == Kind::File;
    const bool counted = !sampled || r.counting == Counting::Yes;
    Row out{};
    out.name = r.name;
    out.source = r.source;
    out.line = r.line;
    out.id = index;
    out.kind = r.kind;
    out.realm = r.realm;
    out.counted = counted;
    out.lastAbort = r.lastAbort;
    out.samples = c.samples;
    out.calls = counted ? c.calls : 0;
    out.inclusiveNs = toNs(c.inclusive);
    out.exclusiveNs = toNs(c.exclusive);
    out.worstNs = counted ? toNs(c.worst) : 0;
    out.interpretedNs = toNs(c.interpreted);
    out.allocBytes = c.bytes;
    return out;
}

constexpr uint32_t FramesBetweenLookups = 512;
void LookAtStates()
{
    for (uint32_t i = 0; i < Realms; i++)
    {
        lua_State* L = g_stateOf(static_cast<Realm>(i));
        if (!L) continue;
        const Realm realm = RealmOf(gmod_cost_state(L));
        if (realm != Realm::Count) FindLibraryFunctions(L, Of(realm));
    }
    FindTimerSites();
}
}   // namespace

// ---- interface ---------------------------------------------------------------------------
int Pcall(lua_State* L, int nargs, int nresults, int errfunc, const void* returnSlot)
{
    if (!OnGameThread()) return lua_pcall(L, nargs, nresults, errfunc);
    const uint32_t depth = g_depth.load(std::memory_order_relaxed);
    if (!Enter(L, nargs, returnSlot)) return lua_pcall(L, nargs, nresults, errfunc);
    const int status = lua_pcall(L, nargs, nresults, errfunc);
    Leave(depth);
    return status;
}

void Call(lua_State* L, int nargs, int nresults)
{
    // inside another call an error passes through here, and the outer call has the time already
    if (!OnGameThread() || g_depth.load(std::memory_order_relaxed) || !Enter(L, nargs, nullptr)) return lua_call(L, nargs, nresults);
    lua_call(L, nargs, nresults);
    Leave(0);
}

void SetStates(StateOfRealm states) { g_stateOf = states; }

bool Start()
{
    if (g_on) return true;
    if (g_stateOf == StateOfInterface && !luavm::g_on) return false;
    g_gameThread = GetCurrentThreadId();
    g_stackBase = reinterpret_cast<uintptr_t>(reinterpret_cast<const NT_TIB*>(NtCurrentTeb())->StackBase);
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_gameHandle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return false;
    const HMODULE kernel = GetModuleHandleW(L"kernelbase.dll");
    g_queueApc = kernel ? reinterpret_cast<QueueUserAPC2Fn>(GetProcAddress(kernel, "QueueUserAPC2")) : nullptr;
    g_timerStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread = g_timerStop ? CreateThread(nullptr, 0, TimerThread, nullptr, CREATE_SUSPENDED, nullptr) : nullptr;
    if (!g_thread)
    {
        if (g_timerStop) CloseHandle(g_timerStop);
        CloseHandle(g_gameHandle);
        return false;
    }
    ClearRows();
    g_depth = 0;
    for (State& s : g_states) s = {};
    QueryPerformanceCounter(&g_qpc0);
    g_tsc0 = __rdtsc();
    const GmodCostHooks hooks = { OnSample, OnSpan, OnCountedCall, OnClosed, OnAbort };
    gmod_cost_start(&hooks);
    g_on = true;
    LookAtStates();
    ReadNames();
    ResumeThread(g_thread);
    return true;
}

void Stop()
{
    if (!g_on) return;
    g_on = false;
    SetEvent(g_timerStop);
    WaitForSingleObject(g_thread, INFINITE);
    CloseHandle(g_thread);
    CloseHandle(g_timerStop);
    CloseHandle(g_gameHandle);
    gmod_cost_stop();
}

bool On() { return g_on; }

void EndFrame()
{
    if (!g_on || !OnGameThread()) return;
    if (g_frameNo % FramesBetweenLookups == 0) LookAtStates();
    if (g_unnamed) NameFunctions();
    g_side ^= 1;
    g_frameNo++;
    g_touchedCount[g_side] = 0;
}

uint32_t FrameRows(Row* out, uint32_t capacity)
{
    const uint32_t side = g_side ^ 1;
    uint32_t* rows = g_touched[side];
    const uint32_t count = g_touchedCount[side], n = std::min(count, capacity);
    std::partial_sort(rows, rows + n, rows + count, [side](uint32_t a, uint32_t b) { return g_rows[a].frame[side].exclusive > g_rows[b].frame[side].exclusive; });
    const double ns = NsPerTick();
    for (uint32_t i = 0; i < n; i++) out[i] = Describe(rows[i], g_rows[rows[i]].frame[side], ns);
    return n;
}

uint32_t Snapshot(Row* out, uint32_t capacity, bool resetWorst)
{
    const uint32_t n = std::min(g_rowCount, capacity);
    const double ns = NsPerTick();
    for (uint32_t i = 0; i < n; i++)
    {
        out[i] = Describe(i, g_rows[i].total, ns);
        if (resetWorst) g_rows[i].total.worst = 0;
    }
    return n;
}

uint32_t Generation() { return g_generation; }
}
