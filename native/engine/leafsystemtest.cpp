// Offline test of leafsystem.h and boxleaves.h with the installed client.dll and engine.dll, which are mapped but not started, and the
// trees of the game's own maps.
//
// A leaf system with a few hundred made-up entities goes through many frames. In each, some entities move, and the shipped PreRender and
// the rewritten one run from the same state: every byte of the leaf system and its lists, the free links among them, and every call of
// an entity, the shadow manager and the engine have to be the same. Then the patch and the way back.
// "bench" times both.
#include "leafsystem.h"
#include "testhelpers.h"
#include "testmap.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>

namespace
{
using namespace leafsystem;
using testmap::World;

int g_failures;
void Check(bool ok, const char* what)
{
    if (ok) return;
    std::printf("  FAIL: %s\n", what);
    g_failures++;
}

unsigned char* g_clientImage;
unsigned char* g_engineImage;
const G64Core* g_helpers;

template <class T> void PokeClient(size_t rva, const T& value) { enginepatch::WriteCode(g_clientImage + rva, &value, sizeof value); }

using Random = std::mt19937;
int Below(Random& random, int limit) { return static_cast<int>(random() % static_cast<unsigned>(limit)); }
float Between(Random& random, float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; }

// ---- what is called ------------------------------------------------------------------------------------------------

enum class Callee { Box, ReceivesShadows, AddReceiver, RemoveReceiver, AreaOf, EnterScope, ExitScope, Warning };
struct Call
{
    Callee callee;
    intptr_t first, second;
    bool operator==(const Call&) const = default;
};
std::vector<Call> g_calls;
bool g_recording = true;
// The rewrite asks for all boxes of a round before it puts the first entity into its leaves. Otherwise the order is the engine's.
bool SameCalls(std::vector<Call> expected, std::vector<Call> made)
{
    const auto boxesFirst = [](std::vector<Call>& calls) { std::stable_partition(calls.begin(), calls.end(), [](const Call& c) { return c.callee == Callee::Box; }); };
    boxesFirst(expected);
    boxesFirst(made);
    return expected == made;
}
void Record(Callee callee, intptr_t first = 0, intptr_t second = 0)
{
    if (g_recording) g_calls.push_back({ callee, first, second });
}

struct Entity
{
    const void* const* table;
    const void* const* unknownTable;   // of the part that is asked whether there is a player or prop behind it
    boxleaves::Box box;
    int handle;
    bool receivesShadows;
    int movesWhenAsked;   // how often a question for the box marks the next entity as moved
    char apart[200];      // entities of the game lie far from each other
};

constexpr int EntityCount = 400, ShadowCount = 60, LinkLimit = 60000, MovedLimit = 8192;
constexpr size_t SystemSize = 0x240;

void MarkMoved(int handle);

const void* g_entityTable[SlotReceivesShadows / 8 + 0x40];
const void* g_unknownTable[8];
const void* g_managerTable[SlotRemoveReceiver / 8 + 1];
const void* g_engineTable[SlotAreaOf / 8 + 1];
const void* g_treeTable[3];

void FillTables()
{
    g_entityTable[0] = reinterpret_cast<const void*>(+[](Entity* self) { return &self->unknownTable; });
    g_unknownTable[0x38 / 8] = reinterpret_cast<const void*>(+[](void*) -> void* { return nullptr; });
    constexpr size_t SlotWorldBox = 0xA8;
    g_entityTable[SlotWorldBox / 8] = reinterpret_cast<const void*>(+[](Entity* self, float* minimum, float* maximum) {
        Record(Callee::Box, self->handle, minimum[0] == 0.0f && maximum[2] == 0.0f);
        memcpy(minimum, self->box.minimum, sizeof self->box.minimum);
        memcpy(maximum, self->box.maximum, sizeof self->box.maximum);
        if (!self->movesWhenAsked) return;
        self->movesWhenAsked--;
        MarkMoved((self->handle + 1) % EntityCount);
    });
    g_entityTable[SlotReceivesShadows / 8] = reinterpret_cast<const void*>(+[](Entity* self, int flags) {
        Record(Callee::ReceivesShadows, self->handle, flags);
        return self->receivesShadows;
    });

    constexpr size_t SlotAddReceiver = 0xC8;
    g_managerTable[SlotAddReceiver / 8] = reinterpret_cast<const void*>(+[](void*, uint16_t shadow, Entity* entity, int type) {
        Record(Callee::AddReceiver, shadow, entity->handle * 8 + type);
    });
    g_managerTable[SlotRemoveReceiver / 8] = reinterpret_cast<const void*>(+[](void*, Entity* entity, int type) { Record(Callee::RemoveReceiver, entity->handle, type); });

    g_engineTable[SlotMapTree / 8] = reinterpret_cast<const void*>(+[](void*) -> const void* {
        static const void* const* const tree = g_treeTable;
        return &tree;
    });
    g_engineTable[SlotAreaOf / 8] = reinterpret_cast<const void*>(+[](void*, const int* leaves, int count) {
        Record(Callee::AreaOf, leaves[0], count);
        return leaves[0] % 50 + count;
    });
    g_treeTable[SlotEnumerateLeavesInBox / 8] = g_engineImage + boxleaves::EnumerateLeavesInBox.rva;
}

// ---- the leaf system -----------------------------------------------------------------------------------------------

struct State   // of everything that the functions write
{
    std::vector<char> system, leaves, entities, shadows, members[2], shadowsOfLeaves[2], shadowsOfEntities[2], moved;
    std::vector<int> movesWhenAsked;
    bool operator==(const State&) const = default;
};

class LeafSystem
{
public:
    explicit LeafSystem(World& world) : world_(world)
    {
        state_.leaves.resize(static_cast<size_t>(world.Leaves()) * sizeof(LeafInfo));
        state_.entities.resize(EntityCount * sizeof(EntityInfo));
        state_.shadows.resize(ShadowCount * sizeof(ShadowInfo));
        state_.moved.resize(MovedLimit * sizeof(uint16_t));
        memset(Bytes(), 0, SystemSize);
        constexpr size_t RvaTable = 0x6C6AE8, RvaLeafTable = 0x6C6C58;
        At<void*>(Bytes(), 0) = g_clientImage + RvaTable;
        At<void*>(Bytes(), 0x10) = g_clientImage + RvaLeafTable;   // takes the leaves the engine finds
        At<void*>(Bytes(), 0x18) = state_.leaves.data();
        At<void*>(Bytes(), 0x38) = state_.entities.data();
        At<uint32_t>(Bytes(), 0x40) = EntityCount;
        At<uint32_t>(Bytes(), 0x5C) = EntityCount - 1;
        At<void*>(Bytes(), 0x68) = state_.shadows.data();
        At<void*>(Bytes(), 0x1E8) = state_.moved.data();
        AddSet(0x98, state_.members, sizeof(Link), sizeof(Link), 0x2126C0, 0x2126F0);
        AddSet(0x108, state_.shadowsOfLeaves, 8, 12, 0x2126E0, 0x212720);
        AddSet(0x178, state_.shadowsOfEntities, 8, 8, 0x212700, 0x212740);

        for (int i = 0; i < world.Leaves(); i++)
        {
            LeafInfo& leaf = reinterpret_cast<LeafInfo*>(state_.leaves.data())[i];
            leaf.firstEntity = None;
            leaf.firstShadow = NoShadow;
        }
        for (size_t i = 0; i < ShadowCount; i++) memset(state_.shadows.data() + i * sizeof(ShadowInfo), 0xFF, 2 * sizeof(uint16_t));   // in no leaf, on no entity
    }
    LeafSystem(const LeafSystem&) = delete;
    LeafSystem& operator=(const LeafSystem&) = delete;

    static char* Bytes() { return reinterpret_cast<char*>(g_clientImage) + RvaSystem; }
    static System Fields() { return { Bytes() }; }

    void Populate(Random& random)
    {
        entities.resize(EntityCount);
        for (int i = 0; i < EntityCount; i++)
        {
            Entity& entity = entities[static_cast<size_t>(i)];
            entity = {};
            entity.table = g_entityTable;
            entity.unknownTable = g_unknownTable;
            entity.handle = i;
            entity.receivesShadows = random() % 4 != 0;
            EntityInfo& info = Fields().Entities()[i];
            info = {};
            info.renderable = reinterpret_cast<char*>(&entity);
            info.firstLeaf = None;
            info.firstShadow = NoShadow;
            constexpr uint8_t Kinds[] = { EntityInfo::StudioModel, EntityInfo::StudioModel, EntityInfo::StudioModel, EntityInfo::BrushModel, EntityInfo::AlphaTested, 0 };
            info.flags = Kinds[random() % std::size(Kinds)];
            info.group = random() % 5 ? 2 : 8;
            reinterpret_cast<uint16_t*>(info.rest)[1] = reinterpret_cast<uint16_t*>(info.rest)[2] = 0xFFFF;   // in the list of entities
            Place(random, i);
            MarkMoved(i);
        }
    }

    // To a random place of the map, or a few steps on.
    void Place(Random& random, int handle)
    {
        Entity& entity = entities[static_cast<size_t>(handle)];
        boxleaves::Box& box = entity.box;
        if (random() % 8 && box.maximum[0] != 0.0f)
        {
            const float step = Between(random, -20.0f, 20.0f);
            for (size_t axis = 0; axis < 2; axis++) box.minimum[axis] += step, box.maximum[axis] += step;
            return;
        }
        int leaf;
        do leaf = Below(random, world_.Leaves());
        while (world_.Record(leaf).contents & treewalks::Solid || world_.Record(leaf).cluster < 0);
        const float half = random() % 20 ? Between(random, 8.0f, 40.0f) : Between(random, 100.0f, 1500.0f);
        for (size_t axis = 0; axis < 3; axis++)
        {
            const float at = Between(random, world_.Record(leaf).minimum[axis], world_.Record(leaf).maximum[axis]);
            box.minimum[axis] = at - half;
            box.maximum[axis] = at + half;
        }
    }

    State Save() const
    {
        State saved = state_;
        saved.system.assign(Bytes(), Bytes() + SystemSize);
        for (const Entity& entity : entities) saved.movesWhenAsked.push_back(entity.movesWhenAsked);
        return saved;
    }
    void Restore(const State& saved)
    {
        memcpy(Bytes(), saved.system.data(), SystemSize);
        const auto back = [](std::vector<char>& to, const std::vector<char>& from) { memcpy(to.data(), from.data(), from.size()); };
        back(state_.leaves, saved.leaves);
        back(state_.entities, saved.entities);
        back(state_.shadows, saved.shadows);
        back(state_.moved, saved.moved);
        for (int i = 0; i < 2; i++)
        {
            back(state_.members[i], saved.members[i]);
            back(state_.shadowsOfLeaves[i], saved.shadowsOfLeaves[i]);
            back(state_.shadowsOfEntities[i], saved.shadowsOfEntities[i]);
        }
        for (size_t i = 0; i < entities.size(); i++) entities[i].movesWhenAsked = saved.movesWhenAsked[i];
    }

    std::vector<Entity> entities;

private:
    static void AddSet(size_t offset, std::vector<char> (&links)[2], size_t size, size_t otherSize, size_t firstOf, size_t firstIn)
    {
        for (size_t i = 0; i < 2; i++)
        {
            links[i].assign(LinkLimit * (i ? otherSize : size), 0);
            LinkArray& list = At<LinkArray>(Bytes(), offset + i * sizeof(LinkArray));
            const uint32_t none = size == sizeof(Link) ? None : NoShadow;
            list = { reinterpret_cast<Link*>(links[i].data()), LinkLimit, 0, none, none, none, 0, 0, None, nullptr };
        }
        At<void*>(Bytes(), offset + 0x60) = g_clientImage + firstOf;
        At<void*>(Bytes(), offset + 0x68) = g_clientImage + firstIn;
    }

    World& world_;
    State state_;
};

void MarkMoved(int handle)
{
    const System system = LeafSystem::Fields();
    EntityInfo& info = system.Entities()[handle];
    if (info.flags & EntityInfo::Moved) return;
    info.flags |= EntityInfo::Moved;
    system.Moved()[system.MovedCount()++] = static_cast<uint16_t>(handle);
}

// The engine and client around the functions.
void SetUpImages(World& world)
{
    static char profile[ProfileOn + 4], model[0x100];
    static const void* const* manager = g_managerTable;
    static const void* const* engine = g_engineTable;
    FillTables();
    constexpr size_t RvaMainThread = 0x63E808;
    PokeClient(RvaProfile, &profile[0]);
    PokeClient(RvaEnterScope, +[](char* self, const char* name, int detail, const char* group, bool, int flags) {
        Record(Callee::EnterScope, reinterpret_cast<intptr_t>(name) ^ reinterpret_cast<intptr_t>(group), flags + detail + (self == profile));
    });
    PokeClient(RvaExitScope, +[](char* self) { Record(Callee::ExitScope, self == profile); });
    PokeClient(RvaWarning, +[](const char* text, ...) { Record(Callee::Warning, reinterpret_cast<intptr_t>(text)); });
    PokeClient(RvaMainThread, +[] { return true; });
    PokeClient(RvaShadowManager, &manager);
    PokeClient(RvaEngineClient, &engine);
    At<char*>(model, lightmarks::model::World) = world.Data();
    At<char*>(g_engineImage, boxleaves::RvaWorldModel) = model;
    At<char*>(g_engineImage, lightmarks::RvaWorld) = world.Data();
    g_client = reinterpret_cast<char*>(g_clientImage);
    g_engine = reinterpret_cast<char*>(g_engineImage);
}

template <class Function> Function* Shipped(const FunctionSite& site) { return reinterpret_cast<Function*>(g_clientImage + site.rva); }
char* SecondPart() { return LeafSystem::Bytes() + SecondInterface; }

// ---- tests ---------------------------------------------------------------------------------------------------------

// Shadows fall on some leaves, so that entities put into these come by them.
void ProjectShadows(World& world, Random& random)
{
    constexpr enginepatch::FunctionSite ProjectShadow = { 0x213D70, 0x1B3, 0x80A5440B56F6FE5Eull };
    for (int i = 0; i < 6; i++)
    {
        int leaves[40];
        const int count = Below(random, 40), first = Below(random, world.Leaves() - 40);
        for (int k = 0; k < count; k++) leaves[k] = first + k;
        Shipped<void(char*, uint16_t, int, const int*)>(ProjectShadow)(LeafSystem::Bytes(), static_cast<uint16_t>(Below(random, ShadowCount)), count, leaves);
    }
}

void TestFrames(World& world, int frames)
{
    Random random(1);
    LeafSystem system(world);
    system.Populate(random);
    int different = 0, differentCalls = 0;
    size_t calls = 0, rounds = 0;
    for (int frame = 0; frame < frames; frame++)
    {
        At<int>(At<char*>(g_client, RvaProfile), ProfileOn) = frame % 2;
        const int moving = frame % 10 == 9 ? EntityCount : Below(random, 120);
        for (int i = 0; i < moving; i++)
        {
            const int handle = Below(random, EntityCount);
            system.Place(random, handle);
            if (random() % 30 == 0) system.entities[static_cast<size_t>(handle)].movesWhenAsked = 1;
            if (frame % 50 == 20) system.entities[static_cast<size_t>(handle)].box.maximum[random() % 3] = std::numeric_limits<float>::quiet_NaN();
            MarkMoved(handle);
        }
        // Entities that move each other for ever: the engine gives up after ten rounds.
        if (frame == 30)
            for (Entity& entity : system.entities) entity.movesWhenAsked = 20;
        if (frame == 31)
            for (Entity& entity : system.entities) entity.movesWhenAsked = 0;

        const unsigned seed = random();
        const auto run = [&](bool ours)
        {
            g_calls.clear();
            if (ours) PreRender(SecondPart());
            else Shipped<PreRenderFn>(PreRenderSite)(SecondPart());
            Random same(seed);
            ProjectShadows(world, same);
        };
        const State before = system.Save();
        run(false);
        const State expected = system.Save();
        const std::vector<Call> expectedCalls = g_calls;
        for (const G64Core* const core : { g_helpers, static_cast<const G64Core*>(nullptr) })
        {
            const testhelpers::Frame helpers(g_helpers);
            g_core = core;
            system.Restore(before);
            run(true);
            different += system.Save() != expected;
            differentCalls += !SameCalls(expectedCalls, g_calls);
        }
        calls += expectedCalls.size();
        rounds += static_cast<size_t>(std::count_if(expectedCalls.begin(), expectedCalls.end(), [](const Call& c) { return c.callee == Callee::Warning; }));
    }
    const Membership& members = LeafSystem::Fields().Members();
    std::printf("  %d frames, %.0f calls each, %d links; %llu entities moved into %llu leaves, %llu frames handed back\n", frames,
                static_cast<double>(calls) / frames, members.ofEntities.taken, static_cast<unsigned long long>(g_report.moved),
                static_cast<unsigned long long>(g_report.leaves), static_cast<unsigned long long>(g_report.handedBack));
    Check(!different, "the leaf system is the same, byte for byte");
    Check(!differentCalls, "the same is called, in the same order but for the boxes");
    Check(rounds > 0 || frames <= 30, "the engine gives up on entities that never settle, and so does the rewrite");
    Check(!g_report.handedBack && g_report.leaves > g_report.moved / 2, "no frame went to the shipped function");
}

// Planes no map has, but the engine's comparisons define an outcome for.
void TestOddPlanes(World& world)
{
    Random random(3);
    for (size_t i = 0; i < world.Planes().size(); i += 9)
    {
        testmap::bsp::PlaneRecord& plane = world.Planes()[i];
        if (random() % 4 == 0) plane.distance = std::numeric_limits<float>::quiet_NaN();
        else plane.type = 3 + Below(random, 3);
        if (random() % 4 == 0) plane.normal[random() % 3] = std::numeric_limits<float>::quiet_NaN();
        else plane.normal[random() % 3] = Between(random, -0.7f, 0.7f);
    }
    TestFrames(world, 60);
}

void TestPatches(World& world)
{
    Random random(2);
    LeafSystem system(world);
    system.Populate(random);
    const auto intact = [] { return enginepatch::MatchesBuild(g_clientImage, PreRenderSite); };
    const State before = system.Save();
    const auto run = [&]
    {
        g_calls.clear();
        Shipped<PreRenderFn>(PreRenderSite)(SecondPart());
        Random same(7);
        ProjectShadows(world, same);
    };
    run();
    const State expected = system.Save();
    const std::vector<Call> expectedCalls = g_calls;

    const char* const why = Install(g_clientImage, g_engineImage, g_helpers);
    if (why) std::printf("  %s\n", why);
    Check(!why && Installed() && !intact(), "the patch is installed");
    if (why) return;
    Check(Install(g_clientImage, g_engineImage, g_helpers) != nullptr, "a second installation is refused");
    system.Restore(before);
    g_report = {};
    run();
    Check(system.Save() == expected && SameCalls(expectedCalls, g_calls), "the patched function does the same");
    Check(g_report.frames == 1 && g_report.moved == EntityCount, "the rewrite ran");

    // Something put off by another thread is left to the shipped function.
    system.Restore(before);
    At<uint16_t>(LeafSystem::Bytes(), 0x238) = 1;
    run();
    Check(g_report.handedBack == 1 && g_calls == expectedCalls, "a frame with leaves put off goes to the shipped function");

    Check(!Remove() && !Installed() && intact(), "the shipped function is back");
}

// ---- times ---------------------------------------------------------------------------------------------------------

std::vector<char> g_otherMemory(64 << 20);
void EmptyCaches()
{
    for (size_t i = 0; i < g_otherMemory.size(); i += 64) g_otherMemory[i]++;
}

double Median(std::vector<double>& times)
{
    std::nth_element(times.begin(), times.begin() + static_cast<ptrdiff_t>(times.size() / 2), times.end());
    return times[times.size() / 2];
}

template <class Call> double Microseconds(Call call)
{
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    call();
    QueryPerformanceCounter(&end);
    return 1e6 * static_cast<double>(end.QuadPart - start.QuadPart) / static_cast<double>(frequency.QuadPart);
}

void Bench(World& world)
{
    g_recording = false;
    At<int>(At<char*>(g_client, RvaProfile), ProfileOn) = 0;
    enum Way { Engine, Rewritten, WithHelpers, Ways };
    for (const bool cold : { false, true })
    {
        Random random(5);
        LeafSystem system(world);
        system.Populate(random);
        Shipped<PreRenderFn>(PreRenderSite)(SecondPart());
        std::vector<double> times[Ways];
        for (int frame = 0; frame < 120; frame++)
        {
            for (int i = 0; i < 100; i++)
            {
                const int handle = Below(random, EntityCount);
                system.Place(random, handle);
                MarkMoved(handle);
            }
            const State before = system.Save();
            for (int run = 0; run < Ways; run++)
            {
                const Way way = static_cast<Way>((run + frame) % Ways);
                system.Restore(before);
                g_core = way == WithHelpers ? g_helpers : nullptr;
                if (cold) EmptyCaches();
                const testhelpers::Frame helpers(g_helpers);
                times[way].push_back(Microseconds([&] { (way == Engine ? Shipped<PreRenderFn>(PreRenderSite) : PreRender)(SecondPart()); }));
            }
        }
        std::printf("  %s, 100 entities moved: %.1f us, now %.1f, with helpers %.1f\n", cold ? "caches emptied" : "in the caches", Median(times[Engine]),
                    Median(times[Rewritten]), Median(times[WithHelpers]));
    }
}
}

int main(int argc, char** argv)
{
    // Mapped with their relocations, but without their imports and without running anything of them.
    const auto map = [](const wchar_t* path) { return reinterpret_cast<unsigned char*>(LoadLibraryExW(path, nullptr, DONT_RESOLVE_DLL_REFERENCES)); };
    g_engineImage = map(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll");
    g_clientImage = map(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\client.dll");
    if (!g_engineImage || !g_clientImage) { std::printf("leafsystem: engine.dll or client.dll not loaded\nFAILED\n"); return 1; }
    g_helpers = testhelpers::Start();
    if (!g_helpers) { std::printf("leafsystem: gthruster64_core.dll is not beside the test\nFAILED\n"); return 1; }
    const bool bench = argc > 1 && !strcmp(argv[1], "bench");

    for (const char* const name : { "gm_construct", "gm_flatgrass" })
    {
        World world;
        if (!world.Load(std::string(testmap::MapFolder) + name + ".bsp")) { Check(false, "the map can be read"); continue; }
        std::printf("%s: %d nodes, %d leaves\n", name, world.Nodes(), world.Leaves());
        SetUpImages(world);
        if (bench) { Bench(world); continue; }
        g_report = {};
        TestFrames(world, 400);
        TestPatches(world);
        g_report = {};
        TestOddPlanes(world);
    }
    if (g_failures) std::printf("FAILED (%d)\n", g_failures);
    else std::printf("leafsystem: PASSED\n");
    return g_failures ? 1 : 0;
}
