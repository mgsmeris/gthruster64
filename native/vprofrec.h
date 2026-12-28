// The engine profiler's recording, rewritten (tier0.dll, CVProfile in vprof.cpp).
//
// The hitch report names what a slow frame ran from the engine's VPROF scopes, so VProf is on
// all the time. Recorded on a large server (7033 frames) that cost 0.28 ms per frame:
//   - 0.111 ms  GetPrevTimeLessChildren: engine.dll (232A00, CVProfExport::
//               CalculateBudgetGroupTimes_Recursive) visits every node every frame to add up
//               times for the budget panel, also when no panel is open
//   - 0.077 ms  GetSubNode: entering a scope searches the parent's children one by one
//   - 0.040 ms  CVProfNode::MarkFrame: every node moved on to the next frame, every frame
//   - 0.050 ms  CVProfNode::EnterScope and ExitScope, the timing itself
//
// CVProfile::EnterScope, ExitScope and MarkFrame jump here instead. The game thread only notes
// what happened: a scope's name and the time at its start, the time at its end, the time at the
// end of a frame, one after the other in a ring buffer. Nothing is looked up and no tree is
// touched. tier0's own tree stays empty, so the engine's walk over it ends at once.
//
// A worker thread turns the notes into a tree with tier0's rules (one node per name under its
// parent, direct recursion stays in the node, a scope's time counts when it ends). Whoever reads
// the tree on the game thread (the hitch report after a slow frame, the 30 s summary) first
// catches up with what the worker has not done yet, so every report is exact and complete.
// The length of the last frame and of one watched scope (the wait for the render thread), which
// are wanted every frame, are kept on the game thread.
//
// When somebody else switches VProf on as well (the vprof commands, the budget panel), every
// call is passed on to tier0's own code too, from the next outermost scope on.
//
// Only the profiler's target thread (the game thread) records; the engine ignores scopes of
// other threads and so does this.
#pragma once
#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <unordered_map>

namespace vprofrec
{
constexpr size_t OffEnabled = 0x100C, OffCurNode = 0x1018, OffRoot = 0x1020, OffTargetThread = 0x2200;
constexpr size_t EnterLen = 183, ExitLen = 114, MarkLen = 74;   // the whole functions
constexpr uint64_t HashEnter = 0x3e54c2335cc7c267ull, HashExit = 0xd02fc306670e88b0ull, HashMark = 0xf58fc33659edcdc1ull;
constexpr size_t StubSize = 128;

using EnterFn = void (*)(char* prof, const char* name, int detail, const char* group, bool accounted, int flags);
using ProfFn = void (*)(char* prof);

struct Node   // 128 bytes, in page-aligned memory
{
    const char* name;      // compared by address, as tier0 does; its module may be gone, so read `text`
    Node* parent;
    Node* last;            // the child looked up last
    uint64_t start;
    uint64_t ticks;        // time and calls in frame `frame`
    uint32_t frame, calls;
    int depth;             // direct recursion
    uint8_t stage, counted;   // from Observer::classify
    char pad[2];
    Node* usedBefore;      // the scopes of frame `frame` in the order of their first use, last one first
    // second cache line: used when the node is first used in a frame, and by the reports
    uint64_t prevTicks;
    uint64_t totalTicks, totalCalls;
    uint32_t prevFrame, prevCalls;
    Node* child;
    Node* sibling;
    const char* text;      // the name, kept for the life of the process
    char pad2[8];
};
static_assert(sizeof(Node) == 128 && offsetof(Node, prevTicks) == 64);

// ---- game thread: the notes ---------------------------------------------------------------
// Words: a name (an address, the top two bits clear) followed by the start time; or a time with
// WordExit or WordFrame set.
constexpr uint64_t WordExit = 1ull << 63, WordFrame = 1ull << 62, TimeMask = WordFrame - 1;
constexpr uint64_t RingSize = 65536;      // words, 512 KB: 10 or more busy frames
constexpr uint64_t PublishEvery = 4096;   // words, for the worker to keep up inside a long frame
struct Writer   // one cache line
{
    uint64_t* ring;
    uint64_t at, limit;    // next word; from `limit` on, see Full
    int depth;             // scopes open
    int own;               // 1 while our own Start is counted in the profiler's enable count
    bool pass;             // somebody else has it on too
    int watchDepth;        // not 0: the watched scope is open, at this depth
    const char* watchName;
    uint64_t watchStart;
};
static_assert(sizeof(Writer) <= 64);
alignas(64) inline Writer g_w;
inline uint64_t g_watchTicks, g_watchPrev, g_rootStart, g_rootPrev;
inline void* g_watchNode;
inline int g_frames;           // frames finished
inline double g_msPerTick;
inline EnterFn g_stockEnter;
inline ProfFn g_stockExit, g_stockMark;
inline unsigned char* g_at[3];
inline unsigned char g_orig[3][8];

alignas(64) inline std::atomic<uint64_t> g_published;   // written by the game thread
alignas(64) inline std::atomic<uint64_t> g_read;        // written by whoever holds g_lock

// Who wants every frame as it ends (session/recorder.h). Set before Install, kept until Uninstall.
struct Observer
{
    // Worker, under g_lock: a scope seen for the first time inside a scope of stage `around`.
    void (*classify)(const char* name, uint8_t around, uint8_t& stage, uint8_t& counted);
    // Worker, under g_lock: frame `number` (1 is the first after Install) took `ticks`; its scopes follow Node::usedBefore.
    void (*tree)(uint32_t number, uint64_t ticks, const Node* lastUsed);
    // Game thread: frame `number` ended at `time` (__rdtsc).
    void (*mark)(uint32_t number, uint64_t time);
    // Worker, under g_lock: the next moment (__rdtsc, rising) of which somebody wants to know the innermost scope; NoMoment: none yet.
    uint64_t (*nextMoment)() = nullptr;
    // The answer: the root when none was open, null when the notes of that time were read before the question came.
    void (*scopeAt)(uint64_t moment, const Node* open) = nullptr;
};
inline Observer g_observer;
constexpr uint64_t NoMoment = ~0ull;

// ---- the tree: under g_lock --------------------------------------------------------------
constexpr uint32_t MaxNodes = 16384, HashSize = 65536;
inline SRWLOCK g_lock = SRWLOCK_INIT;
inline Node* g_nodes;          // [0] is the root
inline uint32_t g_count;
struct Slot { const Node* parent; Node* node; };
inline Slot* g_hash;
inline Node* g_cur;
inline Node* g_lastUsed;       // the frame's scope used first last (Node::usedBefore)
inline uint32_t g_frame;       // frame being read
inline uint64_t g_moment = NoMoment;   // the one asked about
inline uint64_t g_readUpTo;    // time of the last note read

template <class T> inline T& At(char* p, size_t off) { return *reinterpret_cast<T*>(p + off); }
inline bool OnTarget(char* prof) { return At<uint64_t>(prof, OffTargetThread) == __readgsdword(0x48); }

// First use of a node in a new frame: what it holds belongs to an earlier one.
inline void Roll(Node* n)
{
    n->prevTicks = n->ticks; n->prevCalls = n->calls; n->prevFrame = n->frame;
    n->totalTicks += n->ticks; n->totalCalls += n->calls;
    n->ticks = 0; n->calls = 0; n->frame = g_frame;
    n->usedBefore = g_lastUsed; g_lastUsed = n;
}

// Under g_lock. The recorder writes names long after their scope ran, also when the game has unloaded the module they came from.
inline const char* KeptText(const char* name)
{
    static std::unordered_map<const char*, std::unique_ptr<char[]>> texts;
    std::unique_ptr<char[]>& text = texts[name];
    if (!text)
    {
        const size_t size = strlen(name) + 1;
        text = std::make_unique_for_overwrite<char[]>(size);
        memcpy(text.get(), name, size);
    }
    return text.get();
}

inline Node* FindChild(Node* parent, const char* name)
{
    if (parent->last && parent->last->name == name) return parent->last;
    uint64_t h = (reinterpret_cast<uintptr_t>(name) ^ (reinterpret_cast<uintptr_t>(parent) << 13)) * 0x9E3779B97F4A7C15ull;
    for (uint32_t i = uint32_t(h >> 48);; i = (i + 1) & (HashSize - 1))
    {
        Slot& s = g_hash[i];
        if (!s.node)
        {
            if (g_count == MaxNodes) return nullptr;
            Node* n = &g_nodes[g_count++];
            n->name = name; n->text = KeptText(name); n->parent = parent;
            n->frame = g_frame;
            n->usedBefore = g_lastUsed; g_lastUsed = n;
            if (g_observer.classify) g_observer.classify(n->text, parent->stage, n->stage, n->counted);
            n->sibling = parent->child; parent->child = n;
            s = { parent, n };
        }
        else if (s.parent != parent || s.node->name != name) continue;
        return parent->last = s.node;
    }
}

inline void TreeEnter(const char* name, uint64_t t)
{
    Node* n = g_cur;
    if (n->name != name)
    {
        n = FindChild(g_cur, name);
        if (!n) { g_cur->depth++; return; }   // tree full: the scope counts as part of its parent
        g_cur = n;
    }
    if (n->frame != g_frame) Roll(n);
    n->calls++;
    if (n->depth++ == 0) n->start = t;
}

inline void TreeExit(uint64_t t)
{
    Node* n = g_cur;
    if (--n->depth || !n->parent) return;
    if (n->frame != g_frame) Roll(n);
    if (n->calls) n->ticks += t - n->start;   // as tier0: not for a scope that began in an earlier frame
    g_cur = n->parent;
}

inline void TreeFrame(uint64_t t)
{
    Node* r = g_nodes;
    r->ticks = t - r->start; r->calls = 1;
    r->start = t;
    if (g_observer.tree) g_observer.tree(g_frame, r->ticks, g_lastUsed);
    g_lastUsed = nullptr;
    g_frame++;
    Roll(r);
}

inline void NextMoment()
{
    g_moment = g_observer.nextMoment ? g_observer.nextMoment() : NoMoment;
    while (g_moment < g_readUpTo)
    {
        g_observer.scopeAt(g_moment, nullptr);
        g_moment = g_observer.nextMoment();
    }
}
// Before the note of time t changes the innermost scope.
inline void AnswerMoments(uint64_t t)
{
    g_readUpTo = t;
    while (t >= g_moment)
    {
        g_observer.scopeAt(g_moment, g_cur);
        g_moment = g_observer.nextMoment();
    }
}

// Reads up to `most` words of what is published. Returns whether there is more.
inline bool Read(uint64_t most)
{
    AcquireSRWLockExclusive(&g_lock);
    const uint64_t end = g_published.load(std::memory_order_acquire);
    uint64_t r = g_read.load(std::memory_order_relaxed);
    const uint64_t stop = end - r > most ? r + most : end;
    const uint64_t* ring = g_w.ring;
    if (g_moment == NoMoment) NextMoment();
    while (r < stop)
    {
        const uint64_t v = ring[r++ & (RingSize - 1)];
        const uint64_t t = v & (WordExit | WordFrame) ? v & TimeMask : ring[r & (RingSize - 1)];
        if (t >= g_moment) AnswerMoments(t);
        if (v & WordExit) TreeExit(v & TimeMask);
        else if (v & WordFrame) TreeFrame(v & TimeMask);
        else TreeEnter(reinterpret_cast<const char*>(v), ring[r++ & (RingSize - 1)]);
    }
    g_read.store(r, std::memory_order_release);
    if (r) g_readUpTo = (std::max)(g_readUpTo, ring[(r - 1) & (RingSize - 1)] & TimeMask);
    ReleaseSRWLockExclusive(&g_lock);
    return r < end;
}

// Game thread: the tree up to the last published note. It stays as it is until the game thread
// publishes again.
inline void Sync() { if (g_read.load(std::memory_order_acquire) != g_published.load(std::memory_order_relaxed)) Read(~0ull); }

inline HANDLE g_worker, g_stopWorker;
inline DWORD WINAPI Worker(void*)
{
    while (WaitForSingleObject(g_stopWorker, 10) == WAIT_TIMEOUT)
        while (Read(PublishEvery)) {}
    return 0;
}

inline void Publish()
{
    g_published.store(g_w.at, std::memory_order_release);
    // at least one more PublishEvery has to fit behind what is still unread
    if (g_w.at - g_read.load(std::memory_order_acquire) > RingSize - 2 * PublishEvery) Sync();
    g_w.limit = g_w.at + PublishEvery;
}

inline void Enter(char* prof, const char* name, int detail, const char* group, bool accounted, int flags)
{
    if (!OnTarget(prof)) return;
    Writer& w = g_w;
    if (w.depth == 0)
    {
        const int on = At<int>(prof, OffEnabled);
        w.pass = on > w.own;
        if (!on) return;
    }
    if (w.pass) g_stockEnter(prof, name, detail, group, accounted, flags);
    w.depth++;
    if (w.at >= w.limit) Publish();
    const uint64_t at = w.at;
    w.ring[at & (RingSize - 1)] = reinterpret_cast<uint64_t>(name);
    const uint64_t t = __rdtsc();
    w.ring[(at + 1) & (RingSize - 1)] = t;
    w.at = at + 2;
    if (name == w.watchName && !w.watchDepth) { w.watchDepth = w.depth; w.watchStart = t; }
}

inline void Exit(char* prof)
{
    if (!OnTarget(prof)) return;
    Writer& w = g_w;
    if (w.depth == 0)
    {
        // The end of a scope that was open before the install. tier0 knows it if its own tree
        // is not at the root.
        if (At<char*>(prof, OffCurNode) != prof + OffRoot) g_stockExit(prof);
        return;
    }
    const uint64_t t = __rdtsc();
    w.ring[w.at++ & (RingSize - 1)] = t | WordExit;   // fits: Publish leaves room
    if (w.depth == w.watchDepth) { w.watchDepth = 0; g_watchTicks += t - w.watchStart; }
    w.depth--;
    if (w.at >= w.limit) Publish();
    if (w.pass) g_stockExit(prof);
}

// A scope of our own around a wait of the game thread the engine has no scope for. It is only written down here: tier0's
// profiler never sees it. Every OwnEnter that returns true needs its OwnExit.
inline uint64_t g_ownThread;   // the thread that records
inline bool OwnEnter(const char* name)
{
    Writer& w = g_w;
    if (!w.own || !g_worker || g_ownThread != __readgsdword(0x48)) return false;
    if (w.at >= w.limit) Publish();
    w.depth++;
    w.ring[w.at++ & (RingSize - 1)] = reinterpret_cast<uint64_t>(name);
    w.ring[w.at++ & (RingSize - 1)] = __rdtsc();
    return true;
}
// The scope that was entered last, when nothing was entered or left since; else null.
inline const char* JustEntered()
{
    const Writer& w = g_w;
    if (w.at < 2 || !w.depth || w.ring[(w.at - 1) & (RingSize - 1)] & (WordExit | WordFrame)) return nullptr;
    return reinterpret_cast<const char*>(w.ring[(w.at - 2) & (RingSize - 1)]);
}
inline void OwnExit()
{
    Writer& w = g_w;
    w.ring[w.at++ & (RingSize - 1)] = __rdtsc() | WordExit;
    w.depth--;
    if (w.at >= w.limit) Publish();
}

inline void Mark(char* prof)
{
    if (At<int>(prof, OffEnabled))
    {
        const uint64_t t = __rdtsc();
        g_w.ring[g_w.at++ & (RingSize - 1)] = t | WordFrame;
        g_rootPrev = t - g_rootStart; g_rootStart = t;
        g_watchPrev = g_watchTicks; g_watchTicks = 0;
        g_frames++;
        Publish();
        if (g_observer.mark) g_observer.mark(uint32_t(g_frames), t);
    }
    g_stockMark(prof);
}

// The reports read the tree through the same calls as tier0's (gthruster64_dll.cpp, g_vp), on
// the game thread. Asking for the last frame of the root or of the watched node needs no tree.
inline void* Root(void*) { return g_nodes; }
inline void* Child(void* n) { Sync(); return static_cast<Node*>(n)->child; }
inline void* Sibling(void* n) { return static_cast<Node*>(n)->sibling; }
inline const char* Name(void* n) { return static_cast<Node*>(n)->text; }
inline int Frames(void*) { return g_frames; }
inline double TotalMs(void* p) { Sync(); auto n = static_cast<Node*>(p); return double(n->totalTicks + (n->frame != g_frame ? n->ticks : 0)) * g_msPerTick; }
inline int TotalCalls(void* p) { Sync(); auto n = static_cast<Node*>(p); return int(n->totalCalls + (n->frame != g_frame ? n->calls : 0)); }
inline double PrevMs(void* p)
{
    if (p == g_nodes) return double(g_rootPrev) * g_msPerTick;
    if (p == g_watchNode) return double(g_watchPrev) * g_msPerTick;
    Sync();
    auto n = static_cast<Node*>(p);
    if (n->frame == g_frame) return n->prevFrame + 1 == g_frame ? double(n->prevTicks) * g_msPerTick : 0;
    return n->frame + 1 == g_frame ? double(n->ticks) * g_msPerTick : 0;
}
inline int PrevCalls(void* p)
{
    Sync();
    auto n = static_cast<Node*>(p);
    if (n->frame == g_frame) return n->prevFrame + 1 == g_frame ? int(n->prevCalls) : 0;
    return n->frame + 1 == g_frame ? int(n->calls) : 0;
}
// The scope PrevMs is asked for every frame: every scope of that name counts, wherever it is.
inline void Watch(void* n) { g_watchNode = n; g_w.watchName = static_cast<Node*>(n)->name; g_w.watchDepth = 0; g_watchTicks = g_watchPrev = 0; }

inline uint64_t Fnv(const unsigned char* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

struct Sites { unsigned char *enter, *exit, *mark; };

inline const char* Find(HMODULE tier0, Sites& s)
{
    auto get = [&](const char* n) { return reinterpret_cast<unsigned char*>(GetProcAddress(tier0, n)); };
    s = { get("?EnterScope@CVProfile@@QEAAXPEBDH0_NH@Z"), get("?ExitScope@CVProfile@@QEAAXXZ"), get("?MarkFrame@CVProfile@@QEAAXXZ") };
    if (!s.enter || !s.exit || !s.mark) return "tier0 exports not found";
    if (Fnv(s.enter, EnterLen) != HashEnter || Fnv(s.exit, ExitLen) != HashExit || Fnv(s.mark, MarkLen) != HashMark)
        return "tier0's profiler differs from the known build (or is already rewritten)";
    return nullptr;
}

// One 8-byte store: the functions are 16-byte aligned.
inline bool Put(unsigned char* at, const unsigned char* bytes8)
{
    DWORD old;
    if (!VirtualProtect(at, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
    uint64_t v; memcpy(&v, bytes8, 8);
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(at), static_cast<LONG64>(v));
    VirtualProtect(at, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 8);
    return true;
}

// Target thread: an empty tree and the worker that fills it. Install does it; tests that bring their own scopes call it themselves.
inline const char* StartWorker(double ticksPerMs)
{
    if (!g_nodes)
    {
        g_nodes = static_cast<Node*>(VirtualAlloc(nullptr, MaxNodes * sizeof(Node), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        g_hash = static_cast<Slot*>(VirtualAlloc(nullptr, HashSize * sizeof(Slot), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        g_w.ring = static_cast<uint64_t*>(VirtualAlloc(nullptr, RingSize * 8, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    else if (g_count) { memset(g_nodes, 0, g_count * sizeof(Node)); memset(g_hash, 0, HashSize * sizeof(Slot)); }
    if (!g_nodes || !g_hash || !g_w.ring) return "out of memory";
    g_count = 1; g_frame = 1; g_frames = 0;
    g_msPerTick = 1.0 / ticksPerMs;
    g_cur = g_nodes;
    g_lastUsed = nullptr;
    g_ownThread = __readgsdword(0x48);
    g_rootStart = __rdtsc(); g_rootPrev = 0;
    g_nodes[0].name = g_nodes[0].text = "Root"; g_nodes[0].frame = 1; g_nodes[0].start = g_rootStart;
    g_w = { g_w.ring, 0, PublishEvery, 0, g_w.own };
    g_watchNode = nullptr; g_watchTicks = g_watchPrev = 0;
    g_published = 0; g_read = 0;
    g_moment = NoMoment; g_readUpTo = 0;
    g_stopWorker = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_worker = g_stopWorker ? CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr) : nullptr;
    if (!g_worker) { if (g_stopWorker) CloseHandle(g_stopWorker); g_stopWorker = nullptr; return "no worker thread"; }
    return nullptr;
}
inline void StopWorker()
{
    if (!g_worker) return;
    SetEvent(g_stopWorker);
    WaitForSingleObject(g_worker, 1000);
    CloseHandle(g_worker); CloseHandle(g_stopWorker);
    g_worker = g_stopWorker = nullptr;
}

// A module is about to go: the notes still unread may name scopes by addresses inside it.
inline void BeforeUnload()
{
    if (!g_worker) return;
    if (__readgsdword(0x48) == g_ownThread) Publish();
    Sync();
}

// Target thread.
inline void Uninstall()
{
    for (int i = 0; i < 3; i++) if (g_at[i]) { Put(g_at[i], g_orig[i]); g_at[i] = nullptr; }
    StopWorker();
}

// Target thread. mem: StubSize executable bytes within 2 GiB of tier0. A second install starts
// with an empty tree.
inline const char* Install(HMODULE tier0, unsigned char* mem, double ticksPerMs)
{
    Sites s;
    if (const char* why = Find(tier0, s)) return why;
    if (const char* why = StartWorker(ticksPerMs)) return why;

    // Per function, 40 bytes: jmp [hook]; then the moved instructions and jmp [rest of the function].
    struct { unsigned char* at; size_t moved; void* hook; } f[3] = {
        { s.enter, 5, reinterpret_cast<void*>(&Enter) }, { s.exit, 6, reinterpret_cast<void*>(&Exit) }, { s.mark, 11, reinterpret_cast<void*>(&Mark) } };
    unsigned char jmps[3][8];
    for (int i = 0; i < 3; i++)
    {
        unsigned char* p = mem + i * 40;
        const unsigned char jmpInd[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
        memcpy(p, jmpInd, 6); memcpy(p + 6, &f[i].hook, 8);
        unsigned char* t = p + 14;
        unsigned char* rest = f[i].at + f[i].moved;
        memcpy(t, f[i].at, f[i].moved);
        // the 14 bytes of "jmp [rip+0]; address" follow the moved instructions: at most 39 in all
        memcpy(t + f[i].moved, jmpInd, 6); memcpy(t + f[i].moved + 6, &rest, 8);
        memcpy(g_orig[i], f[i].at, 8);
        memcpy(jmps[i], g_orig[i], 8);
        const int rel = static_cast<int>(p - (f[i].at + 5));
        jmps[i][0] = 0xE9; memcpy(jmps[i] + 1, &rel, 4);
    }
    g_stockEnter = reinterpret_cast<EnterFn>(mem + 14);
    g_stockExit = reinterpret_cast<ProfFn>(mem + 40 + 14);
    g_stockMark = reinterpret_cast<ProfFn>(mem + 80 + 14);
    FlushInstructionCache(GetCurrentProcess(), mem, StubSize);
    for (int i = 0; i < 3; i++)
    {
        if (!Put(f[i].at, jmps[i])) { Uninstall(); return "could not unprotect tier0's profiler"; }
        g_at[i] = f[i].at;
    }
    return nullptr;
}
}
