// Our own map and server load: see load.h and docs/engine-load.md.
#include "load.h"
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include "LzmaDec.h"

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
    for (auto& n : nodes_)
        if (n->waiting.load(std::memory_order_relaxed) == 0) Ready(*n);
}

void Graph::Ready(Node& n)
{
    if (n.where == Where::Worker)
    {
        core_.Submit(&Graph::RunWorker, &n, n.priority, &submitted_);
        return;
    }
    std::lock_guard<std::mutex> lock(readyLock_);
    readyGame_.push_back(&n);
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
        n.fn(n.ctx);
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

// ---- BSP lumps ---------------------------------------------------------------------------------

void LumpCache::Begin(void* source, ReadFn read, UnpackFn unpack)
{
    Clear();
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

    const bool packed = info.uncompressedLength != 0;
    const uint32_t size = packed ? info.uncompressedLength : info.fileLength;
    if (size > limits_.lumpBytes || held_.load(std::memory_order_relaxed) + size > limits_.totalBytes)
    {
        slot.state.store(Skipped, std::memory_order_release);
        return;
    }

    auto raw = std::make_unique<uint8_t[]>(info.fileLength);
    if (!read_(source_, info.fileOffset, info.fileLength, raw.get())) return;
    if (packed)
    {
        auto data = std::make_unique<uint8_t[]>(size);
        if (!unpack_(raw.get(), info.fileLength, data.get(), size)) return;
        slot.data = std::move(data);
    }
    else
    {
        slot.data = std::move(raw);
    }
    slot.size = size;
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

void LumpCache::Clear()
{
    for (Slot& slot : slots_)
    {
        slot.data.reset();
        slot.size = 0;
        slot.state.store(Empty, std::memory_order_relaxed);
    }
    held_.store(0, std::memory_order_relaxed);
}

// ---- the engine layer --------------------------------------------------------------------------

namespace
{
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
const int PrefetchLumps[] = { 3, 12, 13, 1, 9, 2, 6, 8, 53, 37, 39, 7, 58, 30, 31, 10, 16, 5, 36, 42, 41, 21, 20, 15, 54, 46, 14 };

bool Matches(const unsigned char* at, const unsigned char* expected, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (expected[i] && at[i] != expected[i]) return false;
    return true;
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

    LumpCache cache;
    std::unique_ptr<Graph> graph;
    HANDLE file = INVALID_HANDLE_VALUE;
    bool mapActive = false;
    double startMs = 0;
};

State& S()
{
    static State s;
    return s;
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

void* ByteSize(size_t n) { return reinterpret_cast<void* (*)(size_t)>(S().engine + RvaAlloc)(n); }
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
    if (!Matches(image + RvaGetLump, GetLumpCode, sizeof GetLumpCode)) return "the lump read differs from the known build (or is already patched)";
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
        const auto fileOverride = *reinterpret_cast<const uint64_t*>(s.engine + RvaLumpOverride + lump * LumpOverrideStride);
        const auto& engineLump = *reinterpret_cast<const LumpInfo*>(s.engine + RvaLumpTable + lump * LumpTableStride);
        if (!fileOverride && engineLump.fileLength && s.cache.Serve(*out, static_cast<int>(lump), engineLump, ByteSize)) return out;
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

void RunHeader(void* ctx) { static_cast<HeaderJob*>(ctx)->cache->ReadHeader(); }
void RunFetch(void* ctx) { auto* job = static_cast<FetchJob*>(ctx); job->cache->Fetch(job->lump); }

std::vector<FetchJob> g_fetchJobs;
HeaderJob g_headerJob;
std::wstring g_bspPath;
}   // namespace

const char* Install(unsigned char* engine, const G64Core& core, bool (*onGameThread)(), const wchar_t* mapsDir)
{
    State& s = S();
    if (s.patched) return "already installed";
    if (const char* why = CheckEngine(engine)) return why;
    s.engine = engine;
    s.core = &core;
    s.onGameThread = onGameThread;
    wcscpy_s(s.mapsDir, mapsDir);
    if (!PatchGetLump(s)) return "could not patch the lump read";
    return nullptr;
}

void Remove()
{
    State& s = S();
    if (!s.patched) return;
    OnEnd(false);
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

    wchar_t name[128];
    if (MultiByteToWideChar(CP_UTF8, 0, mapName, -1, name, 128) <= 0) return;
    g_bspPath = std::wstring(s.mapsDir) + name + L".bsp";
    if (GetFileAttributesW(g_bspPath.c_str()) == INVALID_FILE_ATTRIBUTES) return;   // packed in an addon: the engine reads it

    s.cache.Begin(const_cast<wchar_t*>(g_bspPath.c_str()), ReadBspRange, UnpackLzmaLump);
    s.graph = std::make_unique<Graph>(*s.core, s.onGameThread, Graph::Clock{ NowMs });

    size_t count;
    const int* order = PrefetchOrder(count);
    g_headerJob = { &s.cache };
    g_fetchJobs.assign(count, {});
    const NodeId header = s.graph->Add("bsp header", Where::Worker, 1.0f, RunHeader, &g_headerJob);
    for (size_t i = 0; i < count; i++)
    {
        g_fetchJobs[i] = { &s.cache, order[i] };
        s.graph->After(s.graph->Add("bsp lump", Where::Worker, 1.0f, RunFetch, &g_fetchJobs[i]), header);
    }
    s.startMs = NowMs();
    s.graph->Start();
    s.mapActive = true;
}

void OnEnd(bool complete)
{
    State& s = S();
    if (!s.mapActive) return;
    s.mapActive = false;
    s.graph->Cancel();
    s.graph->Drain();
    if (s.core->Log)
        s.core->Log("engine load: %s, %u lumps read ahead, %u served from memory, %u not ready or different, graph %.0f%% in %.0f ms", complete ? "finished" : "abandoned",
                    s.cache.Fetched(), s.cache.Served(), s.cache.Missed(), s.graph->Progress() * 100.0f, NowMs() - s.startMs);
    s.graph.reset();
    s.cache.Clear();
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
}
