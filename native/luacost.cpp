// The tables and the timer of luacost.h. Everything but the timer thread runs on the game thread.
#define NOMINMAX
#include "luacost.h"
#include "luacost_names.h"
#include "luavm.h"
#include "obj/luajit/src/lj_gmodcost.h"
#include <intrin.h>
#include <algorithm>
#include <atomic>

namespace luacost
{
bool g_on;
void (*g_route)(bool on);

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

// Code from a file is named by its path. Other names of code are not kept: RunString takes any text
// for one, and addons put players' names there.
const char* InternChunk(const GmodCostFrame& f)
{
    constexpr char fromText[] = "[code from a string]", end[] = ".lua";
    constexpr uint32_t endLength = sizeof end - 1;
    const bool isPath = f.chunk && f.chunklen > endLength && f.chunk[0] == '@' && !memcmp(f.chunk + f.chunklen - endLength, end, endLength);
    return isPath ? Intern(f.chunk, f.chunklen) : Intern(fromText, sizeof fromText - 1);
}

// ---- rows --------------------------------------------------------------------------------
struct alignas(64) Cost              // one cache line: a call adds to one of these and nothing else
{
    uint64_t calls, inclusive, exclusive, worst, interpreted, bytes;   // times in TSC ticks
    uint32_t samples;
    uint32_t touched;                // 1: in this frame
    uint32_t inEveryFrame;           // 1: its calls are counted in every frame, not only in those with exact times
    uint32_t unused;

    void Add(const Cost& c, uint32_t framesPerCount)
    {
        calls += c.inEveryFrame ? c.calls : c.calls * framesPerCount;
        inclusive += c.inclusive;
        exclusive += c.exclusive;
        worst = std::max(worst, c.worst);
        interpreted += c.interpreted;
        bytes += c.bytes;
        samples += c.samples;
    }
};
static_assert(sizeof(Cost) == 64);

struct RowKey
{
    uint64_t kindRealmLine, what;    // what: string numbers of the VM or an address
    // whole words, as they were written: a wider load would wait for the stores
    bool operator==(const RowKey& o) const { return ((kindRealmLine ^ o.kindRealmLine) | (what ^ o.what)) == 0; }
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
    bool namedByPlace;               // CFunction: no name was found, so it has its module and offset for one
    uint32_t mark;                   // the last sample that counted it
    uint32_t trialCalls;             // Counting::Trial
    uint64_t trialTicks;
};

constexpr uint32_t RowSlots = 16384, NoRow = ~0u;
RowData g_rows[MaxRows];
uint32_t g_rowCount;
// next: row + 1, 0 = free. usual: ticks of a call when only some are timed, else 0.
// timed: calls timed one by one so far. longOnes: grows with every longer call, shrinks with every short one.
struct RowSlot { RowKey key; uint32_t next, timed, usual, longOnes; };
static_assert(sizeof(RowSlot) == 32);
alignas(64) RowSlot g_rowSlot[RowSlots];
Cost g_now[MaxRows], g_total[MaxRows];           // of the frame that runs; of all frames that ended
struct FrameRow { Cost cost; uint32_t row, unused[15]; };
FrameRow g_last[MaxRows];                        // the frame that ended last
uint32_t g_touched[MaxRows], g_touchedCount, g_lastCount;
uint32_t g_frames;
uint32_t g_unnamed;
uint32_t g_generation;
uint32_t g_mark;

RowKey KeyOf(Realm realm, Kind kind, int32_t line, uint64_t what)
{
    return { static_cast<uint64_t>(kind) | static_cast<uint64_t>(realm) << 8 | static_cast<uint64_t>(static_cast<uint32_t>(line)) << 32, what };
}

RowSlot& SlotOf(const RowKey& key)
{
    const uint64_t h = (key.kindRealmLine * 0x9E3779B97F4A7C15ull ^ key.what) * 0xD6E8FEB86659FD93ull;
    for (uint32_t i = static_cast<uint32_t>(h >> 48);; i++)
    {
        RowSlot& slot = g_rowSlot[i % RowSlots];
        if (!slot.next || slot.key == key) return slot;
    }
}

uint32_t KnownRow(const RowKey& key)
{
    const uint32_t next = SlotOf(key).next;
    return next ? next - 1 : NoRow;
}

// The row of a key. A new one is made with name and source from the caller; NoRow when the table is full.
template <class Describe> uint32_t FindRow(const RowKey& key, Describe describe)
{
    RowSlot& slot = SlotOf(key);
    if (slot.next) return slot.next - 1;
    if (g_rowCount == MaxRows) return NoRow;
    RowData& r = g_rows[g_rowCount];
    r = {};
    g_now[g_rowCount] = {};
    g_total[g_rowCount] = {};
    r.key = key;
    r.kind = static_cast<Kind>(key.kindRealmLine & 0xFF);
    r.realm = static_cast<Realm>(key.kindRealmLine >> 8 & 0xFF);
    r.line = static_cast<int32_t>(key.kindRealmLine >> 32);
    r.name = r.source = g_text;
    describe(r);
    slot.key = key;
    slot.next = ++g_rowCount;
    return g_rowCount - 1;
}

template <class Add> void Charge(uint32_t row, Add add)
{
    if (row == NoRow) return;
    Cost& c = g_now[row];
    if (!c.touched)
    {
        c.touched = 1;
        g_touched[g_touchedCount++] = row;
    }
    add(c);
}

// ---- names that may be kept --------------------------------------------------------------
// Addons put players' names and SteamIDs into names of events and messages. One is kept only when
// the engine itself has it (luacost_names.h), or after it was seen in more than 20 of the engine's
// calls and for more than a second. The time of the others is in one row for each kind.
constexpr uint32_t NameSlotsSeen = 8192, NameCallsNeeded = 20;
constexpr uint64_t NameMsNeeded = 1000;
struct NameSeen { uint32_t sid; Realm realm; uint32_t calls, lastCall; uint64_t firstMs; };
NameSeen g_namesSeen[NameSlotsSeen];
uint32_t g_namesSeenCount;
uint32_t g_callNo;                   // of the engine's calls that are not inside another
constexpr uint32_t OtherNamesSid = ~0u;
constexpr char OtherNames[] = "other names";

bool MayKeep(Realm realm, uint32_t sid, const char* name, uint32_t length)
{
    if (!name || !length || length > 96) return false;
    if (IsEngineName({ name, length })) return true;
    if (g_namesSeenCount > NameSlotsSeen / 4 * 3)
    {
        memset(g_namesSeen, 0, sizeof g_namesSeen);
        g_namesSeenCount = 0;
    }
    for (uint32_t i = sid * 0x9E3779B1u >> 19;; i++)
    {
        NameSeen& n = g_namesSeen[i % NameSlotsSeen];
        if (n.calls && (n.sid != sid || n.realm != realm)) continue;
        const uint64_t now = GetTickCount64();
        if (!n.calls)
        {
            n = { sid, realm, 1, g_callNo, now };
            g_namesSeenCount++;
            return false;
        }
        if (n.lastCall != g_callNo)
        {
            n.lastCall = g_callNo;
            n.calls++;
        }
        return n.calls > NameCallsNeeded && now - n.firstMs > NameMsNeeded;
    }
}

void ClearSites();
void TakeOver();

void ClearRows()
{
    TakeOver();
    memset(g_rowSlot, 0, sizeof g_rowSlot);
    memset(g_namesSeen, 0, sizeof g_namesSeen);
    g_namesSeenCount = 0;
    g_rowCount = 0;
    g_touchedCount = g_lastCount = 0;
    g_unnamed = 0;
    g_generation++;
    ClearSites();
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
uint64_t g_namesReadMs;              // when the names of C functions were last read (ReadNames)

void AddHookCall(State& s, uint32_t sid, int32_t line)
{
    if (!sid) return;
    for (const FunctionId& id : s.hookCall) if (id.sid == sid && id.line == line) return;
    s.hookCall[s.hookCalls++ % _countof(s.hookCall)] = { sid, line };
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
    if (gmod_cost_global(L, "hook", "Call", &f) && !f.func) AddHookCall(s, f.sid, f.line);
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
        g_namesReadMs = 0;           // its functions are others: the next one without a name has them read at once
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
        r.namedByPlace = !name;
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
    const auto keyFor = [&](uint32_t sid) { return KeyOf(realm, kind, f.line, f.sid | static_cast<uint64_t>(sid) << 32); };
    const uint32_t row = KnownRow(keyFor(nameSid));
    if (row != NoRow) return row;
    const bool keep = MayKeep(realm, nameSid, name, nameLen);
    return FindRow(keyFor(keep ? nameSid : OtherNamesSid), [&](RowData& r)
    {
        r.name = keep ? Intern(name, nameLen) : Intern(OtherNames, sizeof OtherNames - 1);
        r.source = InternChunk(f);
    });
}

// The engine's calls that go on now, outermost first.
struct Entry
{
    lua_State* L;
    const void* returnSlot;          // see Pcall; there as long as the call goes on
    uint64_t start, nested;          // start 0: not timed. nested: time of the calls made during this one
    uint64_t sampled;                // in a frame without exact times: what the samples say so far
    RowSlot* timing;                 // of the row
    GmodCostId id;
    uint32_t row, generation;
    uint32_t eventSid;               // Hook: the event, else 0
    uint32_t head;                   // gmod_cost_head at the start of a call that is not timed
};
constexpr uint32_t MaxDepth = 64;
Entry g_entries[MaxDepth];
uint32_t g_depth;

uint32_t RowOfSampledCall(Entry& e, const GmodCostFrame* frames, int n);

// A frame without exact times: what the samples found belongs to the engine's calls that go on, too.
void ChargeSampledCalls(uint64_t ticks, uint32_t samples)
{
    const uint32_t mark = ++g_mark;
    for (uint32_t d = g_depth; d-- > 0;)
    {
        Entry& e = g_entries[d];
        e.sampled += ticks;
        const uint32_t row = RowOfSampledCall(e, nullptr, 0);
        const bool innermost = d + 1 == g_depth;
        if (row == NoRow || g_rows[row].mark == mark) continue;     // a row that is there twice is counted once
        g_rows[row].mark = mark;
        Charge(row, [&](Cost& c)
        {
            c.inclusive += ticks;
            c.exclusive += innermost ? ticks : 0;
            c.samples += samples;
        });
    }
}

constexpr uint32_t CountFromSamples = 4;   // a C function with so many samples has its calls counted

void OnSample(const GmodCostSample* s)
{
    TakeOver();
    Realm realm = RealmOf(s->g);
    if (realm == Realm::Count) return;
    const State& state = Of(realm);
    const GmodCostFrame* f = s->frames;
    const int n = s->nframes;
    if (!gmod_cost_exact)
    {
        // the rows first: the stack below is read with what they say
        for (uint32_t d = 0; d < g_depth; d++) RowOfSampledCall(g_entries[d], f, n);
        if (s->ticks) ChargeSampledCalls(s->ticks, 1);
    }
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
        if (r.counting == Counting::No && g_total[leaf].samples + g_now[leaf].samples >= CountFromSamples && gmod_cost_count(reinterpret_cast<lua_CFunction>(r.key.what))) r.counting = Counting::Trial;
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
            for (uint32_t d = g_depth; d-- > 0;)
            {
                const Entry& e = g_entries[d];
                if (!e.eventSid || e.L != f[i].L || e.id.slot != f[i].slot || e.generation != g_generation || e.row == NoRow) continue;
                const RowData& hook = g_rows[e.row];
                const char* event = hook.key.what == OtherNamesSid ? nullptr : hook.name;
                handler = CalledForRow(realm, Kind::Handler, f[i], e.eventSid, event, event ? static_cast<uint32_t>(strlen(event)) : 0);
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
    // the collector comes here with every step: its row is looked up once for as long as the rows stay
    static struct { uint32_t generation, row; } known[Realms][2];
    auto& k = known[static_cast<size_t>(realm)][collector];
    if (k.generation != g_generation || k.row == NoRow)
    {
        k.generation = g_generation;
        k.row = FindRow(KeyOf(realm, collector ? Kind::Collector : Kind::Compiler, 0, 0), [&](RowData& r)
        {
            const char* name = collector ? "garbage collection" : "trace compiler";
            r.name = Intern(name, strlen(name));
        });
    }
    ChargeCall(k.row, ticks, ticks, ticks, done ? 1 : 0);
    if (k.row != NoRow) g_now[k.row].inEveryFrame = 1;
    if (!gmod_cost_exact) ChargeSampledCalls(ticks, 0);     // an exact time of the call has it in it as well
}

// One call of a counted C function. Counting costs about 30 ns, so cheap functions are left out.
int OnCountedCall(void* vm, lua_CFunction f, uint64_t ticks)
{
    constexpr uint32_t trialCalls = 256;
    const Realm realm = RealmOf(vm);
    if (realm == Realm::Count) return 1;
    const uint32_t row = KnownRow(KeyOf(realm, Kind::CFunction, 0, reinterpret_cast<uint64_t>(f)));
    if (row == NoRow) return 1;      // counted for another state
    RowData& r = g_rows[row];
    if (r.counting != Counting::Trial && r.counting != Counting::Yes) return 1;
    Charge(row, [&](Cost& c) { c.calls++; c.worst = std::max(c.worst, ticks); });
    if (r.counting == Counting::Yes) return 1;
    r.trialTicks += ticks;
    if (++r.trialCalls < trialCalls) return 1;
    const bool worthIt = r.trialTicks / trialCalls > 6000;   // TSC ticks: 1.5 to 2 us
    r.counting = worthIt ? Counting::Yes : Counting::TooCheap;
    return worthIt;
}

// A trace that began in this function was given up; the reason of a blacklisting stays.
void OnAbort(const GmodJitAbort* a)
{
    const Realm realm = RealmOf(a->g);
    if (realm == Realm::Count) return;
    const uint32_t row = KnownRow(KeyOf(realm, Kind::Function, a->firstline, a->sid));
    if (row != NoRow && (a->val == 0 || !g_rows[row].lastAbort)) g_rows[row].lastAbort = static_cast<uint8_t>(a->reason + 1);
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

RowKey KeyOfCall(Realm realm, const GmodCostId& id, const void* returnSlot)
{
    if (id.event) return KeyOf(realm, Kind::Hook, 0, id.event);
    const Kind kind = id.udtype == TypePanel ? Kind::Panel : id.udtype == TypeEntity ? Kind::Entity : CalledByTimer(returnSlot) ? Kind::Timer : Kind::Other;
    return KeyOf(realm, kind, id.line, id.cfunc ? reinterpret_cast<uint64_t>(id.cfunc) : id.sid);
}

uint32_t OtherHooksRow(Realm realm)
{
    return FindRow(KeyOf(realm, Kind::Hook, 0, OtherNamesSid), [](RowData& r) { r.name = Intern(OtherNames, sizeof OtherNames - 1); });
}

// The function's name in the row of a panel's, an entity's or another function, when the engine has it.
void NameAfterKey(RowData& r, uint32_t keysid)
{
    if (r.kind == Kind::Timer || !keysid) return;
    for (std::string_view name : EngineNames)
        if (gmod_cost_sid(name.data(), name.size()) == keysid) r.name = Intern(name.data(), static_cast<uint32_t>(name.size()));
}

// The row of a call in a frame without exact times, looked up when something was sampled in it. A new one is made
// from the function's place on the sampled stack; its name comes with the first exact call (Enter).
uint32_t RowOfSampledCall(Entry& e, const GmodCostFrame* frames, int n)
{
    if (e.generation != g_generation) return NoRow;
    if (e.row != NoRow || e.id.slot < 0) return e.row;
    const Realm realm = RealmOf(gmod_cost_state(e.L));
    if (realm == Realm::Count) return NoRow;
    if (e.id.event) AddHookCall(Of(realm), e.id.sid, e.id.line);
    const RowKey key = KeyOfCall(realm, e.id, e.returnSlot);
    e.row = KnownRow(key);
    if (e.row != NoRow) return e.row;
    const GmodCostFrame* f = std::find_if(frames, frames + n, [&](const GmodCostFrame& frame) { return frame.L == e.L && frame.slot == e.id.slot; });
    if (f == frames + n) return NoRow;
    if (e.id.event)
    {
        const bool named = f->argsid == e.id.event && MayKeep(realm, e.id.event, f->arg, f->arglen);
        e.row = named ? FindRow(key, [&](RowData& r) { r.name = Intern(f->arg, f->arglen); }) : OtherHooksRow(realm);
    }
    else if (!f->func && f->sid == e.id.sid && f->line == e.id.line) e.row = FindRow(key, [&](RowData& r) { r.source = InternChunk(*f); });
    return e.row;
}

// The row of a call, which was not there yet or cannot have one of its own yet.
uint32_t NewRowOfCall(lua_State* L, int nargs, Realm realm, const RowKey& key, uint32_t event)
{
    GmodCostCall c;
    gmod_cost_call(L, nargs, &c);
    if (!c.fn.id) return NoRow;
    if (event)
    {
        if (MayKeep(realm, event, c.fn.arg, c.fn.arglen)) return FindRow(key, [&](RowData& r) { r.name = Intern(c.fn.arg, c.fn.arglen); });
        return OtherHooksRow(realm);
    }
    return FindRow(key, [&](RowData& r)
    {
        if (!c.fn.func) r.source = InternChunk(c.fn);
        NameAfterKey(r, c.keysid);
    });
}

// Two reads of the time stamp counter cost more than all the rest of the recorder. So of the calls
// of rows whose calls take less than about 1 us, one in 32 is timed, at random distances; the others
// count as the average of those. Rows with more than about one longer call in a thousand are timed in
// full. Rarer ones cannot be told from interrupts: they go into the average, so their time is not
// lost but spread over the calls that follow. A long call is also found by the samples during it.
constexpr uint32_t ShortTicks = 4000, TimedBeforeSome = 64;
constexpr uint32_t LongOne = 1024, TooManyLongOnes = 2 * LongOne, MostLongOnes = 8 * LongOne;
uint32_t g_random = 0x9E3779B9;
RowSlot g_noTiming;

uint32_t DistanceToTimed()
{
    g_random = g_random * 0x915F77F5u + 1;
    return 1 + (g_random >> 24) % 63;
}

bool TimeThisOne()
{
    if (--gmod_cost_fast.untiltimed) return false;
    gmod_cost_fast.untiltimed = DistanceToTimed();
    return true;
}

void NoteDuration(RowSlot& r, uint64_t ticks)
{
    const int32_t t = static_cast<int32_t>(std::min<uint64_t>(ticks, 16 * ShortTicks));
    if (ticks >= ShortTicks) r.longOnes = std::min(r.longOnes + LongOne, MostLongOnes);
    else if (r.longOnes) r.longOnes--;
    if (!r.usual)
    {
        if (++r.timed >= TimedBeforeSome && !r.longOnes) r.usual = static_cast<uint32_t>(t) + 1;
    }
    else if (r.longOnes > TooManyLongOnes) r.usual = r.timed = 0;
    else r.usual = static_cast<uint32_t>(std::max<int32_t>(1, static_cast<int32_t>(r.usual) + (t - static_cast<int32_t>(r.usual)) / 16));
}

// The sites of short calls, one cache line each. A call that is not timed and during which nothing
// was sampled is only counted by gmod_cost_pcall; EndFrame charges the rows. Addresses of functions
// name a site, and after a collection another function can have one's address, so all are forgotten
// now and then.
static_assert(sizeof(GmodCostSite) == 64);
constexpr uint32_t FramesPerSites = 256;

void ChargeSite(GmodCostSite& s)
{
    if (!s.calls) return;
    const uint64_t ticks = uint64_t(s.calls) * s.usual;
    ChargeCall(s.row, ticks, ticks, std::min(s.usual, ShortTicks), s.calls);
    s.calls = 0;
}

void ChargeSites()
{
    for (uint32_t i = 0; i < gmod_cost_fast.nlisted; i++)
    {
        GmodCostSite& s = gmod_cost_sites[gmod_cost_fast.listed[i]];
        ChargeSite(s);
        s.listed = 0;
    }
    gmod_cost_fast.nlisted = 0;
}

// A call that gmod_cost_pcall only counts gets its entry when something wants to know more.
void TakeOver()
{
    const GmodCostSite* s = gmod_cost_fast.cur;
    if (!s) return;
    gmod_cost_fast.cur = nullptr;
    g_callNo++;
    Entry& e = g_entries[0];
    e = {};
    e.L = gmod_cost_entry;
    e.row = s->row;
    e.eventSid = s->eventsid;
    e.generation = g_generation;
    e.timing = static_cast<RowSlot*>(s->timing);
    e.id.slot = s->sid ? gmod_cost_fast.slot : -1;    // a C function's samples are taken when it ends
    e.id.sid = s->sid;
    e.id.line = s->line;
    g_depth = 1;
}

void ClearSites()
{
    TakeOver();
    memset(gmod_cost_sites, 0, sizeof gmod_cost_sites);
    gmod_cost_fast.nlisted = 0;
}

// The row's calls are not short any more.
void ForgetSites(uint32_t row)
{
    for (GmodCostSite& s : gmod_cost_sites)
    {
        if (s.row != row) continue;
        ChargeSite(s);
        s.fn = 0;
    }
}

void LearnSite(lua_State* L, int nargs, const Entry& e)
{
    int hit;
    GmodCostSite& s = *gmod_cost_site(L, nargs, &hit);
    ChargeSite(s);
    if (!hit) gmod_cost_siteset(&s, L, nargs);
    s.row = e.row;
    s.eventsid = e.eventSid;
    s.timing = e.timing;
    s.usual = e.timing->usual;
}

bool Enter(lua_State* L, int nargs, const void* returnSlot, bool timeIt = false)
{
    TakeOver();
    const uint32_t depth = g_depth;
    if (depth == MaxDepth) return false;
    const Realm realm = RealmOf(gmod_cost_state(L));
    if (realm == Realm::Count) return false;
    if (!depth) g_callNo++;
    Entry& e = g_entries[depth];
    e.L = L;
    e.nested = 0;
    e.row = NoRow;
    e.timing = &g_noTiming;
    e.generation = g_generation;
    e.eventSid = 0;
    if (gmod_cost_callid(L, nargs, &e.id))
    {
        const GmodCostId& id = e.id;
        if (id.event)
        {
            AddHookCall(Of(realm), id.sid, id.line);
            e.eventSid = id.event;
        }
        const RowKey key = KeyOfCall(realm, id, returnSlot);
        const Kind kind = static_cast<Kind>(key.kindRealmLine & 0xFF);
        RowSlot& known = SlotOf(key);
        if (known.next)
        {
            e.row = known.next - 1;
            e.timing = &known;
            if (!known.timed && !id.event && !*g_rows[e.row].name)      // a sample may have made the row, without a name
            {
                GmodCostCall c;
                gmod_cost_call(L, nargs, &c);
                NameAfterKey(g_rows[e.row], c.keysid);
            }
            // whether a call is a timer's is not known from the site, so the kinds that may be one get none
            if (known.usual && (kind == Kind::Hook || kind == Kind::Panel || kind == Kind::Entity)) LearnSite(L, nargs, e);
            // the row's costs are written when the call ends: fetched now, they are there by then
            _mm_prefetch(reinterpret_cast<const char*>(&g_now[e.row]), _MM_HINT_T0);
        }
        else e.row = NewRowOfCall(L, nargs, realm, key, id.event);
    }
    else e.id.slot = -1;
    gmod_cost_entry = L;
    g_depth = depth + 1;
    e.head = gmod_cost_head;
    e.start = !e.timing->usual || timeIt || TimeThisOne() ? __rdtsc() : 0;
    return true;
}

// Sampled just as the call ended.
uint64_t TakeSampledAtEnd(const Entry& e)
{
    const uint64_t sampled = gmod_cost_take();
    if (!sampled || e.id.slot < 0 || e.generation != g_generation) return sampled;
    const bool isC = e.id.cfunc != nullptr;
    const uint32_t function = KnownRow(KeyOf(RealmOf(gmod_cost_state(e.L)), isC ? Kind::CFunction : Kind::Function, e.id.line,
        isC ? reinterpret_cast<uint64_t>(e.id.cfunc) : e.id.sid));
    Charge(function, [&](Cost& c) { c.exclusive += sampled; c.inclusive += sampled; c.samples++; });
    return sampled;
}

// The end of a call that gmod_cost_pcall began.
void Leave(uint32_t depth);
void OnEnded(uint32_t head)
{
    TakeOver();
    Entry& e = g_entries[0];
    e.start = 0;
    e.head = head;
    if (e.generation != g_generation) e.timing = &g_noTiming;
    Leave(0);
}

void Leave(uint32_t depth)
{
    const Entry& e = g_entries[depth];
    const bool current = e.generation == g_generation;
    uint64_t ticks;
    if (e.start)
    {
        ticks = __rdtsc() - e.start;
        if (current && e.timing != &g_noTiming)
        {
            const uint32_t usual = e.timing->usual;
            NoteDuration(*e.timing, ticks);
            if (usual && !e.timing->usual) ForgetSites(e.row);
        }
    }
    else
    {
        ticks = current ? e.timing->usual : 0;
        if (gmod_cost_head != e.head) ticks = std::max(ticks, __rdtsc() - gmod_cost_ticks[e.head % GMOD_COST_TICKS].time);
    }
    g_depth = depth;
    if (gmod_cost_ctl.pending) TakeSampledAtEnd(e);
    bool nestedInItself = false;
    if (depth)
    {
        for (uint32_t i = 0; i < depth; i++) nestedInItself |= g_entries[i].row == e.row;
        g_entries[depth - 1].nested += ticks;
    }
    gmod_cost_entry = depth ? g_entries[depth - 1].L : nullptr;
    if (current) ChargeCall(e.row, nestedInItself ? 0 : ticks, ticks - std::min(ticks, e.nested), ticks, 1);
}

// ---- frames without exact times ----------------------------------------------------------
// Exact times cost most by what they touch: rows, slots and names that nothing else has put into the cache. So they are
// taken in one frame of ExactTimesOneFrameIn, chosen at random within every ExactTimesOneFrameIn frames, and the calls counted there stand for
// those of all. In the other frames a call only notes what it is, from what the VM reads anyway, and the samples during it
// give its row its time. Both are right on average, so a row's times are the plain sum of the two. A frame that ran long
// shows its calls either way.
//
// The kind of frame changes only at the end of one, and only while the engine is in no call: every call ends as it began.
bool g_exactInEveryFrame;
uint32_t g_frameOfRound, g_exactFrame;      // of ExactTimesOneFrameIn frames
uint32_t g_framesPerCount = 1;              // how many frames the calls counted in this one stand for

void ChooseNextFrame()
{
    g_frameOfRound = (g_frameOfRound + 1) % ExactTimesOneFrameIn;
    if (!g_frameOfRound)
    {
        g_random = g_random * 0x915F77F5u + 1;
        g_exactFrame = (g_random >> 24) % ExactTimesOneFrameIn;
    }
    const bool chosen = g_frameOfRound == g_exactFrame;
    if (!gmod_cost_entry) gmod_cost_exact = g_exactInEveryFrame || chosen;
    g_framesPerCount = chosen && !g_exactInEveryFrame ? ExactTimesOneFrameIn : 1;
}

// False for a state that is not GMod's.
bool BeginSampledCall(lua_State* L, int nargs, const void* returnSlot)
{
    if (g_depth == MaxDepth || (!gmod_cost_attached(L) && RealmOf(gmod_cost_state(L)) == Realm::Count)) return false;
    if (!g_depth) g_callNo++;
    Entry& e = g_entries[g_depth++];
    e.L = L;
    e.returnSlot = returnSlot;
    e.sampled = 0;
    e.row = NoRow;
    e.generation = g_generation;
    e.head = gmod_cost_head;
    e.eventSid = 0;
    if (gmod_cost_callid(L, nargs, &e.id)) e.eventSid = e.id.event;
    else e.id.slot = -1;
    gmod_cost_entry = L;
    return true;
}

// depth: where it began, as for Leave. The recorder may have been stopped and started again since.
void EndSampledCall(uint32_t depth)
{
    Entry& e = g_entries[depth];
    if (gmod_cost_ctl.pending)
        if (const uint64_t sampled = TakeSampledAtEnd(e)) ChargeSampledCalls(sampled, 1);
    if (gmod_cost_head != e.head && e.row != NoRow && e.generation == g_generation)
    {
        // It lasted at least from its first sample to now. The ring has forgotten that one when the call was very long.
        const bool kept = gmod_cost_head - e.head <= GMOD_COST_TICKS;
        const uint64_t lasted = kept ? __rdtsc() - gmod_cost_ticks[e.head % GMOD_COST_TICKS].time : e.sampled;
        Charge(e.row, [&](Cost& c) { c.worst = std::max(c.worst, lasted); });
    }
    g_depth = depth;
    gmod_cost_entry = depth ? g_entries[depth - 1].L : nullptr;
}

DWORD g_gameThread;
bool OnGameThread() { return __readgsdword(0x48) == g_gameThread; }    // GetCurrentThreadId, without a call

// ---- the timer thread --------------------------------------------------------------------
// It asks for samples while the game thread is inside a call the engine made into Lua. In a C function
// the next poll tells all there is to know. In Lua code the game thread may be in machine code, and it
// notes itself where, in a special user APC (Windows 11). lj_gmodapi.h has why that cannot reach it in
// the engine's code. Older Windows: the timer thread suspends the game thread and looks. That costs the
// game thread 20 to 30 us each time, so it is done less often.
//
// Both take some microseconds before the game thread can be asked, longer than many functions run. So
// nothing is decided before that: a look at the start would find the functions that follow a C function
// too seldom.
//
// While the recorder rests (Rest) nothing is asked for: asking stops every processor of the game for
// a moment, and nobody takes the samples then. The thread looks every RestingIntervalUs whether that
// is over.
constexpr uint32_t IntervalUs = 2000, IntervalSuspendingUs = 8000, RestingIntervalUs = 100000;
std::atomic<bool> g_resting;
using QueueUserAPC2Fn = BOOL(WINAPI*)(PAPCFUNC, HANDLE, ULONG_PTR, int);
constexpr int ApcSpecialWithContext = 0x1 | 0x10000;    // QUEUE_USER_APC_FLAGS_SPECIAL_USER_APC | _CALLBACK_DATA_CONTEXT
QueueUserAPC2Fn g_queueApc;
bool g_suspend;
HANDLE g_thread, g_timerStop, g_gameHandle;
uintptr_t g_stackBase;

// ctx: nullptr when the thread is in a C function or just leaves Lua.
void NoteTick(const CONTEXT* ctx, uint64_t weight)
{
    const uint32_t head = gmod_cost_head;
    GmodCostTick& t = gmod_cost_ticks[head % GMOD_COST_TICKS];
    t.time = __rdtsc();
    t.weight = weight;
    t.pc = ctx ? ctx->Rip : GMOD_COST_LEFT;
    const uintptr_t lo = gmod_cost_mclo, hi = gmod_cost_mchi;
    uint32_t found = 0;
    if (ctx && ctx->Rip - lo >= hi - lo && lo < hi && ctx->Rsp < g_stackBase)
    {
        auto sp = reinterpret_cast<const uintptr_t*>(ctx->Rsp);
        const size_t words = std::min<size_t>(GMOD_COST_SCAN, (g_stackBase - ctx->Rsp) / sizeof *sp);
        for (size_t i = 0; i < words && found < GMOD_COST_RETS; i++)
            if (sp[i] - lo < hi - lo) t.ret[found++] = sp[i];
    }
    while (found < GMOD_COST_RETS) t.ret[found++] = 0;
    gmod_cost_head = head + 1;
    gmod_cost_ctl.pending = 1;
}

void CALLBACK OnApc(ULONG_PTR p)
{
    auto data = reinterpret_cast<const APC_CALLBACK_DATA*>(p);
    // waiting for this APC on the way out of Lua, the stack may still hold addresses of machine code
    NoteTick(gmod_cost_ctl.inlua ? data->ContextRecord : nullptr, data->Parameter);
    gmod_cost_ask();
    _ReadWriteBarrier();
    gmod_cost_ctl.sending = 0;
}

// Only while no APC is on its way.
void AskForSample(uint64_t weight)
{
    if (g_queueApc)
    {
        gmod_cost_ctl.sending = GMOD_COST_ASKING;
        FlushProcessWriteBuffers();
        auto sending = reinterpret_cast<volatile long*>(&gmod_cost_ctl.sending);
        for (long seen = *sending; gmod_cost_ctl.inlua; seen = *sending)
        {
            if (_InterlockedCompareExchange(sending, GMOD_COST_COMING, seen) != seen) continue;
            if (g_queueApc(OnApc, g_gameHandle, static_cast<ULONG_PTR>(weight), ApcSpecialWithContext)) return;
            break;
        }
        if (gmod_cost_entry) NoteTick(nullptr, weight);
        _ReadWriteBarrier();
        gmod_cost_ctl.sending = 0;
        return;
    }
    CONTEXT ctx;
    ctx.ContextFlags = CONTEXT_CONTROL;
    if (SuspendThread(g_gameHandle) == ~0u) return;
    // the thread stands still only once its context was read; no lock it may hold is needed until it goes on
    if (GetThreadContext(g_gameHandle, &ctx) && gmod_cost_entry)
    {
        const bool inLua = gmod_cost_ctl.inlua;
        NoteTick(inLua ? &ctx : nullptr, weight);
        if (inLua) gmod_cost_ask();
    }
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
        const bool resting = g_resting.load(std::memory_order_relaxed);
        LARGE_INTEGER due;
        due.QuadPart = -10LL * (resting ? RestingIntervalUs : interval / 2 + random % interval);
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0) break;
        if (resting) { last = __rdtsc(); continue; }        // a rest is no pause of this thread that a sample would stand for
        if (gmod_cost_ctl.sending) continue;                // its time goes to the next
        const uint64_t now = __rdtsc(), passed = now - last;
        last = now;
        usual = usual ? usual + (static_cast<int64_t>(passed) - static_cast<int64_t>(usual)) / 64 : passed;
        // a sample after a long pause of this thread does not stand for all of the pause
        AskForSample(std::min(passed, usual * 4));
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
    out.namedByPlace = r.namedByPlace;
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
    if (!g_on || !OnGameThread()) return lua_pcall(L, nargs, nresults, errfunc);
    if (!gmod_cost_exact)
    {
        const uint32_t depth = g_depth;
        const bool noted = BeginSampledCall(L, nargs, returnSlot);
        const int ended = lua_pcall(L, nargs, nresults, errfunc);
        if (noted) EndSampledCall(depth);
        return ended;
    }
    int status = gmod_cost_pcall(L, nargs, nresults, errfunc);
    if (status >= 0) return status;
    TakeOver();
    const bool timeIt = gmod_cost_fast.untiltimed == 0;
    if (timeIt) gmod_cost_fast.untiltimed = DistanceToTimed();
    const uint32_t depth = g_depth;
    if (!Enter(L, nargs, returnSlot, timeIt)) return lua_pcall(L, nargs, nresults, errfunc);
    status = lua_pcall(L, nargs, nresults, errfunc);
    Leave(depth);
    return status;
}

void Call(lua_State* L, int nargs, int nresults)
{
    // inside another call an error passes through here, and the outer call has the time already
    if (!g_on || !OnGameThread() || gmod_cost_entry) return lua_call(L, nargs, nresults);
    if (!gmod_cost_exact)
    {
        const bool noted = BeginSampledCall(L, nargs, nullptr);
        lua_call(L, nargs, nresults);
        if (noted) EndSampledCall(0);
        return;
    }
    if (!Enter(L, nargs, nullptr)) return lua_call(L, nargs, nresults);
    lua_call(L, nargs, nresults);
    Leave(0);
}

void SetStates(StateOfRealm states) { g_stateOf = states; }
void SampleBySuspending(bool on) { g_suspend = on; }
void TimeEveryFrame(bool on) { g_exactInEveryFrame = on; }
uint64_t AllocatedBytes() { return gmod_cost_allocated(); }

bool Start()
{
    if (g_on) return true;
    if (g_stateOf == StateOfInterface && !luavm::g_on) return false;
    g_gameThread = GetCurrentThreadId();
    g_stackBase = reinterpret_cast<uintptr_t>(reinterpret_cast<const NT_TIB*>(NtCurrentTeb())->StackBase);
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_gameHandle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return false;
    const HMODULE kernel = GetModuleHandleW(L"kernelbase.dll");
    g_queueApc = kernel && !g_suspend ? reinterpret_cast<QueueUserAPC2Fn>(GetProcAddress(kernel, "QueueUserAPC2")) : nullptr;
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
    const GmodCostHooks hooks = { OnSample, OnSpan, OnCountedCall, OnClosed, OnAbort, OnEnded };
    gmod_cost_start(&hooks);
    g_on = true;
    g_resting.store(false, std::memory_order_relaxed);
    g_frames = 0;
    g_framesPerCount = 1;
    if (g_route) g_route(true);
    LookAtStates();
    ReadNames();
    ResumeThread(g_thread);
    return true;
}

void Stop()
{
    if (!g_on) return;
    g_on = false;
    if (g_route) g_route(false);
    SetEvent(g_timerStop);
    WaitForSingleObject(g_thread, INFINITE);
    CloseHandle(g_thread);
    CloseHandle(g_timerStop);
    CloseHandle(g_gameHandle);
    gmod_cost_stop();
}

bool On() { return g_on; }

void Rest(bool resting) { g_resting.store(resting, std::memory_order_relaxed); }

void EndFrame()
{
    if (!g_on || !OnGameThread()) return;
    if (g_frames++ % FramesBetweenLookups == 0) LookAtStates();
    if (g_unnamed) NameFunctions();
    ChargeSites();
    if (g_frames % FramesPerSites == 0) ClearSites();
    for (uint32_t i = 0; i < g_touchedCount; i++)
    {
        const uint32_t row = g_touched[i];
        g_last[i].cost = g_now[row];
        g_last[i].row = row;
        g_total[row].Add(g_now[row], g_framesPerCount);
        g_now[row] = {};
    }
    g_lastCount = g_touchedCount;
    g_touchedCount = 0;
    ChooseNextFrame();
}

uint32_t FrameRows(Row* out, uint32_t capacity)
{
    const uint32_t n = std::min(g_lastCount, capacity);
    std::partial_sort(g_last, g_last + n, g_last + g_lastCount, [](const FrameRow& a, const FrameRow& b) { return a.cost.exclusive > b.cost.exclusive; });
    const double ns = NsPerTick();
    for (uint32_t i = 0; i < n; i++) out[i] = Describe(g_last[i].row, g_last[i].cost, ns);
    return n;
}

uint32_t Snapshot(Row* out, uint32_t capacity, bool resetWorst)
{
    const uint32_t n = std::min(g_rowCount, capacity);
    const double ns = NsPerTick();
    for (uint32_t i = 0; i < n; i++)
    {
        out[i] = Describe(i, g_total[i], ns);
        if (resetWorst) g_total[i].worst = 0;
    }
    return n;
}

uint32_t Generation() { return g_generation; }
}
