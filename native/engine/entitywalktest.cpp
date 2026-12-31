// Offline test of engine/varhistory.h, nearestplayer.h and thinkwalk.h: entitywalktest.exe
// Two copies of the same entities: the installed client.dll's own functions work on one, the rewritten ones on the other, and
// after every call both have to hold the same bytes and have made the same virtual calls.
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "nearestplayer.h"
#include "thinkwalk.h"
#include "varhistory.h"

static int g_failures;
static void Check(bool ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

static unsigned char* g_module;   // client.dll
static std::vector<int> g_calls;   // the virtual calls of the entities, in order

template <class T> static void Poke(size_t rva, T value) { enginepatch::WriteCode(g_module + rva, &value, sizeof value); }

struct GlobalVars
{
    char head[0x10];
    double time;
    char middle[4];
    int maxClients;
    char rest[0x100];
};
static_assert(offsetof(GlobalVars, time) == varhistory::GlobalVarsTime && offsetof(GlobalVars, maxClients) == nearestplayer::GlobalVarsMaxClients);
static GlobalVars g_globals;

static double Microseconds(const std::function<void()>& work)
{
    const auto start = std::chrono::steady_clock::now();
    work();
    return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
}

static double Median(std::vector<double> values)
{
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

static void EmptyCaches()
{
    static std::vector<char> other(96 << 20);
    static volatile char sink;
    for (size_t i = 0; i < other.size(); i += 64) sink = other[i]++;
}

// ---- histories ------------------------------------------------------------------------------

namespace history
{
using namespace varhistory;

struct KindOfVariable
{
    size_t functions;
    size_t entrySize;
    int floats, elements;
    bool array;
    size_t grow;   // makes the ring larger
};
constexpr KindOfVariable Kinds[] = {
    { 0x6983E0, 24, 3, 1, false, 0x1B37F0 }, { 0x6985B0, 24, 3, 1, false, 0x1B37F0 }, { 0x692F08, 16, 1, 1, false, 0x19C580 },
    { 0x692DB8, 24, 24, 24, true, 0x19C400 }, { 0x692E28, 24, 4, 4, true, 0x19C400 }, { 0x699DC8, 24, 5, 5, true, 0x19C400 },
};
constexpr int KindCount = static_cast<int>(std::size(Kinds)), VariableTotal = KindCount + 2;   // and one of a foreign kind, one with debug output
constexpr size_t EntitySize = 0x1C00, FunctionCount = 0x200;
constexpr size_t LoopingFlags = 0x38, DebugName = 0x48, RvaMsg = 0x63E848;

static const void* g_entityFunctions[FunctionCount];
static const void* g_playerFunctions[FunctionCount];
static const void* g_foreignVariable[16];

struct World;
static World* g_world;   // the one being worked on

// Memory in shuffled places, as the game's heap has after an hour.
class Heap
{
public:
    explicit Heap(size_t size) : memory_(static_cast<char*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))), size_(size) {}
    ~Heap() { VirtualFree(memory_, 0, MEM_RELEASE); }
    Heap(const Heap&) = delete;
    Heap& operator=(const Heap&) = delete;

    template <class T = char> T* Take(size_t bytes)
    {
        used_ = (used_ + 63 & ~size_t(63)) + random_() % 8 * 64;
        char* const at = memory_ + used_;
        used_ += bytes;
        if (used_ > size_) { puts("test heap too small"); exit(1); }
        return reinterpret_cast<T*>(at);
    }

private:
    char* memory_;
    size_t size_, used_ = 0;
    std::mt19937 random_{ 7 };
};

struct World
{
    Heap heap;
    std::vector<char*> entities;
    std::vector<AnimatedEntity> list;
    int steps = 0;   // of the player's update

    World(int count, int capacity) : heap(size_t(count) * (EntitySize + 1024 + VariableTotal * (1024 + size_t(capacity) * 24)) + (1 << 20)), entities(count)
    {
        std::vector<int> order(count);
        for (int i = 0; i < count; i++) order[i] = i;
        std::shuffle(order.begin(), order.end(), std::mt19937(3));
        for (int i : order) entities[i] = MakeEntity(capacity);
        for (char* entity : entities) list.push_back({ entity, UpdateWanted });
        list.reserve(list.size() + 16);
    }

    char* MakeEntity(int capacity)
    {
        char* const entity = heap.Take(EntitySize);
        At<const void*>(entity, 0) = g_entityFunctions;
        At<uint8_t>(entity, entity::AnimatesOnClient) = 1;
        auto* const slots = heap.Take<VariableSlot>(VariableTotal * sizeof(VariableSlot));
        At<VariableSlot*>(entity, entity::Variables) = slots;
        At<int>(entity, entity::VariableCount) = VariableTotal;
        for (int i = 0; i < VariableTotal; i++)
        {
            const KindOfVariable& kind = Kinds[i % KindCount];
            auto* const variable = heap.Take<Variable>(0x58);
            slots[i].variable = variable;
            variable->functions = i == KindCount ? reinterpret_cast<const unsigned char*>(g_foreignVariable) : g_client + kind.functions;
            variable->debug = false;
            variable->type = static_cast<uint8_t>(i % 4 == 3 ? SimulationVariable : AnimationVariable);
            variable->elements = static_cast<uint8_t>(kind.elements);
            variable->amount = 0.1f;
            variable->value = heap.Take<float>(kind.floats * sizeof(float));
            variable->networkedValue = heap.Take<float>(kind.floats * sizeof(float));
            At<char*>(variable, LoopingFlags) = heap.Take(kind.elements);
            At<const char*>(variable, DebugName) = "test";
            variable->history.growBy = 1;
            if (capacity) reinterpret_cast<void (*)(Ring*, int)>(g_client + kind.grow)(&variable->history, capacity);
        }
        return entity;
    }
};

static Variable& VariableOf(char* entity, int i) { return *At<VariableSlot*>(entity, entity::Variables)[i].variable; }

static std::string Contents(char* entity)
{
    std::string bytes;
    const auto add = [&](const void* from, size_t count) { if (count) bytes.append(static_cast<const char*>(from), count); };
    for (int i = 0; i < VariableTotal; i++)
    {
        const KindOfVariable& kind = Kinds[i % KindCount];
        const Variable& variable = VariableOf(entity, i);
        add(&At<VariableSlot*>(entity, entity::Variables)[i].needsInterpolation, sizeof(uint16_t));
        add(&variable.history.capacity, 8);
        add(variable.networkedValue, variable.elements * (kind.floats / kind.elements) * sizeof(float));
        add(&variable.networkedTime, sizeof(double));
        for (unsigned place = 0; place < variable.history.count; place++)
        {
            if (kind.array)
            {
                const ArrayEntry& entry = variable.history.At<ArrayEntry>(place);
                add(&entry, 12);
                add(entry.values, entry.count * sizeof(float));
            }
            else if (kind.entrySize == sizeof(NumberEntry)) add(&variable.history.At<NumberEntry>(place), 12);
            else add(&variable.history.At<VectorEntry>(place), 20);
        }
    }
    return bytes;
}

static int IndexInWorld(const char* entity)
{
    return static_cast<int>(std::find(g_world->entities.begin(), g_world->entities.end(), entity) - g_world->entities.begin());
}
static void NoteCall(const char* entity, int slot) { g_calls.push_back(IndexInWorld(entity) * 0x1000 + slot); }

static void PrepareFunctions()
{
    g_entityFunctions[entity::SlotRecord / 8] = g_client + RvaRecord;
    g_entityFunctions[entity::SlotIsClientCreated / 8] = +[](char* self) { NoteCall(self, entity::SlotIsClientCreated); return At<bool>(self, 0xF0); };
    g_entityFunctions[entity::SlotShouldInterpolate / 8] = +[](char* self) { NoteCall(self, entity::SlotShouldInterpolate); return false; };
    g_entityFunctions[entity::SlotAdvance / 8] = +[](char* self, float interval) { NoteCall(self, entity::SlotAdvance + (interval != 0)); };
    g_entityFunctions[entity::SlotUpdateAnimation / 8] = g_client + RvaUpdateAnimation;

    // A player's update runs Lua: here it changes entities further on, and takes entries out of the list or adds some.
    std::copy(std::begin(g_entityFunctions), std::end(g_entityFunctions), std::begin(g_playerFunctions));
    g_playerFunctions[entity::SlotUpdateAnimation / 8] = +[](char* self) {
        NoteCall(self, entity::SlotUpdateAnimation);
        World& world = *g_world;
        std::mt19937 random(world.steps++);
        const int at = IndexInWorld(self);
        for (int next = at + 1; next < at + 6 && next < static_cast<int>(world.entities.size()); next++)
        {
            if (!At<VariableSlot*>(world.entities[next], entity::Variables)) continue;   // removed earlier
            VariableOf(world.entities[next], random() % VariableTotal).value[0] += 1;
            if (random() % 4 == 0) VariableOf(world.entities[next], random() % VariableTotal).history.count = 0;
        }
        auto& list = world.list;
        const size_t place = std::find_if(list.begin(), list.end(), [self](const AnimatedEntity& e) { return e.entity == self; }) - list.begin();
        if (random() % 2 && list.size() > place + 4)
        {
            // As the game removes one: the last takes its place. Its variables are gone at once.
            const size_t removed = place + 1 + random() % (std::min)(size_t(5), list.size() - place - 1);
            char* const gone = list[removed].entity;
            list[removed] = list.back();
            list.pop_back();
            At<int>(gone, entity::VariableCount) = 0;
            At<VariableSlot*>(gone, entity::Variables) = nullptr;
        }
        else if (random() % 4 == 0) list.push_back({ world.entities[random() % at], UpdateWanted });
        Poke(RvaAnimated, list.data());
        Poke(RvaAnimatedCount, static_cast<int>(list.size()));
        reinterpret_cast<void (*)(char*)>(g_client + RvaUpdateAnimation)(self);
    };
    std::copy_n(reinterpret_cast<const void* const*>(g_client + Kinds[0].functions), 13, g_foreignVariable);
    Poke(RvaMsg, +[](const char*, ...) { g_calls.push_back(-1); });   // what a variable with debug output writes
}

// The same change to both worlds.
template <class Change> static void ForBoth(World& shipped, World& ours, unsigned seed, Change change)
{
    for (World* world : { &shipped, &ours })
    {
        std::mt19937 random(seed);
        change(*world, random);
    }
}

static void ChangeValues(char* entity, std::mt19937& random)
{
    for (int i = 0; i < VariableTotal; i++)
    {
        const KindOfVariable& kind = Kinds[i % KindCount];
        Variable& variable = VariableOf(entity, i);
        float* const value = variable.value;
        switch (random() % 6)
        {
        case 0: value[random() % kind.floats] = static_cast<float>(random() % 1000) / 8; break;
        case 1: value[random() % kind.floats] = random() % 2 ? 0.0f : -0.0f; break;   // equal numbers, other bytes
        case 2: At<uint32_t>(value, 0) = 0x7FC00000; break;                            // unequal numbers, same bytes
        default: break;
        }
        if (random() % 40 == 0) variable.amount = std::vector<float>{ 0, 0.05f, 0.1f, 0.4f, 1 }[random() % 5];
        using ResetFn = void(Variable*);
        using CopyFn = void(Variable*, const Variable*);
        if (random() % 200 == 0) Method<ResetFn>(&variable, 0x28)(&variable);
        char* const source = g_world->entities[random() % g_world->entities.size()];
        if (random() % 200 == 0 && source != entity && i != KindCount) Method<CopyFn>(&variable, 0x48)(&variable, &VariableOf(source, i));
        if (kind.array && random() % 200 == 0)   // as the game does: a new length starts a new history
        {
            variable.elements = static_cast<uint8_t>(random() % (kind.floats + 1));
            Method<ResetFn>(&variable, 0x28)(&variable);
        }
        if (random() % 300 == 0) variable.debug = !variable.debug;
    }
}

static void TestRecord()
{
    puts("histories, call by call");
    World shipped(12, 0), ours(12, 0);
    const auto shippedRecord = reinterpret_cast<void (*)(char*, int)>(g_client + RvaRecord);
    const int flagSets[] = { 1, 1, 1, 1 | 0x20, 2, 2 | 0x20, 3, 0, 5, 0x10 };
    std::mt19937 random(5);
    double time = 10;
    int different = 0, calls = 0;
    size_t longest = 0;
    for (int step = 0; step < 60000; step++)
    {
        const int kindOfStep = random() % 100;
        if (kindOfStep < 60) time += (random() % 20) * 0.001;
        else if (kindOfStep < 62) time -= (random() % 300) * 0.001;   // a full update sets the clock back
        else if (kindOfStep < 63) time += 0.00005;                    // as good as the same time
        g_globals.time = time;
        Poke(RvaLastPacketTime, time - 0.02);
        const int which = random() % 12, flags = flagSets[random() % std::size(flagSets)];
        ForBoth(shipped, ours, random(), [&](World& world, std::mt19937& same) {
            g_world = &world;
            char* const entity = world.entities[which];
            ChangeValues(entity, same);
            At<double>(entity, entity::AnimationTime) = time - (same() % 5) * 0.004;
            At<double>(entity, entity::SimulationTime) = same() % 4 ? time - 0.015 : 0;
            At<uint8_t>(entity, entity::Predictable) = same() % 8 == 0;
            At<bool>(entity, 0xF0) = same() % 8 == 0;
        });
        g_calls.clear();
        g_world = &shipped;
        shippedRecord(shipped.entities[which], flags);
        const std::vector<int> expected = std::move(g_calls);
        g_calls.clear();
        g_world = &ours;
        Record(ours.entities[which], flags);
        calls++;
        const std::string contents = Contents(shipped.entities[which]);
        longest = (std::max)(longest, contents.size());
        different += contents != Contents(ours.entities[which]) || expected != g_calls;
    }
    char what[160];
    snprintf(what, sizeof what, "%d calls leave the same histories (up to %zu bytes), flags and calls; %d differ", calls, longest, different);
    Check(!different, what);
}

static std::vector<std::string> g_scopes;

static void TestWalk()
{
    puts("the walk over all entities");
    static char profile[ProfileOn + 4];
    Poke(RvaProfile, profile);
    Poke(RvaEnterScope, +[](char* self, const char* name, int detail, const char* group, bool assertAccounted, int flags) {
        char text[200];
        snprintf(text, sizeof text, "%d %s %d %s %d %d", self == profile, name, detail, group, assertAccounted, flags);
        g_scopes.push_back(text);
    });
    Poke(RvaExitScope, +[](char* self) { g_scopes.push_back(self == profile ? "left" : "left another"); });

    const auto shippedWalk = reinterpret_cast<void (*)()>(g_client + UpdateAnimations.rva);
    int different = 0;
    size_t calls = 0;
    for (int round = 0; round < 60; round++)
    {
        World shipped(80, round % 3 * 8), ours(80, round % 3 * 8);
        At<int>(profile, ProfileOn) = round % 2;
        ForBoth(shipped, ours, round, [](World& world, std::mt19937& same) {
            for (char* entity : world.entities)
            {
                if (entity != world.entities[0] && same() % 9 == 0) At<const void*>(entity, 0) = g_playerFunctions;
                At<uint8_t>(entity, entity::AnimatesOnClient) = same() % 10 != 0;
                At<int>(entity, entity::AnimationHandle) = same() % 10 ? 0 : -1;
            }
            for (AnimatedEntity& listed : world.list) listed.flags = same() % 10 ? 1 : 2;
        });
        for (int frame = 0; frame < 12; frame++)
        {
            g_globals.time = 10 + frame * 0.013;
            std::vector<int> made[2];
            std::vector<std::string> scopes[2];
            World* const worlds[] = { &shipped, &ours };
            const unsigned seed = round * 100 + frame;
            for (int which = 0; which < 2; which++)
            {
                g_world = worlds[which];
                std::mt19937 same(seed);
                for (char* entity : g_world->entities)
                {
                    At<double>(entity, entity::AnimationTime) = g_globals.time;
                    if (At<VariableSlot*>(entity, entity::Variables)) VariableOf(entity, same() % VariableTotal).value[0] = static_cast<float>(same() % 3);
                }
                Poke(RvaAnimated, g_world->list.data());
                Poke(RvaAnimatedCount, static_cast<int>(g_world->list.size()));
                g_calls.clear();
                g_scopes.clear();
                which ? Walk() : shippedWalk();
                made[which] = g_calls;
                scopes[which] = g_scopes;
            }
            calls += made[0].size();
            bool same = made[0] == made[1] && scopes[0] == scopes[1] && scopes[0].size() == (round % 2 ? 2u : 0u);
            for (size_t i = 0; i < shipped.entities.size(); i++)
                if (At<VariableSlot*>(shipped.entities[i], entity::Variables)) same &= Contents(shipped.entities[i]) == Contents(ours.entities[i]);
            different += !same;
        }
    }
    char what[160];
    snprintf(what, sizeof what, "720 walks with updates that change, remove and add entities: %zu calls in the same order, %d walks differ", calls, different);
    Check(!different && calls > 10000, what);
    At<int>(profile, ProfileOn) = 0;
    Poke(RvaAnimatedCount, 0);
    g_calls.clear();
    Walk();
    Check(g_calls.empty(), "an empty list is walked");
}

static void TimeWalks(int count, int framesPerSecond)
{
    // Without the notes about the calls.
    static const void* quickFunctions[FunctionCount];
    std::copy(std::begin(g_entityFunctions), std::end(g_entityFunctions), std::begin(quickFunctions));
    quickFunctions[entity::SlotIsClientCreated / 8] = quickFunctions[entity::SlotShouldInterpolate / 8] = +[](char*) { return false; };
    quickFunctions[entity::SlotAdvance / 8] = +[](char*, float) {};
    World shipped(count, framesPerSecond / 4 + 16), ours(count, framesPerSecond / 4 + 16);
    const auto shippedWalk = reinterpret_cast<void (*)()>(g_client + UpdateAnimations.rva);
    for (World* world : { &shipped, &ours })
        for (char* entity : world->entities)
        {
            At<const void*>(entity, 0) = quickFunctions;
            At<int>(entity, entity::VariableCount) = KindCount;
        }
    std::vector<double> times[2];
    for (int frame = 0; frame < 140; frame++)
    {
        g_globals.time = 10 + static_cast<double>(frame) / framesPerSecond;
        for (int which = 0; which < 2; which++)
        {
            g_world = which ? &ours : &shipped;
            std::mt19937 same(frame);
            for (char* entity : g_world->entities)
            {
                At<double>(entity, entity::AnimationTime) = g_globals.time;
                if (same() % 4 == 0) VariableOf(entity, 2).value[0] = static_cast<float>(same() % 1000);
            }
            Poke(RvaAnimated, g_world->list.data());
            Poke(RvaAnimatedCount, static_cast<int>(g_world->list.size()));
            EmptyCaches();
            const double time = Microseconds([&] { which ? Walk() : shippedWalk(); });
            if (frame >= 60) times[which].push_back(time);
        }
    }
    printf("  INFO  %d entities at %d frames per second, caches empty: %.0f us shipped, %.0f us rewritten\n", count, framesPerSecond, Median(times[0]), Median(times[1]));
}
}

// ---- the nearest player ---------------------------------------------------------------------

namespace nearest
{
using namespace nearestplayer;

constexpr int Slots = 24, PlayerSize = 0x3900;
constexpr size_t FunctionCount = 0x200, Inner = 0x100;   // a foreign object hands out the entity inside it
constexpr size_t MoveParent = 0x20C, ParentAttachment = 0x1FE, LocalPosition = 0x34C, ParentTransform = 0x408;

struct Player
{
    alignas(64) char bytes[PlayerSize];
};
static std::vector<Player> g_players(Slots + 1);
struct ListEntry
{
    char* object;
    int serial;
    char rest[0x14];
};
static_assert(sizeof(ListEntry) == ListEntrySize);
struct EntityList
{
    void* functions;
    ListEntry entries[Slots + 2];
};
static EntityList g_list;
static const void* g_foreignFunctions[FunctionCount];
static const void* g_foreignNetworkFunctions[16];
static const void* g_collisionFunctions[64];   // of the member a new position is reported to
constexpr size_t Collision = 0x920, SlotIsListening = 0x130;

static void NoteCall(const char* object, size_t slot)
{
    g_calls.push_back(static_cast<int>((object - g_players[0].bytes) / PlayerSize * 0x1000 + slot));
}

static void PrepareFunctions()
{
    std::copy_n(reinterpret_cast<const void* const*>(g_client + RvaPlayerFunctions), FunctionCount, g_foreignFunctions);
    g_foreignFunctions[SlotEntity / 8] = +[](char* self) -> char* { NoteCall(self, SlotEntity); return At<int>(self, 0x20) == 1 ? nullptr : self; };
    g_foreignFunctions[SlotIsPlayer / 8] = +[](char* self) { NoteCall(self, SlotIsPlayer); return At<int>(self, 0x24)++ != At<int>(self, 0x20) - 2; };
    g_foreignFunctions[SlotPosition / 8] = +[](char* self) { NoteCall(self, SlotPosition); return self + AbsolutePosition; };
    g_foreignFunctions[SlotEyePosition / 8] = +[](char* self, Vector* out) {
        NoteCall(self, SlotEyePosition);
        out->z += 1;   // holds the searching player's position
        return At<int>(self, 0x20) % 2 ? out : &At<Vector>(self, AbsolutePosition);
    };
    g_foreignFunctions[SlotLookTargetChanged / 8] = +[](char* self) { NoteCall(self, SlotLookTargetChanged); };
    g_foreignNetworkFunctions[SlotIndex / 8] = +[](char* self) { NoteCall(self, SlotIndex); return At<int>(self, EntityIndex - Networkable); };
    g_collisionFunctions[SlotIsListening / 8] = +[](char* self) { NoteCall(self, SlotIsListening); return false; };
}

static void MakePlayer(std::mt19937& random, int index, const Vector& centre, bool foreign)
{
    char* const player = g_players[index].bytes;
    memset(player, 0, PlayerSize);
    At<const void*>(player, 0) = foreign ? static_cast<const void*>(g_foreignFunctions) : g_client + RvaPlayerFunctions;
    At<const void*>(player, Networkable) = foreign ? static_cast<const void*>(g_foreignNetworkFunctions) : g_client + RvaPlayerNetworkFunctions;
    At<const void*>(player, Collision) = g_collisionFunctions;
    At<int>(player, 0x20) = random() % 6;
    At<int>(player, EntityIndex) = index;
    At<int>(player, MoveParent) = -1;

    const auto number = [&](float limit) { return std::uniform_real_distribution<float>(-limit, limit)(random); };
    Vector way = { number(1), number(1), number(1) };
    const float length = sqrtf(way.x * way.x + way.y * way.y + way.z * way.z);
    const float distances[] = { 0, 40, 126, 127.99f + number(0.02f), 128 + number(0.0001f), 128, 129, 3000 };
    const float distance = distances[random() % std::size(distances)];
    if (random() % 4 == 0) way = { distance, 0, 0 };
    else way = { way.x / length * distance, way.y / length * distance, way.z / length * distance };
    Vector position = { centre.x + way.x, centre.y + way.y, centre.z + way.z };
    if (random() % 60 == 0) position.y = NAN;

    At<Vector>(player, AbsolutePosition) = position;
    At<Vector>(player, LocalPosition) = position;
    if (random() % 5 == 0)
    {
        At<uint8_t>(player, HasFixedPosition) = static_cast<uint8_t>(1 + random() % 2);
        At<Vector>(player, FixedPosition) = { position.x + number(2), position.y, position.z };
    }
    if (random() % 3 == 0)
    {
        At<uint32_t>(player, EntityFlags) |= PositionOutdated;
        At<Vector>(player, AbsolutePosition).x += 500;   // the old one
        if (!foreign && index > 1 && random() % 3 == 0)
        {
            At<int>(player, MoveParent) = 1 + random() % (index - 1);
            At<Vector>(player, LocalPosition) = { number(100), number(100), number(5) };
        }
    }
    At<Vector>(player, 0x35B0) = { number(89), number(180), 0 };   // eye angles
}

static void UseList()
{
    Poke(RvaEntityList, static_cast<void*>(&g_list));
    Poke(0x881F78, static_cast<void*>(&g_list));   // the same list, for handles
}

static void Test()
{
    puts("the nearest player");
    UseList();
    const auto shipped = reinterpret_cast<void (*)(char*)>(g_client + LookAtNearest.rva);
    std::mt19937 random(11);
    int different = 0, found = 0, ahead = 0;
    size_t calls = 0;
    for (int round = 0; round < 40000; round++)
    {
        const Vector centre = { float(random() % 8000) - 4000, float(random() % 8000) - 4000, float(random() % 500) };
        const int self = 1 + random() % Slots;
        const bool foreigners = round % 2;
        g_globals.maxClients = round % 50 ? 1 + random() % Slots : 0;
        for (int index = 1; index <= Slots; index++)
        {
            MakePlayer(random, index, centre, foreigners && random() % 3 == 0);
            g_list.entries[index] = { random() % 3 || index == self ? g_players[index].bytes : nullptr, 0, {} };
        }
        const std::vector<Player> before = g_players;
        g_calls.clear();
        shipped(g_players[self].bytes + Thinkable);
        const std::vector<Player> expected = g_players;
        const std::vector<int> expectedCalls = g_calls;
        g_players.assign(before.begin(), before.end());
        g_calls.clear();
        Look(g_players[self].bytes + Thinkable);
        different += memcmp(expected.data(), g_players.data(), expected.size() * sizeof(Player)) != 0 || expectedCalls != g_calls;
        calls += expectedCalls.size();
        const auto target = At<Vector>(g_players[self].bytes, LookTarget);
        const float distance = fabsf(target.x - centre.x) + fabsf(target.y - centre.y) + fabsf(target.z - centre.z);
        (distance > 512 ? ahead : found)++;
    }
    char what[200];
    snprintf(what, sizeof what, "40,000 searches leave the same players and make the same %zu calls (%d found one, %d look ahead); %d differ", calls, found, ahead, different);
    Check(!different && found > 1000 && ahead > 1000, what);
}

static void Time()
{
    constexpr int Players = 26, MaxClients = 128;
    struct LongList { void* functions; ListEntry entries[MaxClients + 1]; };
    static LongList list;
    std::vector<Player> players(Players);
    std::mt19937 random(2);
    for (int i = 0; i < Players; i++)
    {
        MakePlayer(random, 1, { float(random() % 6000), float(random() % 6000), 0 }, false);
        players[i] = g_players[1];
        At<int>(players[i].bytes, EntityIndex) = 1 + i * 4;
        At<int>(players[i].bytes, MoveParent) = -1;
        At<uint32_t>(players[i].bytes, EntityFlags) = 0;
        list.entries[1 + i * 4].object = players[i].bytes;
    }
    g_globals.maxClients = MaxClients;
    Poke(RvaEntityList, static_cast<void*>(&list));
    const auto shipped = reinterpret_cast<void (*)(char*)>(g_client + LookAtNearest.rva);
    for (const bool emptyCaches : { true, false })
    {
        std::vector<double> times[2];
        for (int frame = 0; frame < 200; frame++)
            for (int which = 0; which < 2; which++)
            {
                const auto everyoneLooks = [&] { for (Player& player : players) (which ? Look : shipped)(player.bytes + Thinkable); };
                if (emptyCaches) EmptyCaches();
                else everyoneLooks();
                times[which].push_back(Microseconds(everyoneLooks));
            }
        printf("  INFO  %d players on a server for %d, caches %s: %.1f us shipped, %.1f us rewritten\n", Players, MaxClients, emptyCaches ? "empty" : "warm",
               Median(times[0]), Median(times[1]));
    }
    UseList();
}
}

// ---- installing -----------------------------------------------------------------------------

// ---- entities that think --------------------------------------------------------------------

namespace thinking
{
using namespace thinkwalk;

constexpr size_t EntitySize = 0x1C00, FunctionCount = 0x20;
constexpr size_t Thinkable = 0x18, ThinkerIndex = 0x24, SlotSelf = 0x38, SlotThinkerOf = 0x10, SlotFindEntity = 0x10;
constexpr size_t RvaEntityList = 0x881F70, HandleLookup = 0x80028, SlotSerial = 0x10, ThinkListBytes = 0x98, WalkNumber = 0x90;
constexpr uint32_t Serial = 5, NoHandle = ~0u, SerialShift = 14;

static const void* g_entityFunctions[FunctionCount];
static const void* g_thinkFunctions[FunctionCount];
static const void* g_lookupFunctions[FunctionCount];

struct World
{
    history::Heap heap;
    std::vector<char> slots = std::vector<char>((HandleSlotMask + 1) * SlotSize);
    std::vector<char> entityList = std::vector<char>(HandleLookup + sizeof(void*));
    std::vector<Thinker> thinkers;
    std::vector<char> thinkListBytes = std::vector<char>(ThinkListBytes);
    std::vector<Thinker*> due;

    explicit World(int count) : heap(size_t(count) * (EntitySize + 1024) + (1 << 20)), thinkers(count), due(count)
    {
        std::mt19937 random(11);
        std::vector<uint16_t> order(count);
        for (int i = 0; i < count; i++) order[i] = static_cast<uint16_t>(i);
        std::shuffle(order.begin(), order.end(), random);
        for (uint16_t index : order) MakeEntity(index, random() % 6 == 0 ? HandleOf(random() % count) : NoHandle);
        std::shuffle(order.begin(), order.end(), random);
        for (int i = 0; i < count; i++)
        {
            Thinker& thinker = thinkers[order[i]];
            thinker.entity = random() % 30 ? HandleOf(order[i]) : HandleOf(order[i]) + (1u << SerialShift);   // some are gone
            thinker.time = random() % 3 == 0 ? At<double>(g_module, RvaThinkAlways) : 90.0 + random() % 20;
            thinker.previous = i ? order[i - 1] : EndOfList;
            thinker.next = i + 1 < count ? order[i + 1] : EndOfList;
        }
        At<const void*>(entityList.data(), HandleLookup) = g_lookupFunctions;
        List()->thinkers = thinkers.data();
        List()->first = order[0];
        Poke(RvaEntityList, static_cast<const void*>(entityList.data()));
        Poke(RvaEntitySlots, static_cast<const void*>(slots.data()));
    }

    static uint32_t HandleOf(uint32_t index) { return index | Serial << SerialShift; }
    ThinkList* List() { return reinterpret_cast<ThinkList*>(thinkListBytes.data()); }

    void MakeEntity(uint16_t index, uint32_t moveParent)
    {
        char* const self = heap.Take(EntitySize);
        At<const void*>(self, 0) = g_entityFunctions;
        At<const void*>(self, Thinkable) = g_thinkFunctions;
        At<uint32_t>(self, ThinkerIndex) = index;
        At<uint32_t>(self, EntityMoveParent) = moveParent;
        At<char*>(slots.data(), index * SlotSize + SlotEntity) = self;
        At<uint32_t>(slots.data(), index * SlotSize + SlotSerial) = Serial;
    }

    // The first loop of the shipped walk.
    std::vector<Thinker*> FindDue(AddThinkerFn* add)
    {
        ThinkList* const list = List();
        At<int>(list, WalkNumber)++;
        int count = 0;
        for (uint16_t at = list->first; at != EndOfList; at = list->thinkers[at].next) add(list, &list->thinkers[at], false, &count, due.data());
        return { due.begin(), due.begin() + count };
    }
};

static char* FindEntity(void*, const uint32_t* handle)
{
    const char* const slot = At<const char*>(g_module, RvaEntitySlots) + (*handle & HandleSlotMask) * SlotSize;
    return At<uint32_t>(slot, SlotSerial) == *handle >> SerialShift ? At<char*>(slot, SlotEntity) : nullptr;
}
static char* Self(char* self) { return self; }
static uint64_t ThinkerOf(char* thinkable) { return At<uint32_t>(thinkable, ThinkerIndex - Thinkable); }

static AddThinkerFn* Shipped() { return reinterpret_cast<AddThinkerFn*>(g_module + AddThinker.rva); }

static void Test()
{
    puts("entities that think");
    g_entityFunctions[SlotSelf / 8] = reinterpret_cast<const void*>(&Self);
    g_thinkFunctions[SlotThinkerOf / 8] = reinterpret_cast<const void*>(&ThinkerOf);
    g_lookupFunctions[SlotFindEntity / 8] = reinterpret_cast<const void*>(&FindEntity);
    g_globals.time = 100;
    bool same = true;
    size_t total = 0;
    for (int count : { 1, 2, 7, 13, 300, 1700 })
    {
        World world(count);
        const std::vector<Thinker*> shipped = world.FindDue(Shipped());
        same &= world.FindDue(&AddThinkerAhead) == shipped;
        total += shipped.size();
    }
    Check(same && total > 1000, "the same entities in the same order, move parents first");
}

static void Time(int count)
{
    World world(count);
    for (bool cold : { true, false })
    {
        std::vector<double> shipped, ours;
        for (int round = 0; round < 41; round++)
            for (bool rewritten : { false, true })
            {
                if (cold) EmptyCaches();
                (rewritten ? ours : shipped).push_back(Microseconds([&] { world.FindDue(rewritten ? &AddThinkerAhead : Shipped()); }));
            }
        printf("  INFO  %d entities, caches %s: %.1f us shipped, %.1f us with fetching ahead\n", count, cold ? "empty" : "warm", Median(shipped), Median(ours));
    }
}
}

template <size_t Count>
static void TestInstall(const char* name, const char* (*install)(unsigned char*), const std::function<const char*()>& remove,
                        const enginepatch::FunctionSite (&patched)[Count], const enginepatch::FunctionSite& inlined)
{
    puts(name);
    const auto restored = [&] { return std::all_of(std::begin(patched), std::end(patched), [](const auto& site) { return enginepatch::MatchesBuild(g_module, site); }); };
    const char* const why = install(g_module);
    Check(!why, why ? why : "installed over the known build");
    Check(std::none_of(std::begin(patched), std::end(patched), [](const auto& site) { return enginepatch::MatchesBuild(g_module, site); }), "the functions lead to the rewritten ones");
    Check(install(g_module) != nullptr, "not installed twice");
    Check(!remove() && restored(), "removal restores the functions");
    const size_t changed = inlined.rva + inlined.size - 1;
    const auto original = varhistory::At<unsigned char>(g_module, changed);
    Poke(changed, static_cast<unsigned char>(original ^ 1));
    Check(install(g_module) != nullptr && restored(), "a changed byte in a function it stands for is refused");
    Poke(changed, original);
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::wstring game = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";
    SetDllDirectoryW((game + L"bin\\win64").c_str());
    g_module = reinterpret_cast<unsigned char*>(LoadLibraryW((game + L"garrysmod\\bin\\win64\\client.dll").c_str()));
    Check(g_module != nullptr, "client.dll loaded");
    if (!g_module) return 1;
    varhistory::g_client = nearestplayer::g_client = thinkwalk::g_client = g_module;
    Poke(varhistory::RvaGlobalVars, static_cast<void*>(&g_globals));

    history::PrepareFunctions();
    history::TestRecord();
    history::TestWalk();
    history::TimeWalks(300, 80);
    history::TimeWalks(300, 200);
    nearest::PrepareFunctions();
    nearest::Test();
    nearest::Time();
    thinking::Test();
    thinking::Time(300);
    thinking::Time(1700);
    TestInstall("installing the histories", varhistory::Install, varhistory::Remove, { varhistory::UpdateAnimations, varhistory::RecordVariables }, varhistory::Inlined[1]);
    TestInstall("installing the search", nearestplayer::Install, [] { return nearestplayer::g_patch.Remove(); }, { nearestplayer::LookAtNearest }, nearestplayer::Inlined[0]);
    TestInstall("installing the search for thinkers", thinkwalk::Install, [] { return thinkwalk::g_patch.Remove(); }, { thinkwalk::Walk }, thinkwalk::AddThinker);
    puts(g_failures ? "FAILED" : "all passed");
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_failures ? 1 : 0);   // client.dll's exit code expects the engine
}
