// Shader manager of the D3D12 shader API. The shader DLLs name a shader file and a static combo
// index in the shadow state, and a dynamic combo index per draw. Each .vcs file is read through
// the game's file system where stock looks for it: shaders\psh\ or shaders\vsh\ first, where
// stdshader_dx8's shader model 1 files are, then shaders\fxc\, each under the search paths MOD,
// BSP and THIRDPARTY, so the files of addons, of mounted .gma files and of the map are found
// too. Without a file system (the offline tests) the loose files in garrysmod\, garrysmod's VPK
// and hl2's are read instead. A static combo is decoded on first use, and each dynamic combo is
// turned into Shader Model 5 on first draw: the SM1-SM3 bytecode goes through the converter
// (sm3hlsl.h), which compiles the whole shipped corpus, and the result is kept for the session.
//
// Compiling one combo takes tens of milliseconds, so:
//  - every compiled combo is written to a disk cache (SetCacheDir), one file per combo, keyed by
//    the combo's SM2/SM3 bytecode, vertex or pixel, the options and TranslatorVersion; a later
//    session loads it instead of compiling. A file's time is the time a session last loaded it,
//    and once per session a background thread deletes the files that were unused for
//    CacheKeepDays when the cache was last in use;
//  - with async set, a combo that is neither in memory nor on disk is compiled on a pool of
//    background threads and Get returns Pending() meanwhile (the draw is skipped; the next draw
//    after the compile finds it);
//  - Prefetch queues the combos of a static combo at low priority (snapshots are taken while the
//    material system precaches materials at map load), behind combos a draw is waiting for.
// With the warm-up on (warmup.h), loadPrefetched makes the background threads also load the
// prefetched combos that are on disk, so a draw finds them in memory, and the warm-up's own
// threads call Get with wait set: they load or compile the combo themselves.
// With async off (the default; the offline tests, which read pixels right after a draw, and the
// device with SA12_SYNC_SHADERS=1 in the environment) Get compiles on the calling thread and
// returns the finished shader, taking over a queued prefetch or waiting for a running one.
#pragma once
#include <windows.h>
#include <d3dcompiler.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "vpk.h"
#include "vcs.h"
#include "../sm3hlsl.h"

namespace sa12
{
// Part of every disk cache key: bump it whenever sm3hlsl.h's output or the compile flags change,
// so files made by an older converter are never loaded.
// Vertex and pixel shaders have their own, so a change to one keeps the other's files.
constexpr uint32_t VertexTranslatorVersion = 2, PixelTranslatorVersion = 1;
constexpr uint32_t TranslatorVersion = VertexTranslatorVersion * 100 + PixelTranslatorVersion;   // both (warmup.h)
constexpr uint32_t VersionOf(bool pixel) { return pixel ? PixelTranslatorVersion : VertexTranslatorVersion; }

struct Compiled
{
    std::vector<uint8_t> code;   // SM5 bytecode; empty when the conversion failed
    sm3::Info info;
    uint64_t id = 0;             // unique for the session
};

class ShaderManager
{
public:
    void (*log)(const char*, ...) = nullptr;
    // telemetry: each combo compiled (kind 1), loaded from disk (2) or prefetched (3), with its time
    void (*event)(uint32_t kind, float ms, int staticCombo, int dynamicCombo, const char* file) = nullptr;
    // the file being compiled now (for the overlay): copied in by the compile threads, read as
    // text by the game thread (a torn read shows a mixed name for one frame, nothing worse)
    char compilingNow[96] = {};
    std::atomic<int> compilingCount{ 0 };
    // compiled: combos translated and compiled (compileMs: their time, summed over threads);
    // diskHits: combos loaded from the disk cache (diskUs: their time); prefetched: compiled
    // by Prefetch; waits: Get calls answered Pending()
    std::atomic<uint64_t> compiled{ 0 }, compileMs{ 0 }, failed{ 0 }, diskHits{ 0 }, diskUs{ 0 }, prefetched{ 0 }, waits{ 0 };
    std::atomic<uint64_t> prefetchStatics{ 0 };   // static combos Prefetch accepted
    bool async = false;
    std::atomic<bool> loadPrefetched{ false };
    UINT compileFlags = D3DCOMPILE_OPTIMIZATION_LEVEL1;   // level 3 gives the same code and is no faster
    // A whole file through the game's file system: the path is relative to a search path, pathId names the search paths asked.
    // Any thread. Set before Open; without it the shader files are read from the game's folder and packs directly.
    bool (*gameFile)(const char* path, const char* pathId, std::vector<uint8_t>& out) = nullptr;
    // The file system behind gameFile goes away (the shader API shuts down) or is there again. Once it is closed no thread is inside
    // gameFile and none calls it: a file not read yet is not looked up and not taken for missing, so a draw after the file system
    // is back finds it.
    void SetGameFilesOpen(bool open)
    {
        std::lock_guard<std::mutex> g(lock);
        gameFilesOpen = open;
    }
    // A cache file no session had loaded for this long when the cache was last in use is deleted.
    static constexpr int CacheKeepDays = 42;

    ShaderManager() = default;
    ShaderManager(const ShaderManager&) = delete;
    ShaderManager& operator=(const ShaderManager&) = delete;
    ~ShaderManager() { Stop(); }

    // What Get returns while the combo compiles in the background.
    static const Compiled* Pending() { static const Compiled p{}; return &p; }

    bool Opened() const { return !loose.empty(); }
    // root: the GarrysMod folder
    void Open(const std::wstring& root)
    {
        loose = root + L"\\garrysmod\\shaders\\";
        if (gameFile) return;
        const wchar_t* paks[] = { L"\\garrysmod\\garrysmod_dir.vpk", L"\\sourceengine\\hl2_misc_dir.vpk" };
        for (auto* p : paks)
        {
            auto v = std::make_unique<Vpk>();
            if (v->Open(root + p)) vpks.push_back(std::move(v));
            else if (log) log("shaderapi12: %ls%ls not read", root.c_str(), p);
        }
    }
    // The disk cache folder (made if missing); empty: no disk cache. Set before the first Get.
    void SetCacheDir(const std::wstring& dir)
    {
        cacheDir = dir;
        if (cacheDir.empty()) return;
        if (cacheDir.back() != L'\\' && cacheDir.back() != L'/') cacheDir += L'\\';
        CreateDirectoryW(cacheDir.c_str(), nullptr);
        FILETIME now; GetSystemTimeAsFileTime(&now);
        cacheOpened = Ticks(now);
    }
    const std::wstring& CacheDir() const { return cacheDir; }
    // The folder of the module this code is linked into.
    static std::wstring ModuleFolder()
    {
        HMODULE m = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&ShaderManager::ModuleFolder), &m);
        wchar_t p[MAX_PATH]; DWORD n = GetModuleFileNameW(m, p, MAX_PATH);
        std::wstring d(p, n);
        size_t s = d.find_last_of(L"\\/");
        return s == std::wstring::npos ? std::wstring(L".") : d.substr(0, s);
    }
    // The Garry's Mod folder: the first folder above the executable that holds
    // garrysmod\gameinfo.txt (gmod_win64.exe sits in it; tools sit in bin\win64).
    static std::wstring GameRoot()
    {
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring d(exe);
        for (int up = 0; up < 5; up++)
        {
            size_t s = d.find_last_of(L"\\/");
            if (s == std::wstring::npos) break;
            d.resize(s);
            if (GetFileAttributesW((d + L"\\garrysmod\\gameinfo.txt").c_str()) != INVALID_FILE_ATTRIBUTES) return d;
        }
        return {};
    }

    // Bytecode of a dynamic combo, converted with the given options; nullptr when the file or
    // combo is missing, Pending() while it compiles in the background (async only).
    // wait: made on this thread whatever async says (the warm-up's workers, which ask ahead of the game).
    const Compiled* Get(const std::string& file, int staticIndex, int dynamicIndex, bool pixel, const sm3::Options& options, bool wait = false)
    {
        Static* s = Find(file, pixel, staticIndex, wait);
        if (!s || dynamicIndex < 0 || size_t(dynamicIndex) >= s->sm3.size() || s->sm3[size_t(dynamicIndex)].empty()) return nullptr;
        const sm3::Options o = ForBytecode(options, s->sm3[size_t(dynamicIndex)]);
        Job j{ s, file, staticIndex, dynamicIndex, pixel, o, false };
        std::unique_lock<std::mutex> g(lock);
        Slot& slot = s->variants[{ dynamicIndex, OptionsKey(o) }];
        bool background = async && !stop && !wait;
        for (;;)
        {
            if (slot.state == Done) return slot.c.get();
            if (slot.state != Running) break;
            if (background) { waits++; return Pending(); }
            done.wait(g);
        }
        if (background)
        {
            if (slot.state == Queued)
            {
                // a prefetch not yet started: the same job again at the front
                if (!slot.urgent) { slot.urgent = true; high.push_back(j); work.notify_one(); }
                waits++;
                return Pending();
            }
            slot.state = Running;
            g.unlock();
            std::unique_ptr<Compiled> c = LoadReported(j);
            g.lock();
            if (c) return Finish(slot, std::move(c));
            slot.state = Queued; slot.urgent = true; slot.diskChecked = true;
            high.push_back(j);
            StartWorkers();
            work.notify_one();
            waits++;
            return Pending();
        }
        slot.state = Running;
        g.unlock();
        std::unique_ptr<Compiled> c = LoadReported(j);
        if (!c) { c = Make(j, wait); if (wait) prefetched++; }
        g.lock();
        return Finish(slot, std::move(c));
    }

    // 1 when the combo is in memory or in the disk cache, 0 when not (yet), -1 when the file or
    // combo does not exist. Never compiles.
    int Ready(const std::string& file, int staticIndex, int dynamicIndex, bool pixel, const sm3::Options& options)
    {
        Static* s = Find(file, pixel, staticIndex);
        if (!s || dynamicIndex < 0 || size_t(dynamicIndex) >= s->sm3.size() || s->sm3[size_t(dynamicIndex)].empty()) return -1;
        const sm3::Options o = ForBytecode(options, s->sm3[size_t(dynamicIndex)]);
        {
            std::lock_guard<std::mutex> g(lock);
            auto it = s->variants.find({ dynamicIndex, OptionsKey(o) });
            if (it != s->variants.end() && it->second.state == Done) return 1;
        }
        return OnDisk(Key(s->sm3[size_t(dynamicIndex)], pixel, OptionsKey(o))) ? 1 : 0;
    }
    int DynamicCount(const std::string& file, bool pixel, int staticIndex)
    {
        Static* s = Find(file, pixel, staticIndex);
        return s ? int(s->sm3.size()) : 0;
    }

    // Queues every stored dynamic combo of a static combo for a background compile, behind the
    // combos draws wait for. Combos in memory, queued or in the disk cache are left alone.
    void Prefetch(const std::string& file, int staticIndex, bool pixel, const sm3::Options& o)
    {
        if (file.empty() || staticIndex < 0 || !Opened()) return;
        uint64_t k = Mix(Mix(Fnv(file.data(), file.size(), 0xcbf29ce484222325ull), uint64_t(uint32_t(staticIndex)) * 2 + (pixel ? 1 : 0)), OptionsKey(o));
        std::lock_guard<std::mutex> g(lock);
        if (stop || low.size() >= MaxQueued || !prefetchSeen.insert(k).second) return;
        low.push_back(Job{ nullptr, file, staticIndex, 0, pixel, o, true });
        prefetchStatics++;
        StartWorkers();
        work.notify_one();
    }
    // A snapshot's shaders, with the options most draws use: no clip planes, the snapshot's own
    // alpha test (alphaFunc: D3DCMPFUNC, 0 for none), no shadow samplers, float vertex inputs.
    void PrefetchSnapshot(const char* vs, int vsStatic, const char* ps, int psStatic, uint32_t alphaFunc)
    {
        sm3::Options vo{}, po{};
        po.alphaFunc = alphaFunc;
        if (vs && *vs) Prefetch(vs, vsStatic, false, vo);
        if (ps && *ps) Prefetch(ps, psStatic, true, po);
    }
    // Nothing queued and no background compile running.
    bool Idle()
    {
        std::lock_guard<std::mutex> g(lock);
        return high.empty() && low.empty() && busy == 0;
    }
    size_t QueueLength() { std::lock_guard<std::mutex> g(lock); return high.size() + low.size(); }

    // Stops the background threads: queued work is dropped, a compile in progress finishes
    // first. A thread still compiling after the wait (only at process exit, when the threads
    // are already gone, can the wait be cut short) is left to the process exit.
    void Stop()
    {
        {
            // at process exit the threads are gone and one may have died holding the lock
            std::unique_lock<std::mutex> g(lock, std::defer_lock);
            for (int i = 0; i < 200 && !g.try_lock(); i++) Sleep(5);
            stop = true;
            if (g.owns_lock()) { high.clear(); low.clear(); }
        }
        work.notify_all();
        done.notify_all();
        for (auto& t : workers)
        {
            if (!t.joinable()) continue;
            if (WaitForSingleObject(static_cast<HANDLE>(t.native_handle()), 10000) == WAIT_OBJECT_0) t.join();
            else t.detach();
        }
        workers.clear();
    }

    bool Has(const std::string& file, bool pixel) { std::lock_guard<std::mutex> g(lock); return File(file, pixel) != nullptr; }

    static uint64_t OptionsKey(const sm3::Options& o)
    {
        // alpha func 4 bits, fog 3, clip planes 6, shadow samplers 16, unsigned and signed vertex inputs 16 each,
        // filtered shadows 1 (bit 61; a shader without shadow samplers never has it, so the keys of every
        // shader made without gfx_soft_shadows are what they were), reversed depth 1 (bit 62, likewise only on shaders
        // that compare against a shadow map or write depth). The ps 1.x texture types share the unsigned
        // inputs' bits: those are vertex shader options, the types pixel shader ones (ForBytecode clears
        // them for every other shader, so no other key changes); the filtered shadows' revision shares the
        // signed inputs' bits in the same way. The instanced props variant takes bit 63, which no other shader sets.
        return uint64_t(o.alphaFunc & 15) | (uint64_t(o.fog & 7) << 4) | (uint64_t(o.clipMask & 63) << 7) | (uint64_t(o.shadowMask & 0xFFFF) << 13)
             | (uint64_t((o.uintInputs | o.sm1Textures) & 0xFFFF) << 29) | (uint64_t(o.sintInputs & 0xFFFF) << 45)
             | (uint64_t(o.softShadows ? sm3::SoftShadowRevision & 0xFFFF : 0) << 45) | (uint64_t(o.softShadows & 1) << 61)
             | (uint64_t(o.reversedZ & 1) << 62) | (uint64_t(o.instanced & 1) << 63);
    }
    // The options as they matter to this bytecode: the ps 1.x texture types only to a ps 1.x shader.
    static sm3::Options ForBytecode(sm3::Options o, const std::vector<uint8_t>& bytecode)
    {
        uint32_t version = 0;
        if (bytecode.size() >= 4) memcpy(&version, bytecode.data(), 4);
        if ((version & 0xFFFFFF00) != 0xFFFF0100) o.sm1Textures = 0;
        return o;
    }

    // HLSL made here (fixed-function emulation) to SM5, with the given reflection info.
    std::unique_ptr<Compiled> CompileHlsl(const std::string& hlsl, bool pixel, const char* name, const sm3::Info& info)
    {
        auto c = std::make_unique<Compiled>();
        c->id = ++nextId;
        c->info = info;
        pD3DCompile compile = Compiler();
        if (!compile) { failed++; return c; }
        ID3DBlob *b = nullptr, *m = nullptr;
        if (SUCCEEDED(compile(hlsl.data(), hlsl.size(), name, nullptr, nullptr, "main", pixel ? "ps_5_0" : "vs_5_0", compileFlags, 0, &b, &m)))
            c->code.assign(static_cast<uint8_t*>(b->GetBufferPointer()), static_cast<uint8_t*>(b->GetBufferPointer()) + b->GetBufferSize());
        else
        {
            failed++;
            if (log) log("shaderapi12: %s: compile failed: %.300s", name, m ? static_cast<char*>(m->GetBufferPointer()) : "?");
        }
        if (b) b->Release();
        if (m) m->Release();
        compiled++;
        return c;
    }

    // The disk cache file of a combo.
    std::wstring CacheFile(const std::string& file, int staticIndex, int dynamicIndex, bool pixel, const sm3::Options& o)
    {
        Static* s = Find(file, pixel, staticIndex);
        if (!s || cacheDir.empty() || dynamicIndex < 0 || size_t(dynamicIndex) >= s->sm3.size()) return {};
        return PathOf(Key(s->sm3[size_t(dynamicIndex)], pixel, OptionsKey(ForBytecode(o, s->sm3[size_t(dynamicIndex)]))));
    }

    // Deletes the cache files no session had loaded for CacheKeepDays when the cache was last in use, those of an older converter
    // among them (no session asks for them again), and the files a killed process was still writing. The cache's last use is the
    // newest time its files had before this session: measured against the clock, the first session after a long break would
    // delete every file and compile them all again. A file with a time from SetCacheDir on was loaded or written by this session;
    // the time it had before is in lastUseReplaced. A file's time is the time of its last use only since Load writes it, so the
    // folder holds a marker file made by the first call: nothing counts as unused from before the marker's time.
    void PruneCache()
    {
        if (cacheDir.empty()) return;
        FILETIME nowTime; GetSystemTimeAsFileTime(&nowTime);
        const uint64_t now = Ticks(nowTime);
        uint64_t since = now;
        const std::wstring marker = cacheDir + L"last-use-times.since";
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (GetFileAttributesExW(marker.c_str(), GetFileExInfoStandard, &a)) since = Ticks(a.ftLastWriteTime);
        else if (HANDLE h = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr); h != INVALID_HANDLE_VALUE) CloseHandle(h);
        WIN32_FIND_DATAW fd;
        HANDLE find = FindFirstFileW((cacheDir + L"*.s5*").c_str(), &fd);
        if (find == INVALID_HANDLE_VALUE) return;
        const auto endsWith = [](const std::wstring& name, const wchar_t* end) { const size_t n = wcslen(end); return name.size() >= n && !name.compare(name.size() - n, n, end); };
        struct Cached { std::wstring name; uint64_t used; };
        std::vector<Cached> cached;
        uint64_t lastUse = 0, unused = 0, unfinished = 0;
        do
        {
            const std::wstring name = fd.cFileName;
            const uint64_t written = Ticks(fd.ftLastWriteTime);
            if (endsWith(name, L".s5"))
            {
                if (written < cacheOpened && written > lastUse) lastUse = written;
                cached.push_back({ name, written > since ? written : since });
            }
            else if (endsWith(name, L".tmp") && now > written + TicksPerDay && DeleteFileW((cacheDir + name).c_str())) unfinished++;
        } while (!stop && FindNextFileW(find, &fd));
        FindClose(find);
        // read after the files' times: Load notes a time before it writes over it
        const uint64_t replaced = lastUseReplaced;
        if (replaced > lastUse) lastUse = replaced;
        for (size_t i = 0; i < cached.size() && !stop; i++)
            if (cached[i].used + CacheKeepDays * TicksPerDay <= lastUse && DeleteFileW((cacheDir + cached[i].name).c_str())) unused++;
        if ((unused || unfinished) && log)
            log("shaderapi12: shader cache: %llu files not used for %d days before its last use and %llu unfinished ones deleted", (unsigned long long)unused, CacheKeepDays,
                (unsigned long long)unfinished);
    }

private:
    enum : uint8_t { None, Queued, Running, Done };
    static constexpr size_t MaxQueued = 16384;      // prefetch jobs waiting; more are dropped
    struct Slot { std::unique_ptr<Compiled> c; uint8_t state = None; bool urgent = false, diskChecked = false; };   // urgent: in the draw queue
    struct Static
    {
        std::atomic<bool> decoded{ false };
        std::vector<std::vector<uint8_t>> sm3;                        // per dynamic combo; fixed once decoded
        std::map<std::pair<int, uint64_t>, Slot> variants;            // (dynamic combo, options), under lock
    };
    struct FileEntry { std::unique_ptr<Vcs> vcs; std::map<int, std::unique_ptr<Static>> statics; bool missing = false; std::mutex decode; };
    // A combo to make, or (whole) a static combo to queue the combos of.
    struct Job { Static* s; std::string file; int st, dyn; bool pixel; sm3::Options o; bool whole; };
    struct DiskKey { uint64_t a, b, options; uint32_t pixel; };
    struct DiskHeader { uint32_t magic, version, pixel, codeSize, infoSize, reserved; uint64_t a, b, options, sum; };
    static constexpr uint32_t DiskMagic = 0x35433553;   // "S5C5"
    static constexpr uint64_t TicksPerDay = 864000000000ull;      // of a FILETIME: 100 ns each
    static uint64_t Ticks(const FILETIME& t) { return uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime; }

    std::wstring loose, cacheDir;
    std::vector<std::unique_ptr<Vpk>> vpks;
    std::unordered_map<std::string, FileEntry> files;
    std::mutex lock;                         // everything above and below; never held while compiling
    std::condition_variable work, done;      // work queued; a slot finished
    std::deque<Job> high, low;               // draws waiting; prefetch
    std::unordered_set<uint64_t> prefetchSeen;
    bool gameFilesOpen = true;
    std::vector<std::thread> workers;
    int busy = 0;
    std::atomic<bool> stop{ false };
    std::atomic<uint64_t> nextId{ 0 };
    uint64_t cacheOpened = 0;                       // SetCacheDir's time: a cache file with a later time is this session's
    std::atomic<uint64_t> lastUseReplaced{ 0 };     // the newest file time Load has written over
    std::once_flag compilerOnce;
    pD3DCompile compiler = nullptr;

    static uint64_t Mix(uint64_t h, uint64_t v)
    {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h ^= h >> 31; h *= 0xBF58476D1CE4E5B9ull; h ^= h >> 29;
        return h;
    }
    static uint64_t Fnv(const void* p, size_t n, uint64_t h)
    {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ull; }
        return h;
    }
    pD3DCompile Compiler()
    {
        std::call_once(compilerOnce, [this] {
            HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
            compiler = m ? reinterpret_cast<pD3DCompile>(GetProcAddress(m, "D3DCompile")) : nullptr;
        });
        return compiler;
    }

    const Compiled* Finish(Slot& slot, std::unique_ptr<Compiled> c)
    {
        slot.c = std::move(c);
        slot.state = Done;
        done.notify_all();
        return slot.c.get();
    }

    void StartWorkers()
    {
        if (!workers.empty() || stop) return;
        unsigned n = std::thread::hardware_concurrency() / 2;
        if (n < 2) n = 2;
        for (unsigned i = 0; i < n; i++) workers.emplace_back([this, i] { Worker(i == 0); });
    }
    // prunes: this thread cleans the disk cache up before its first job, once per session and off the game's threads.
    void Worker(bool prunes)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        if (prunes) PruneCache();
        for (;;)
        {
            Job j;
            Slot* slot = nullptr;
            bool pre, checked = false;
            {
                std::unique_lock<std::mutex> g(lock);
                work.wait(g, [this] { return stop || !high.empty() || !low.empty(); });
                if (stop) return;
                pre = high.empty();
                std::deque<Job>& q = pre ? low : high;
                j = std::move(q.front()); q.pop_front();
                if (!j.whole)
                {
                    slot = &j.s->variants[{ j.dyn, OptionsKey(j.o) }];
                    if (slot->state != Queued) continue;    // made or taken meanwhile
                    slot->state = Running;
                    checked = slot->diskChecked;
                }
                busy++;
            }
            if (j.whole) { Expand(j); std::lock_guard<std::mutex> g(lock); busy--; continue; }
            std::unique_ptr<Compiled> c;
            if (!checked)
            {
                if (pre && !loadPrefetched && OnDisk(Key(j.s->sm3[size_t(j.dyn)], j.pixel, OptionsKey(j.o))))
                {
                    // already on disk: loaded when a draw asks
                    std::lock_guard<std::mutex> g(lock);
                    slot->state = None; slot->urgent = false; busy--;
                    done.notify_all();
                    continue;
                }
                c = LoadReported(j);
            }
            if (!c) { c = Make(j, pre); if (pre) prefetched++; }
            std::lock_guard<std::mutex> g(lock);
            Finish(*slot, std::move(c));
            busy--;
        }
    }
    // A prefetched static combo: decoded here, its combos queued.
    void Expand(const Job& j)
    {
        Static* s = Find(j.file, j.pixel, j.st);
        if (!s) return;
        std::lock_guard<std::mutex> g(lock);
        uint64_t ok = OptionsKey(j.o);
        for (size_t d = 0; d < s->sm3.size() && low.size() < MaxQueued && !stop; d++)
        {
            if (s->sm3[d].empty()) continue;
            Slot& slot = s->variants[{ int(d), ok }];
            if (slot.state != None) continue;
            slot.state = Queued;
            low.push_back(Job{ s, j.file, j.st, int(d), j.pixel, j.o, false });
        }
        work.notify_all();
    }

    // A shader file, looked up once per name and stage (a vertex and a pixel shader file may share a name in psh\ and vsh\).
    // ahead: asked before the game asks (the warm-up, from an earlier session's record). The file may not be there yet: an
    // addon's Lua mounts its .gma after the map is known, and the map's own files come with the map. So a file not found
    // ahead is looked up again by the next ask; only the game's own ask takes it for missing, as stock does.
    FileEntry* File(const std::string& name, bool pixel, bool ahead = false)
    {
        const std::string key = (pixel ? "p:" : "v:") + name;
        auto it = files.find(key);
        if (it != files.end()) return it->second.missing ? nullptr : &it->second;
        if (gameFile && !gameFilesOpen) return nullptr;
        std::vector<uint8_t> bytes;
        const bool found = Read(name + ".vcs", pixel, bytes);
        if (!found && ahead) return nullptr;
        FileEntry& f = files[key];
        if (!found) { f.missing = true; if (log) log("shaderapi12: shader file %s.vcs not found", name.c_str()); return nullptr; }
        f.vcs = std::make_unique<Vcs>();
        if (!f.vcs->Load(std::move(bytes))) { f.missing = true; if (log) log("shaderapi12: %s.vcs: %s", name.c_str(), f.vcs->error); return nullptr; }
        return &f;
    }

    // As stock: shaders\psh (pixel) or shaders\vsh (vertex) first, then shaders\fxc. Stock asks the file system for each under the
    // search paths MOD (the game's folder and packs), BSP (the files packed into the map) and THIRDPARTY (addons, workshop items and
    // mounted .gma files), in that order.
    bool Read(const std::string& file, bool pixel, std::vector<uint8_t>& out)
    {
        for (const char* folder : { pixel ? "psh" : "vsh", "fxc" })
        {
            if (gameFile)
            {
                const std::string inGame = std::string("shaders\\") + folder + "\\" + file;
                for (const char* pathId : { "MOD", "BSP", "THIRDPARTY" })
                    if (gameFile(inGame.c_str(), pathId, out)) return true;
                continue;
            }
            const std::string path = std::string(folder) + "/" + file;
            std::wstring w(path.begin(), path.end());
            FILE* fp = nullptr;
            if (!_wfopen_s(&fp, (loose + w).c_str(), L"rb") && fp)
            {
                fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
                out.resize(size_t(n > 0 ? n : 0));
                bool ok = n > 0 && fread(out.data(), 1, out.size(), fp) == out.size();
                fclose(fp);
                if (ok) return true;
            }
            for (auto& v : vpks)
                if (const auto* e = v->Find("shaders/" + path)) return v->Read(*e, out);
        }
        return false;
    }

    // A static combo, decoded on first use outside the manager lock (under its file's).
    Static* Find(const std::string& name, bool pixel, int staticIndex, bool ahead = false)
    {
        FileEntry* f;
        Static* s;
        {
            std::lock_guard<std::mutex> g(lock);
            f = File(name, pixel, ahead);
            if (!f) return nullptr;
            auto& p = f->statics[staticIndex];
            if (!p) p = std::make_unique<Static>();
            s = p.get();
        }
        if (!s->decoded.load(std::memory_order_acquire))
        {
            std::lock_guard<std::mutex> d(f->decode);
            if (!s->decoded.load(std::memory_order_relaxed))
            {
                if (!f->vcs->Combos(uint32_t(staticIndex), s->sm3) && log) log("shaderapi12: %s.vcs static %d: %s", name.c_str(), staticIndex, f->vcs->error);
                s->decoded.store(true, std::memory_order_release);
            }
        }
        return s;
    }

    // ---- disk cache

    // Shaders that read vPos were translated again for gfx_render_scale (sm3hlsl.h); this part of their key keeps every other
    // cached shader valid.
    static constexpr uint64_t ScaledPixelPositionTag = 1ull << 32;
    // Whether a ps_3_0 declares vPos: a dcl instruction whose register is number 0 of D3DSPR_MISCTYPE.
    static bool ReadsPixelPosition(const std::vector<uint8_t>& sm3)
    {
        constexpr uint32_t PixelShader3 = 0xFFFF0300, OpDcl = 31, OpComment = 0xFFFE, End = 0x0000FFFF, RegisterMisc = 17;
        const size_t count = sm3.size() / 4;
        const auto token = [&](size_t i) { uint32_t t; memcpy(&t, sm3.data() + i * 4, 4); return t; };
        if (!count || token(0) != PixelShader3) return false;
        for (size_t i = 1; i < count && token(i) != End;)
        {
            const uint32_t t = token(i), op = t & 0xFFFF;
            const size_t length = op == OpComment ? t >> 16 & 0x7FFF : t >> 24 & 0xF;
            if (op == OpDcl && i + 2 < count)
            {
                const uint32_t reg = token(i + 2), type = (reg >> 28 & 7) | (reg >> 8 & 0x18);
                if (type == RegisterMisc && !(reg & 0x7FF)) return true;
            }
            i += 1 + length;
        }
        return false;
    }
    static DiskKey Key(const std::vector<uint8_t>& sm3, bool pixel, uint64_t options)
    {
        uint64_t tag = (uint64_t(VersionOf(pixel)) << 8) | (pixel ? 1 : 0);
        if (pixel && ReadsPixelPosition(sm3)) tag |= ScaledPixelPositionTag;
        DiskKey k;
        k.a = Mix(Mix(Fnv(sm3.data(), sm3.size(), 0xcbf29ce484222325ull), options), tag);
        k.b = Mix(Mix(Fnv(sm3.data(), sm3.size(), 0x84222325cbf29ce4ull ^ sm3.size()), tag), options);
        k.options = options; k.pixel = pixel ? 1 : 0;
        return k;
    }
    std::wstring PathOf(const DiskKey& k) const
    {
        wchar_t n[48]; swprintf_s(n, L"%016llx%016llx.s5", (unsigned long long)k.a, (unsigned long long)k.b);
        return cacheDir + n;
    }
    bool OnDisk(const DiskKey& k) const
    {
        if (cacheDir.empty()) return false;
        WIN32_FILE_ATTRIBUTE_DATA a;
        return GetFileAttributesExW(PathOf(k).c_str(), GetFileExInfoStandard, &a) && (a.nFileSizeLow || a.nFileSizeHigh);
    }

    static void Put(std::vector<uint8_t>& o, uint32_t v) { o.insert(o.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4); }
    static std::vector<uint8_t> InfoBytes(const sm3::Info& i)
    {
        std::vector<uint8_t> o;
        Put(o, i.pixel); Put(o, uint32_t(i.major)); Put(o, uint32_t(i.minor)); Put(o, i.samplers);
        o.insert(o.end(), i.samplerType, i.samplerType + 16);
        Put(o, i.writesColor); Put(o, i.writesDepth); Put(o, uint32_t(i.constF)); Put(o, i.constIB);
        Put(o, uint32_t(i.inputs.size()));
        for (auto& in : i.inputs) { Put(o, uint32_t(in.reg)); Put(o, uint32_t(in.usage)); Put(o, uint32_t(in.index)); }
        return o;
    }
    static bool InfoFrom(const uint8_t* p, size_t n, sm3::Info& i)
    {
        size_t at = 0;
        auto get = [&](uint32_t& v) { if (at + 4 > n) return false; memcpy(&v, p + at, 4); at += 4; return true; };
        uint32_t px, mj, mn, wd, cf, ib, cnt;
        if (!get(px) || !get(mj) || !get(mn) || !get(i.samplers) || at + 16 > n) return false;
        memcpy(i.samplerType, p + at, 16); at += 16;
        if (!get(i.writesColor) || !get(wd) || !get(cf) || !get(ib) || !get(cnt) || cnt > 64) return false;
        i.pixel = px != 0; i.major = int(mj); i.minor = int(mn); i.writesDepth = wd != 0; i.constF = int(cf); i.constIB = ib != 0;
        i.inputs.resize(cnt);
        for (auto& in : i.inputs)
        {
            uint32_t r, u, x;
            if (!get(r) || !get(u) || !get(x)) return false;
            in = { int(r), int(u), int(x) };
        }
        return at == n;
    }

    // The combo from the disk cache; nullptr when missing, short, or not matching its header.
    std::unique_ptr<Compiled> Load(const Job& j)
    {
        if (cacheDir.empty()) return nullptr;
        LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
        DiskKey k = Key(j.s->sm3[size_t(j.dyn)], j.pixel, OptionsKey(j.o));
        // Opened with the right to write the file's time (below); a cache that may only be read is loaded from without it.
        const std::wstring path = PathOf(k);
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_NOT_FOUND)
            h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) return nullptr;
        std::vector<uint8_t> b;
        LARGE_INTEGER size{};
        bool ok = GetFileSizeEx(h, &size) && size.QuadPart >= LONGLONG(sizeof(DiskHeader)) && size.QuadPart < (16 << 20);
        if (ok)
        {
            b.resize(size_t(size.QuadPart));
            DWORD got = 0;
            ok = ReadFile(h, b.data(), DWORD(b.size()), &got, nullptr) && got == b.size();
        }
        // The file's time says when it was last used (PruneCache); written once a day at most. PruneCache measures against the
        // times the files had before this session, so the newest time written over is kept for it.
        FILETIME used, now;
        GetSystemTimeAsFileTime(&now);
        if (ok && GetFileTime(h, nullptr, nullptr, &used) && Ticks(now) > Ticks(used) + TicksPerDay)
        {
            uint64_t newest = lastUseReplaced;
            while (newest < Ticks(used) && !lastUseReplaced.compare_exchange_weak(newest, Ticks(used))) {}
            SetFileTime(h, nullptr, nullptr, &now);
        }
        CloseHandle(h);
        if (!ok) return nullptr;
        DiskHeader hd; memcpy(&hd, b.data(), sizeof hd);
        if (hd.magic != DiskMagic || hd.version != VersionOf(k.pixel != 0) || hd.pixel != k.pixel || hd.a != k.a || hd.b != k.b || hd.options != k.options
            || !hd.codeSize || uint64_t(sizeof hd) + hd.codeSize + hd.infoSize != b.size()
            || Fnv(b.data() + sizeof hd, b.size() - sizeof hd, 0xcbf29ce484222325ull) != hd.sum)
            return nullptr;
        auto c = std::make_unique<Compiled>();
        if (!InfoFrom(b.data() + sizeof hd + hd.codeSize, hd.infoSize, c->info)) return nullptr;
        c->code.assign(b.data() + sizeof hd, b.data() + sizeof hd + hd.codeSize);
        c->id = ++nextId;
        QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
        diskHits++;
        diskUs += uint64_t((t1.QuadPart - t0.QuadPart) * 1000000 / fq.QuadPart);
        return c;
    }
    // Written to a file of its own name, then renamed over the cache file: a reader sees the
    // whole file or none.
    void Store(const Job& j, const Compiled& c)
    {
        if (cacheDir.empty() || c.code.empty()) return;
        DiskKey k = Key(j.s->sm3[size_t(j.dyn)], j.pixel, OptionsKey(j.o));
        std::vector<uint8_t> info = InfoBytes(c.info);
        DiskHeader hd{ DiskMagic, VersionOf(k.pixel != 0), k.pixel, uint32_t(c.code.size()), uint32_t(info.size()), 0, k.a, k.b, k.options, 0 };
        std::vector<uint8_t> b(sizeof hd);
        b.insert(b.end(), c.code.begin(), c.code.end());
        b.insert(b.end(), info.begin(), info.end());
        hd.sum = Fnv(b.data() + sizeof hd, b.size() - sizeof hd, 0xcbf29ce484222325ull);
        memcpy(b.data(), &hd, sizeof hd);
        std::wstring path = PathOf(k);
        wchar_t sfx[40]; swprintf_s(sfx, L".%lu.%lu.tmp", GetCurrentProcessId(), GetCurrentThreadId());
        std::wstring tmp = path + sfx;
        HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        DWORD put = 0;
        bool ok = WriteFile(h, b.data(), DWORD(b.size()), &put, nullptr) && put == b.size();
        CloseHandle(h);
        if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp.c_str());
    }

    // Translated, compiled and written to the disk cache; never under the lock.
    std::unique_ptr<Compiled> Make(const Job& j, bool prefetch = false)
    {
        compilingCount++;
        strncpy_s(compilingNow, j.file.c_str(), _TRUNCATE);
        LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
        auto c = Convert(j.s->sm3[size_t(j.dyn)], j.pixel, j.o, j.file, j.st, j.dyn);
        QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
        compilingCount--;
        Store(j, *c);
        if (event) event(prefetch ? 3 : 1, float(double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart)), j.st, j.dyn, j.file.c_str());
        return c;
    }
    std::unique_ptr<Compiled> LoadReported(const Job& j)
    {
        LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
        auto c = Load(j);
        QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
        if (c && event) event(2, float(double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart)), j.st, j.dyn, j.file.c_str());
        return c;
    }

    std::unique_ptr<Compiled> Convert(const std::vector<uint8_t>& bytes, bool pixel, const sm3::Options& o, const std::string& file, int st, int dyn)
    {
        auto c = std::make_unique<Compiled>();
        c->id = ++nextId;
        LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
        pD3DCompile compile = Compiler();
        std::string hlsl, err;
        bool translated = sm3::Translate(reinterpret_cast<const uint32_t*>(bytes.data()), bytes.size() / 4, o, hlsl, c->info, err);
        // SA12_DUMP=<folder>: every translated shader's HLSL goes there (debugging)
        if (const char* dump = getenv("SA12_DUMP"); dump && *dump && translated)
        {
            char path[600];
            snprintf(path, sizeof path, "%s\\%s_%d_%d_%llx.hlsl", dump, file.c_str(), st, dyn, (unsigned long long)c->id);
            if (FILE* f = fopen(path, "wb")) { fwrite(hlsl.data(), 1, hlsl.size(), f); fclose(f); }
        }
        if (!translated)
        {
            failed++;
            if (log) log("shaderapi12: %s static %d dynamic %d: conversion failed: %s", file.c_str(), st, dyn, err.c_str());
        }
        else if (compile)
        {
            ID3DBlob *b = nullptr, *m = nullptr;
            if (SUCCEEDED(compile(hlsl.data(), hlsl.size(), file.c_str(), nullptr, nullptr, "main", pixel ? "ps_5_0" : "vs_5_0", compileFlags, 0, &b, &m)))
                c->code.assign(static_cast<uint8_t*>(b->GetBufferPointer()), static_cast<uint8_t*>(b->GetBufferPointer()) + b->GetBufferSize());
            else
            {
                failed++;
                if (log) log("shaderapi12: %s static %d dynamic %d: compile failed: %.300s", file.c_str(), st, dyn, m ? static_cast<char*>(m->GetBufferPointer()) : "?");
            }
            if (b) b->Release();
            if (m) m->Release();
        }
        QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
        compiled++;
        compileMs += uint64_t((t1.QuadPart - t0.QuadPart) * 1000 / fq.QuadPart);
        return c;
    }
};
}  // namespace sa12
