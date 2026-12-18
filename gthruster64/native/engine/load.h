// Our own map and server load (switch engine_load): a dependency graph on the core scheduler, and
// the engine patches that feed it. docs/engine-load.md has the map of the engine's load and the design.
//
// This header has two independent parts:
//   - load::Graph, which knows nothing about the engine: nodes with dependencies, run on the core's
//     workers or on the game thread, with cancellation and a progress value that never goes back;
//   - load::LumpCache and the engine layer (Install, OnMap, OnEnd), which read the lumps of the
//     map's BSP ahead on the graph and answer the engine's lump reads from memory.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <mutex>
#include <vector>
#include "../core/g64core.h"

namespace load
{
// ---- the graph ---------------------------------------------------------------------------------

// Where a node's function runs. Everything that touches a Lua state is a Game node: the game
// thread is the only thread that may be inside Lua while a load runs. A Signal node has no function:
// it finishes when Signal() is called for it, once its dependencies have finished (a step of the load
// that the engine runs itself and reports).
enum class Where : uint8_t { Worker, Game, Signal };

using NodeId = uint32_t;

class Graph
{
public:
    struct Clock { double (*nowMs)(); };

    // `onGameThread` tells whether the caller is the game thread; Game nodes assert on it.
    Graph(const G64Core& core, bool (*onGameThread)(), Clock clock);
    Graph(const Graph&) = delete;
    Graph& operator=(const Graph&) = delete;
    ~Graph();   // waits for the jobs it submitted

    // Before Start. `weight` is the node's share of the progress value (any positive unit).
    NodeId Add(const char* name, Where where, float weight, G64JobFn fn, void* ctx, G64Priority priority = G64_LOAD);
    void After(NodeId node, NodeId dependency);

    // Game thread. Submits every node without a dependency; later nodes follow as theirs finish.
    void Start();
    // Game thread. Finishes a Signal node: now if its dependencies are done, else when they are.
    void Signal(NodeId node);
    // Game thread. Runs ready Game nodes until `budgetMs` has passed (at least one when one is
    // ready). True once every node has finished or been skipped.
    bool Pump(double budgetMs);
    // Any thread. Nodes that have not started are skipped, running ones finish. Skipped nodes
    // still release their dependants, so the graph drains and Done() becomes true.
    void Cancel();
    bool Cancelled() const { return cancelled_.load(std::memory_order_relaxed); }
    bool Done() const { return unfinished_.load(std::memory_order_acquire) == 0; }
    // Game thread. Returns when the workers have no job of this graph left.
    void Drain();

    // Finished weight over total weight, 0 to 1. Only rises: a node adds its weight once, when it
    // has run to its end, and a cancelled graph stays where it was.
    float Progress() const;
    uint32_t Finished() const { return finished_.load(std::memory_order_relaxed); }
    uint32_t Count() const { return static_cast<uint32_t>(nodes_.size()); }
    // Weight of a node (the unit it was added with).
    float WeightOf(NodeId node) const { return nodes_[node]->weight; }

private:
    struct Node
    {
        const char* name;
        Where where;
        G64Priority priority;
        float weight;
        G64JobFn fn;
        void* ctx;
        std::vector<NodeId> next;
        std::atomic<uint32_t> waiting{ 0 };   // dependencies not finished yet
        std::atomic<uint8_t> gate{ 0 };       // Signal nodes: bit 0 dependencies done, bit 1 signalled; the second to arrive runs it
        Graph* graph = nullptr;
        NodeId id = 0;
    };

    static void RunWorker(void* node);
    void Run(Node& n);
    void Release(Node& n);
    void Ready(Node& n);

    const G64Core& core_;
    bool (*onGameThread_)();
    Clock clock_;
    std::vector<std::unique_ptr<Node>> nodes_;
    G64Counter submitted_{ 0 };
    std::atomic<uint32_t> unfinished_{ 0 };
    std::atomic<uint32_t> finished_{ 0 };
    std::atomic<uint64_t> doneWeight_{ 0 };   // micro-units
    uint64_t totalWeight_ = 0;
    std::atomic<bool> cancelled_{ false };
    bool started_ = false;
    std::mutex readyLock_;
    std::vector<Node*> readyGame_;
};

// ---- the load's own steps ----------------------------------------------------------------------

// The steps of a whole load as a chain of Signal nodes on a graph, each weighted by the time it took on the
// map's last complete load: the progress value is the finished weight over the total. A step the engine
// reaches finishes its node and every node before it (a step the plan skipped over still counts). Inside the
// running step the value creeps towards, and never reaches, the end of its weight, so the bar moves while a
// long step runs. Game thread only.
class Journey
{
public:
    Journey(const G64Core& core, bool (*onGameThread)(), Graph::Clock clock) : core_(core), onGameThread_(onGameThread), clock_(clock) {}

    // The plan: step i ended `endMs[i]` into the load (ascending), the whole load took `totalMs`.
    // Replaces the current plan; the value shown never falls because of it.
    void Plan(const uint64_t* keys, const float* endMs, size_t count, float totalMs);
    // The step `key` was reached `loadMs` into the load. Keys that are not in the plan are ignored.
    void Reached(uint64_t key, double loadMs);
    // The load is over: every step is finished.
    void Complete(double loadMs);
    // 0 to 1, only rises.
    float Progress(double loadMs);
    bool Planned() const { return graph_ != nullptr; }

private:
    const G64Core& core_;
    bool (*onGameThread_)();
    Graph::Clock clock_;
    std::unique_ptr<Graph> graph_;
    std::vector<NodeId> nodes_;                // one per plan step, then the tail
    std::vector<std::pair<uint64_t, uint32_t>> byKey_;
    double totalWeight_ = 0;
    uint32_t next_ = 0;                        // first node not finished
    double segmentStart_ = 0;                  // load time the running step began
    float shown_ = 0;
};

// ---- BSP lumps ---------------------------------------------------------------------------------

constexpr int LumpCount = 64;
constexpr uint32_t BspIdent = 'P' << 24 | 'S' << 16 | 'B' << 8 | 'V';           // "VBSP" as a little endian word
constexpr uint32_t LzmaIdent = 'A' << 24 | 'M' << 16 | 'Z' << 8 | 'L';          // "LZMA"

// dheader_t and lump_t of the BSP file format.
struct LumpInfo { uint32_t fileOffset, fileLength, version, uncompressedLength; };
struct BspHeader { uint32_t ident, version; LumpInfo lumps[LumpCount]; uint32_t mapRevision; };
static_assert(sizeof(BspHeader) == 1036, "BSP header layout");

// The engine's lump read answers with this record (engine 118740 fills it).
struct LumpResult
{
    uint32_t size;          // bytes of data, after unpacking
    uint32_t fileOffset;
    uint32_t version;
    uint32_t unused;
    void* rawBuffer;        // from the file system, freed by it
    void* data;             // what the caller reads
    void* ownedBuffer;      // from the engine's allocator, freed by the caller when not null
    uint32_t lump;
};
static_assert(offsetof(LumpResult, lump) == 40, "lump result layout");
// What the engine's lump read writes: the caller's record goes on with the file name of an external lump.
constexpr size_t LumpResultBytes = 44;

// Reads `length` bytes at `offset` of the BSP into `dst`. False when it cannot.
using ReadFn = bool (*)(void* source, uint64_t offset, uint32_t length, uint8_t* dst);
// Unpacks a Source LZMA lump (header included) into `dst` of `dstSize` bytes. False on damage.
using UnpackFn = bool (*)(const uint8_t* src, uint32_t srcSize, uint8_t* dst, uint32_t dstSize);

struct LumpCacheLimits
{
    uint64_t totalBytes = 512ull << 20;     // all lumps held at once
    uint32_t lumpBytes = 256u << 20;        // one lump
};

// One map's lumps, read ahead. Written by worker jobs, read by the game thread.
class LumpCache
{
public:
    explicit LumpCache(LumpCacheLimits limits = {}) : limits_(limits) {}

    // Forgets everything and starts a map. `source` is handed to `read`. The lumps in `pinMask` (bit n =
    // lump n) stay available through Pinned after the engine has been served them.
    void Begin(void* source, ReadFn read, UnpackFn unpack, uint64_t pinMask = 0);
    // Worker: reads a byte range of the file (the game lump's contents, which no lump entry covers).
    bool ReadRange(uint64_t offset, uint32_t length, uint8_t* dst) const { return read_ && read_(source_, offset, length, dst); }
    UnpackFn Unpacker() const { return unpack_; }
    // After the lump's Fetch has finished: its unpacked bytes, or null when it was not kept (not pinned,
    // skipped or unreadable).
    std::shared_ptr<const uint8_t[]> Pinned(int lump, uint32_t& size) const;
    // Worker: reads the header. False when it is not a BSP this code knows.
    bool ReadHeader();
    // Worker: reads one lump and unpacks it when it is packed.
    void Fetch(int lump);
    // Game thread: answers a lump read from memory when the lump is ready and the engine's own
    // table (`engineLump`) says what the file said. `allocate` is the engine's allocator.
    // False leaves `out` alone: the engine reads the lump itself.
    bool Serve(LumpResult& out, int lump, const LumpInfo& engineLump, void* (*allocate)(size_t));
    // Frees every lump. Safe while Fetch jobs have finished (the graph is drained).
    void Clear();

    uint32_t Served() const { return served_.load(std::memory_order_relaxed); }
    uint32_t Missed() const { return missed_.load(std::memory_order_relaxed); }
    uint64_t HeldBytes() const { return held_.load(std::memory_order_relaxed); }
    uint32_t Fetched() const { return fetched_.load(std::memory_order_relaxed); }
    bool HeaderValid() const { return headerState_.load(std::memory_order_acquire) == 2; }
    const BspHeader& Header() const { return header_; }

private:
    enum State : uint8_t { Empty, Ready, Skipped };
    struct Slot
    {
        std::atomic<uint8_t> state{ Empty };
        std::shared_ptr<uint8_t[]> data;
        uint32_t size = 0;
    };

    LumpCacheLimits limits_;
    void* source_ = nullptr;
    ReadFn read_ = nullptr;
    UnpackFn unpack_ = nullptr;
    BspHeader header_{};
    std::atomic<uint8_t> headerState_{ 0 };     // 0 none, 1 failed, 2 valid
    Slot slots_[LumpCount];
    uint64_t pinMask_ = 0;
    std::shared_ptr<const uint8_t[]> pinned_[LumpCount];
    uint32_t pinnedSize_[LumpCount]{};
    std::atomic<uint64_t> held_{ 0 };
    std::atomic<uint32_t> served_{ 0 }, missed_{ 0 }, fetched_{ 0 };
};

// ---- the engine layer --------------------------------------------------------------------------

// engine.dll of the December 2026 build; every address is checked against the bytes first.
constexpr size_t RvaGetLump = 0x118740, RvaMapLoadModel = 0x11D600, RvaPrecacheLighting = 0x224CA0;
constexpr size_t RvaAlloc = 0x1EA1F0, RvaFree = 0x1EA210;
// The BSP header the engine read from the map file it opened (dheader_t, 40Ch bytes; ident compared at 11B4CC,
// mapRevision read at 11B580); its lump table at +8 is what the lump read uses. RvaLoading: the engine's
// loading flag (a byte, loadscreen.h).
constexpr size_t RvaBspHeader = 0x7E5CA0, RvaLumpTable = 0x7E5CA8, RvaLumpOverride = 0x7E63E0, RvaLoading = 0x7E22B4;
constexpr size_t LumpTableStride = sizeof(LumpInfo), LumpOverrideStride = 0x20;
static_assert(RvaLumpTable == RvaBspHeader + offsetof(BspHeader, lumps), "the lump table is the header's");

// Unpacks a Source LZMA lump (an UnpackFn).
bool UnpackLzmaLump(const uint8_t* src, uint32_t srcSize, uint8_t* dst, uint32_t dstSize);

// Why the engine's code is not the build this was written for; nullptr when it is.
// `engineImage` is the module as mapped (or read from disk with sections laid out by RVA).
const char* CheckEngine(const unsigned char* engineImage);

// The lumps worth reading ahead: those the engine asks for through its lump read, in its order.
const int* PrefetchOrder(size_t& count);

// Loads gthruster64_core.dll from `dir` (the folder of this module) and returns its table; nullptr
// when it is missing or too old.
const G64Core* LoadCore(const wchar_t* dir);

// IFileSystem::GetSearchPath (slot 13): returns the length of the list plus one, or 0.
using GetSearchPathFn = int (*)(void* fs, const char* pathId, bool packs, char* dest, int max);
// A hash of the search path list of `pathId` with its pack files (the stock output: lower case, a trailing
// backslash on loose paths, a VPK without "_dir"), in the order the file system searches them. The same
// list gives the same value; a path added, removed or moved gives another. 0 when it cannot be read.
uint64_t SearchPathSignature(GetSearchPathFn read, void* fs, const char* pathId);

// Outside a load (refused while the engine's loading flag is up). `mapsDir` ends with a backslash. Returns
// nullptr on success, else why not.
const char* Install(unsigned char* engine, const G64Core& core, bool (*onGameThread)(), const wchar_t* mapsDir);
// Restores the lump read. On the game thread the running load's state is freed as well; from another thread
// (the hand-over to a newer instance) it is left alone, since the game thread may be inside it.
void Remove();
// Game thread: the map of the running load is known.
void OnMap(const char* mapName);
// Game thread: the load is over or was abandoned.
void OnEnd(bool complete);
// Game thread: a step of the load that began `ms` ago has ended. The long ones are listed in the summary.
void OnStep(const char* name, double ms);
// Game thread, from UncacheAllMaterials: true when the file system's search paths are the ones the map
// load started with, so no file a material resolves to can have changed and the unload can be skipped.
bool SearchPathsUnchanged();
// Game thread. The plan of the load (its steps and when each ended last time) and the steps reached; see
// Journey. JourneyProgress is 0 to 1 and only rises, `loadMs` is the time since the load began without downloads.
void JourneyPlan(const uint64_t* keys, const float* endMs, size_t count, float totalMs);
void JourneyReached(uint64_t key, double loadMs);
float JourneyProgress(double loadMs);
// Game thread, once per frame during a load: runs the graph's game nodes.
void Pump();
// 0 to 1; only rises during a load.
float Progress();
}
