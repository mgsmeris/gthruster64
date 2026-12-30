// Our own map and server load: see load.h and docs/engine-load.md.
#include "load.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include "LzmaDec.h"
#include "lightprep.h"
#include "prefetch.h"

namespace load
{
// ---- the graph ---------------------------------------------------------------------------------

namespace
{
constexpr double MicroUnits = 1e6;
}

Graph::Graph(const G64Core& core, bool (*onGameThread)(), Clock clock) : core_(core), onGameThread_(onGameThread), clock_(clock) {}

Graph::~Graph()
{
    Cancel();
    Drain();
}

NodeId Graph::Add(const char* name, Where where, float weight, G64JobFn fn, void* ctx, G64Priority priority)
{
    auto node = std::make_unique<Node>();
    node->name = name;
    node->where = where;
    node->priority = priority;
    node->weight = weight;
    node->fn = fn;
    node->ctx = ctx;
    node->graph = this;
    node->id = static_cast<NodeId>(nodes_.size());
    totalWeight_ += static_cast<uint64_t>(weight * MicroUnits);
    nodes_.push_back(std::move(node));
    return nodes_.back()->id;
}

void Graph::After(NodeId node, NodeId dependency)
{
    nodes_[dependency]->next.push_back(node);
    nodes_[node]->waiting.fetch_add(1, std::memory_order_relaxed);
}

void Graph::Start()
{
    started_ = true;
    unfinished_.store(static_cast<uint32_t>(nodes_.size()), std::memory_order_release);
    // The nodes without a dependency are listed before the first of them is made ready. A node that finishes releases
    // those after it itself, and one of them found here with nothing left to wait for would be made ready a second time.
    std::vector<Node*> roots;
    for (auto& n : nodes_)
        if (n->waiting.load(std::memory_order_relaxed) == 0) roots.push_back(n.get());
    for (Node* root : roots) Ready(*root);
}

void Graph::Ready(Node& n)
{
    if (n.where == Where::Signal)
    {
        if (n.gate.fetch_or(1, std::memory_order_acq_rel) & 2) Run(n);
        return;
    }
    if (n.where == Where::Worker)
    {
        core_.Submit(&Graph::RunWorker, &n, n.priority, &submitted_);
        return;
    }
    std::lock_guard<std::mutex> lock(readyLock_);
    readyGame_.push_back(&n);
}

void Graph::Signal(NodeId node)
{
    Node& n = *nodes_[node];
    const uint8_t before = n.gate.fetch_or(2, std::memory_order_acq_rel);
    if (before == 1) Run(n);   // a second call finds bit 1 and 2 set and does nothing
}

void Graph::RunWorker(void* node)
{
    auto& n = *static_cast<Node*>(node);
    n.graph->Run(n);
}

void Graph::Run(Node& n)
{
    const bool skipped = cancelled_.load(std::memory_order_acquire);
    if (!skipped)
    {
        if (n.fn) n.fn(n.ctx);
        doneWeight_.fetch_add(static_cast<uint64_t>(n.weight * MicroUnits), std::memory_order_relaxed);
        finished_.fetch_add(1, std::memory_order_relaxed);
    }
    Release(n);
}

void Graph::Release(Node& n)
{
    for (NodeId id : n.next)
    {
        Node& after = *nodes_[id];
        if (after.waiting.fetch_sub(1, std::memory_order_acq_rel) == 1) Ready(after);
    }
    unfinished_.fetch_sub(1, std::memory_order_acq_rel);
}

bool Graph::Pump(double budgetMs)
{
    const double start = clock_.nowMs();
    for (;;)
    {
        Node* n = nullptr;
        {
            std::lock_guard<std::mutex> lock(readyLock_);
            if (!readyGame_.empty())
            {
                n = readyGame_.front();
                readyGame_.erase(readyGame_.begin());
            }
        }
        if (!n) break;
        Run(*n);
        if (clock_.nowMs() - start >= budgetMs) break;
    }
    return Done();
}

void Graph::Cancel()
{
    cancelled_.store(true, std::memory_order_release);
}

void Graph::Drain()
{
    if (!started_) return;
    core_.Wait(&submitted_, G64_LOAD);
}

float Graph::Progress() const
{
    if (!totalWeight_) return 1.0f;
    const double p = static_cast<double>(doneWeight_.load(std::memory_order_relaxed)) / static_cast<double>(totalWeight_);
    return static_cast<float>(p < 1.0 ? p : 1.0);
}

// ---- the load's own steps ----------------------------------------------------------------------

void Journey::Plan(const uint64_t* keys, const float* endMs, size_t count, float totalMs)
{
    graph_ = std::make_unique<Graph>(core_, onGameThread_, clock_);
    nodes_.clear();
    byKey_.clear();
    totalWeight_ = 0;
    next_ = 0;
    segmentStart_ = 0;
    float previous = 0;
    for (size_t i = 0; i < count; i++)
    {
        const float weight = (std::max)(1.0f, endMs[i] - previous);
        previous = endMs[i];
        nodes_.push_back(graph_->Add("step", Where::Signal, weight, nullptr, nullptr));
        if (i) graph_->After(nodes_[i], nodes_[i - 1]);
        byKey_.push_back({ keys[i], static_cast<uint32_t>(i) });
        totalWeight_ += weight;
    }
    const float tail = (std::max)(1.0f, totalMs - previous);
    nodes_.push_back(graph_->Add("end", Where::Signal, tail, nullptr, nullptr));
    if (count) graph_->After(nodes_[count], nodes_[count - 1]);
    totalWeight_ += tail;
    std::sort(byKey_.begin(), byKey_.end());
    graph_->Start();
}

void Journey::Reached(uint64_t key, double loadMs)
{
    if (!graph_) return;
    auto it = std::lower_bound(byKey_.begin(), byKey_.end(), std::pair<uint64_t, uint32_t>{ key, 0 });
    if (it == byKey_.end() || it->first != key || it->second < next_) return;
    for (; next_ <= it->second; next_++) graph_->Signal(nodes_[next_]);
    segmentStart_ = loadMs;
}

void Journey::Complete(double loadMs)
{
    if (!graph_) return;
    for (; next_ < nodes_.size(); next_++) graph_->Signal(nodes_[next_]);
    segmentStart_ = loadMs;
}

float Journey::Progress(double loadMs)
{
    if (!graph_ || totalWeight_ <= 0) return shown_;
    const double finished = static_cast<double>(graph_->Progress()) * totalWeight_;
    double creep = 0;
    if (next_ < nodes_.size())
    {
        const double length = graph_->WeightOf(nodes_[next_]);
        creep = 0.9 * length * (1.0 - std::exp(-(std::max)(0.0, loadMs - segmentStart_) / length));
    }
    const float now = static_cast<float>((std::min)(1.0, (finished + creep) / totalWeight_));
    shown_ = (std::max)(shown_, now);
    return shown_;
}

// ---- BSP lumps ---------------------------------------------------------------------------------

void LumpCache::Begin(void* source, ReadFn read, UnpackFn unpack, uint64_t pinMask)
{
    Clear();
    pinMask_ = pinMask;
    source_ = source;
    read_ = read;
    unpack_ = unpack;
    header_ = {};
    headerState_.store(0, std::memory_order_relaxed);
    served_ = missed_ = fetched_ = 0;
}

bool LumpCache::ReadHeader()
{
    BspHeader header;
    const bool ok = read_(source_, 0, sizeof header, reinterpret_cast<uint8_t*>(&header)) && header.ident == BspIdent;
    if (ok) header_ = header;
    headerState_.store(ok ? 2 : 1, std::memory_order_release);
    return ok;
}

void LumpCache::Fetch(int lump)
{
    if (!HeaderValid()) return;
    Slot& slot = slots_[lump];
    const LumpInfo& info = header_.lumps[lump];
    if (!info.fileLength) return;

    // Both lengths come from the file: the packed one is capped as well as the unpacked one.
    const bool packed = info.uncompressedLength != 0;
    const uint32_t size = packed ? info.uncompressedLength : info.fileLength;
    if (size > limits_.lumpBytes || info.fileLength > limits_.lumpBytes || held_.load(std::memory_order_relaxed) + size > limits_.totalBytes)
    {
        slot.state.store(Skipped, std::memory_order_release);
        return;
    }

    try
    {
        auto raw = std::make_shared<uint8_t[]>(info.fileLength);
        if (!read_(source_, info.fileOffset, info.fileLength, raw.get())) return;
        uint32_t magic = 0;
        if (info.fileLength >= sizeof magic) memcpy(&magic, raw.get(), sizeof magic);
        if (packed)
        {
            auto data = std::make_shared<uint8_t[]>(size);
            if (!unpack_(raw.get(), info.fileLength, data.get(), size)) return;
            slot.data = std::move(data);
        }
        else if (magic == LzmaIdent)
        {
            // The engine unpacks by the data's own "LZMA", whatever the table says: its bytes are not the file's here.
            slot.state.store(Skipped, std::memory_order_release);
            return;
        }
        else
        {
            slot.data = std::move(raw);
        }
    }
    catch (const std::bad_alloc&)
    {
        slot.state.store(Skipped, std::memory_order_release);   // a read ahead is optional: the engine reads this lump itself
        return;
    }
    slot.size = size;
    if (pinMask_ >> lump & 1) { pinned_[lump] = slot.data; pinnedSize_[lump] = size; }
    held_.fetch_add(size, std::memory_order_relaxed);
    fetched_.fetch_add(1, std::memory_order_relaxed);
    slot.state.store(Ready, std::memory_order_release);
}

bool LumpCache::Serve(LumpResult& out, int lump, const LumpInfo& engineLump, void* (*allocate)(size_t))
{
    if (lump < 0 || lump >= LumpCount || !HeaderValid()) return false;
    Slot& slot = slots_[lump];
    if (slot.state.load(std::memory_order_acquire) != Ready) { missed_.fetch_add(1, std::memory_order_relaxed); return false; }

    // The engine opened the file itself and parsed its header: the lump must be the one we read.
    const LumpInfo& read = header_.lumps[lump];
    if (engineLump.fileOffset != read.fileOffset || engineLump.fileLength != read.fileLength || engineLump.version != read.version ||
        engineLump.uncompressedLength != read.uncompressedLength)
    {
        missed_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    void* copy = allocate(slot.size);
    if (!copy) return false;
    memcpy(copy, slot.data.get(), slot.size);

    memset(&out, 0, LumpResultBytes);
    out.size = slot.size;
    out.fileOffset = engineLump.fileOffset;
    out.version = engineLump.version;
    out.data = copy;
    out.ownedBuffer = copy;
    out.lump = static_cast<uint32_t>(lump);

    held_.fetch_sub(slot.size, std::memory_order_relaxed);
    slot.data.reset();
    slot.size = 0;
    slot.state.store(Empty, std::memory_order_release);
    served_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

std::shared_ptr<const uint8_t[]> LumpCache::Pinned(int lump, uint32_t& size) const
{
    if (lump < 0 || lump >= LumpCount || !pinned_[lump]) return nullptr;
    size = pinnedSize_[lump];
    return pinned_[lump];
}

void LumpCache::Clear()
{
    for (Slot& slot : slots_)
    {
        slot.data.reset();
        slot.size = 0;
        slot.state.store(Empty, std::memory_order_relaxed);
    }
    for (int i = 0; i < LumpCount; i++) { pinned_[i].reset(); pinnedSize_[i] = 0; }
    held_.store(0, std::memory_order_relaxed);
}

// ---- the engine layer --------------------------------------------------------------------------

namespace
{
// The lump read and the lump helper's destructor (which frees what the read hands out) by all their bytes:
// the hook answers in the shape the one fills and the other frees.
constexpr size_t GetLumpSize = 0x23B, RvaLumpHelperFree = 0x118B90, LumpHelperFreeSize = 0x3C;
constexpr uint64_t GetLumpHash = 0x3A38297D7B5C4887, LumpHelperFreeHash = 0xBD498E54C66B6CCF;
// Prologues of the engine functions this patches or calls, as in engine.dll of the December 2026 build.
const unsigned char GetLumpCode[] = { 0x40, 0x53, 0x56, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x63, 0xF2, 0x48, 0x8B, 0xD9, 0x83, 0xFE, 0x3F };
const unsigned char MapLoadModelCode[] = { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x48, 0x89, 0x70, 0x18, 0x48, 0x89, 0x78, 0x20, 0x55, 0x41, 0x54 };
const unsigned char PrecacheLightingCode[] = { 0x48, 0x8B, 0xC4, 0x55, 0x48, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00, 0x80, 0x3D };
// mov rax,[rip+x] ; mov rdx,rcx ; mov rcx,[rax] ; mov rax,[rcx] ; jmp [rax+disp8]    (x differs, 0 = any)
const unsigned char AllocCode[] = { 0x48, 0x8B, 0x05, 0, 0, 0, 0, 0x48, 0x8B, 0xD1, 0x48, 0x8B, 0x08, 0x48, 0x8B, 0x01, 0x48, 0xFF, 0x60, 0x08 };
const unsigned char FreeCode[] = { 0x48, 0x8B, 0x05, 0, 0, 0, 0, 0x48, 0x8B, 0xD1, 0x48, 0x8B, 0x08, 0x48, 0x8B, 0x01, 0x48, 0xFF, 0x60, 0x28 };
constexpr size_t DisplacedBytes = 5;      // push rbx ; push rsi ; push r14: whole instructions, no relative operand

// Lumps the engine reads through its lump read (engine 118740), in the order of Map_LoadModel and
// the Mod_Load* functions it calls (lump numbers of the BSP format).
// The last five are read for the graph's own jobs (visibility, the game lump with the static props, the material names).
const int PrefetchLumps[] = { 3, 12, 13, 1, 9, 2, 6, 8, 53, 37, 39, 7, 58, 30, 31, 10, 16, 5, 36, 42, 41, 21, 20, 15, 54, 46, 14,
                              lightprep::LumpVisibility, lightprep::LumpGame, 43, 44 };
// Lumps the jobs below read after the engine has been served them: the geometry and lights of the lighting
// pre-pass, the game lump, and the material names.
constexpr uint64_t PinnedLumps = 1ull << lightprep::LumpPlanes | 1ull << lightprep::LumpVisibility | 1ull << lightprep::LumpNodes | 1ull << lightprep::LumpLeafs |
                                 1ull << lightprep::LumpModels | 1ull << lightprep::LumpWorldLights | 1ull << lightprep::LumpWorldLightsHdr |
                                 1ull << lightprep::LumpGame | 1ull << 43 | 1ull << 44;
constexpr uint32_t LightRowJobs = 4;
constexpr uint64_t LightListBytes = 96ull << 20;

bool Matches(const unsigned char* at, const unsigned char* expected, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (expected[i] && at[i] != expected[i]) return false;
    return true;
}

uint64_t Fnv1a(const unsigned char* p, size_t n)
{
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

using GetLumpFn = LumpResult* (*)(LumpResult*, uint32_t);

struct State
{
    unsigned char* engine = nullptr;
    const G64Core* core = nullptr;
    bool (*onGameThread)() = nullptr;
    wchar_t mapsDir[MAX_PATH]{};
    unsigned char* stub = nullptr;
    GetLumpFn original = nullptr;
    unsigned char entryBytes[DisplacedBytes]{};
    bool patched = false;

    // The file system (filesystem_stdio, VFileSystem022): the search path signature and the prefetch reads.
    void* fs = nullptr;
    uint64_t pathsAtMap = 0;                // search path signature when the map became known; 0 = not read
    bool pathsKnown = false;

    LumpCache cache;
    std::unique_ptr<Graph> graph;
    bool mapActive = false;
    double startMs = 0;

    // This map's jobs.
    std::shared_ptr<const uint8_t[]> staticProps;   // the 'sprp' game lump, unpacked
    uint32_t staticPropsSize = 0;
    std::unique_ptr<lightprep::Prepared> prepared;  // the lists and the lumps they read; freed when the load ends
    std::unique_ptr<prefetch::Prefetcher> prefetcher;

    // The steps of the load that took long, for the summary.
    struct SlowStep { char name[64]; double ms; };
    std::vector<SlowStep> slow;

    std::unique_ptr<Journey> journey;
    double journeyEnd = 0;
};

State& S()
{
    static State s;
    return s;
}

double TickRate()
{
    static const double perSecond = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart); }();
    return perSecond;
}

double NowMs()
{
    static const double perMs = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart) / 1000.0; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) / perMs;
}

// The BSP is read through one handle per job: reads at an offset without a shared file position.
bool ReadBspRange(void* source, uint64_t offset, uint32_t length, uint8_t* dst)
{
    HANDLE file = CreateFileW(static_cast<const wchar_t*>(source), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    for (uint32_t done = 0; ok && done < length;)
    {
        OVERLAPPED at{};
        const uint64_t pos = offset + done;
        at.Offset = static_cast<DWORD>(pos);
        at.OffsetHigh = static_cast<DWORD>(pos >> 32);
        DWORD got = 0;
        ok = ReadFile(file, dst + done, length - done, &got, &at) && got != 0;
        done += got;
    }
    CloseHandle(file);
    return ok;
}

void* EngineAlloc(size_t n) { return reinterpret_cast<void* (*)(size_t)>(S().engine + RvaAlloc)(n); }
}   // namespace

bool UnpackLzmaLump(const uint8_t* src, uint32_t srcSize, uint8_t* dst, uint32_t dstSize)
{
    // Valve's header: 'LZMA', actual size, compressed size, five property bytes, then the stream.
    constexpr uint32_t HeaderSize = 17;
    if (srcSize < HeaderSize) return false;
    uint32_t id, actual, packed;
    memcpy(&id, src, 4);
    memcpy(&actual, src + 4, 4);
    memcpy(&packed, src + 8, 4);
    if (id != LzmaIdent || actual != dstSize || packed > srcSize - HeaderSize) return false;
    static ISzAlloc alloc = { [](void*, size_t n) -> void* { return malloc(n); }, [](void*, void* p) { free(p); } };
    SizeT outLen = actual, inLen = packed;
    ELzmaStatus status;
    const SRes result = LzmaDecode(dst, &outLen, src + HeaderSize, &inLen, src + 12, LZMA_PROPS_SIZE, LZMA_FINISH_END, &status, &alloc);
    return result == SZ_OK && outLen == actual;
}

const char* CheckEngine(const unsigned char* image)
{
    if (!image) return "engine.dll is not loaded";
    if (!Matches(image + RvaGetLump, GetLumpCode, sizeof GetLumpCode) || Fnv1a(image + RvaGetLump, GetLumpSize) != GetLumpHash)
        return "the lump read differs from the known build (or is already patched)";
    if (Fnv1a(image + RvaLumpHelperFree, LumpHelperFreeSize) != LumpHelperFreeHash) return "the lump helper's free differs from the known build";
    if (!Matches(image + RvaMapLoadModel, MapLoadModelCode, sizeof MapLoadModelCode)) return "Map_LoadModel differs from the known build";
    if (!Matches(image + RvaPrecacheLighting, PrecacheLightingCode, sizeof PrecacheLightingCode)) return "PrecacheLighting differs from the known build";
    if (!Matches(image + RvaAlloc, AllocCode, sizeof AllocCode) || !Matches(image + RvaFree, FreeCode, sizeof FreeCode))
        return "the engine's allocator differs from the known build";
    return nullptr;
}

const int* PrefetchOrder(size_t& count)
{
    count = sizeof PrefetchLumps / sizeof PrefetchLumps[0];
    return PrefetchLumps;
}

const G64Core* LoadCore(const wchar_t* dir)
{
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%sgthruster64_core.dll", dir);
    HMODULE module = LoadLibraryW(path);
    auto get = module ? reinterpret_cast<G64CoreGetFn>(GetProcAddress(module, "G64CoreGet")) : nullptr;
    const G64Core* core = get ? get() : nullptr;
    constexpr uint32_t NeededSize = static_cast<uint32_t>(offsetof(G64Core, Wait) + sizeof(void*));
    return core && core->size >= NeededSize ? core : nullptr;
}

namespace
{
LumpResult* HookGetLump(LumpResult* out, uint32_t lump)
{
    State& s = S();
    if (s.mapActive && lump < LumpCount && s.onGameThread())
    {
        // The engine read its header from the file it opened (engine 11B276, 40Ch bytes): the whole header,
        // the map revision included, must be the one the prefetch read, so a map of the same name elsewhere
        // in the search paths (a download, an addon) is never answered from ours.
        const auto& engineHeader = *reinterpret_cast<const BspHeader*>(s.engine + RvaBspHeader);
        const auto fileOverride = *reinterpret_cast<const uint64_t*>(s.engine + RvaLumpOverride + lump * LumpOverrideStride);
        const LumpInfo& engineLump = engineHeader.lumps[lump];
        if (!fileOverride && engineLump.fileLength && s.cache.HeaderValid() && !memcmp(&engineHeader, &s.cache.Header(), sizeof engineHeader) &&
            s.cache.Serve(*out, static_cast<int>(lump), engineLump, EngineAlloc))
            return out;
    }
    return s.original(out, lump);
}

// Free memory within reach of a 32-bit jump from `anchor`, for the stub.
unsigned char* AllocateStubNear(unsigned char* anchor, size_t size)
{
    constexpr uintptr_t Reach = 0x7FF00000, Step = 0x10000;
    const auto base = reinterpret_cast<uintptr_t>(anchor);
    for (uintptr_t d = Step; d < Reach; d += Step)
        for (int sign : { 1, -1 })
        {
            const uintptr_t hint = sign > 0 ? base + d : base - d;
            if (void* p = VirtualAlloc(reinterpret_cast<void*>(hint), size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) return static_cast<unsigned char*>(p);
        }
    return nullptr;
}

void WriteAbsoluteJump(unsigned char* at, const void* target)
{
    const unsigned char jump[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
    memcpy(at, jump, sizeof jump);
    memcpy(at + sizeof jump, &target, sizeof target);
}

// Stub: [0] the displaced prologue and a jump back (the original), [32] a jump to the hook.
bool PatchGetLump(State& s)
{
    unsigned char* entry = s.engine + RvaGetLump;
    s.stub = AllocateStubNear(entry, 64);
    if (!s.stub) return false;
    memcpy(s.entryBytes, entry, DisplacedBytes);
    memcpy(s.stub, entry, DisplacedBytes);
    WriteAbsoluteJump(s.stub + DisplacedBytes, entry + DisplacedBytes);
    WriteAbsoluteJump(s.stub + 32, reinterpret_cast<const void*>(&HookGetLump));
    s.original = reinterpret_cast<GetLumpFn>(s.stub);

    unsigned char jump[DisplacedBytes] = { 0xE9 };
    const int32_t rel = static_cast<int32_t>(s.stub + 32 - (entry + DisplacedBytes));
    memcpy(jump + 1, &rel, sizeof rel);
    DWORD old;
    if (!VirtualProtect(entry, DisplacedBytes, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(entry, jump, sizeof jump);
    VirtualProtect(entry, DisplacedBytes, old, &old);
    FlushInstructionCache(GetCurrentProcess(), entry, DisplacedBytes);
    s.patched = true;
    return true;
}

struct FetchJob { LumpCache* cache; int lump; };
struct HeaderJob { LumpCache* cache; };
struct RowJob { uint32_t index; };

void RunHeader(void* ctx) { static_cast<HeaderJob*>(ctx)->cache->ReadHeader(); }
void RunFetch(void* ctx) { auto* job = static_cast<FetchJob*>(ctx); job->cache->Fetch(job->lump); }

std::vector<FetchJob> g_fetchJobs;
HeaderJob g_headerJob;
RowJob g_rowJobs[LightRowJobs];
std::wstring g_bspPath;

// ---- the file system ----------------------------------------------------------------------------

// IFileSystem slots of VFileSystem022 (docs/fs-rewrite.md): 13 GetSearchPath, 37 AsyncReadMultiple.
constexpr size_t SlotGetSearchPath = 13, SlotAsyncReadMultiple = 37;

int GetSearchPathOf(void* fs, const char* pathId, bool packs, char* dest, int max)
{
    using Fn = int (*)(void*, const char*, bool, char*, int);
    return reinterpret_cast<Fn>((*static_cast<void***>(fs))[SlotGetSearchPath])(fs, pathId, packs, dest, max);
}

// FileAsyncRequest_t of the SDK (72 bytes on x64).
struct AsyncRequest
{
    const char* fileName;
    void* data;
    int offset;
    int bytes;
    void (*callback)(const AsyncRequest&, int, int);
    void* context;
    int priority;
    unsigned flags;
    const char* pathId;
    void* specificFile;
    void* (*alloc)(const char*, unsigned);
};
static_assert(sizeof(AsyncRequest) == 72, "FileAsyncRequest_t layout");

struct ReadTicket { prefetch::ReadDone done; void* ctx; };

void* AllocateForRead(const char*, unsigned bytes) { return malloc(bytes ? bytes : 1); }

void OnAsyncRead(const AsyncRequest& request, int bytes, int status)
{
    std::unique_ptr<ReadTicket> ticket(static_cast<ReadTicket*>(request.context));
    const bool ok = status == 0 && request.data && bytes >= 0;
    ticket->done(ticket->ctx, static_cast<const uint8_t*>(request.data), ok ? bytes : 0, ok);
    free(request.data);   // from AllocateForRead; null for a file that was not there
}

// One whole-file read of `path` in the GAME search paths, into a buffer of ours that is dropped after `done`.
bool ReadAsync(void* fs, const char* path, prefetch::ReadDone done, void* ctx)
{
    void* const InvalidHint = reinterpret_cast<void*>(0xFFFF);   // FS_INVALID_ASYNC_FILE
    using Fn = int (*)(void*, const AsyncRequest*, int, void*);
    auto* ticket = new ReadTicket{ done, ctx };
    AsyncRequest request{};
    request.fileName = path;
    request.callback = OnAsyncRead;
    request.context = ticket;
    request.pathId = "GAME";
    request.specificFile = InvalidHint;
    request.alloc = AllocateForRead;
    const int status = reinterpret_cast<Fn>((*static_cast<void***>(fs))[SlotAsyncReadMultiple])(fs, &request, 1, nullptr);
    if (status >= 0) return true;
    delete ticket;   // refused before queueing: no callback will come
    return false;
}

// ---- the graph's jobs ----------------------------------------------------------------------------

// The unpacked 'sprp' game lump (the static props), read from the file: no lump entry covers it.
void RunStaticProps(void*)
{
    State& s = S();
    uint32_t dirSize = 0;
    const auto dir = s.cache.Pinned(lightprep::LumpGame, dirSize);
    if (!dir || s.cache.Header().lumps[lightprep::LumpGame].uncompressedLength) return;   // a packed directory has packed offsets
    lightprep::GameLumpEntry entry;
    if (!lightprep::FindGameLump(dir.get(), dirSize, lightprep::GameLumpStaticProps, entry) || !entry.fileLength || entry.fileLength > (256u << 20)) return;
    auto raw = std::make_shared<uint8_t[]>(entry.fileLength);
    if (!s.cache.ReadRange(entry.fileOffset, entry.fileLength, raw.get())) return;
    if (!(entry.flags & 1))
    {
        s.staticProps = raw;
        s.staticPropsSize = entry.fileLength;
        return;
    }
    uint32_t actual = 0;
    if (entry.fileLength < 12) return;
    memcpy(&actual, raw.get() + 4, 4);
    if (!actual || actual > (256u << 20)) return;
    auto data = std::make_shared<uint8_t[]>(actual);
    if (!s.cache.Unpacker()(raw.get(), entry.fileLength, data.get(), actual)) return;
    s.staticProps = data;
    s.staticPropsSize = actual;
}

// The clusters the props touch and the world lights, as lightprep.h needs them.
void RunLightPlan(void*)
{
    State& s = S();
    if (!s.staticProps) return;
    const BspHeader& header = s.cache.Header();
    std::vector<std::shared_ptr<const uint8_t[]>> keep;
    auto lump = [&](int number, lightprep::Span& span)
    {
        auto bytes = s.cache.Pinned(number, span.size);
        span.data = bytes.get();
        if (bytes) keep.push_back(std::move(bytes));
        return span.data != nullptr;
    };
    lightprep::BspView view;
    view.leafVersion = header.lumps[lightprep::LumpLeafs].version;
    lightprep::Span lights;
    const int lightLump = header.lumps[lightprep::LumpWorldLightsHdr].fileLength ? lightprep::LumpWorldLightsHdr : lightprep::LumpWorldLights;
    if (!lump(lightprep::LumpPlanes, view.planes) || !lump(lightprep::LumpNodes, view.nodes) || !lump(lightprep::LumpLeafs, view.leafs) ||
        !lump(lightprep::LumpModels, view.models) || !lump(lightprep::LumpVisibility, view.visibility) || !lump(lightLump, lights) || !view.Valid())
        return;
    lightprep::StaticProps props;
    if (!lightprep::ParseStaticProps(s.staticProps.get(), s.staticPropsSize, props)) return;
    auto prepared = std::make_unique<lightprep::Prepared>();
    if (!prepared->Setup(view, std::move(keep), lights.data, lights.size, lightprep::ClustersOfProps(view, props), LightListBytes)) return;
    s.prepared = std::move(prepared);
}

void RunLightRows(void* ctx)
{
    State& s = S();
    if (s.prepared) s.prepared->Fill(static_cast<RowJob*>(ctx)->index, LightRowJobs);
}

const int* FindPrepared(const char* lights, int n, const uint8_t* vis, int& count)
{
    lightprep::Prepared* p = S().prepared.get();
    return p ? p->Find(lights, n, vis, count) : nullptr;
}

// Game node: the lists are complete; the entries may use them from here on.
void PublishLightLists(void*)
{
    State& s = S();
    if (!s.prepared) return;
    s.prepared->Publish();
    lightcache::g_prepared = FindPrepared;
}

// The names the BSP holds, handed to the prefetcher.
void RunPrefetch(void*)
{
    State& s = S();
    uint32_t dataSize = 0, tableSize = 0;
    const auto data = s.cache.Pinned(43, dataSize);
    const auto table = s.cache.Pinned(44, tableSize);
    prefetch::ConnectRenderer();
    auto prefetcher = std::make_unique<prefetch::Prefetcher>(*s.core, s.fs, ReadAsync);
    if (data && table) prefetcher->AddMaterials(prefetch::MaterialPaths(data.get(), dataSize, table.get(), tableSize));
    if (s.staticProps) prefetcher->AddModels(prefetch::ModelBases(s.staticProps.get(), s.staticPropsSize));
    prefetcher->Start();
    s.prefetcher = std::move(prefetcher);
}
}   // namespace

uint64_t SearchPathSignature(GetSearchPathFn read, void* fs, const char* pathId)
{
    constexpr int MaxBytes = 8 << 20;
    std::vector<char> text(4096);
    for (;;)
    {
        const int needed = read(fs, pathId, true, text.data(), static_cast<int>(text.size()));
        if (needed <= 0) return 0;
        if (static_cast<size_t>(needed) < text.size()) break;    // length + 1 fits with its terminator
        if (needed >= MaxBytes) return 0;
        text.resize(static_cast<size_t>(needed) + 1);
    }
    uint64_t hash = 0xcbf29ce484222325ull;
    for (const char* c = text.data(); *c; c++) hash = (hash ^ static_cast<unsigned char>(*c)) * 0x100000001b3ull;
    return hash ? hash : 1;
}

const char* Install(unsigned char* engine, const G64Core& core, bool (*onGameThread)(), const wchar_t* mapsDir)
{
    State& s = S();
    if (s.patched) return "already installed";
    if (const char* why = CheckEngine(engine)) return why;
    if (engine[RvaLoading]) return "a load is running: the lump read is not patched under it";
    s.engine = engine;
    s.core = &core;
    s.onGameThread = onGameThread;
    wcscpy_s(s.mapsDir, mapsDir);
    // The file system is optional: without it the lump prefetch still works, the material pass and the file prefetch do not.
    if (HMODULE fsModule = GetModuleHandleW(L"filesystem_stdio.dll"))
        if (auto create = reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(fsModule, "CreateInterface")))
            s.fs = create("VFileSystem022", nullptr);
    if (!PatchGetLump(s)) return "could not patch the lump read";
    return nullptr;
}

void Remove()
{
    State& s = S();
    if (!s.patched) return;
    if (s.onGameThread()) OnEnd(false);
    DWORD old;
    unsigned char* entry = s.engine + RvaGetLump;
    if (VirtualProtect(entry, DisplacedBytes, PAGE_EXECUTE_READWRITE, &old))
    {
        memcpy(entry, s.entryBytes, DisplacedBytes);
        VirtualProtect(entry, DisplacedBytes, old, &old);
        FlushInstructionCache(GetCurrentProcess(), entry, DisplacedBytes);
    }
    s.patched = false;
}

void OnMap(const char* mapName)
{
    State& s = S();
    if (!s.patched || s.mapActive || !mapName || !*mapName) return;

    // The search paths as Map_LoadModel will see them: read before anything else of the load.
    s.pathsAtMap = s.fs ? SearchPathSignature(GetSearchPathOf, s.fs, "GAME") : 0;
    s.pathsKnown = s.pathsAtMap != 0;
    s.slow.clear();
    lightcache::g_calls = lightcache::g_ticks = lightcache::g_preparedHits = 0;
    lightcache::g_timed = true;

    wchar_t name[128];
    if (MultiByteToWideChar(CP_UTF8, 0, mapName, -1, name, 128) <= 0) return;
    g_bspPath = std::wstring(s.mapsDir) + name + L".bsp";
    if (GetFileAttributesW(g_bspPath.c_str()) == INVALID_FILE_ATTRIBUTES) return;   // packed in an addon: the engine reads it

    s.prepared.reset();
    s.prefetcher.reset();
    s.staticProps.reset();
    s.cache.Begin(const_cast<wchar_t*>(g_bspPath.c_str()), ReadBspRange, UnpackLzmaLump, PinnedLumps);
    s.graph = std::make_unique<Graph>(*s.core, s.onGameThread, Graph::Clock{ NowMs });

    size_t count;
    const int* order = PrefetchOrder(count);
    g_headerJob = { &s.cache };
    g_fetchJobs.assign(count, {});
    const NodeId header = s.graph->Add("bsp header", Where::Worker, 1.0f, RunHeader, &g_headerJob);
    NodeId fetched[LumpCount]{};
    for (size_t i = 0; i < count; i++)
    {
        g_fetchJobs[i] = { &s.cache, order[i] };
        fetched[order[i]] = s.graph->Add("bsp lump", Where::Worker, 1.0f, RunFetch, &g_fetchJobs[i]);
        s.graph->After(fetched[order[i]], header);
    }

    // The static props, then the lighting pre-pass (workers) and its publication (the game thread).
    const NodeId props = s.graph->Add("static props", Where::Worker, 1.0f, RunStaticProps, nullptr);
    s.graph->After(props, fetched[lightprep::LumpGame]);
    const NodeId plan = s.graph->Add("lighting plan", Where::Worker, 2.0f, RunLightPlan, nullptr);
    for (int lump : { lightprep::LumpPlanes, lightprep::LumpNodes, lightprep::LumpLeafs, lightprep::LumpModels, lightprep::LumpVisibility,
                      lightprep::LumpWorldLights, lightprep::LumpWorldLightsHdr })
        s.graph->After(plan, fetched[lump]);
    s.graph->After(plan, props);
    const NodeId publish = s.graph->Add("lighting lists published", Where::Game, 1.0f, PublishLightLists, nullptr);
    for (uint32_t i = 0; i < LightRowJobs; i++)
    {
        g_rowJobs[i] = { i };
        const NodeId rows = s.graph->Add("lighting rows", Where::Worker, 2.0f, RunLightRows, &g_rowJobs[i]);
        s.graph->After(rows, plan);
        s.graph->After(publish, rows);
    }
    // The prefetch of the files the lumps name.
    if (s.fs)
    {
        const NodeId names = s.graph->Add("prefetch", Where::Worker, 1.0f, RunPrefetch, nullptr);
        s.graph->After(names, props);
        s.graph->After(names, fetched[43]);
        s.graph->After(names, fetched[44]);
    }
    s.startMs = NowMs();
    s.graph->Start();
    s.mapActive = true;
}

bool SearchPathsUnchanged()
{
    State& s = S();
    if (!s.pathsKnown || !s.fs) return false;
    const uint64_t now = SearchPathSignature(GetSearchPathOf, s.fs, "GAME");
    const bool same = now == s.pathsAtMap;
    if (s.core->Log)
        s.core->Log("engine load: search paths %s since the map load: materials are %s", same ? "unchanged" : (now ? "changed" : "unreadable"),
                    same ? "kept, the reload only adds what is missing" : "unloaded and reloaded as the engine does");
    return same;
}

void OnStep(const char* name, double ms)
{
    State& s = S();
    if (!lightcache::g_timed.load(std::memory_order_relaxed) || ms < 200.0 || s.slow.size() >= 24) return;
    State::SlowStep step{};
    strncpy_s(step.name, name, _TRUNCATE);
    step.ms = ms;
    s.slow.push_back(step);
}

void OnEnd(bool complete)
{
    State& s = S();
    const bool wasTimed = lightcache::g_timed.exchange(false);
    s.pathsKnown = false;
    if (s.journey) { s.journey->Complete(s.journeyEnd); }
    if (!s.mapActive)
    {
        if (wasTimed && s.core && s.core->Log && lightcache::g_calls)
            s.core->Log("engine load: lighting entries (no map prefetch): %llu entries, %.0f ms",
                        static_cast<unsigned long long>(lightcache::g_calls.load()), lightcache::g_ticks.load() * 1000.0 / TickRate());
        return;
    }
    s.mapActive = false;
    s.graph->Cancel();
    s.graph->Drain();
    lightcache::g_prepared = nullptr;
    const auto log = s.core->Log;
    if (log)
    {
        log("engine load: %s, %u lumps read ahead, %u served from memory, %u not ready or different, graph %.0f%% in %.0f ms", complete ? "finished" : "abandoned",
            s.cache.Fetched(), s.cache.Served(), s.cache.Missed(), s.graph->Progress() * 100.0f, NowMs() - s.startMs);
        const double entryMs = lightcache::g_ticks.load() * 1000.0 / TickRate();
        if (s.prepared && s.prepared->Ready())
            log("engine load: lighting: %llu entries walked their lights in %.0f ms, %llu of them from %zu prepared lists (%.1f MB), %llu rows were not prepared%s",
                static_cast<unsigned long long>(lightcache::g_calls.load()), entryMs, static_cast<unsigned long long>(s.prepared->Hits()), s.prepared->Lists(),
                s.prepared->Bytes() / 1048576.0, static_cast<unsigned long long>(s.prepared->Misses()),
                s.prepared->Rejected() ? "; the engine's lights differ from the lump's, so none was used" : "");
        else
            log("engine load: lighting: %llu entries walked their lights in %.0f ms; no lists were prepared", static_cast<unsigned long long>(lightcache::g_calls.load()), entryMs);
        for (const auto& step : s.slow) log("engine load: step %.0f ms: %s", step.ms, step.name);
    }
    if (s.prefetcher)
    {
        s.prefetcher->Cancel();
        const bool idle = s.prefetcher->WaitIdle(3000);
        const prefetch::Stats st = s.prefetcher->Snapshot();
        if (log)
            log("engine load: prefetch: %u files asked for (%u not there), %.0f MB read, %u textures found in materials, %u names taken by the datacache or renderer%s", st.issued,
                st.missing, st.bytes / 1048576.0, st.textures, st.taken, idle ? "" : "; reads still running, kept");
        if (!idle) (void)s.prefetcher.release();   // a read in flight still calls into it
        else s.prefetcher.reset();
    }
    s.graph.reset();
    s.cache.Clear();
    // Nothing asks for the lists any more (g_prepared is null and is read on the game thread only): the lists and
    // the pinned lumps they keep go now, not with the next map.
    s.prepared.reset();
    s.staticProps.reset();
    s.staticPropsSize = 0;
}

void Pump()
{
    State& s = S();
    if (s.mapActive) s.graph->Pump(1.0);
}

float Progress()
{
    State& s = S();
    return s.mapActive ? s.graph->Progress() : 0.0f;
}

// ---- the load's steps and the bar ------------------------------------------------------------------

void JourneyPlan(const uint64_t* keys, const float* endMs, size_t count, float totalMs)
{
    State& s = S();
    if (!s.patched) return;
    if (!s.journey) s.journey = std::make_unique<Journey>(*s.core, s.onGameThread, Graph::Clock{ NowMs });
    s.journey->Plan(keys, endMs, count, totalMs);
}

void JourneyReached(uint64_t key, double loadMs)
{
    State& s = S();
    s.journeyEnd = loadMs;
    if (s.journey) s.journey->Reached(key, loadMs);
}

float JourneyProgress(double loadMs)
{
    State& s = S();
    s.journeyEnd = loadMs;
    return s.journey ? s.journey->Progress(loadMs) : 0.0f;
}
}
