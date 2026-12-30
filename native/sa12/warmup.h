// Shader and pipeline warm-up of the D3D12 shader API (shaderapi_warmup): the pipelines a map
// will draw with are made while it loads, by worker threads, and the first frame in the map
// waits a few seconds at most for what is left. Included by shaderapi12.cpp after draw.h.
//
// What to make ahead comes from three places:
//  - the use record (warmup.use in the shader cache folder): every pipeline a session drew with,
//    as the plain values it is made from (PipelineUse, shader files by name), with the maps it
//    was drawn on and the last session that drew it. When the map's name is known, early in the
//    load, the pipelines recorded for it are queued;
//  - the snapshots taken while materials precache: a snapshot is queued with the dynamic combos,
//    vertex formats, topologies and targets that the same shader pair was drawn with before (the
//    same static combos count most). The full set of dynamic combos of a shader runs into the
//    thousands; the drawn ones are a handful;
//  - pipelines recorded on other maps, last and at low priority.
// The instanced variants of static props' pipelines (docs/instanced-props.md) are recorded and made like the others, but only for the
// maps and passes they were drawn on: nothing is guessed from them, as their props are drawn one by one until they are there.
// And when the scene's multisampling changes (PrepareSamples), the scene pipelines of this session for
// the new sample count, before the switch is made.
//
// Pipelines are kept between sessions in an ID3D12PipelineLibrary, one file per adapter, driver
// version, TranslatorVersion and WarmFormatVersion (they are the file's name and its header). The
// file has a checksum of its own; a file that does not match, or that the driver refuses, is
// deleted and a new library started. Two snapshots that differ only in what a pipeline does not
// hold (fog, sampler bits) share one pipeline here: they are keyed by shader bytecode and state.
// The file is the library's whole content, so it is written seldom: when a map's background part
// is done, each time LibrarySaveAfter more pipelines were stored in the map, and when the device
// goes. It is written beside the old file and replaces it when complete.
//
// The moment: CMaterialSystem::BeginFrame reaches IShaderAPI::BeginFrame (slot 161) before
// anything of a frame is drawn. There the engine is asked, through its own exported client
// interface (VEngineClient015: IsInGame, IsDrawingLoadingImage, GetLevelName; the three methods
// are checked by their code before the first call), whether the map is loaded and the loading
// plaque gone. The first frame where both hold is the first in-map frame, after
// CL_FullyConnected: the wait is there. Nothing is hooked.
//
// A pipeline a draw needs and nobody made yet goes to the front of the queue; the draw waits for
// it at most what is left of the frame's 2 ms (Renderer::PipelineBudgetMs), then is skipped until
// it is ready, as draws whose shader is compiling are. A pipeline a worker could not make is made
// by the draw, as without the warm-up, so its error is reported the same way.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "enginestate.h"

namespace sa12
{
// Bump when PipelineUse, the root signature or how a pipeline is described changes.
constexpr uint32_t WarmFormatVersion = 2;

inline bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& out)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER n{};
    bool ok = GetFileSizeEx(h, &n) && n.QuadPart > 0 && n.QuadPart < (1ll << 30);
    if (ok)
    {
        out.resize(size_t(n.QuadPart));
        DWORD got = 0;
        ok = ReadFile(h, out.data(), DWORD(out.size()), &got, nullptr) && got == out.size();
    }
    CloseHandle(h);
    return ok;
}
// Written beside the file, then renamed over it: a reader sees the whole file or none.
inline bool WriteWholeFile(const std::wstring& path, const std::vector<uint8_t>& b)
{
    wchar_t sfx[24]; swprintf_s(sfx, L".%lu.tmp", GetCurrentProcessId());
    std::wstring tmp = path + sfx;
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(h, b.data(), DWORD(b.size()), &put, nullptr) && put == b.size();
    CloseHandle(h);
    if (ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    DeleteFileW(tmp.c_str());
    return false;
}

// ---------------------------------------------------------------- the pipeline library

struct AdapterId { uint32_t vendor = 0, device = 0, subsys = 0, revision = 0; int64_t driver = 0; };

struct PipelineName
{
    uint64_t a = 0, b = 0;
    bool operator==(const PipelineName& o) const { return a == o.a && b == o.b; }
};
struct PipelineNameHash { size_t operator()(const PipelineName& n) const { return size_t(n.a); } };

class PipelineLibrary
{
public:
    void (*log)(const char*, ...) = nullptr;
    uint64_t rejected = 0;              // files refused since the process started
    static constexpr size_t MaxBytes = 400u << 20;

    void Open(ID3D12Device* d, const std::wstring& dir, const AdapterId& id)
    {
        Close();
        adapter = id;
        if (dir.empty() || FAILED(d->QueryInterface(IID_PPV_ARGS(&dev)))) return;
        D3D12_FEATURE_DATA_SHADER_CACHE fc{};
        if (FAILED(d->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE, &fc, sizeof fc)) || !(fc.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_LIBRARY))
        {
            if (log) log("shaderapi12: the driver has no pipeline library: pipelines are made again each session");
            return;
        }
        wchar_t card[64], name[128];
        swprintf_s(card, L"pipelines-%04x-%04x-%08x-", adapter.vendor, adapter.device, adapter.subsys);
        swprintf_s(name, L"%s%llx-%u.%u.lib", card, (unsigned long long)adapter.driver, TranslatorVersion, WarmFormatVersion);
        path = dir + name;
        // libraries of this card for another driver or converter version are of no use any more, nor is a file a killed process was
        // still writing (one a running process writes is open and stays)
        std::vector<std::wstring> old;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + card + L"*.lib*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            do if (_wcsicmp(fd.cFileName, name)) old.push_back(fd.cFileName);
            while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        for (auto& o : old)
            if (DeleteFileW((dir + o).c_str()) && log) log("shaderapi12: pipeline library file %ls deleted (other driver or converter version, or left unfinished)", o.c_str());
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            if (const char* why = Read())
            {
                rejected++;
                lib.Reset(); names.clear(); blob.clear();
                DeleteFileW(path.c_str());
                if (log) log("shaderapi12: pipeline library refused (%s): deleted, a new one is made", why);
            }
        }
        if (!lib && FAILED(dev->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib)))) lib.Reset();
    }
    void Close() { lib.Reset(); dev.Reset(); names.clear(); blob.clear(); path.clear(); dirty = 0; }

    size_t Count() { std::lock_guard<std::mutex> g(m); return names.size(); }
    // Pipelines stored since the last save.
    uint64_t Unsaved() const { return dirty; }

    // No two threads may load the same name at once (the caller makes each name once).
    bool Load(const PipelineName& n, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, ComPtr<ID3D12PipelineState>& out)
    {
        if (!lib) return false;
        { std::lock_guard<std::mutex> g(m); if (!names.count(n)) return false; }
        wchar_t w[40]; Wide(n, w);
        HRESULT hr = lib->LoadGraphicsPipeline(w, &d, IID_PPV_ARGS(&out));
        if (FAILED(hr) && !loadFailed.exchange(true) && log) log("shaderapi12: a pipeline in the library was not loaded (0x%08x): made again", unsigned(hr));
        return SUCCEEDED(hr);
    }
    void Store(const PipelineName& n, ID3D12PipelineState* p)
    {
        if (!lib) return;
        std::shared_lock<std::shared_mutex> s(saving);
        { std::lock_guard<std::mutex> g(m); if (!names.insert(n).second) return; }
        wchar_t w[40]; Wide(n, w);
        if (SUCCEEDED(lib->StorePipeline(w, p))) dirty++;
        else { std::lock_guard<std::mutex> g(m); names.erase(n); }
    }
    // Writes the library when pipelines were stored since the last save. The file is the library's whole content, so the caller saves
    // seldom. Loads go on meanwhile: they share only the lock the names are copied under. Stores wait until the content is copied; no
    // draw waits for a store. The file is written beside the old one and takes its place when complete (WriteWholeFile).
    bool Save()
    {
        if (!lib || !dirty) return true;
        const ULONGLONG began = GetTickCount64();
        std::vector<uint8_t> b;
        size_t pipelines = 0;
        {
            std::unique_lock<std::shared_mutex> s(saving);
            size_t size = lib->GetSerializedSize();
            dirty = 0;
            if (!size || size > MaxBytes)
            {
                // grown past its limit (pipelines of shaders long gone): the next session starts over
                DeleteFileW(path.c_str());
                if (log) log("shaderapi12: pipeline library of %zu MB not kept: started over next session", size >> 20);
                return false;
            }
            std::vector<PipelineName> stored;
            { std::lock_guard<std::mutex> g(m); stored.assign(names.begin(), names.end()); }
            size_t at = sizeof(Header) + stored.size() * sizeof(PipelineName);
            b.resize(at + size);
            Header hd = Expected();
            hd.names = uint32_t(stored.size()); hd.bytes = size;
            memcpy(b.data(), &hd, sizeof hd);
            memcpy(b.data() + sizeof hd, stored.data(), stored.size() * sizeof(PipelineName));
            if (FAILED(lib->Serialize(b.data() + at, size))) return false;
            pipelines = stored.size();
        }
        uint64_t sum = Renderer::HashBytes(b.data() + sizeof(Header), b.size() - sizeof(Header));
        memcpy(b.data() + offsetof(Header, sum), &sum, sizeof sum);
        const bool written = WriteWholeFile(path, b);
        if (log)
            log("shaderapi12: pipeline library %s: %zu pipelines, %zu MB, %llu ms", written ? "written" : "not written", pipelines, b.size() >> 20,
                (unsigned long long)(GetTickCount64() - began));
        return written;
    }

private:
    struct Header { uint32_t magic, format, translator, names; AdapterId id; uint64_t bytes, sum; };
    static constexpr uint32_t Magic = 0x4C503231;     // "12PL"
    ComPtr<ID3D12Device1> dev;
    ComPtr<ID3D12PipelineLibrary> lib;
    std::vector<uint8_t> blob;          // the library reads from it as long as it lives
    std::unordered_set<PipelineName, PipelineNameHash> names;
    std::mutex m;
    std::shared_mutex saving;           // stores share it; serializing needs the library to keep its size
    std::atomic<uint64_t> dirty{ 0 };
    std::atomic<bool> loadFailed{ false };      // logged once
    std::wstring path;
    AdapterId adapter;

    static void Wide(const PipelineName& n, wchar_t (&w)[40]) { swprintf_s(w, L"%016llx%016llx", (unsigned long long)n.a, (unsigned long long)n.b); }
    Header Expected() const { Header h{}; h.magic = Magic; h.format = WarmFormatVersion; h.translator = TranslatorVersion; h.id = adapter; return h; }
    const char* Read()
    {
        if (!ReadWholeFile(path, blob) || blob.size() < sizeof(Header)) return "unreadable or short";
        Header h; memcpy(&h, blob.data(), sizeof h);
        Header e = Expected();
        if (h.magic != e.magic) return "not a pipeline library";
        if (h.format != e.format || h.translator != e.translator) return "another converter version";
        if (memcmp(&h.id, &e.id, sizeof h.id)) return "another graphics card or driver";
        uint64_t at = sizeof h + uint64_t(h.names) * sizeof(PipelineName);
        if (h.bytes > blob.size() || at + h.bytes != blob.size()) return "cut short";
        if (Renderer::HashBytes(blob.data() + sizeof h, blob.size() - sizeof h) != h.sum) return "checksum differs";
        HRESULT hr = dev->CreatePipelineLibrary(blob.data() + at, size_t(h.bytes), IID_PPV_ARGS(&lib));
        if (hr == D3D12_ERROR_DRIVER_VERSION_MISMATCH) return "the driver says it was made by another version";
        if (hr == D3D12_ERROR_ADAPTER_NOT_FOUND) return "the driver says it was made on another card";
        if (FAILED(hr)) return "the driver refused it";
        for (uint32_t i = 0; i < h.names; i++)
        {
            PipelineName n; memcpy(&n, blob.data() + sizeof h + size_t(i) * sizeof n, sizeof n);
            names.insert(n);
        }
        return nullptr;
    }
};

// ---------------------------------------------------------------- the warm-up

class Warmup final : public PipelineSource
{
public:
    // Urgent: a draw waits; Recorded: drawn on this map before; Likely: a snapshot of this load
    // with the combos its shaders are usually drawn with; Rest: less likely, and other maps'.
    enum Class : uint8_t { Urgent, Recorded, Likely, Rest, Classes };
    static constexpr size_t LikelyPerSnapshot = 4, GuessesPerSnapshot = 8, RestMax = 1500, KeepMax = 8000;
    // Pipelines made in a map after its background part that are worth writing the library for: what a killed game loses at most.
    static constexpr uint64_t LibrarySaveAfter = 256;

    void (*log)(const char*, ...) = nullptr;
    int capMs = 4000;                   // the wait at the end of loading: under the 5 s after which Windows calls a window hung
    EngineState engine;
    PipelineLibrary library;
    struct Counters
    {
        std::atomic<uint64_t> made{ 0 }, loaded{ 0 }, shared{ 0 }, failed{ 0 };    // created; from the library; same pipeline as another's; not made
        std::atomic<uint64_t> urgent{ 0 };                                          // asked for by a draw
        std::atomic<uint64_t> makeUs{ 0 }, loadUs{ 0 };                             // time, summed over the threads
    } count;
    // the last wait at the end of loading
    struct Wait { double ms = 0; uint64_t left = 0, waits = 0; } last;

    Warmup(ShaderManager& s, SnapshotTable& n) : shaders(s), names(n) {}
    ~Warmup() { Stop(false); }
    Warmup(const Warmup&) = delete;
    Warmup& operator=(const Warmup&) = delete;

    // cacheDir ends with a backslash.
    void Start(ID3D12Device* d, ID3D12RootSignature* r, HWND w, const AdapterId& id, const std::wstring& cacheDir)
    {
        Stop(true);
        dev = d; root = r; window = w; adapter = id; dir = cacheDir;
        library.log = log; engine.log = log;
        shaders.loadPrefetched = true;
        if (!recordRead) { recordRead = true; ReadRecord(); }
        {
            std::lock_guard<std::mutex> g(m);
            stop = false; libraryOpen = opening = inGame = held = false;
            samplesFrom = samplesTo = 0; samplesBatch.clear();
            epoch++;
            SetMap("");
        }
        unsigned n = std::thread::hardware_concurrency();
        n = n > 2 ? n - 1 : 2;
        for (unsigned i = 0; i < n; i++) workers.emplace_back([this, i] { Worker(int(i)); });
    }

    // Ends the workers and drops the pipelines (the device goes away). save: the record and the
    // library are written; not at process exit, where the threads are gone already.
    void Stop(bool save)
    {
        if (workers.empty()) return;
        {
            // at process exit a thread may have died holding the lock
            std::unique_lock<std::mutex> g(m, std::defer_lock);
            for (int i = 0; i < 200 && !g.try_lock(); i++) Sleep(5);
            stop = true;
        }
        work.notify_all(); done.notify_all(); madeDone.notify_all();
        for (auto& t : workers)
        {
            if (!t.joinable()) continue;
            if (WaitForSingleObject(static_cast<HANDLE>(t.native_handle()), 10000) == WAIT_OBJECT_0) t.join();
            else t.detach();
        }
        workers.clear();
        if (!save) return;
        Save();
        for (auto& q : queue) q.clear();
        for (auto& o : outstanding) o = 0;
        guesses.clear();
        for (auto& r : records) { r.second->state = Idle; r.second->pso.Reset(); }
        byKey.clear(); made.clear(); fixedFunction.clear();
        library.Close();
        dev.Reset(); root.Reset(); instancedRoot.Reset();
    }
    bool Running() const { return !workers.empty(); }
    // Null while no device draws instanced props: their pipelines are not made then.
    void SetInstancedRoot(ID3D12RootSignature* r) { std::lock_guard<std::mutex> g(m); instancedRoot = r; }

    // The use record and the library, if they changed.
    void Save()
    {
        SaveRecord();
        std::lock_guard<std::mutex> s(saveLock);
        library.Save();
    }

    // ---- from the game: the start of a frame, before anything is drawn. True when it waited.
    bool FrameStart()
    {
        if (!Running()) return false;
        bool wait = false;
        Poll(&wait);
        if (wait) Hold();
        return wait;
    }
    // A snapshot was taken: its pipelines with the combos its shaders are usually drawn with.
    void Snapshotted(const Snapshot& t)
    {
        if (!Running() || !t.UsesShaders()) return;
        Poll(nullptr);                     // the map's name is known before its materials load
        auto s = std::make_shared<Snap>();
        s->s = t; s->s.alphaRef = 0; s->s.stencilRef = 0;
        // a pass without stencil as it is drawn (ShaderApi::ApplyDynamicState)
        if (!t.stencil)
        {
            s->s.stencilFunc = SHADER_STENCILFUNC_ALWAYS; s->s.stencilPass = s->s.stencilFail = s->s.stencilZFail = SHADER_STENCILOP_KEEP;
            s->s.stencilMask = s->s.stencilWriteMask = 0xFF;
        }
        uint64_t h = Renderer::HashBytes(&s->s, sizeof s->s);
        bool all;
        {
            std::lock_guard<std::mutex> g(m);
            if (!snapSeen.insert(h).second) return;
            guesses.push_back(std::move(s));
            outstanding[Likely]++;         // until it is worked out
            all = inGame;                  // then not every worker takes it
        }
        if (all) work.notify_all(); else work.notify_one();
    }

    // ---- PipelineSource (the drawing thread)
    Answer Find(uint64_t key, const PipelineUse& use, double maxWaitMs, ComPtr<ID3D12PipelineState>& out) override
    {
        std::unique_lock<std::mutex> g(m);
        Record* r = nullptr;
        if (auto it = byKey.find(key); it != byKey.end()) r = it->second;
        else
        {
            r = FindOrAdd(use);
            const Class c = IsInstanced(use) ? Likely : Urgent;     // a prop's draw does not wait for its instanced variant
            if (r->state == Idle || (r->state == Queued && r->cls > c))
            {
                if (c == Urgent) count.urgent++;
                Enqueue(r, c);
                if (c == Urgent) work.notify_one(); else work.notify_all();     // any worker takes an urgent one
            }
            if (maxWaitMs > 1000) done.wait(g, [&] { return r->state == Done || stop; });      // offline tests
            else if (maxWaitMs > 0)
            {
                // a timed wait can last a whole timer tick (up to 15.6 ms) longer than asked: polled
                LARGE_INTEGER t, fq; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t);
                int64_t end = t.QuadPart + int64_t(maxWaitMs * double(fq.QuadPart) / 1000.0);
                while (r->state != Done && !stop && t.QuadPart < end)
                {
                    // spinning, not yielding: a yielded processor may go to a compile for a whole time slice
                    g.unlock();
                    for (int i = 0; i < 200; i++) YieldProcessor();
                    QueryPerformanceCounter(&t);
                    g.lock();
                }
            }
            if (r->state != Done) return stop ? MakeIt : Pending;
        }
        if (!r->pso || r->key != key) return MakeIt;
        out = r->pso;
        return Ready;
    }
    void Used(const PipelineUse& use) override
    {
        std::lock_guard<std::mutex> g(m);
        Record* r = FindOrAdd(use);
        bool first = r->sessions == 0;
        if (r->last != session) { r->last = session; r->sessions++; }
        if (std::find(r->maps.begin(), r->maps.end(), map) == r->maps.end()) r->maps.push_back(map);
        recordDirty = true;
        if (first && Teaches(use)) Learn(r);
    }
    bool PrepareSamples(UINT from, UINT to, DXGI_FORMAT depthFormat) override
    {
        std::lock_guard<std::mutex> g(m);
        if (stop) return true;
        if (from != samplesFrom || to != samplesTo)
        {
            samplesFrom = from; samplesTo = to;
            samplesBatch.clear();
            std::vector<PipelineUse> uses;
            for (auto& e : records)
            {
                const Record& r = *e.second;
                const PipelineUse& u = r.use;
                const auto colour = DXGI_FORMAT(u.rtf[0]);
                if (r.last == session && r.sessions && TargetSamples(u.targets) == from && TargetCount(u.targets) == 1 && DXGI_FORMAT(u.dsf) == depthFormat &&
                    (colour == DXGI_FORMAT_B8G8R8A8_UNORM || colour == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB))
                    uses.push_back(u);
            }
            for (PipelineUse& u : uses)          // added after the walk: FindOrAdd may grow the map
            {
                u.targets = PackTargets(TargetCount(u.targets), to);
                Record* r = FindOrAdd(u);
                Enqueue(r, Recorded);
                samplesBatch.push_back(r);
            }
            if (log) log("shaderapi12: warm-up: %zu scene pipelines made for %u samples ahead of the switch from %u", uses.size(), to, from);
            work.notify_all();
        }
        for (const Record* r : samplesBatch)
            if (r->state != Done) return false;
        return true;
    }
    std::shared_ptr<FfPair> FixedFunction(uint64_t key, const Snapshot& s, const ff::Variant& v) override
    {
        std::shared_ptr<FfEntry> e;
        {
            std::lock_guard<std::mutex> g(m);
            auto& p = fixedFunction[key];
            if (!p) p = std::make_shared<FfEntry>();
            e = p;
        }
        std::call_once(e->once, [&] { Renderer::MakeFixedFunction(e->pair, s, v, shaders); });
        return std::shared_ptr<FfPair>(e, &e->pair);
    }

    // ---- numbers
    uint64_t Outstanding() { std::lock_guard<std::mutex> g(m); uint64_t n = 0; for (auto o : outstanding) n += o; return n; }
    size_t RecordCount() { std::lock_guard<std::mutex> g(m); size_t n = 0; for (auto& r : records) n += r.second->sessions > 0; return n; }

private:
    enum : uint8_t { Idle, Queued, Making, Done };
    struct Record
    {
        PipelineUse use;                          // shader names as this session's ids
        std::string vs, ps;
        uint32_t sessions = 0, last = 0;          // sessions that drew with it (0: a guess), the last one
        std::vector<uint16_t> maps;
        uint8_t state = Idle, cls = Rest;
        uint64_t key = 0;
        ComPtr<ID3D12PipelineState> pso;
    };
    struct Snap { Snapshot s; size_t guessed = 0; };
    struct Pair { std::vector<Record*> drawn; std::vector<std::shared_ptr<Snap>> snaps; std::unordered_set<uint64_t> ways; };
    struct FfEntry { std::once_flag once; FfPair pair; };
    struct Made { ComPtr<ID3D12PipelineState> pso; bool ready = false; };

    ShaderManager& shaders;
    SnapshotTable& names;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12RootSignature> instancedRoot;    // under the lock
    HWND window = nullptr;
    AdapterId adapter;
    std::wstring dir;

    std::mutex m;                                 // everything below; never held while loading or making
    std::condition_variable work, done;
    std::unordered_map<uint64_t, std::unique_ptr<Record>> records;     // by what they are made from; never removed
    std::unordered_map<uint64_t, Record*> byKey;                       // made, by the draw path's key
    std::unordered_map<uint64_t, Pair> pairs;                          // by vertex and pixel shader file
    std::unordered_map<uint64_t, std::shared_ptr<FfEntry>> fixedFunction;
    std::unordered_set<uint64_t> snapSeen;
    std::deque<Record*> queue[Classes];
    std::deque<std::shared_ptr<Snap>> guesses;
    uint64_t outstanding[Classes] = {};
    std::vector<std::string> maps;
    uint16_t map = 0;
    uint32_t session = 1;
    // PrepareSamples: the switch asked for and the pipelines it waits for
    UINT samplesFrom = 0, samplesTo = 0;
    std::vector<Record*> samplesBatch;
    bool recordRead = false, recordDirty = false;
    bool libraryOpen = false, opening = false, inGame = false, held = false;
    std::atomic<bool> stop{ false }, boost{ false };
    std::vector<std::thread> workers;

    std::mutex madeLock;                          // pipelines by name: each is made once
    std::condition_variable madeDone;
    std::unordered_map<PipelineName, Made, PipelineNameHash> made;

    std::mutex saveLock;
    ULONGLONG recordSaved = 0;
    // what the load that is running started from (for the log)
    struct Base { ULONGLONG at = 0; uint64_t compiled = 0, disk = 0, made = 0, loaded = 0; bool reported = true; } base;

    static bool IsInstanced(const PipelineUse& u) { return (u.shadowMask & UseInstanced) != 0; }
    // Whether other snapshots of its shaders are tried the way it was drawn.
    static bool Teaches(const PipelineUse& u) { return u.s.UsesShaders() && !IsInstanced(u); }
    static uint64_t PairKey(const Snapshot& s) { return (uint64_t(uint32_t(s.vs)) << 32) | uint32_t(s.ps); }

    // ---- under the lock
    Record* FindOrAdd(const PipelineUse& use)
    {
        auto& p = records[Renderer::HashBytes(&use, sizeof use)];
        if (!p)
        {
            p = std::make_unique<Record>();
            memcpy(&p->use, &use, sizeof use);
            p->vs = names.NameOf(use.s.vs); p->ps = names.NameOf(use.s.ps);
        }
        return p.get();
    }
    void Enqueue(Record* r, Class c)
    {
        if (r->state == Idle) r->state = Queued;
        else if (r->state == Queued && c < r->cls) outstanding[r->cls]--;
        else return;
        r->cls = c; outstanding[c]++; queue[c].push_back(r);
    }
    // A new map ("" is the menu): its recorded pipelines, then the others' by how recent they are.
    void SetMap(const char* name)
    {
        size_t i = 0;
        while (i < maps.size() && maps[i] != name) i++;
        if (i == maps.size()) { if (maps.size() >= 0xFFFF) i = 0; else maps.push_back(name); }
        map = uint16_t(i);
        base.at = GetTickCount64(); base.compiled = shaders.compiled; base.disk = shaders.diskHits;
        base.made = count.made; base.loaded = count.loaded; base.reported = false;
        std::vector<Record*> rest;
        size_t own = 0;
        for (auto& e : records)
        {
            Record* r = e.second.get();
            if (!r->sessions || (IsInstanced(r->use) && !instancedRoot)) continue;
            if (std::find(r->maps.begin(), r->maps.end(), map) != r->maps.end()) { own++; Enqueue(r, Recorded); }
            else if (!IsInstanced(r->use)) rest.push_back(r);
        }
        if (!*name) return;
        std::sort(rest.begin(), rest.end(), Recent);
        if (rest.size() > RestMax) rest.resize(RestMax);
        for (auto* r : rest) Enqueue(r, Rest);
        if (log) log("shaderapi12: warm-up: map %s: %zu pipelines recorded on it, %zu on other maps", name, own, rest.size());
    }
    static bool Recent(const Record* a, const Record* b) { return a->last != b->last ? a->last > b->last : a->sessions > b->sessions; }

    // How a record was drawn, apart from its snapshot: what a guess takes over from it.
    struct Way { int32_t vsIndex, psIndex; uint32_t clipMask, shadowMask; uint64_t format; uint32_t rtf[4], dsf; uint8_t staticLit, topology, cullCW, targets, srgb, ownFormat, pad[6]; };
    static Way WayOf(const Record* r)
    {
        const PipelineUse& u = r->use;
        Way w; memset(&w, 0, sizeof w);
        w.vsIndex = u.vsIndex; w.psIndex = u.psIndex; w.clipMask = u.clipMask; w.shadowMask = u.shadowMask;
        // a mesh built for its material has the snapshot's own format
        w.ownFormat = u.format == u.s.vertexUsage; w.format = w.ownFormat ? 0 : u.format;
        memcpy(w.rtf, u.rtf, sizeof w.rtf); w.dsf = u.dsf;
        w.staticLit = u.staticLit; w.topology = u.topology; w.cullCW = u.cullCW; w.targets = u.targets; w.srgb = u.s.srgbWrite;
        return w;
    }
    static uint64_t HashWay(const Way& w) { return Renderer::HashBytes(&w, sizeof w); }
    // The colour target's format as a pass with the other sRGB write setting sees it.
    static uint32_t TargetFormat(uint32_t f, bool from, bool to)
    {
        if (from == to) return f;
        switch (f)
        {
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return to ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return to ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        default: return f;
        }
    }
    void Guess(Snap& s, const Way& w, Class c)
    {
        PipelineUse u;
        memset(&u, 0, sizeof u);
        u.s = s.s;
        u.vsIndex = w.vsIndex; u.psIndex = w.psIndex; u.clipMask = w.clipMask; u.shadowMask = w.shadowMask;
        u.format = w.ownFormat ? s.s.vertexUsage : w.format;
        memcpy(u.rtf, w.rtf, sizeof u.rtf); u.dsf = w.dsf; u.targets = w.targets;
        if (TargetCount(u.targets)) u.rtf[0] = TargetFormat(u.rtf[0], w.srgb != 0, s.s.srgbWrite != 0);
        u.staticLit = w.staticLit; u.topology = w.topology; u.cullCW = w.cullCW;
        s.guessed++;
        Enqueue(FindOrAdd(u), c);
    }
    // The ways a snapshot's shaders were drawn, the likeliest first.
    void GuessAll(const std::shared_ptr<Snap>& s)
    {
        Pair& p = pairs[PairKey(s->s)];
        p.snaps.push_back(s);
        struct Score { Way w; uint64_t score; };
        std::unordered_map<uint64_t, Score> ways;
        for (Record* r : p.drawn)
        {
            Way w = WayOf(r);
            bool vs = r->use.s.vsStatic == s->s.vsStatic, ps = r->use.s.psStatic == s->s.psStatic;
            ways.emplace(HashWay(w), Score{ w, 0 }).first->second.score += uint64_t(vs && ps ? 10000 : vs || ps ? 100 : 1) * (std::min)(r->sessions, 10u);
        }
        std::vector<Score> order;
        for (auto& w : ways) order.push_back(w.second);
        std::sort(order.begin(), order.end(), [](const Score& a, const Score& b) { return a.score > b.score; });
        for (size_t i = 0; i < order.size() && i < GuessesPerSnapshot; i++) Guess(*s, order[i].w, i < LikelyPerSnapshot ? Likely : Rest);
    }
    // A pipeline drawn for the first time ever: a way its shader pair was not drawn before is
    // tried on the pair's other snapshots too.
    void Learn(Record* r)
    {
        Pair& p = pairs[PairKey(r->use.s)];
        p.drawn.push_back(r);
        Way w = WayOf(r);
        if (!p.ways.insert(HashWay(w)).second) return;
        for (auto& s : p.snaps)
        {
            bool same = s->s.vsStatic == r->use.s.vsStatic && s->s.psStatic == r->use.s.psStatic;
            if (s->guessed < (same ? GuessesPerSnapshot : LikelyPerSnapshot)) Guess(*s, w, Likely);
        }
        work.notify_all();
    }

    void Poll(bool* wait)
    {
        char now[64];
        int st = engine.Read(now);
        if (st == EngineState::Unknown) return;
        std::lock_guard<std::mutex> g(m);
        if (maps[map] != now)
        {
            epoch++;
            held = false;
            SetMap(now);
            work.notify_all();
        }
        if (st != EngineState::InGame)
        {
            held = false;
            if (inGame) { inGame = false; work.notify_all(); }
            return;
        }
        if (!held && wait) { held = true; *wait = true; }
    }

    // The end of the loading screen: until the recorded and likely pipelines are there, at most
    // capMs. The window stays responsive: its thread looks at its messages (and answers those
    // other threads send) without taking any out of the queue.
    void Hold()
    {
        LARGE_INTEGER t0, t1, fq; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
        bool pump = window && GetWindowThreadProcessId(window, nullptr) == GetCurrentThreadId();
        auto ms = [&] { QueryPerformanceCounter(&t1); return double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart); };
        uint64_t left = 0;
        boost = true;
        work.notify_all();
        for (;;)
        {
            {
                std::unique_lock<std::mutex> g(m);
                auto ready = [&] { left = outstanding[Urgent] + outstanding[Recorded] + outstanding[Likely]; return !left || stop; };
                double rest = double(capMs) - ms();
                if (ready() || rest <= 0) break;
                done.wait_for(g, std::chrono::microseconds(int64_t((std::min)(rest, 15.0) * 1000)), ready);
            }
            if (pump) { MSG msg; PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE); }
        }
        boost = false;
        std::lock_guard<std::mutex> g(m);
        inGame = true;
        last.ms = ms(); last.left = left; last.waits++;
        if (log)
            log("shaderapi12: warm-up: the first frame of %s waited %.0f ms (at most %d), %.1f s after the map was known: %llu shader combos from the disk cache, %llu compiled, %llu pipelines from the library, %llu made; left for the background: %llu likely ones, %llu others",
                maps[map].c_str(), last.ms, capMs, double(GetTickCount64() - base.at) / 1000.0,
                (unsigned long long)(shaders.diskHits - base.disk), (unsigned long long)(shaders.compiled - base.compiled),
                (unsigned long long)(count.loaded - base.loaded), (unsigned long long)(count.made - base.made),
                (unsigned long long)left, (unsigned long long)outstanding[Rest]);
    }

    // ---- the workers
    // In the map only a few threads work, so the game keeps the processor.
    bool Allowed(int c, int worker) const
    {
        if (c == Urgent || !inGame) return true;
        int n = int(std::thread::hardware_concurrency());
        return worker < (c == Rest ? (std::max)(n / 8, 1) : (std::max)(n / 4, 2));
    }
    bool HasWork(int worker) const
    {
        for (int c = 0; c < Classes; c++) if (!queue[c].empty() && Allowed(c, worker)) return true;
        return !guesses.empty() && Allowed(Likely, worker);
    }
    void Worker(int id)
    {
        int priority = THREAD_PRIORITY_NORMAL;
        auto setPriority = [&](bool high)
        {
            int want = high ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_BELOW_NORMAL;
            if (want != priority) { SetThreadPriority(GetCurrentThread(), want); priority = want; }
        };
        std::unique_lock<std::mutex> g(m);
        if (!opening && !libraryOpen)
        {
            opening = true;
            g.unlock();
            library.Open(dev.Get(), dir, adapter);
            if (log) log("shaderapi12: warm-up: %zu pipelines recorded, %zu in the pipeline library", RecordCount(), library.Count());
            g.lock();
            libraryOpen = true;
            work.notify_all();
        }
        while (!stop)
        {
            if (!libraryOpen || !HasWork(id))
            {
                if (id == 0 && libraryOpen)
                {
                    work.wait_for(g, std::chrono::seconds(2), [&] { return stop || HasWork(id); });
                    if (!stop && !HasWork(id)) { g.unlock(); setPriority(false); Housekeeping(); g.lock(); }
                }
                else work.wait(g, [&] { return stop || (libraryOpen && HasWork(id)); });
                continue;
            }
            if (!guesses.empty() && Allowed(Likely, id) && queue[Urgent].empty())
            {
                auto s = std::move(guesses.front()); guesses.pop_front();
                GuessAll(s);
                outstanding[Likely]--;
                work.notify_all(); done.notify_all();
                continue;
            }
            Record* r = nullptr;
            for (int c = 0; c < Classes && !r; c++)
                while (!r && !queue[c].empty() && Allowed(c, id))
                {
                    r = queue[c].front(); queue[c].pop_front();
                    if (r->state != Queued || r->cls != c) r = nullptr;       // moved to another queue
                }
            if (!r) continue;
            r->state = Making;
            uint8_t cls = r->cls;
            g.unlock();
            setPriority(boost || cls == Urgent);
            uint64_t key = 0;
            ComPtr<ID3D12PipelineState> p;
            PipelineName name;
            const bool created = Make(*r, key, p, name);        // reads what never changes once added: use and the file names
            g.lock();
            r->pso = p; r->key = key; r->state = Done;
            if (r->pso) byKey[key] = r;
            outstanding[cls]--;
            done.notify_all();
            if (created)
            {
                // into the library once the draw that waits has its pipeline: a store waits while the library is saved
                g.unlock();
                library.Store(name, p.Get());
                g.lock();
            }
        }
    }

    // True: the pipeline was created here, not loaded or shared, and the library does not hold it under `name` yet.
    bool Make(const Record& r, uint64_t& key, ComPtr<ID3D12PipelineState>& out, PipelineName& name)
    {
        const PipelineUse& u = r.use;
        const Compiled *vs = nullptr, *ps = nullptr;
        const Compiled *instancedVs = nullptr, *instancedPs = nullptr;
        ComPtr<ID3D12RootSignature> layout = root;
        if (IsInstanced(u))
        {
            std::lock_guard<std::mutex> g(m);
            layout = instancedRoot;
        }
        if (!layout) { count.failed++; return false; }
        std::shared_ptr<FfPair> pair;
        std::unique_ptr<Renderer::Layout> L;
        uint64_t snapHash = Renderer::HashBytes(&u.s, sizeof u.s);
        // the shaders as Renderer::Draw picks them
        if (!u.s.UsesShaders())
        {
            pair = FixedFunction(Renderer::FixedFunctionKey(snapHash, u.ff), u.s, u.ff);
            vs = pair->vs.get(); ps = pair->ps.get();
            if (!vs || vs->code.empty() || !ps || ps->code.empty()) { count.failed++; return false; }
            L = Renderer::BuildLayout(vs, u.format, u.staticLit != 0);
        }
        else
        {
            sm3::Options vo{}, po{};
            vo.clipMask = u.clipMask;
            vs = shaders.Get(r.vs, u.s.vsStatic, u.vsIndex, false, vo, true);
            if (!vs || vs->code.empty()) { count.failed++; return false; }
            L = Renderer::BuildLayout(vs, u.format, u.staticLit != 0);
            if (L->uintIn || L->sintIn)
            {
                vo.uintInputs = L->uintIn; vo.sintInputs = L->sintIn;
                vs = shaders.Get(r.vs, u.s.vsStatic, u.vsIndex, false, vo, true);
                if (!vs || vs->code.empty()) { count.failed++; return false; }
            }
            if (u.s.ps >= 0)
            {
                po.alphaFunc = Renderer::AlphaFunc(u.s); po.shadowMask = u.shadowMask & UseShadowSamplers; po.softShadows = u.shadowMask >> 31; po.reversedZ = u.shadowMask >> 30 & 1;
                po.sm1Textures = u.shadowMask >> UseSm1TexturesShift & 0xFFF;
                ps = shaders.Get(r.ps, u.s.psStatic, u.psIndex, true, po, true);
                if (!ps || ps->code.empty()) { count.failed++; return false; }
            }
            if (IsInstanced(u))
            {
                vo.instanced = po.instanced = 1;
                instancedVs = shaders.Get(r.vs, u.s.vsStatic, u.vsIndex, false, vo, true);
                instancedPs = u.s.ps >= 0 ? shaders.Get(r.ps, u.s.psStatic, u.psIndex, true, po, true) : nullptr;
                if (!instancedVs || instancedVs->code.empty() || !instancedPs || instancedPs->code.empty()) { count.failed++; return false; }
            }
        }
        if (stop) return false;
        DXGI_FORMAT rtf[4] = { DXGI_FORMAT(u.rtf[0]), DXGI_FORMAT(u.rtf[1]), DXGI_FORMAT(u.rtf[2]), DXGI_FORMAT(u.rtf[3]) };
        auto tt = D3D12_PRIMITIVE_TOPOLOGY_TYPE(u.topology);
        const int nrt = (std::min)(TargetCount(u.targets), 4);
        const UINT samples = TargetSamples(u.targets);
        key = Renderer::PipelineKey(snapHash, vs, ps, L->hash, tt, u.cullCW != 0, rtf, nrt, DXGI_FORMAT(u.dsf), samples);
        if (instancedVs)
        {
            key = Renderer::InstancedKey(key, instancedVs, instancedPs);
            vs = instancedVs; ps = instancedPs;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
        memset(&d, 0, sizeof d);
        Renderer::Describe(d, layout.Get(), u.s, vs, ps, L->il, L->nil, tt, u.cullCW != 0, rtf, nrt, DXGI_FORMAT(u.dsf), samples);
        name = NameOf(d);
        {
            std::unique_lock<std::mutex> g(madeLock);
            auto it = made.find(name);
            if (it != made.end())
            {
                Made& e = it->second;        // the same pipeline as another record's (references stay valid)
                madeDone.wait(g, [&] { return e.ready || stop; });
                out = e.pso;
                if (out) count.shared++; else count.failed++;
                return false;
            }
            made.emplace(name, Made{});
        }
        LARGE_INTEGER t0, t1, fq; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
        bool loaded = library.Load(name, d, out);
        if (!loaded) dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&out));
        QueryPerformanceCounter(&t1);
        (loaded ? count.loadUs : count.makeUs) += uint64_t((t1.QuadPart - t0.QuadPart) * 1000000 / fq.QuadPart);
        if (loaded) count.loaded++;
        else if (out) count.made++;
        else count.failed++;
        {
            std::lock_guard<std::mutex> g(madeLock);
            Made& e = made[name];
            e.pso = out; e.ready = true;
        }
        madeDone.notify_all();
        return !loaded && out;
    }
    // Shader bytecode, input layout and every state value.
    static PipelineName NameOf(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d)
    {
        uint64_t code[2] = { Renderer::HashBytes(d.VS.pShaderBytecode, d.VS.BytecodeLength), d.PS.BytecodeLength ? Renderer::HashBytes(d.PS.pShaderBytecode, d.PS.BytecodeLength) : 0 };
        D3D12_GRAPHICS_PIPELINE_STATE_DESC k;
        memcpy(&k, &d, sizeof k);
        k.pRootSignature = nullptr; k.VS.pShaderBytecode = nullptr; k.PS.pShaderBytecode = nullptr;
        memset(&k.InputLayout, 0, sizeof k.InputLayout);         // its padding is not zero; hashed below
        k.InputLayout.NumElements = d.InputLayout.NumElements;
        uint64_t state = Renderer::HashBytes(&k, sizeof k);
        for (UINT i = 0; i < d.InputLayout.NumElements; i++)
        {
            const auto& e = d.InputLayout.pInputElementDescs[i];
            state = Renderer::Mix(state, Renderer::HashBytes(e.SemanticName, strlen(e.SemanticName)));
            uint32_t v[6] = { e.SemanticIndex, uint32_t(e.Format), e.InputSlot, e.AlignedByteOffset, uint32_t(e.InputSlotClass), e.InstanceDataStepRate };
            state = Renderer::Mix(state, Renderer::HashBytes(v, sizeof v));
        }
        PipelineName n;
        n.a = Renderer::Mix(Renderer::Mix(0x47543634ull, code[0]), Renderer::Mix(code[1], state));
        n.b = Renderer::Mix(Renderer::Mix(state, code[1] ^ 0x9E3779B97F4A7C15ull), code[0]);
        return n;
    }

    // Worker 0 with nothing to do: the background part reported once, changed files written. The
    // record goes out soon (it is small). The library is written whole, so only when a map's background
    // part is done and, later in the map, each time LibrarySaveAfter more pipelines were stored.
    void Housekeeping()
    {
        ULONGLONG now = GetTickCount64();
        bool record = false, lib = false;
        {
            std::lock_guard<std::mutex> g(m);
            uint64_t left = 0;
            for (auto o : outstanding) left += o;
            if (!left && inGame && !base.reported)
            {
                base.reported = true;
                lib = true;
                if (log)
                    log("shaderapi12: warm-up: background part done %.1f s after the map was known: %llu shader combos from the disk cache, %llu compiled, %llu pipelines from the library, %llu made in all",
                        double(now - base.at) / 1000.0, (unsigned long long)(shaders.diskHits - base.disk), (unsigned long long)(shaders.compiled - base.compiled),
                        (unsigned long long)(count.loaded - base.loaded), (unsigned long long)(count.made - base.made));
            }
            record = recordDirty && now - recordSaved > 15000;
            lib = !left && library.Unsaved() >= (lib ? 1 : LibrarySaveAfter);
        }
        if (record) { SaveRecord(); recordSaved = now; }
        if (lib) { std::lock_guard<std::mutex> s(saveLock); library.Save(); }
    }

    // ---- the use record
    struct RecordHeader { uint32_t magic, format, useSize, session, names, maps, records, pad; uint64_t sum; };
    static constexpr uint32_t RecordMagic = 0x45533231;     // "12SE"
    std::wstring RecordPath() const { return dir + L"warmup.use"; }

    static void PutBytes(std::vector<uint8_t>& o, const void* p, size_t n) { o.insert(o.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); }
    static void PutText(std::vector<uint8_t>& o, const std::string& s) { uint16_t n = uint16_t((std::min)(s.size(), size_t(400))); PutBytes(o, &n, 2); PutBytes(o, s.data(), n); }
    struct Cursor
    {
        const uint8_t* p; size_t left; bool ok = true;
        bool Get(void* to, size_t n) { if (!ok || n > left) return ok = false; memcpy(to, p, n); p += n; left -= n; return true; }
        std::string Text()
        {
            uint16_t n = 0;
            if (!Get(&n, 2) || n > left) { ok = false; return {}; }
            std::string s(reinterpret_cast<const char*>(p), n);
            p += n; left -= n;
            return s;
        }
    };

    void SaveRecord()
    {
        std::lock_guard<std::mutex> s(saveLock);
        std::vector<uint8_t> b(sizeof(RecordHeader));
        {
            std::lock_guard<std::mutex> g(m);
            if (!recordDirty || dir.empty()) return;
            recordDirty = false;
            std::vector<const Record*> keep;
            for (auto& r : records) if (r.second->sessions) keep.push_back(r.second.get());
            std::sort(keep.begin(), keep.end(), Recent);
            if (keep.size() > KeepMax) keep.resize(KeepMax);
            std::unordered_map<std::string, int32_t> ids;
            std::vector<const std::string*> list;
            auto id = [&](const std::string& n, int32_t own) -> int32_t
            {
                if (own < 0) return -1;
                auto it = ids.emplace(n, int32_t(list.size()));
                if (it.second) list.push_back(&it.first->first);
                return it.first->second;
            };
            std::vector<uint8_t> body;
            for (const Record* r : keep)
            {
                PipelineUse u; memcpy(&u, &r->use, sizeof u);
                u.s.vs = id(r->vs, r->use.s.vs); u.s.ps = id(r->ps, r->use.s.ps);
                uint16_t n = uint16_t(r->maps.size());
                PutBytes(body, &u, sizeof u); PutBytes(body, &r->sessions, 4); PutBytes(body, &r->last, 4);
                PutBytes(body, &n, 2); PutBytes(body, r->maps.data(), size_t(n) * 2);
            }
            for (auto* n : list) PutText(b, *n);
            for (auto& n : maps) PutText(b, n);
            PutBytes(b, body.data(), body.size());
            RecordHeader h{ RecordMagic, WarmFormatVersion, uint32_t(sizeof(PipelineUse)), session, uint32_t(list.size()), uint32_t(maps.size()), uint32_t(keep.size()), 0, 0 };
            memcpy(b.data(), &h, sizeof h);
        }
        uint64_t sum = Renderer::HashBytes(b.data() + sizeof(RecordHeader), b.size() - sizeof(RecordHeader));
        memcpy(b.data() + offsetof(RecordHeader, sum), &sum, sizeof sum);
        WriteWholeFile(RecordPath(), b);
    }
    // Before the workers start. A file that does not match is left to be written over.
    void ReadRecord()
    {
        std::vector<uint8_t> b;
        RecordHeader h{};
        if (dir.empty() || !ReadWholeFile(RecordPath(), b)) return;
        if (b.size() >= sizeof h) memcpy(&h, b.data(), sizeof h);
        if (h.magic != RecordMagic || h.format != WarmFormatVersion || h.useSize != sizeof(PipelineUse)
            || Renderer::HashBytes(b.data() + sizeof h, b.size() - sizeof h) != h.sum)
        {
            if (log) log("shaderapi12: warm-up: the record of drawn pipelines does not match this version: started over");
            return;
        }
        session = h.session + 1;
        Cursor c{ b.data() + sizeof h, b.size() - sizeof h };
        std::vector<std::string> files;
        for (uint32_t i = 0; i < h.names && c.ok; i++) files.push_back(c.Text());
        for (uint32_t i = 0; i < h.maps && c.ok; i++) maps.push_back(c.Text());
        for (uint32_t i = 0; i < h.records && c.ok; i++)
        {
            PipelineUse u; uint32_t sessions = 0, lastSeen = 0; uint16_t n = 0;
            c.Get(&u, sizeof u); c.Get(&sessions, 4); c.Get(&lastSeen, 4);
            if (!c.Get(&n, 2)) break;
            std::vector<uint16_t> on(n);
            if (n && !c.Get(on.data(), size_t(n) * 2)) break;
            if (u.s.vs >= int(files.size()) || u.s.ps >= int(files.size())) continue;
            if (u.s.vs >= 0) u.s.vs = names.Name(files[size_t(u.s.vs)].c_str());
            if (u.s.ps >= 0) u.s.ps = names.Name(files[size_t(u.s.ps)].c_str());
            Record* r = FindOrAdd(u);
            r->sessions = (std::max)(sessions, 1u); r->last = lastSeen; r->maps = std::move(on);
            if (!Teaches(u)) continue;
            Pair& p = pairs[PairKey(u.s)];
            p.drawn.push_back(r);
            p.ways.insert(HashWay(WayOf(r)));
        }
    }
};
}  // namespace sa12
