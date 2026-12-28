// The history of networked values the client interpolates between. Every frame UpdateClientSideAnimations (client.dll 1A7900)
// goes over all animated entities, and each notes the values its animation has changed (1B7B10): compare the value with the
// newest entry, add an entry, drop the entries that are too old. The arithmetic is small; the time goes into waiting for
// memory, because entity, list of variables, variable, history and value lie one behind the other in different places.
//
// Record stands for 1B7B10 and does the six known kinds of variable without a virtual call. Walk stands for 1A7900 and brings
// the memory of the next entities into the cache, one step of that chain per entity.
//
// Looking ahead only reads, and nothing it read is used later: a player's update runs Lua, which may change or remove any other
// entity, so every step starts from the list again and Record reads all values when it is their turn. Virtual calls that may
// reach other code (of an entity, or a variable of an unknown kind) are the shipped ones in the shipped order.
#pragma once
#include <algorithm>
#include <iterator>
#include <xmmintrin.h>

#include "detour.h"

namespace varhistory
{
using enginepatch::At;
using enginepatch::FunctionSite;
using enginepatch::Method;

constexpr FunctionSite UpdateAnimations = { 0x1A7900, 0xAF, 0xbdf058a381b37a97ull };
constexpr FunctionSite RecordVariables = { 0x1B7B10, 0x129, 0x23aa5d87345f4d8full };
constexpr FunctionSite Inlined[] = {
    { 0x1A78B0, 0x44, 0x4957505b458dec40ull },                                               // an entity's animation update
    { 0x7C5E0, 0x5, 0x9485d82d4fc61456ull },                                                 // a variable: its type,
    { 0x1A2780, 0x199, 0x31617bc1eafe191cull }, { 0x1B7630, 0x19A, 0x4047e97b65de4c60ull },  // noting a number, a vector,
    { 0x1A25F0, 0x18A, 0x33a5c2d1552feb59ull },                                              // an array,
    { 0x1A2920, 0x32, 0xa96b69e28f7be727ull }, { 0x1B77D0, 0x35, 0xfd65903574afb9f7ull },    // and the networked value
    { 0x197FB0, 0x1CC, 0x7a8a5c887e618593ull }, { 0x1AFF80, 0x1FC, 0x6f99fb02ef6ff467ull }, { 0x197D70, 0x235, 0x33ae2edf39964ce9ull },   // adding an entry
};

constexpr size_t RvaUpdateAnimation = 0x1A78B0, RvaRecord = 0x1B7B10, RvaAddToInterpolationList = 0x1B0180;
constexpr size_t RvaGlobalVars = 0x8818F8, GlobalVarsTime = 0x10;
constexpr size_t RvaLastPacketTime = 0xA2FC08;
constexpr size_t RvaAnimated = 0x93D7D0, RvaAnimatedCount = 0x93D7E0;
constexpr size_t RvaProfile = 0x63E7D8, RvaExitScope = 0x63E7E0, RvaEnterScope = 0x63E7E8, ProfileOn = 0x100C;   // imports from tier0.dll
constexpr size_t RvaScopeName = 0x694FA0, RvaScopeGroup = 0x6949B8;

namespace entity
{
constexpr size_t SlotRecord = 0x300, SlotIsClientCreated = 0x380, SlotShouldInterpolate = 0x4A0, SlotAdvance = 0x750, SlotUpdateAnimation = 0x760;
constexpr size_t Variables = 0x28, VariableCount = 0x38;
constexpr size_t AnimationTime = 0xA0, SimulationTime = 0xB0, Predictable = 0x203;
constexpr size_t AnimatesOnClient = 0x1A01, AnimationHandle = 0x1A04;
}

enum VariableType : int { AnimationVariable = 1 << 0, SimulationVariable = 1 << 1, NeverRecorded = 1 << 2, KeepNetworkedValue = 1 << 5 };   // also the flags of Record

namespace variable
{
constexpr size_t SlotNoteNetworked = 0x18, SlotNoteChanged = 0x20, SlotType = 0x38;
}

struct Ring   // the newest entry is at `head`, the older ones follow
{
    void* entries;
    uint16_t capacity, head, count, growBy;

    template <class Entry>
    Entry& At(unsigned place) const   // counted from the newest
    {
        const unsigned at = head + place;
        return static_cast<Entry*>(entries)[at < capacity ? at : at - capacity];
    }
    unsigned BeforeHead() const { return head ? head - 1u : capacity - 1u; }
};

struct NumberEntry
{
    double time;
    float value;
};
struct VectorEntry
{
    double time;
    float value[3];
};
struct ArrayEntry
{
    double time;
    int count;
    float* values;
};
static_assert(sizeof(NumberEntry) == 0x10 && sizeof(VectorEntry) == 0x18 && sizeof(ArrayEntry) == 0x18 && offsetof(ArrayEntry, values) == 0x10);

struct Variable   // CInterpolatedVarArrayBase
{
    const unsigned char* functions;
    float* value;
    Ring history;
    float* networkedValue;
    double networkedTime;
    uint8_t type;
    uint8_t elements;
    bool debug;
    char looping[0xD];
    float amount;   // seconds to interpolate over
};
static_assert(offsetof(Variable, history) == 0x10 && offsetof(Variable, networkedValue) == 0x20 && offsetof(Variable, type) == 0x30 && offsetof(Variable, amount) == 0x40);

struct VariableSlot   // VarMapEntry_t
{
    uint16_t type;
    uint16_t needsInterpolation;
    void* data;
    Variable* variable;
};
static_assert(sizeof(VariableSlot) == 0x18 && offsetof(VariableSlot, variable) == 0x10);

struct AnimatedEntity
{
    char* entity;
    uint32_t flags;
};
constexpr uint32_t UpdateWanted = 1;

constexpr double SameTime = 0.0001f, ExtraHistory = 0.05f;
constexpr unsigned EntriesPastTheEnd = 3;   // that the interpolation curve needs

inline unsigned char* g_client;

inline double CurrentTime() { return At<double>(At<const char*>(g_client, RvaGlobalVars), GlobalVarsTime); }

// ---------------------------------------------------------------- one variable

// The three layouts of a history, each with the shipped function that adds an entry to it: for a full ring, and for an array
// entry that has no memory of the right size yet.
struct Number
{
    using Entry = NumberEntry;
    static constexpr size_t RvaAdd = 0x197FB0;
    static size_t Floats(const Variable&) { return 1; }
    static float* Values(Entry& entry) { return &entry.value; }
    static bool HasRoom(const Entry&, size_t) { return true; }
};
struct Vector
{
    using Entry = VectorEntry;
    static constexpr size_t RvaAdd = 0x1AFF80;
    static size_t Floats(const Variable&) { return 3; }
    static float* Values(Entry& entry) { return entry.value; }
    static bool HasRoom(const Entry&, size_t) { return true; }
};
struct Array
{
    using Entry = ArrayEntry;
    static constexpr size_t RvaAdd = 0x197D70;
    static size_t Floats(const Variable& variable) { return variable.elements; }
    static float* Values(Entry& entry) { return entry.values; }
    static bool HasRoom(const Entry& entry, size_t floats) { return entry.values && entry.count == static_cast<int>(floats); }
};

enum class Kind { Unknown, Number, Vector, Array };

// By the variable's table of functions. Debug output, and a vector or number that is several, stay with the shipped functions.
inline Kind KindOf(const Variable& variable)
{
    Kind kind;
    switch (variable.functions - g_client)
    {
    case 0x692F08: kind = Kind::Number; break;
    case 0x6983E0: case 0x6985B0: kind = Kind::Vector; break;
    case 0x692DB8: case 0x692E28: case 0x699DC8: return variable.debug ? Kind::Unknown : Kind::Array;
    default: return Kind::Unknown;
    }
    return variable.debug || variable.elements != 1 ? Kind::Unknown : kind;
}

template <class Layout>
void AddEntry(Variable& variable, double time, size_t bytes)
{
    using Entry = typename Layout::Entry;
    Ring& history = variable.history;
    const unsigned place = history.BeforeHead();
    if (history.count >= history.capacity || !Layout::HasRoom(static_cast<Entry*>(history.entries)[place], bytes / sizeof(float)))
    {
        constexpr bool RemoveNewer = true;
        reinterpret_cast<void (*)(Variable*, double, const float*, bool)>(g_client + Layout::RvaAdd)(&variable, time, variable.value, RemoveNewer);
        return;
    }
    history.head = static_cast<uint16_t>(place);
    history.count++;
    Entry& entry = history.At<Entry>(0);
    entry.time = time;
    memcpy(Layout::Values(entry), variable.value, bytes);
}

// Keeps EntriesPastTheEnd of the entries from before `oldest` and drops the rest. The shipped function looks for the first such
// entry from the newest one on and so reads the whole history. From the other end the search finds the same place, because
// times never rise from an entry to the next older one: the shipped functions that add an entry first remove those that are not
// older, a reset adds the same time three times to an empty history, and a copy takes over the order of its source.
template <class Entry>
void DropOldEntries(Ring& history, double oldest)
{
    unsigned recent = history.count;
    while (recent && oldest > history.At<Entry>(recent - 1).time) recent--;
    if (recent + EntriesPastTheEnd < history.count) history.count = static_cast<uint16_t>(recent + EntriesPastTheEnd);
}

// True when the value is not the newest entry's, byte for byte.
template <class Layout>
bool NoteChanged(Variable& variable, double time, bool noteNetworked)
{
    using Entry = typename Layout::Entry;
    Ring& history = variable.history;
    const size_t bytes = Layout::Floats(variable) * sizeof(float);
    const bool changed = !history.count || memcmp(variable.value, Layout::Values(history.At<Entry>(0)), bytes) != 0;
    while (history.count && history.At<Entry>(0).time + SameTime > time)
    {
        history.head = static_cast<uint16_t>(history.head + 1u < history.capacity ? history.head + 1u : 0);
        history.count--;
    }
    AddEntry<Layout>(variable, time, bytes);
    if (noteNetworked)
    {
        memcpy(variable.networkedValue, variable.value, bytes);
        variable.networkedTime = At<double>(g_client, RvaLastPacketTime);
    }
    DropOldEntries<Entry>(history, CurrentTime() - variable.amount - ExtraHistory);
    return changed;
}

// ---------------------------------------------------------------- one entity

inline bool IsRecorded(int type, int flags) { return (type & flags) && !(type & NeverRecorded); }

inline bool NoteVariable(Variable& variable, int flags, double time)
{
    const bool noteNetworked = !(flags & KeepNetworkedValue);
    const Kind kind = KindOf(variable);
    if (kind == Kind::Unknown)
    {
        return IsRecorded(Method<int(Variable*)>(&variable, variable::SlotType)(&variable), flags) &&
               Method<bool(Variable*, double, bool)>(&variable, variable::SlotNoteChanged)(&variable, time, noteNetworked);
    }
    if (!IsRecorded(variable.type, flags)) return false;
    switch (kind)
    {
    case Kind::Number: return NoteChanged<Number>(variable, time, noteNetworked);
    case Kind::Vector: return NoteChanged<Vector>(variable, time, noteNetworked);
    default: return NoteChanged<Array>(variable, time, noteNetworked);
    }
}

inline double TimeOfValues(char* self, int flags)
{
    if (At<uint8_t>(self, entity::Predictable) || Method<bool(char*)>(self, entity::SlotIsClientCreated)(self)) return CurrentTime();
    if (flags & AnimationVariable) return At<double>(self, entity::AnimationTime);
    const double simulated = At<double>(self, entity::SimulationTime);
    const bool known = simulated < 0 || simulated > 0;   // a NaN counts as unknown, as in the shipped comparison
    return (flags & SimulationVariable) && known ? simulated : CurrentTime();
}

// C_BaseEntity::OnLatchInterpolatedVariables
inline void Record(char* self, int flags)
{
    const double time = TimeOfValues(self, flags);
    const int count = At<int>(self, entity::VariableCount);
    for (int i = 0; i < count; i++)
    {
        VariableSlot& slot = At<VariableSlot*>(self, entity::Variables)[i];
        if (NoteVariable(*slot.variable, flags, time)) slot.needsInterpolation = 1;
    }
    if (Method<bool(char*)>(self, entity::SlotShouldInterpolate)(self))
        reinterpret_cast<void (*)(char*)>(g_client + RvaAddToInterpolationList)(self);
}

// ---------------------------------------------------------------- all entities

inline void Prefetch(const void* at) { _mm_prefetch(static_cast<const char*>(at), _MM_HINT_T0); }

constexpr size_t CacheLine = 64;
inline void PrefetchRange(const void* start, size_t bytes)
{
    const auto first = reinterpret_cast<uintptr_t>(start) & ~(CacheLine - 1), end = reinterpret_cast<uintptr_t>(start) + bytes;
    for (uintptr_t line = first; line < end; line += CacheLine) Prefetch(reinterpret_cast<const void*>(line));
}

inline void PrefetchEntity(const char* self)
{
    for (size_t field : { size_t(0), entity::Variables, entity::AnimationTime, entity::Predictable, entity::AnimatesOnClient }) Prefetch(self + field);
}

inline void PrefetchSlots(const char* self)
{
    PrefetchRange(At<const VariableSlot*>(self, entity::Variables), At<int>(self, entity::VariableCount) * sizeof(VariableSlot));
}

template <class Visit>
void ForEachVariable(const char* self, Visit visit)
{
    const VariableSlot* const slots = At<const VariableSlot*>(self, entity::Variables);
    const int count = At<int>(self, entity::VariableCount);
    for (int i = 0; i < count; i++) visit(*slots[i].variable);
}

inline void PrefetchVariables(const char* self)
{
    ForEachVariable(self, [](const Variable& variable) { PrefetchRange(&variable, sizeof variable); });
}

// The entry about to be written, the newest one, and the oldest ones up to the first that stays.
template <class Entry>
void PrefetchHistory(const Ring& history)
{
    Prefetch(static_cast<const Entry*>(history.entries) + history.BeforeHead());
    if (!history.count) return;
    const unsigned last = history.count - 1u;
    for (unsigned place : { 0u, last, last - (std::min)(last, EntriesPastTheEnd) }) Prefetch(&history.At<Entry>(place));
}

inline void PrefetchValues(const char* self)
{
    ForEachVariable(self, [](const Variable& variable) {
        const Kind kind = KindOf(variable);
        if (kind == Kind::Unknown || !IsRecorded(variable.type, AnimationVariable)) return;
        const size_t floats = kind == Kind::Array ? variable.elements : kind == Kind::Vector ? 3 : 1;
        PrefetchRange(variable.value, floats * sizeof(float));
        PrefetchRange(variable.networkedValue, floats * sizeof(float));
        if (!variable.history.capacity) return;
        if (kind == Kind::Number) PrefetchHistory<NumberEntry>(variable.history);
        else PrefetchHistory<VectorEntry>(variable.history);   // an array's entries have the same size
    });
}
static_assert(sizeof(VectorEntry) == sizeof(ArrayEntry));

// An array's entries point to their values: those compared with and those about to be written.
inline void PrefetchArrays(const char* self)
{
    ForEachVariable(self, [](const Variable& variable) {
        const Ring& history = variable.history;
        if (KindOf(variable) != Kind::Array || !IsRecorded(variable.type, AnimationVariable) || !history.capacity) return;
        const auto entries = static_cast<const ArrayEntry*>(history.entries);
        for (unsigned place : { unsigned(history.head), history.BeforeHead() }) PrefetchRange(entries[place].values, variable.elements * sizeof(float));
    });
}

// One step along the chain for each of the next entities, the farthest first.
constexpr void (*LookAhead[])(const char*) = { PrefetchEntity, PrefetchSlots, PrefetchVariables, PrefetchValues, PrefetchArrays };
constexpr int Steps = static_cast<int>(std::size(LookAhead));

inline void PrefetchAfter(int current, int count)
{
    const auto list = At<const AnimatedEntity*>(g_client, RvaAnimated);
    const int end = (std::min)(count, At<int>(g_client, RvaAnimatedCount));
    for (int step = 0; step < Steps; step++)
    {
        const int next = current + Steps - step;
        if (next < end && (list[next].flags & UpdateWanted)) LookAhead[step](list[next].entity);
    }
}

// C_BaseAnimating::UpdateClientSideAnimation
inline void UpdateAnimation(char* self)
{
    constexpr int NoHandle = -1;
    if (!At<uint8_t>(self, entity::AnimatesOnClient) || At<int>(self, entity::AnimationHandle) == NoHandle) return;
    const auto record = Method<void(char*, int)>(self, entity::SlotRecord);
    if (reinterpret_cast<const unsigned char*>(record) == g_client + RvaRecord) Record(self, AnimationVariable);
    else record(self, AnimationVariable);
    Method<void(char*, float)>(self, entity::SlotAdvance)(self, 0.0f);
}

inline void UpdateListed()
{
    const int count = At<int>(g_client, RvaAnimatedCount);
    for (int i = 0; i < count; i++)
    {
        PrefetchAfter(i, count);
        const AnimatedEntity& listed = At<const AnimatedEntity*>(g_client, RvaAnimated)[i];
        if (!(listed.flags & UpdateWanted)) continue;
        char* const self = listed.entity;
        const auto update = Method<void(char*)>(self, entity::SlotUpdateAnimation);
        if (reinterpret_cast<const unsigned char*>(update) == g_client + RvaUpdateAnimation) UpdateAnimation(self);
        else update(self);
    }
}

// C_BaseAnimating::UpdateClientSideAnimations, with its scope in the game's profiler.
inline void Walk()
{
    char* const profile = At<char*>(g_client, RvaProfile);
    const bool profiling = At<int>(profile, ProfileOn) != 0;
    if (profiling)
    {
        constexpr int BudgetFlags = 4;
        At<void (*)(char*, const char*, int, const char*, bool, int)>(g_client, RvaEnterScope)(
            profile, reinterpret_cast<const char*>(g_client + RvaScopeName), 0, reinterpret_cast<const char*>(g_client + RvaScopeGroup), false, BudgetFlags);
    }
    UpdateListed();
    if (profiling) At<void (*)(char*)>(g_client, RvaExitScope)(profile);
}

// ---------------------------------------------------------------- installing

inline enginepatch::Replacement g_recordPatch, g_walkPatch;

inline const char* Remove()
{
    const char* const walk = g_walkPatch.Remove();
    const char* const record = g_recordPatch.Remove();
    return walk ? walk : record;
}

// Both or none.
inline const char* Install(unsigned char* client)
{
    if (g_recordPatch.Installed()) return "already installed";
    for (const FunctionSite& site : Inlined)
        if (!enginepatch::MatchesBuild(client, site)) return "a function it calls differs from the known build";
    const struct { size_t table, noteChanged, noteNetworked; } kinds[] = {
        { 0x692F08, 0x1A2780, 0x1A2920 }, { 0x6983E0, 0x1B7630, 0x1B77D0 }, { 0x6985B0, 0x1B7630, 0x1B77D0 },
        { 0x692DB8, 0x1A25F0, 0x1A2920 }, { 0x692E28, 0x1A25F0, 0x1A2920 }, { 0x699DC8, 0x1A25F0, 0x1A2920 },
    };
    for (const auto& kind : kinds)
    {
        const auto isAt = [&](size_t slot, size_t function) { return At<const unsigned char*>(client, kind.table + slot) == client + function; };
        if (!isAt(variable::SlotNoteNetworked, kind.noteNetworked) || !isAt(variable::SlotNoteChanged, kind.noteChanged) || !isAt(variable::SlotType, 0x7C5E0))
            return "the kinds of variables differ from the known build";
    }
    g_client = client;
    const char* why = g_recordPatch.Install(client, RecordVariables, reinterpret_cast<const void*>(&Record));
    if (!why) why = g_walkPatch.Install(client, UpdateAnimations, reinterpret_cast<const void*>(&Walk));
    if (why) Remove();
    return why;
}
}
