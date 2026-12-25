// The collision traces of a Lua particle emitter (ParticleEmitter, the client's CLuaEmitter) on worker threads (particle_traces;
// docs/client-simulation.md).
//
// A particle with SetCollide(true) asks the engine for one line trace each frame (client.dll 107170), one after the other. That is
// most of what the emitters cost. The trace depends only on the particle's own numbers and on the world, so the particles still to
// come, of this emitter and the Lua emitters right behind it, can be traced ahead while the game thread is inside the loop and waits.
// The loop itself stays the engine's, on the game thread, in the engine's order: when it reaches a particle's trace it takes the
// finished answer if the ray it asks for is bit for bit the ray that was traced, and otherwise traces as always.
//
// What keeps an answer true:
//   - Lua only runs from this loop, in a particle's think and collide callbacks. After either, every answer left is thrown away.
//   - Between two Lua emitters in the particle manager's list (298A60) only the manager's own bookkeeping runs: bounds, a random number,
//     a mark in the leaf system. Any other kind of effect may do anything, so looking ahead ends in front of it.
//   - An answer is only taken in the frame and at the place in the walk it was made for.
//   - The first trace of a walk, and the first after a callback, is always the engine's own on the game thread. It makes the client
//     bring moved entities up to date in the spatial partition (228240); a worker never finds one waiting.
//   - A worker looks at the world and static props only. The moment a trace asks its filter about an entity, that answer is thrown away
//     and the game thread traces the particle itself: no entity code, and so no Lua TestCollision or ShouldCollide, runs on a worker.
//   - Workers trace with the game thread's floating point settings and inside the model cache's frame lock, as bone setup does.
// The engine's own particle systems trace on its worker threads through the same call and the same filter (29D400).
//
// What several traces share in the engine, as read in the binary:
//   - The map: only read. Visited marks are in a record each trace takes from a lock-free pool (188B90, 18BA40).
//   - A displacement's planes: made on first use under a mutex, kept locked while in use (19D4C0, 2BCF10).
//   - The partition: a shared read lock and visited bits per thread (21BEE0, 21B270); its cells are only read, voxel_bitmap's bits too.
//   - The trace interface's +18: every clip writes back what it found; only entities with a flag static props never have change it (1B6EC0).
//   - Static props: the model's collision is loaded with the map and asked for at scale 1 (221CC0, 5B5A0), so datacache.dll's list of
//     scaled copies, which has no lock, is not reached.
// Two things are not safe in the engine itself, on its own particle threads as here:
//   - vphysics.dll looks a surface's name up with a string it stores in the table under a read lock (B9FF0). Two static props hit at the same
//     moment can swap surface indices. 107170 reads end, normal and fraction only, so no particle and no script sees it.
//   - A static prop with a bounding box for collision reads its corners from a ring of 128 vectors all threads share (221290). A thread
//     stopped for 128 of them would trace against another prop's box.
#pragma once
#include <windows.h>
#include <xmmintrin.h>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "engine/passjobs.h"
#include "engine/patch.h"

namespace particletraces
{
// client.dll, Dec 2026 build
inline constexpr enginepatch::FunctionSite Simulate = { 0x108A00, 0x75, 0xF56D968A8C4E8B61ull };         // CLuaEmitter::SimulateParticles
inline constexpr enginepatch::FunctionSite SimulateOne = { 0x1087C0, 0x23F, 0xCDB8A4F814A84C1Eull };     // one particle: motion, trace, think
inline constexpr enginepatch::FunctionSite Move = { 0x107170, 0x54C, 0x629AE25C41EEB075ull };            // the trace and what a hit does
inline constexpr enginepatch::FunctionSite RemoveParticle = { 0x297210, 0x6F, 0x6953224C1B4B0FB5ull };
inline constexpr enginepatch::FunctionSite UpdatePartition = { 0x228240, 0x440, 0x9CA7CCBD1324C77Eull }; // moved entities, before a query
inline constexpr enginepatch::FunctionSite FilterInit = { 0x2E7450, 0x1A, 0x2A8467B32C410507ull };       // CTraceFilterSimple's constructor
inline constexpr enginepatch::FunctionSite FilterType = { 0x57ED0, 0x3, 0x58389C18233078FFull };         // its GetTraceType: 0
inline constexpr enginepatch::FunctionSite FilterFlag = { 0x58250, 0x3, 0x62941518298855C4ull };         // its third virtual: false
inline constexpr enginepatch::FunctionSite FrameLock = { 0x1A4390, 0x11, 0xB0A842E677CE3E66ull };        // IMDLCache::BeginLock
inline constexpr enginepatch::FunctionSite FrameUnlock = { 0x1A41F0, 0x11, 0x900A42B767649097ull };
inline constexpr enginepatch::FunctionSite ManagerWalk = { 0x298A60, 0x551, 0x7CBAEA8EBE7DAFD1ull };    // CParticleMgr: every effect of the frame
inline constexpr enginepatch::FunctionSite EffectWalk = { 0x297ED0, 0x38C, 0x2DA8ACF80587295Aull };     // one effect: every list of particles
inline constexpr enginepatch::FunctionSite EmitterUpdate = { 0x574F0, 0x3, 0x69BC481C23DE2D4Dull };       // CLuaEmitter's Update: empty
inline constexpr enginepatch::FunctionSite EmitterSimulates = { 0x1087B0, 0x8, 0xFE393DF1B7BA7C39ull };   // its ShouldSimulate: the byte at +140
constexpr size_t EmitterVtable = 0x67F388, SimulateSlot = EmitterVtable + 0x28;
constexpr size_t FilterVtable = 0x6EC348;
constexpr size_t TraceCall = 0x107375;          // mov rax,[rcx]; call [rax+20h]
constexpr size_t EngineTrace = 0x954680, Globals = 0x8818F8, MovedEntities = 0xA261D8;   // interface, CGlobalVars*, entries waiting
inline constexpr unsigned char TraceCode[6] = { 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x20 };
// engine.dll
inline constexpr enginepatch::FunctionSite TraceRay = { 0x1B6270, 0x428, 0x8451F8A481D85C06ull };

constexpr int CollisionMask = 0x400B;           // what 107170 passes: solid, window, grate, moveable
constexpr uint32_t MinBatch = 8;                // fewer traces than this are not worth waking a worker for

struct Vec3
{
    float x, y, z;
};

struct Particle
{
    Particle *previous, *next;
    char unknown10[8];
    Vec3 position;              // 18
    char unknown24[4];
    Vec3 velocity;              // 28
    Vec3 gravity;               // 34
    char unknown40[0x18];
    float airResistance;        // 58
    float dieTime;              // 5C
    float lifetime;             // 60
    char unknown64[0x14];
    uint8_t flags;              // 78
    char unknown79[7];
    const void* collideCallback;    // 80
    float nextThink;            // 88
    const void* thinkCallback;  // 90
};
static_assert(offsetof(Particle, position) == 0x18 && offsetof(Particle, velocity) == 0x28 && offsetof(Particle, gravity) == 0x34 &&
              offsetof(Particle, airResistance) == 0x58 && offsetof(Particle, lifetime) == 0x60 && offsetof(Particle, flags) == 0x78 &&
              offsetof(Particle, collideCallback) == 0x80 && offsetof(Particle, nextThink) == 0x88 && offsetof(Particle, thinkCallback) == 0x90);
constexpr uint8_t FlagGravity = 4, FlagCollide = 8;

// CParticleSimulateIterator and the list it walks (a ring through `head`).
struct ParticleList
{
    void* unknown0;
    Particle head;
};
struct Iterator
{
    const char* effect;
    ParticleList* list;
    float frameTime;            // 10
    Particle* next;             // 18
};
static_assert(offsetof(Iterator, frameTime) == 0x10 && offsetof(Iterator, next) == 0x18);

struct alignas(16) Ray          // Ray_t
{
    float start[4], delta[4], startOffset[4], extents[4];
    bool isRay, isSwept;
    char unused[14];
};
static_assert(sizeof(Ray) == 0x50);

// A linked list kept in an array, as the manager keeps its effects and an effect its particle lists.
struct ListNode
{
    const void* element;
    uint16_t previous, next;
};
constexpr uint16_t EndOfList = 0xFFFF;
static_assert(sizeof(ListNode) == 16 && offsetof(ListNode, next) == 0xA);
struct LinkedArray
{
    const ListNode* nodes;
    uint64_t unknown8;
    uint16_t head;
};
static_assert(offsetof(LinkedArray, head) == 0x10);

// CParticleEffectBinding (EffectNode: its place in the manager's list) and CParticleMgr, as CParticleMgr::AddEffect (292E50) links them
constexpr size_t EffectNode = 0x94, EffectEmitter = 0x98, EffectManager = 0xA0, EffectFlags = 0xA8, EffectLists = 0xF0, ManagerEffects = 0x38;
constexpr uint32_t EffectRemoved = 1, EffectSkipsFrame = 0x800, EffectHasOwnWalk = 0x1000;
constexpr size_t EmitterSimulatesByte = 0x140;

constexpr size_t TraceSize = 0x68, TraceFraction = 0x2C;      // trace_t, all of it written by the engine
struct Trace
{
    unsigned char bytes[TraceSize];
};

// The virtuals of the game's ITraceFilter, in its order.
class TraceFilter
{
public:
    virtual bool ShouldHitEntity(void* entity, int mask) = 0;
    virtual int GetTraceType() const = 0;
    virtual bool ThirdVirtual() const = 0;
};

// CTraceFilterSimple(nullptr, 0) for a trace that meets no entity; notes when it does.
class WorldFilter final : public TraceFilter
{
public:
    bool ShouldHitEntity(void*, int) override { reachedEntity_ = true; return false; }
    int GetTraceType() const override { return 0; }
    bool ThirdVirtual() const override { return false; }
    bool ReachedEntity() const { return reachedEntity_; }

private:
    bool reachedEntity_ = false;
};

using TraceRayFn = void (*)(void* engineTrace, const Ray* ray, unsigned mask, void* filter, Trace* out);
using SimulateFn = void (*)(void* emitter, Iterator* it);
using SimulateOneFn = void (*)(void* emitter, Particle* particle, float frameTime);
using RemoveParticleFn = void (*)(const char* effect, Particle* particle);

struct Job
{
    Ray ray;
    Trace trace;
    const Particle* particle;
    bool usable;
};

// A list the walk will come to while the current answers last.
struct Place
{
    const char* effect;
    const ParticleList* list;
    bool operator==(const Place&) const = default;
};

// CGlobalVars: frame number and time.
struct FrameStamp
{
    int frame;
    double time;
    bool operator==(const FrameStamp&) const = default;
};

struct Stats
{
    uint64_t taken, engine, batches, discarded;     // answers used, traces made by the loop itself, batches, answers thrown away
};

struct State
{
    unsigned char* client = nullptr;        // null when not installed
    unsigned char* stub = nullptr;
    enginepatch::Rel32Instruction call = {};
    const G64Core* core = nullptr;
    int workers = 0;
    std::vector<Job> jobs;                  // the answers, in the walk's order
    std::vector<Place> places;              // the lists after the current one that they reach into
    size_t nextJob = 0, nextPlace = 0;
    FrameStamp frame = {};
    bool ahead = true;                      // whether looking ahead still pays this frame
    const Particle* current = nullptr;      // the particle whose trace comes next; null outside our loop
    bool inLoop = false, traced = false, hit = false;
    unsigned fpControl = 0;
    Stats stats = {};
};
inline State g;

inline TraceRayFn EngineTraceRay(void* engineTrace) { return reinterpret_cast<TraceRayFn>((*static_cast<void***>(engineTrace))[4]); }

// The ray 1087C0 and 107170 will ask for, computed as they do; false when the particle will not trace this frame, or when its numbers
// are not finite (such a trace is left to the engine).
inline bool PredictRay(const Particle& p, float frameTime, Ray& ray)
{
    if (!(p.lifetime + frameTime >= 0.0f) || !(p.flags & FlagCollide)) return false;
    Vec3 v = p.velocity;
    if (p.flags & FlagGravity)
    {
        v.x = p.gravity.x * frameTime + v.x;
        v.y = p.gravity.y * frameTime + v.y;
        v.z = p.gravity.z * frameTime + v.z;
    }
    if (p.airResistance != 0.0f)
    {
        float drag = 100.0f / (p.airResistance * frameTime + 100.0f);
        drag *= drag;
        v = { v.x * drag, v.y * drag, v.z * drag };
    }
    if (v.x == 0.0f && v.y == 0.0f && v.z == 0.0f) return false;     // resting
    const Vec3 end = { v.x * frameTime + p.position.x, v.y * frameTime + p.position.y, v.z * frameTime + p.position.z };
    if (end.x == p.position.x && end.y == p.position.y && end.z == p.position.z) return false;

    ray = {};
    ray.start[0] = p.position.x;
    ray.start[1] = p.position.y;
    ray.start[2] = p.position.z;
    ray.delta[0] = end.x - p.position.x;
    ray.delta[1] = end.y - p.position.y;
    ray.delta[2] = end.z - p.position.z;
    ray.isRay = true;
    const float lengthSquared = ray.delta[0] * ray.delta[0] + ray.delta[1] * ray.delta[1] + ray.delta[2] * ray.delta[2];
    ray.isSwept = lengthSquared != 0.0f;
    return std::isfinite(lengthSquared) && std::isfinite(p.position.x + p.position.y + p.position.z);
}

// The fourth floats are never set by the game.
inline bool SameRay(const Ray& a, const Ray& b)
{
    const auto same = [](const float (&u)[4], const float (&v)[4]) { return !memcmp(u, v, 3 * sizeof(float)); };
    return same(a.start, b.start) && same(a.delta, b.delta) && same(a.startOffset, b.startOffset) && same(a.extents, b.extents) &&
           a.isRay == b.isRay && a.isSwept == b.isSwept;
}

inline void TraceJob(void* item)    // any thread, while the game thread is inside RunBatch
{
    Job& job = *static_cast<Job*>(item);
    const unsigned own = _mm_getcsr();
    _mm_setcsr(g.fpControl);
    WorldFilter filter;
    void* engineTrace = *reinterpret_cast<void**>(g.client + EngineTrace);
    EngineTraceRay(engineTrace)(engineTrace, &job.ray, CollisionMask, &filter, &job.trace);
    job.usable = !filter.ReachedEntity();
    _mm_setcsr(own);
}

template <class T> inline const T& Field(const void* object, size_t offset)
{
    return *reinterpret_cast<const T*>(static_cast<const char*>(object) + offset);
}

inline FrameStamp CurrentFrame()
{
    const auto* globals = Field<const char*>(g.client, Globals);
    return { Field<int>(globals, 8), Field<double>(globals, 0x10) };
}

inline void DropAnswers()
{
    g.jobs.clear();
    g.places.clear();
    g.nextJob = g.nextPlace = 0;
}

inline void CollectList(const ParticleList& list, const Particle* from, float frameTime)
{
    for (const Particle* p = from; p != &list.head; p = p->next)
    {
        Ray ray;
        if (p->dieTime > p->lifetime && PredictRay(*p, frameTime, ray)) g.jobs.push_back({ ray, {}, p, false });
    }
}

inline void CollectEffect(const char* effect, uint16_t from, float frameTime)
{
    const auto& lists = Field<LinkedArray>(effect, EffectLists);
    for (uint16_t i = from; i != EndOfList; i = lists.nodes[i].next)
    {
        const auto* list = static_cast<const ParticleList*>(lists.nodes[i].element);
        g.places.push_back({ effect, list });
        CollectList(*list, list->head.next, frameTime);
    }
}

// Everything that will trace from here on: the rest of this list, of this effect, and the effects behind it for as long as they are Lua
// emitters. The tests are those of the manager's and the effect's walks.
inline void Collect(const Iterator& it)
{
    CollectList(*it.list, it.next, it.frameTime);
    const auto& lists = Field<LinkedArray>(it.effect, EffectLists);
    uint16_t current = lists.head;
    while (current != EndOfList && lists.nodes[current].element != it.list) current = lists.nodes[current].next;
    if (current == EndOfList) return;
    CollectEffect(it.effect, lists.nodes[current].next, it.frameTime);

    const auto& effects = Field<LinkedArray>(Field<const char*>(it.effect, EffectManager), ManagerEffects);
    for (uint16_t i = effects.nodes[Field<uint16_t>(it.effect, EffectNode)].next; i != EndOfList; i = effects.nodes[i].next)
    {
        const auto* effect = static_cast<const char*>(effects.nodes[i].element);
        const uint32_t flags = Field<uint32_t>(effect, EffectFlags);
        if (flags & EffectRemoved) continue;
        const auto* emitter = Field<const char*>(effect, EffectEmitter);
        if (Field<const unsigned char*>(emitter, 0) != g.client + EmitterVtable || (flags & EffectHasOwnWalk)) return;
        if (!(flags & EffectSkipsFrame) && Field<bool>(emitter, EmitterSimulatesByte)) CollectEffect(effect, Field<LinkedArray>(effect, EffectLists).head, it.frameTime);
    }
}

// Makes the traces after the iterator's current particle ahead of time. False when there are too few of them.
inline bool TraceAhead(const Iterator& it)
{
    DropAnswers();
    if (Field<volatile uint16_t>(g.client, MovedEntities)) return false;
    Collect(it);
    if (g.jobs.size() < MinBatch)
    {
        DropAnswers();
        return false;
    }
    g.fpControl = _mm_getcsr();
    const passjobs::Processor processor = { TraceJob, reinterpret_cast<void (*)()>(g.client + FrameLock.rva),
                                            reinterpret_cast<void (*)()>(g.client + FrameUnlock.rva) };
    passjobs::RunPass(*g.core, g.workers, processor, g.jobs.data(), sizeof(Job), static_cast<uint32_t>(g.jobs.size()), 0x7FFFFFFF);
    g.stats.batches++;
    return true;
}

// In place of the engine trace call in 107170.
inline void TraceHook(void* engineTrace, const Ray* ray, unsigned mask, void* filter, Trace* out)
{
    const Particle* particle = g.current;
    g.current = nullptr;
    const Job* job = particle && g.nextJob < g.jobs.size() && g.jobs[g.nextJob].particle == particle ? &g.jobs[g.nextJob++] : nullptr;
    if (job && job->usable && SameRay(job->ray, *ray))
    {
        memcpy(out, &job->trace, sizeof *out);
        g.stats.taken++;
    }
    else
    {
        EngineTraceRay(engineTrace)(engineTrace, ray, mask, filter, out);
        g.stats.engine++;
    }
    float fraction;
    memcpy(&fraction, out->bytes + TraceFraction, sizeof fraction);
    g.traced = true;
    g.hit = fraction != 1.0f;
}

// Whether 1087C0 will reach the particle's Lua think this frame, by its own test (it may still find the callback gone).
inline bool ThinkDue(const Particle& p)
{
    return p.nextThink != 0.0f && p.thinkCallback && !(static_cast<double>(p.nextThink) > CurrentFrame().time);
}

// The walk has come to a list: the answers stay only when they were made in this frame and this is the list they expect next.
inline void EnterList(const Iterator& it)
{
    const FrameStamp now = CurrentFrame();
    if (!(now == g.frame))
    {
        g.frame = now;
        g.ahead = true;
        DropAnswers();
    }
    if (g.nextPlace < g.places.size() && g.places[g.nextPlace] == Place{ it.effect, it.list }) g.nextPlace++;
    else DropAnswers();
}

// Lua ran and may have changed anything.
inline void AfterCallback()
{
    const size_t unused = g.jobs.size() - g.nextJob;
    g.stats.discarded += unused;
    if (unused > g.nextJob) g.ahead = false;        // callbacks come too often for looking ahead to pay
    DropAnswers();
}

// CLuaEmitter::SimulateParticles (108A00), with the traces still to come made ahead.
inline void SimulateHook(void* emitter, Iterator* it)
{
    if (g.inLoop)       // a callback simulates another emitter
    {
        reinterpret_cast<SimulateFn>(g.client + Simulate.rva)(emitter, it);
        return;
    }
    g.inLoop = true;
    EnterList(*it);
    const auto simulateOne = reinterpret_cast<SimulateOneFn>(g.client + SimulateOne.rva);
    const auto removeParticle = reinterpret_cast<RemoveParticleFn>(g.client + RemoveParticle.rva);
    const float frameTime = it->frameTime;
    bool enoughLeft = true;
    for (Particle* p = it->list->head.next; p != &it->list->head; p = it->next)
    {
        it->next = p->next;
        if (!(p->dieTime > p->lifetime))
        {
            removeParticle(it->effect, p);
            continue;
        }
        const bool thinks = ThinkDue(*p), hasCollideCallback = p->collideCallback != nullptr;
        g.current = p;
        g.traced = g.hit = false;
        simulateOne(emitter, p, frameTime);
        g.current = nullptr;
        if (thinks || (g.hit && hasCollideCallback)) AfterCallback();
        else if (g.traced && g.nextJob == g.jobs.size() && g.ahead && enoughLeft) enoughLeft = TraceAhead(*it);
    }
    if (g.nextPlace == g.places.size()) DropAnswers();
    g.inLoop = false;
}

// nullptr when both modules are the known build, else why not.
inline const char* Check(const unsigned char* client)
{
    for (const enginepatch::FunctionSite* f : { &Simulate, &SimulateOne, &Move, &RemoveParticle, &UpdatePartition, &FilterInit, &FilterType, &FilterFlag, &FrameLock, &FrameUnlock,
                                                 &ManagerWalk, &EffectWalk, &EmitterUpdate, &EmitterSimulates })
        if (!enginepatch::MatchesBuild(client, *f)) return "a function of the Lua emitter differs from the known build (or is already patched)";
    if (memcmp(client + TraceCall, TraceCode, sizeof TraceCode)) return "the trace call is not where it was";
    const auto pointsTo = [client](size_t slot, size_t target) { return *reinterpret_cast<const unsigned char* const*>(client + slot) == client + target; };
    if (!pointsTo(SimulateSlot, Simulate.rva)) return "the emitter's vtable differs from the known build (or is already patched)";
    if (!pointsTo(EmitterVtable + 8, EmitterUpdate.rva) || !pointsTo(EmitterVtable + 0x18, EmitterSimulates.rva)) return "the emitter's virtuals differ from the known build";
    return pointsTo(FilterVtable + 8, FilterType.rva) && pointsTo(FilterVtable + 0x10, FilterFlag.rva) ? nullptr : "the trace filter differs from the known build";
}

// The client has asked the engine for its interfaces. Before that there is nothing to check.
inline bool Connected(const unsigned char* client) { return *reinterpret_cast<void* const*>(client + EngineTrace) != nullptr; }

// The trace interface the client holds is the known engine's.
inline const char* CheckEngine(const unsigned char* client, const unsigned char* engine)
{
    void* engineTrace = *reinterpret_cast<void* const*>(client + EngineTrace);
    if (!engineTrace) return "the client has no trace interface";
    if (!enginepatch::MatchesBuild(engine, TraceRay)) return "the engine's trace differs from the known build (or is already patched)";
    return reinterpret_cast<const unsigned char*>(EngineTraceRay(engineTrace)) == engine + TraceRay.rva ? nullptr : "the client's trace interface is not the engine's";
}

// Game thread, between frames, after Check. core must outlive the hook.
inline const char* Install(unsigned char* client, const G64Core* core)
{
    if (g.client) return "already installed";
    if (!core || core->size < offsetof(G64Core, Wait) + sizeof core->Wait) return "the shared core has no job scheduler";
    if (!g.stub) g.stub = enginepatch::AllocateNear(client, enginepatch::AbsoluteJumpSize);
    if (!g.stub) return "no memory near the module";
    enginepatch::WriteAbsoluteJump(g.stub, reinterpret_cast<const void*>(&TraceHook));
    g.core = core;
    g.workers = core->Workers();
    g.client = client;

    unsigned char patched[sizeof TraceCode];
    g.call = enginepatch::Rel32(0xE8, client + TraceCall, g.stub);
    memcpy(patched, g.call.bytes, sizeof g.call.bytes);
    patched[5] = 0x90;
    const SimulateFn hook = &SimulateHook;
    if (!enginepatch::WriteCode(client + TraceCall, patched, sizeof patched))
    {
        g.client = nullptr;
        return "could not write the trace call";
    }
    if (!enginepatch::WriteCode(client + SimulateSlot, &hook, sizeof hook))
    {
        enginepatch::WriteCode(client + TraceCall, TraceCode, sizeof TraceCode);
        g.client = nullptr;
        return "could not write the emitter's vtable";
    }
    return nullptr;
}

// Game thread, between frames. nullptr when both sites hold the game's bytes again; a site someone else has patched since is left alone,
// and our code then stays usable for it.
inline const char* Remove()
{
    if (!g.client) return nullptr;
    unsigned char patched[sizeof TraceCode];
    memcpy(patched, g.call.bytes, sizeof g.call.bytes);
    patched[5] = 0x90;
    const SimulateFn hook = &SimulateHook;
    const unsigned char* original = g.client + Simulate.rva;
    const char* slot = enginepatch::RestoreWhy(enginepatch::RestoreCode(g.client + SimulateSlot, reinterpret_cast<const unsigned char*>(&hook), &original, sizeof original),
                                               "the emitter's vtable was patched by someone else");
    const char* call = enginepatch::RestoreWhy(enginepatch::RestoreCode(g.client + TraceCall, patched, TraceCode, sizeof TraceCode), "the trace call was patched by someone else");
    if (!slot && !call) g.client = nullptr;
    return slot ? slot : call;
}
}
