// Offline test of the client simulation work (particletraces.h): clientsimtest.exe
// Loads the installed client.dll and runs its own emitter code on made-up particles, first as shipped, then with ours installed, from
// the same memory. Everything written and every call out of the client has to be the same, in the same
// order. The engine, the Lua interface and the world behind them are small stand-ins; particle callbacks change that world, other
// particles and the list, as a script can.
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "particletraces.h"

static int g_fail;
static void Expect(bool ok, const char* what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) g_fail++; }

static unsigned char* g_module;
template <class T> static T& At(size_t rva) { return *reinterpret_cast<T*>(g_module + rva); }

// An object of the game reduced to its vtable.
struct Interface
{
    void** vtable;
    void* slots[256];
    template <class F> void Set(size_t offset, F* function) { slots[offset / 8] = reinterpret_cast<void*>(function); }
    Interface() : vtable(slots) { std::fill(std::begin(slots), std::end(slots), reinterpret_cast<void*>(+[]() -> uint64_t { return 0; })); }
};

// The scheduler: three threads that take jobs from a stack until the process ends.
struct QueuedJob
{
    G64JobFn fn;
    void* ctx;
    G64Counter* done;
};
static std::mutex g_queueLock;
static std::condition_variable g_queueFilled;
static std::vector<QueuedJob> g_queue;

static void RunJobs()
{
    for (;;)
    {
        std::unique_lock lock(g_queueLock);
        g_queueFilled.wait(lock, [] { return !g_queue.empty(); });
        const QueuedJob job = g_queue.back();
        g_queue.pop_back();
        lock.unlock();
        job.fn(job.ctx);
        InterlockedDecrement(&job.done->pending);
    }
}

static G64Core MakeCore()
{
    G64Core core{};
    core.size = sizeof core;
    core.Workers = [] { return 3; };
    core.Submit = [](G64JobFn fn, void* ctx, G64Priority, G64Counter* done)
    {
        InterlockedIncrement(&done->pending);
        {
            std::lock_guard lock(g_queueLock);
            g_queue.push_back({ fn, ctx, done });
        }
        g_queueFilled.notify_one();
    };
    core.Wait = [](G64Counter* done, G64Priority) { while (done->pending) YieldProcessor(); };
    for (int i = 0; i < core.Workers(); i++) std::thread(RunJobs).detach();
    return core;
}

namespace emitter
{
using namespace particletraces;

constexpr int MaxParticles = 600, MaxEffects = 40, ListsPerEffect = 2;
struct FullParticle
{
    alignas(16) Particle p;
    char rest[0x100 - sizeof(Particle)];
};

// CParticleEffectBinding: a Lua emitter or another kind of effect, with up to two lists of particles.
struct Effect
{
    char unknown0[0x94];
    uint16_t node;
    char unknown96[2];
    void* emitter;                  // 98
    void* manager;                  // A0
    uint32_t flags;                 // A8
    char unknownAC[0x44];
    LinkedArray lists;              // F0
    char unknown108[0x10];
    uint16_t boundsCounter;         // 118
    char rest[0x40];
};
static_assert(offsetof(Effect, node) == EffectNode && offsetof(Effect, emitter) == EffectEmitter && offsetof(Effect, manager) == EffectManager &&
              offsetof(Effect, flags) == EffectFlags && offsetof(Effect, lists) == EffectLists);

struct Emitter                      // what is bound to it: a vtable and the byte ShouldSimulate reads
{
    void** vtable;
    char unknown8[0x138];
    bool simulates;                 // 140
};
static_assert(offsetof(Emitter, simulates) == EmitterSimulatesByte);

struct Manager
{
    char unknown0[0x38];
    LinkedArray effects;
    char rest[0x40];
};
static_assert(offsetof(Manager, effects) == ManagerEffects);

// Everything a run may change, so that two runs can start from the same bytes.
struct Memory
{
    FullParticle particles[MaxParticles];
    ParticleList lists[MaxEffects][ListsPerEffect];
    ListNode listNodes[MaxEffects][ListsPerEffect], effectNodes[MaxEffects];
    Effect effects[MaxEffects];
    Emitter emitters[MaxEffects];
    Manager manager;
    float floorHeight, entityAt;
    uint32_t callbackSeed;
    int used;
};
static Memory* g_memory;

struct Event
{
    int kind;                       // 1 think, 2 collide, 3 removed, 4 lighting
    const void* particle;
    float a, b, c;
    bool operator==(const Event& o) const { return kind == o.kind && particle == o.particle && !memcmp(&a, &o.a, 12); }
};
static std::vector<Event> g_events;
static const void* g_pushed;
static std::atomic<int> g_locks, g_lockDepth, g_entityTests;
static DWORD g_gameThread;
static std::atomic<bool> g_entityCodeOnWorker;
static int g_traceSpins;
static void* g_entity;

// A floor, pillars and one moving entity; the entity counts only when the filter lets it through.
static void FakeTraceRay(void*, const Ray* ray, unsigned mask, void* filter, Trace* out)
{
    for (volatile int i = 0; i < g_traceSpins; i = i + 1) {}
    float r[TraceSize / 4 + 1] = {};
    float fraction = 1.0f, normal[3] = {};
    const auto plane = [&](int axis, float at, float side)
    {
        const float from = ray->start[axis] - at, to = from + ray->delta[axis];
        if (from * side < 0.0f || to * side >= 0.0f) return;
        const float f = from / (from - to);
        if (f < fraction) { fraction = f; normal[0] = normal[1] = normal[2] = 0.0f; normal[axis] = side; }
    };
    plane(2, g_memory->floorHeight, 1.0f);
    for (int k = 0; k < 6; k++) plane(k & 1, 60.0f * k - 150.0f, k & 2 ? 1.0f : -1.0f);
    if (std::fabs(ray->start[0] - g_memory->entityAt) < 25.0f)
    {
        g_entityTests++;
        if ((*static_cast<bool (***)(void*, void*, int)>(filter))[0](filter, g_entity, static_cast<int>(mask)) && fraction > 0.3f) { fraction = 0.3f; normal[0] = 1.0f; }
    }
    for (int k = 0; k < 3; k++)
    {
        r[k] = ray->start[k];
        r[3 + k] = ray->start[k] + ray->delta[k] * fraction;
        r[6 + k] = normal[k];
    }
    r[11] = fraction;
    memcpy(out->bytes, r, TraceSize);
}

static float* FakeLight(void*, float* out, const float* position, bool)
{
    for (int k = 0; k < 3; k++) out[k] = position[k] * 0.01f;
    g_events.push_back({ 4, nullptr, position[0], position[1], position[2] });
    return out;
}

static uint32_t Random() { return g_memory->callbackSeed = g_memory->callbackSeed * 1664525u + 1013904223u, g_memory->callbackSeed >> 8; }

// A fault ends the test with its address; the game's own handler would wait for a dump.
static LONG CALLBACK ReportFault(EXCEPTION_POINTERS* e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    printf("  FAIL  fault touching %llX, called from\n", static_cast<unsigned long long>(e->ExceptionRecord->ExceptionInformation[1]));
    void* frames[24];
    const USHORT count = CaptureStackBackTrace(0, 24, frames, nullptr);
    for (int i = -1; i < count; i++)
    {
        const void* at = i < 0 ? e->ExceptionRecord->ExceptionAddress : frames[i];
        HMODULE module = nullptr;
        char path[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<const char*>(at), &module)) GetModuleFileNameA(module, path, MAX_PATH);
        printf("    %s+%llX\n", path, static_cast<unsigned long long>(static_cast<const char*>(at) - reinterpret_cast<const char*>(module)));
    }
    TerminateProcess(GetCurrentProcess(), 1);
    return EXCEPTION_CONTINUE_SEARCH;
}

static bool RunCallback(int kind)
{
    Memory& m = *g_memory;
    auto* self = const_cast<Particle*>(static_cast<const Particle*>(g_pushed));
    g_events.push_back({ kind, self, self->position.x, self->position.y, self->velocity.z });
    switch (Random() % 6)
    {
    case 0: m.floorHeight += 3.0f; break;
    case 1: m.entityAt = static_cast<float>(Random() % 300) - 150.0f; break;
    case 2: m.particles[Random() % m.used].p.velocity.x += 40.0f; break;
    case 3: m.particles[Random() % m.used].p.dieTime = 0.0f; break;
    case 4:                                 // another particle at the end of the list
        if (m.used < MaxParticles)
        {
            Particle& added = m.particles[m.used].p;
            memcpy(&m.particles[m.used], &m.particles[0], sizeof(FullParticle));
            m.used++;
            added.lifetime = 0.0f;
            Particle& head = m.lists[Random() % MaxEffects][0].head;
            added.previous = head.previous;
            added.next = &head;
            head.previous->next = &added;
            head.previous = &added;
        }
        break;
    default: break;
    }
    if (kind == 1 && Random() % 2) self->nextThink = 0.05f;
    return kind == 2 && Random() % 8 == 0;      // a collide callback that returns true ends the particle
}

struct Fakes
{
    Interface engineTrace, engine, modelCache, lua, metatable, callback, leafSystem, random, otherEffect, entity, entityCollideable, modelInfo, rules;
    double globals[8] = {};
};
static Fakes* g_fakes;
static struct FakeEntity { void** vtable; void** collideable; char rest[0x500]; } g_base;

static void NoteEntityCode() { if (GetCurrentThreadId() != g_gameThread) g_entityCodeOnWorker = true; }

static void InstallFakes()
{
    static Fakes f;
    g_fakes = &f;
    f.engineTrace.Set(0x20, &FakeTraceRay);
    f.engine.Set(0x8, &FakeLight);
    f.modelCache.Set(0xD0, +[] { g_locks++; g_lockDepth++; });
    f.modelCache.Set(0xD8, +[] { g_lockDepth--; });
    f.lua.Set(0x88, +[](void*) -> void* { static char userdata[64]; return userdata; });
    f.lua.Set(0x1A8, +[](void*, const void* particle, int) { g_pushed = particle; });
    f.lua.Set(0x208, +[](void*, int) { RunCallback(1); });
    f.lua.Set(0x210, +[](void*, int) { return RunCallback(2); });
    f.metatable.Set(0x118, +[] { return true; });
    f.callback.Set(0x130, +[] { return true; });
    // Another kind of effect: it moves the world and has no particles of ours.
    f.otherEffect.Set(0x18, +[] { return true; });
    f.otherEffect.Set(0x28, +[](void*, Iterator*) { g_memory->floorHeight += 2.0f; });
    f.otherEffect.Set(0x48, +[](void*) { static const Vec3 origin{}; return &origin; });
    // A Lua emitter that loses a particle frees its callbacks, which are stand-ins here.
    const auto removed = +[](void*, const void* particle) { g_events.push_back({ 3, particle, 0, 0, 0 }); };
    enginepatch::WriteCode(g_module + EmitterVtable + 0x40, &removed, sizeof removed);
    f.entity.Set(0x38, +[](void*) -> void* { NoteEntityCode(); return &g_base; });
    f.entity.Set(0x248, +[] { return 1; });
    f.entity.Set(0x488, +[] { NoteEntityCode(); return true; });
    f.modelInfo.Set(0x48, +[] { return 1; });
    f.rules.Set(0xF0, +[] { return true; });
    g_base.vtable = f.entity.slots;
    g_base.collideable = f.entityCollideable.slots;
    g_entity = &g_base;
    At<void*>(EngineTrace) = &f.engineTrace;
    At<void*>(0x954618) = &f.engine;
    At<void*>(0x954648) = &f.modelInfo;
    At<void*>(0x953CE8) = &f.rules;
    At<void*>(0xA8DEB8) = &f.modelCache;
    At<void*>(0x8F96B0) = &f.lua;
    At<void*>(0x881F80) = &f.leafSystem;
    At<void*>(0x9547D0) = &f.random;
    At<void**>(0x9371C8) = f.metatable.slots;       // the CLuaParticle metatable's object
    At<void*>(Globals) = f.globals;
}

static void Fill(Memory& m, std::mt19937& rng, int count, bool callbacks)
{
    memset(static_cast<void*>(&m), 0, sizeof m);
    const auto real = [&](float low, float high) { return std::uniform_real_distribution<float>(low, high)(rng); };
    const auto chance = [&](int in) { return rng() % in == 0; };
    m.used = count;
    m.floorHeight = -20.0f;
    m.entityAt = 100.0f;
    m.callbackSeed = rng();
    // One big emitter now and then, else many small ones with other effects between them.
    const int effects = chance(6) ? 1 : 1 + static_cast<int>(rng() % MaxEffects);
    for (int e = 0; e < MaxEffects; e++)
    {
        for (int l = 0; l < ListsPerEffect; l++)
        {
            Particle& head = m.lists[e][l].head;
            head.previous = head.next = &head;
            m.listNodes[e][l] = { &m.lists[e][l], EndOfList, static_cast<uint16_t>(l + 1 < ListsPerEffect ? l + 1 : EndOfList) };
        }
        Emitter& emitter = m.emitters[e];
        const bool other = effects > 1 && chance(10);
        emitter.vtable = other ? g_fakes->otherEffect.slots : reinterpret_cast<void**>(g_module + EmitterVtable);
        emitter.simulates = !chance(12);
        Effect& effect = m.effects[e];
        effect.node = static_cast<uint16_t>(e);
        effect.emitter = &emitter;
        effect.manager = &m.manager;
        effect.flags = 8 | (effects > 1 && chance(12) ? EffectSkipsFrame : 0) | (effects > 1 && chance(15) ? EffectRemoved : 0);
        effect.lists = { m.listNodes[e], 0, static_cast<uint16_t>(chance(15) ? EndOfList : 0) };
        reinterpret_cast<char*>(&effect)[0x58] = 1;             // particles in world space
        m.effectNodes[e] = { &effect, EndOfList, static_cast<uint16_t>(e + 1 < effects ? e + 1 : EndOfList) };
    }
    m.manager.effects = { m.effectNodes, 0, 0 };
    for (int i = 0; i < count; i++)
    {
        Particle& p = m.particles[i].p;
        p.position = { real(-150, 150), real(-150, 150), real(-20, 80) };
        p.velocity = chance(12) ? Vec3{} : Vec3{ real(-300, 300), real(-300, 300), real(-300, 100) };
        p.gravity = { 0.0f, 0.0f, -600.0f };
        p.airResistance = chance(2) ? real(0, 200) : 0.0f;
        p.lifetime = chance(20) ? -0.02f : 0.0f;
        p.dieTime = real(0.02f, 1.0f);
        p.flags = static_cast<uint8_t>((chance(2) ? FlagGravity : 0) | (chance(5) ? 0 : FlagCollide) | (chance(4) ? 0x10 : 0));
        if (callbacks && chance(15)) p.collideCallback = &g_fakes->callback;
        if (callbacks && chance(25)) { p.thinkCallback = &g_fakes->callback; p.nextThink = 0.01f; }
        auto* raw = reinterpret_cast<char*>(&p);
        const float bounce = chance(3) ? 0.0f : 0.5f, spin = chance(3) ? 0.0f : 9.0f;
        const int references = 1 << 20;
        memcpy(raw + 0x64, &bounce, 4);
        memcpy(raw + 0x4C, &spin, 4);
        memcpy(raw + 0xC0, &references, 4);
        raw[0x24] = 1;                              // the list does not free it
        Particle& head = m.lists[rng() % effects][rng() % ListsPerEffect].head;
        p.previous = head.previous;
        p.next = &head;
        head.previous->next = &p;
        head.previous = &p;
    }
}

// The manager's walk (298A60) without its bounds; the walk over each effect's lists is the client's.
static void RunFrames(int frames)
{
    const auto walkEffect = reinterpret_cast<void (*)(Effect*, float)>(g_module + EffectWalk.rva);
    const LinkedArray& effects = g_memory->manager.effects;
    for (int i = 0; i < frames; i++)
    {
        g_fakes->globals[2] = 0.015 * i;
        for (uint16_t node = effects.head; node != EndOfList; node = effects.nodes[node].next)
        {
            auto& effect = *static_cast<Effect*>(const_cast<void*>(effects.nodes[node].element));
            if (effect.flags & EffectRemoved) continue;
            if (effect.flags & EffectSkipsFrame) effect.flags &= ~EffectSkipsFrame;
            else walkEffect(&effect, 0.015f);
        }
    }
}

static void Test(const G64Core& core)
{
    printf("Lua particle traces\n");
    g_gameThread = GetCurrentThreadId();
    InstallFakes();
    const char* why = Check(g_module);
    Expect(!why, why ? why : "the installed client.dll is the known build");
    if (why) return;
    static const wchar_t* const EnginePath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";
    // Mapped to be read, not run; the handle's low bits only say how it was mapped.
    const auto handle = reinterpret_cast<uintptr_t>(LoadLibraryExW(EnginePath, nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE));
    if (auto* engine = reinterpret_cast<unsigned char*>(handle & ~uintptr_t(0xFFFF)))
    {
        Interface real;
        real.slots[4] = engine + TraceRay.rva;
        At<void*>(EngineTrace) = &real;
        Expect(!CheckEngine(g_module, engine), "the installed engine.dll's trace is the known one");
        At<void*>(EngineTrace) = &g_fakes->engineTrace;
        Expect(CheckEngine(g_module, engine) != nullptr, "and another trace is refused");
    }
    else Expect(false, "engine.dll maps");

    std::vector<unsigned char> code(g_module + 0x107000, g_module + 0x108B00);
    g_memory = static_cast<Memory*>(_aligned_malloc(sizeof(Memory), 16));
    std::vector<char> start(sizeof(Memory)), shipped(sizeof(Memory));
    std::mt19937 rng(20261225);
    bool sameMemory = true, sameEvents = true;
    size_t events = 0;
    int entityTests = 0;
    constexpr int Rounds = 1500;
    for (int round = 0; round < Rounds; round++)
    {
        const unsigned control = _mm_getcsr();
        if (round % 3 == 0) _mm_setcsr(control | 0x8040);       // flush denormals: the workers have to follow
        Fill(*g_memory, rng, round % 10 == 0 ? static_cast<int>(rng() % 12) : 20 + static_cast<int>(rng() % 380), round % 4 != 0);
        memcpy(start.data(), g_memory, sizeof(Memory));
        g_events.clear();
        RunFrames(12);
        memcpy(shipped.data(), g_memory, sizeof(Memory));
        const std::vector<Event> want = g_events;
        entityTests += g_entityTests.exchange(0);

        memcpy(static_cast<void*>(g_memory), start.data(), sizeof(Memory));
        g_events.clear();
        g_entityCodeOnWorker = false;
        if (const char* failed = Install(g_module, &core)) { Expect(false, failed); return; }
        RunFrames(12);
        if (const char* failed = Remove()) { Expect(false, failed); return; }
        sameMemory &= !memcmp(shipped.data(), g_memory, sizeof(Memory));
        sameEvents &= want == g_events && !g_entityCodeOnWorker;
        events += want.size();
        _mm_setcsr(control);
    }
    Expect(sameMemory, "every particle, list and world byte is the same after 12 frames, 1500 random sets of emitters");
    Expect(sameEvents && events > 10000, "callbacks, removals and lighting calls are the same in the same order; no entity code ran on a worker");
    Expect(g.stats.taken > 100000 && g.stats.discarded > 1000 && g.stats.engine > 1000 && entityTests > 1000, "answers were used, thrown away after callbacks, and left to the engine near entities");
    Expect(g_locks > 0 && g_lockDepth == 0, "workers hold the model cache's frame lock, and every lock is released");
    printf("    taken %llu, traced by the loop %llu, batches %llu, discarded %llu, callouts %zu\n", static_cast<unsigned long long>(g.stats.taken),
           static_cast<unsigned long long>(g.stats.engine), static_cast<unsigned long long>(g.stats.batches), static_cast<unsigned long long>(g.stats.discarded), events);

    // One emitter of 300 colliding particles, each trace costing about what the engine's does.
    g_traceSpins = 1500;
    double best[2] = { 1e9, 1e9 };
    for (int i = 0; i < 40; i++)
    {
        std::mt19937 same(3);
        Fill(*g_memory, same, 300, false);
        g_memory->entityAt = 1e6f;
        for (Emitter& emitter : g_memory->emitters) emitter = { reinterpret_cast<void**>(g_module + EmitterVtable), {}, true };
        if (i & 1) Install(g_module, &core);
        const auto from = std::chrono::steady_clock::now();
        RunFrames(1);
        best[i & 1] = std::min(best[i & 1], std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - from).count());
        Remove();
    }
    g_traceSpins = 0;
    printf("    300 particles, no callbacks, one frame: %.0f us as shipped, %.0f us with three helpers\n", best[0], best[1]);

    // Moved entities waiting for the partition: no batch may start.
    Fill(*g_memory, rng, 200, false);
    At<uint16_t>(MovedEntities) = 1;
    const uint64_t batches = g.stats.batches;
    Install(g_module, &core);
    RunFrames(1);
    Expect(g.stats.batches == batches, "no trace is made ahead while the partition has entities to update");
    At<uint16_t>(MovedEntities) = 0;
    Expect(Check(g_module) != nullptr && Install(g_module, &core) != nullptr, "a second install is refused");
    Expect(!Remove() && !Check(g_module) && !memcmp(code.data(), g_module + 0x107000, code.size()), "Remove restores the game's bytes");
    unsigned char* inside = g_module + SimulateOne.rva + 20;
    const unsigned char byte = *inside, changed = byte ^ 1;
    enginepatch::WriteCode(inside, &changed, 1);
    Expect(Check(g_module) != nullptr, "a changed byte is refused");
    enginepatch::WriteCode(inside, &byte, 1);
}
}

// The engine's own trace against an installed map: brushes and displacements, on four threads and on one. Static props are not in it: they
// need the model cache and the physics module, which do not run outside the game.
namespace realtrace
{
using namespace particletraces;

static const wchar_t* const EnginePath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";
static const wchar_t* const MapPath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\maps\\gm_construct.bsp";
// engine.dll, Dec 2026 build
constexpr size_t MapHeaderLumps = 0x7E5CA8, MapFileName = 0x7E6D00, MapInMemory = 0x7E5B70;    // CMapLoadHelper's
constexpr size_t CollisionData = 0x898C40, LoadCollision = 0x18C950, HunkAlloc = 0x2426D0, SysError = 0x227930;
constexpr size_t LinkDisplacements = 0x18F6A0, FloodAreas = 0x18BB40;
constexpr size_t MaterialSystem = 0xDBD180, PhysicsCollision = 0xDBD1A0, ModelCache = 0xDBD258, SurfaceProps = 0x89AF00, MapPhysics = 0x89AF08, EntityList = 0x611D20;
constexpr size_t ClientTraceVtable = 0x3DFEA8, SpatialPartition = 0x4F5700, PartitionInitSlot = 34;
constexpr size_t LumpEntrySize = 16, LumpsAt = 8, LumpCount = 64, PhysicsLump = 29;
constexpr size_t DisplacementFlags = 0x34;

static void Refuse(const char* what) { printf("  FAIL  the engine gave up: %s\n", what); TerminateProcess(GetCurrentProcess(), 1); }

static std::vector<char> ReadMap()
{
    std::vector<char> bytes;
    const HANDLE file = CreateFileW(MapPath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return bytes;
    bytes.resize(GetFileSize(file, nullptr));
    DWORD read = 0;
    if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size()) bytes.clear();
    CloseHandle(file);
    return bytes;
}

static Ray RandomRay(std::mt19937& rng)
{
    const auto real = [&](float low, float high) { return std::uniform_real_distribution<float>(low, high)(rng); };
    const float length = rng() % 4 ? 400.0f : 6000.0f;
    Ray ray = {};
    ray.start[0] = real(-5000, 5000);
    ray.start[1] = real(-6000, 6000);
    ray.start[2] = real(-300, 1500);
    ray.delta[0] = real(-length, length);
    ray.delta[1] = real(-length, length);
    ray.delta[2] = real(-length, length * 0.2f);
    ray.isRay = ray.isSwept = true;
    return ray;
}

static void Test(const G64Core& core)
{
    printf("the engine's trace on a real map\n");
    auto* engine = reinterpret_cast<unsigned char*>(LoadLibraryW(EnginePath));
    static const std::vector<char> map = ReadMap();
    Expect(engine && !map.empty() && enginepatch::MatchesBuild(engine, TraceRay), "engine.dll and gm_construct.bsp load");
    if (!engine || map.empty()) return;

    unsigned char jump[enginepatch::AbsoluteJumpSize];
    enginepatch::WriteAbsoluteJump(jump, reinterpret_cast<const void*>(+[](int bytes, bool) { return calloc(1, static_cast<size_t>(bytes) + 16); }));
    enginepatch::WriteCode(engine + HunkAlloc, jump, sizeof jump);
    enginepatch::WriteAbsoluteJump(jump, reinterpret_cast<const void*>(&Refuse));
    enginepatch::WriteCode(engine + SysError, jump, sizeof jump);
    static Interface nothing;
    static void* object = &nothing;
    for (size_t global : { MaterialSystem, PhysicsCollision, ModelCache, SurfaceProps, MapPhysics, EntityList }) *reinterpret_cast<void**>(engine + global) = object;
    memcpy(engine + MapHeaderLumps, map.data() + LumpsAt, LumpEntrySize * LumpCount);
    memset(engine + MapHeaderLumps + LumpEntrySize * PhysicsLump, 0, LumpEntrySize);
    *reinterpret_cast<const char**>(engine + MapFileName) = "gm_construct";
    *reinterpret_cast<const char**>(engine + MapInMemory) = map.data();

    void* const collision = engine + CollisionData;
    reinterpret_cast<void (*)(const char*, void*)>(engine + LoadCollision)("gm_construct", collision);
    reinterpret_cast<void (*)(void*)>(engine + LinkDisplacements)(collision);
    reinterpret_cast<void (*)(void*)>(engine + FloodAreas)(collision);
    void* const partition = engine + SpatialPartition;
    const Vec3 mins{ -16384, -16384, -16384 }, maxs{ 16384, 16384, 16384 };
    reinterpret_cast<void (*)(void*, const Vec3*, const Vec3*)>((*static_cast<void***>(partition))[PartitionInitSlot])(partition, &mins, &maxs);

    alignas(16) static void* engineTrace[8];
    engineTrace[0] = engine + ClientTraceVtable;
    At<void*>(EngineTrace) = engineTrace;
    g.client = g_module;
    g.fpControl = _mm_getcsr();

    // The threads go first: the first ray to reach a displacement makes its planes.
    constexpr size_t Rays = 200000;
    std::mt19937 rng(20261225);
    std::vector<Job> jobs(Rays);
    for (Job& job : jobs) job = { RandomRay(rng), {}, nullptr, false };
    const passjobs::Processor processor = { TraceJob, nullptr, nullptr };
    const auto run = [&](int workers)
    {
        const auto from = std::chrono::steady_clock::now();
        passjobs::RunPass(core, workers, processor, jobs.data(), sizeof(Job), static_cast<uint32_t>(jobs.size()), 0x7FFFFFFF);
        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - from).count() / static_cast<double>(jobs.size());
    };
    run(core.Workers());
    const std::vector<Job> cold = jobs;
    const double together = run(core.Workers());
    const std::vector<Job> warm = jobs;
    const double alone = run(0);
    size_t different = 0, hits = 0, displacements = 0, unusable = 0;
    for (size_t i = 0; i < jobs.size(); i++)
    {
        const Trace& want = jobs[i].trace;
        different += memcmp(&want, &cold[i].trace, sizeof want) != 0 || memcmp(&want, &warm[i].trace, sizeof want) != 0;
        float fraction;
        uint16_t surface;
        memcpy(&fraction, want.bytes + TraceFraction, sizeof fraction);
        memcpy(&surface, want.bytes + DisplacementFlags, sizeof surface);
        hits += fraction < 1.0f;
        displacements += fraction < 1.0f && surface != 0;
        unusable += !jobs[i].usable;
    }
    Expect(!different, "200000 rays give the same bytes on four threads, displacements made on first use, as on one");
    Expect(hits > Rays / 20 && displacements > 1000 && !unusable, "brushes and displacements were hit");
    printf("    %zu hits, %zu of them displacements, %zu different; %.2f us a ray alone, %.2f us with three helpers\n", hits, displacements, different, alone, together);
    g.client = nullptr;
}
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    AddVectoredExceptionHandler(1, &emitter::ReportFault);
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    g_module = reinterpret_cast<unsigned char*>(LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\client.dll"));
    if (!g_module) { printf("client.dll does not load\n"); return 1; }
    const G64Core core = MakeCore();
    emitter::Test(core);
    realtrace::Test(core);
    printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_fail ? 1 : 0);      // the client was never initialised, so it is not shut down either
}
