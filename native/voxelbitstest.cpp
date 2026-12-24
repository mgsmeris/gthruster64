// Offline test of the spatial partition's bitmap (voxelbits.h): voxelbitstest.exe
// Loads the installed engine.dll twice, the second time from a copy, and puts the same made-up entities into the spatial partition of
// both. One keeps its own code, the other gets the bitmap after it is filled. Every box, sphere, ray and point then has to report the
// same entities in the same order in both, also while entities move, and while they move from inside a query's callback.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "voxelbits.h"

using namespace voxelbits;

static int g_fail;
static void Expect(bool ok, const std::string& what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what.c_str()); if (!ok) g_fail++; }

static const wchar_t* const EngineFolder = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";

struct Vector { float x, y, z; };
struct alignas(16) Ray                      // Ray_t
{
    float start[4], delta[4], startOffset[4], extents[4];
    bool isRay, isSwept;
    char unused[14];
};

// ---- the engine's partition through its own tables

constexpr uint32_t ServerLists = 0x1AC, ClientLists = 0x53;     // which lists live in which tree (21D240)

struct Engine
{
    char* base;
    char* partition() const { return base + Partition; }
    char* tree(uint32_t lists) const { return base + Trees[lists & ServerLists ? 0 : 1]; }
    template <class Fn> Fn Method(char* object, int slot) const { return reinterpret_cast<Fn>(At<void**>(object, 0)[slot]); }

    void Init() const
    {
        const Vector mins{ -16384, -16384, -16384 }, maxs{ 16384, 16384, 16384 };
        Method<void (*)(char*, const Vector*, const Vector*)>(partition(), 34)(partition(), &mins, &maxs);
    }
    uint16_t Create(void* entity, uint32_t lists, const Vector& mins, const Vector& maxs) const
    {
        return Method<uint16_t (*)(char*, void*, uint32_t, const Vector*, const Vector*)>(partition(), 1)(partition(), entity, lists, &mins, &maxs);
    }
    void Destroy(uint16_t handle) const { Method<void (*)(char*, uint16_t)>(partition(), 3)(partition(), handle); }
    void Move(uint16_t handle, const Vector& mins, const Vector& maxs) const
    {
        Method<void (*)(char*, uint16_t, const Vector*, const Vector*)>(partition(), 8)(partition(), handle, &mins, &maxs);
    }
    void SetHidden(uint16_t handle, bool hidden) const
    {
        uint8_t& flags = At<Entity*>(partition() + 8, 0x18)[handle].flags;
        flags = static_cast<uint8_t>(hidden ? flags | EntityHidden : flags & ~EntityHidden);
    }
    void Box(uint32_t lists, const Vector& mins, const Vector& maxs, Enumerator* e) const
    {
        Method<void (*)(char*, uint32_t, const Vector*, const Vector*, bool, Enumerator*)>(tree(lists), 3)(tree(lists), lists, &mins, &maxs, false, e);
    }
    void Sphere(uint32_t lists, const Vector& centre, float radius, Enumerator* e) const
    {
        Method<void (*)(char*, uint32_t, const Vector*, float, bool, Enumerator*)>(tree(lists), 4)(tree(lists), lists, &centre, radius, false, e);
    }
    void Cast(uint32_t lists, const Ray& ray, Enumerator* e) const
    {
        Method<void (*)(char*, uint32_t, const Ray*, bool, Enumerator*)>(tree(lists), 5)(tree(lists), lists, &ray, false, e);
    }
    void Point(uint32_t lists, const Vector& point, Enumerator* e) const
    {
        Method<void (*)(char*, uint32_t, const Vector*, bool, Enumerator*)>(tree(lists), 6)(tree(lists), lists, &point, false, e);
    }
};

// ---- made-up scenes

using Random = std::mt19937;
static float Between(Random& random, float low, float high) { return std::uniform_real_distribution<float>(low, high)(random); }

struct Bounds { Vector mins, maxs; };

// A city: most entities stand close together near the ground, some are large, a few stand at or beyond the edge of the map.
static Bounds MakeBounds(Random& random)
{
    const int kind = static_cast<int>(random() % 100);
    const float reach = kind < 5 ? 17000.0f : 9000.0f, size = kind < 85 ? Between(random, 2, 60) : kind < 97 ? Between(random, 60, 900) : Between(random, 900, 9000);
    const Vector at{ Between(random, -reach, reach), Between(random, -reach, reach), kind < 5 ? Between(random, -reach, reach) : Between(random, -600, 1500) };
    const Vector half{ size * Between(random, 0.2f, 1), size * Between(random, 0.2f, 1), size * Between(random, 0.2f, 1) };
    return { { at.x - half.x, at.y - half.y, at.z - half.z }, { at.x + half.x, at.y + half.y, at.z + half.z } };
}

struct Query
{
    enum Kind { Box, Sphere, Line, Hull, Still, Point } kind;
    uint32_t lists;
    Bounds box;
    Ray ray;
    float radius;
};
static Query MakeQuery(Random& random)
{
    static const float Sizes[] = { 0.0f, 16.0f, 40.0f, 200.0f, 1000.0f, 4000.0f };
    Query q = {};
    q.kind = static_cast<Query::Kind>(random() % 6);
    q.lists = random() % 2 ? (random() % 4 ? ServerLists : 0x4u) : ClientLists;
    const float reach = random() % 20 ? 9000.0f : 18000.0f, size = Sizes[random() % std::size(Sizes)];
    const Vector at{ Between(random, -reach, reach), Between(random, -reach, reach), Between(random, -800, 1600) };
    q.box = { { at.x - size, at.y - size, at.z - size }, { at.x + size, at.y + size, at.z + size } };
    q.radius = size;
    const float length = random() % 2 ? 300.0f : 9000.0f;
    q.ray = { { at.x, at.y, at.z }, { Between(random, -length, length), Between(random, -length, length), Between(random, -length, length) * (random() % 3 ? 0.1f : 1.0f) }, {}, {}, true, true, {} };
    if (random() % 10 == 0) q.ray.delta[0] = 0;
    if (q.kind == Query::Hull || q.kind == Query::Still)
    {
        q.ray.isRay = false;
        q.ray.extents[0] = q.ray.extents[1] = 16; q.ray.extents[2] = 36;
    }
    if (q.kind == Query::Still) { q.ray.isSwept = false; memset(q.ray.delta, 0, sizeof q.ray.delta); }
    return q;
}
static void Ask(const Engine& engine, const Query& q, Enumerator* e)
{
    const Vector centre{ q.ray.start[0], q.ray.start[1], q.ray.start[2] };
    switch (q.kind)
    {
    case Query::Box: engine.Box(q.lists, q.box.mins, q.box.maxs, e); break;
    case Query::Sphere: engine.Sphere(q.lists, centre, q.radius, e); break;
    case Query::Point: engine.Point(q.lists, centre, e); break;
    default: engine.Cast(q.lists, q.ray, e); break;
    }
}

struct Collector : Enumerator
{
    std::vector<void*> found;
    size_t stopAt = SIZE_MAX;
    int EnumElement(void* handle) override { found.push_back(handle); return found.size() >= stopAt ? StopEnumeration : 0; }
};

// Moves an entity every few entities it is given, as a touched trigger may.
struct Mover : Collector
{
    Mover(const Engine& e, const std::vector<uint16_t>& h, unsigned seed) : engine(e), handles(h), random(seed) {}
    const Engine& engine;
    const std::vector<uint16_t>& handles;
    Random random;
    int EnumElement(void* handle) override
    {
        const int result = Collector::EnumElement(handle);
        if (random() % 4 == 0)
        {
            const size_t other = random() % handles.size();
            // The engine goes on from the entity it is at, so only another one is moved.
            const Bounds to = MakeBounds(random);
            if (reinterpret_cast<uintptr_t>(handle) != other + 1) engine.Move(handles[other], to.mins, to.maxs);
        }
        return result;
    }
};

static void Compare(const std::string& name, const Engine& stock, const Engine& ours, Random& random, int queries)
{
    size_t found = 0, wrong = 0;
    for (int i = 0; i < queries; ++i)
    {
        const Query q = MakeQuery(random);
        Collector a, b;
        if (random() % 8 == 0) a.stopAt = b.stopAt = 1 + random() % 5;
        Ask(stock, q, &a);
        Ask(ours, q, &b);
        found += a.found.size();
        wrong += a.found != b.found;
    }
    char line[200];
    snprintf(line, sizeof line, "%s: %d queries, %zu entities, %zu queries differ", name.c_str(), queries, found, wrong);
    Expect(wrong == 0 && found > 0, line);
}

// ---- the pair of engines

struct Pair
{
    Engine stock, ours;
    std::vector<uint16_t> stockHandles, handles;

    void Add(Random& random, int count)
    {
        static const uint32_t Lists[] = { 0x4, 0x8, 0x20, 0x100, 0x1, 0x2, 0x10, 0x4 | 0x1, 0x8 | 0x10 };
        for (int i = 0; i < count; ++i)
        {
            const Bounds b = MakeBounds(random);
            const uint32_t lists = Lists[random() % std::size(Lists)];
            void* entity = reinterpret_cast<void*>(handles.size() + 1);
            stockHandles.push_back(stock.Create(entity, lists, b.mins, b.maxs));
            handles.push_back(ours.Create(entity, lists, b.mins, b.maxs));
        }
    }
    void Move(Random& random, int count)
    {
        for (int i = 0; i < count; ++i)
        {
            const size_t which = random() % handles.size();
            const Bounds to = MakeBounds(random);
            stock.Move(stockHandles[which], to.mins, to.maxs);
            ours.Move(handles[which], to.mins, to.maxs);
        }
    }
    void HideSome(Random& random)
    {
        for (size_t i = 0; i < handles.size(); ++i)
        {
            const bool hidden = random() % 10 == 0;
            stock.SetHidden(stockHandles[i], hidden);
            ours.SetHidden(handles[i], hidden);
        }
    }
    void RemoveAll()
    {
        for (size_t i = 0; i < handles.size(); ++i) { stock.Destroy(stockHandles[i]); ours.Destroy(handles[i]); }
        stockHandles.clear(); handles.clear();
    }
};

// Bits and nodes say the same, both ways.
static bool BitsMatchNodes()
{
    for (Tree& t : g_trees)
        for (int i = 0; i < LevelCount; ++i)
        {
            char* hash = At<char*>(t.tree, TreeHashes) + i * HashSize;
            for (uint32_t x = 0; x < Level::CellsOf(i); ++x)
                for (uint32_t y = 0; y < Level::CellsOf(i); ++y)
                    for (uint32_t z = 0; z < Level::CellsOf(i); ++z)
                        if (t.levels[i].MayHold(Cell(Key(x, y, z))) != (Walk(hash + HashBuckets, Key(x, y, z)) != nullptr)) return false;
        }
    return true;
}

// Threads ask for entities that never move while the main thread moves the others: none may ever be missing.
static void TestThreads(const Engine& engine, Random& random)
{
    struct Fixed { Bounds bounds; void* entity; };
    std::vector<Fixed> fixed;
    std::vector<uint16_t> moving, all;
    for (int i = 0; i < 3000; ++i)
    {
        const Bounds b = MakeBounds(random);
        void* entity = reinterpret_cast<void*>(uintptr_t(i + 1));
        all.push_back(engine.Create(entity, 0x4, b.mins, b.maxs));
        const bool inside = (std::max)({ fabsf(b.mins.x), fabsf(b.mins.y), fabsf(b.mins.z) }) < 15000;
        if (i % 2 && inside) fixed.push_back({ b, entity });
        else if (!(i % 2)) moving.push_back(all.back());
    }
    std::atomic<bool> stop{ false };
    std::atomic<size_t> missing{ 0 }, asked{ 0 };
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < 4; ++t)
        threads.emplace_back([&, t] {
            Random own(t + 1);
            while (!stop)
            {
                const Fixed& f = fixed[own() % fixed.size()];
                Collector c;
                if (own() % 2) engine.Box(0x4, f.bounds.mins, f.bounds.maxs, &c);
                else
                {
                    Ray ray = { { f.bounds.mins.x - 100, (f.bounds.mins.y + f.bounds.maxs.y) / 2, (f.bounds.mins.z + f.bounds.maxs.z) / 2 },
                                { f.bounds.maxs.x - f.bounds.mins.x + 200, 0, 0 }, {}, {}, true, true, {} };
                    engine.Cast(0x4, ray, &c);
                }
                missing += std::find(c.found.begin(), c.found.end(), f.entity) == c.found.end();
                ++asked;
            }
        });
    size_t moves = 0;
    for (const uint64_t end = GetTickCount64() + 2000; GetTickCount64() < end; ++moves)
    {
        const Bounds to = MakeBounds(random);
        engine.Move(moving[random() % moving.size()], to.mins, to.maxs);
    }
    stop = true;
    for (std::thread& t : threads) t.join();
    char line[160];
    snprintf(line, sizeof line, "four threads ask while entities move: %zu queries, %zu moves, %zu entities missing", asked.load(), moves, missing.load());
    Expect(missing == 0 && asked > 0 && BitsMatchNodes(), line);
    for (uint16_t handle : all) engine.Destroy(handle);
}

// ---- time

static double Microseconds(const Engine& engine, const std::vector<Query>& queries)
{
    LARGE_INTEGER start, end, rate;
    QueryPerformanceFrequency(&rate);
    double best = 1e18;
    Collector c;
    for (int round = 0; round < 15; ++round)
    {
        QueryPerformanceCounter(&start);
        for (const Query& q : queries) { c.found.clear(); Ask(engine, q, &c); }
        QueryPerformanceCounter(&end);
        best = (std::min)(best, double(end.QuadPart - start.QuadPart) * 1e6 / double(rate.QuadPart) / double(queries.size()));
    }
    return best;
}
static void Time(Pair& pair, Random& random)
{
    const auto ask = [&](const char* name, Query::Kind kind, float half, float length) {
        std::vector<Query> queries;
        for (int i = 0; i < 400; ++i)
        {
            Query q = {};
            q.kind = kind;
            q.lists = 0x4;
            const Vector at{ Between(random, -8000, 8000), Between(random, -8000, 8000), Between(random, 0, 600) };
            q.box = { { at.x - half, at.y - half, at.z - half }, { at.x + half, at.y + half, at.z + half } };
            const float angle = Between(random, 0, 6.283f);
            q.ray = { { at.x, at.y, at.z }, { cosf(angle) * length, sinf(angle) * length, 0 }, {}, {}, kind == Query::Line, true, {} };
            if (kind == Query::Hull) { q.ray.extents[0] = q.ray.extents[1] = 16; q.ray.extents[2] = 36; }
            queries.push_back(q);
        }
        const double stock = Microseconds(pair.stock, queries), ours = Microseconds(pair.ours, queries);
        printf("        %-28s engine %7.2f us, ours %7.2f us\n", name, stock, ours);
    };
    printf("        time per query, %zu entities\n", pair.handles.size());
    ask("box, 32 units", Query::Box, 16, 0);
    ask("box, 500 units", Query::Box, 250, 0);
    ask("box, 1800 units", Query::Box, 900, 0);
    ask("line, 300 units", Query::Line, 0, 300);
    ask("line, 8000 units", Query::Line, 0, 8000);
    ask("player hull, 300 units", Query::Hull, 0, 300);
    ask("player hull, 3000 units", Query::Hull, 0, 3000);

    std::vector<std::pair<size_t, Bounds>> moves;
    for (int i = 0; i < 20000; ++i) moves.push_back({ random() % pair.handles.size(), MakeBounds(random) });
    const auto time = [&](const Engine& engine, const std::vector<uint16_t>& handles) {
        LARGE_INTEGER start, end, rate;
        QueryPerformanceFrequency(&rate);
        QueryPerformanceCounter(&start);
        for (const auto& [which, to] : moves) engine.Move(handles[which], to.mins, to.maxs);
        QueryPerformanceCounter(&end);
        return double(end.QuadPart - start.QuadPart) * 1e6 / double(rate.QuadPart) / double(moves.size());
    };
    const double stock = time(pair.stock, pair.stockHandles), ours = time(pair.ours, pair.handles);
    printf("        %-28s engine %7.2f us, ours %7.2f us\n", "move of an entity", stock, ours);
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    printf("spatial partition bitmap\n");
    SetDllDirectoryW(EngineFolder);
    const std::wstring installed = std::wstring(EngineFolder) + L"\\engine.dll";
    wchar_t copy[MAX_PATH];
    GetModuleFileNameW(nullptr, copy, MAX_PATH);
    wcscpy_s(wcsrchr(copy, L'\\') + 1, 32, L"voxelbitstest-engine.dll");
    auto* ours = reinterpret_cast<unsigned char*>(LoadLibraryW(installed.c_str()));
    auto* stock = CopyFileW(installed.c_str(), copy, FALSE) ? reinterpret_cast<unsigned char*>(LoadLibraryW(copy)) : nullptr;
    if (!ours || !stock) { printf("  FAIL  engine.dll does not load (%lu)\n", GetLastError()); return 1; }

    Pair pair = { { reinterpret_cast<char*>(stock) }, { reinterpret_cast<char*>(ours) }, {}, {} };
    pair.stock.Init();
    pair.ours.Init();
    const char* why = Check(ours);
    Expect(!why, why ? why : "the installed engine.dll is the known build");
    if (why) return 1;
    unsigned char* stub = enginepatch::AllocateNear(ours, StubSize);
    Expect(stub != nullptr, "memory near the engine");
    if (!stub) return 1;

    Random random(64);
    pair.Add(random, 6000);
    Compare("before", pair.stock, pair.ours, random, 5000);

    struct Installer : Enumerator       // from a callback: the write lock would never come
    {
        unsigned char *engine, *stub;
        const char* answer = nullptr;
        int EnumElement(void*) override { answer = Hook(engine, stub); return StopEnumeration; }
    } installer;
    installer.engine = ours; installer.stub = stub;
    pair.ours.Box(ServerLists, { -16000, -16000, -16000 }, { 16000, 16000, 16000 }, &installer);
    Expect(installer.answer == Busy && !Check(ours), "inside a query it is not installed");

    why = Hook(ours, stub);
    Expect(!why, why ? why : "installed over a filled tree");
    if (why) return 1;
    Expect(Check(ours) != nullptr, "and not a second time");
    Expect(BitsMatchNodes(), "every cell's bit is what the tree holds");
    Compare("after", pair.stock, pair.ours, random, 40000);
    pair.HideSome(random);
    pair.Move(random, 20000);
    Expect(BitsMatchNodes(), "the bits follow 20000 moves");
    Compare("moved, some hidden", pair.stock, pair.ours, random, 40000);

    size_t wrong = 0, found = 0;
    for (unsigned i = 0; i < 5000; ++i)
    {
        Query q = MakeQuery(random);
        if (q.kind == Query::Point) q.kind = Query::Box;    // a point query keeps its lock: moving an entity there hangs the engine itself
        Mover a(pair.stock, pair.stockHandles, i), b(pair.ours, pair.handles, i);
        Ask(pair.stock, q, &a);
        Ask(pair.ours, q, &b);
        wrong += a.found != b.found;
        found += a.found.size();
    }
    Expect(wrong == 0 && found > 0 && BitsMatchNodes(), "entities that move inside a query's callback: " + std::to_string(found) + " entities, " + std::to_string(wrong) + " queries differ");

    Time(pair, random);

    pair.RemoveAll();
    Expect(BitsMatchNodes(), "an empty tree has no bits");
    pair.stock.Init(); pair.ours.Init();     // the next map
    pair.Add(random, 2000);
    pair.stock.Init(); pair.ours.Init();     // and one whose entities were never taken out
    pair.stockHandles.clear(); pair.handles.clear();
    pair.Add(random, 2000);
    Compare("after two new maps", pair.stock, pair.ours, random, 10000);
    pair.RemoveAll();
    TestThreads(pair.ours, random);

    pair.Add(random, 1000);
    why = Unhook();
    Expect(!why && !Check(ours), why ? why : "removal puts the engine's bytes back");
    Compare("removed", pair.stock, pair.ours, random, 3000);

    printf(g_fail ? "%d failed\n" : "all passed\n", g_fail);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_fail ? 1u : 0u);   // the engine's own exit code expects a running game
}
