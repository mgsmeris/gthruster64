// Unpacks the compressed files of a map ahead of time and keeps them.
//
// A map's own textures and models are LZMA files inside its BSP. The file system's
// ReadFromPack (filesystem_stdio 21080) unpacks the whole file again for every read of it,
// on the thread that asks, and keeps nothing: a texture read in three pieces is unpacked
// three times, and once more when the materials are reloaded.
//
// Two calls inside that function are redirected. The decoder's (213CA) is answered from a
// table of unpacked files; one that is not there is unpacked by the game's decoder as before
// and then kept. The raw read's (2137A) shows which pack is being read: the first time a pack
// is seen, threads of this module read its compressed files and unpack them with the same
// decoder into the same table.
//
// An entry is found by the compressed bytes themselves (length and a 128-bit hash, seeded per
// process), never by a name or an address, so a pack that was closed, replaced or rewritten
// cannot return another file's contents. Only complete, successful results are kept.
// Everything is freed each time nothing was read for two minutes, and when another pack is opened.
#pragma once
#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace packcache
{
constexpr size_t RvaRead = 0x21080, RvaRawCall = 0x2137A, RvaRaw = 0x20EA0, RvaDecodeCall = 0x213CA, RvaDecode = 0x502D0;
constexpr size_t OffBase = 0x28, OffName = 0x30, OffEntries = 0xA0, OffCount = 0xB0;                       // CZipPackFile
constexpr unsigned MethodLzma = 14;
// The packed data starts with version (2), property size (2) and the properties (5). The game
// passes the length including these 9 bytes with a pointer after them: the last 9 bytes are
// not the file's.
constexpr size_t Head = 9;
constexpr size_t MaxFile = 256u << 20;

using DecodeFn = int (*)(unsigned char* out, size_t* outSize, const unsigned char* in, size_t* inSize, const unsigned char* props, unsigned propSize);
using RawFn = DWORD (*)(void* pack, int index, void* buf, int dest, int bytes, int64_t offset);
inline DecodeFn g_decode;
inline RawFn g_raw;
inline void (*g_log)(const char* fmt, ...);

struct PackEntry { uint32_t offset, size, packed, hash; uint16_t preload, pad, method, pad2; uint64_t name; };   // CPackFileEntry
static_assert(sizeof(PackEntry) == 32);

// ---- the table -----------------------------------------------------------------------------
struct Key
{
    uint64_t a, b; size_t in, out;
    bool operator==(const Key& k) const { return a == k.a && b == k.b && in == k.in && out == k.out; }
};
struct KeyHash { size_t operator()(const Key& k) const { return static_cast<size_t>(k.a); } };

inline uint64_t Seed(int i)
{
    static const struct S
    {
        uint64_t v[4];
        S()
        {
            LARGE_INTEGER q; QueryPerformanceCounter(&q);
            uint64_t x = static_cast<uint64_t>(q.QuadPart) ^ __rdtsc() ^ (uint64_t(GetCurrentProcessId()) << 40);
            for (auto& o : v)
            {
                uint64_t z = x += 0x9E3779B97F4A7C15ull;
                z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
                z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
                o = (z ^ (z >> 31)) | 1;
            }
        }
    } s;
    return s.v[i];
}

inline uint64_t Mix(uint64_t x, uint64_t y) { uint64_t h, l = _umul128(x, y, &h); return l ^ h; }

inline Key MakeKey(const unsigned char* in, size_t n, const unsigned char* props, size_t out)
{
    const uint64_t s0 = Seed(0), s1 = Seed(1), s2 = Seed(2), s3 = Seed(3);
    uint64_t p = 0, w[4];
    memcpy(&p, props, 5);
    uint64_t a = s0 ^ p, b = s1 + p;
    auto step = [&] { a = Mix(a ^ w[0], s2 ^ w[1]) + w[2]; b = Mix(b ^ w[2], s3 ^ w[3]) + w[0]; };
    size_t i = 0;
    for (; i + 32 <= n; i += 32) { memcpy(w, in + i, 32); step(); }
    if (i < n) { memset(w, 0, sizeof w); memcpy(w, in + i, n - i); step(); }
    return { Mix(a ^ n, s1), Mix(b ^ out, s0), n, out };
}

struct File
{
    std::unique_ptr<unsigned char[]> data;           // set once, before ready
    size_t used = 0;                                 // compressed bytes the decoder took
    std::atomic<int> state{ 0 };                     // 0 being unpacked, 1 ready, 2 failed
    uint64_t last = 0;                               // under the lock
};
using FilePtr = std::shared_ptr<File>;

struct Table
{
    SRWLOCK lock = SRWLOCK_INIT;
    CONDITION_VARIABLE done = CONDITION_VARIABLE_INIT;
    std::unordered_map<Key, FilePtr, KeyHash> files;
    size_t bytes = 0, cap = 256u << 20;
    uint64_t clock = 0;
};
inline Table& Tab() { static Table& t = *new Table; return t; }        // in use until the process ends

struct Stats { std::atomic<uint64_t> hits, waits, misses, ahead, hitBytes, missTicks, hitTicks; };
inline Stats g_stats;
inline std::atomic<uint64_t> g_lastUse;              // GetTickCount64 of the last read
inline std::atomic<uint64_t> g_idleMs{120000};       // nothing read for this long: the table is freed (the self test shortens it)

inline void Clear()
{
    Table& t = Tab();
    AcquireSRWLockExclusive(&t.lock);
    t.bytes = 0;
    for (auto i = t.files.begin(); i != t.files.end();)
        if (i->second->state.load()) i = t.files.erase(i);
        else { t.bytes += i->first.out; ++i; }       // being unpacked: its thread publishes it
    ReleaseSRWLockExclusive(&t.lock);
}

// Finds an entry, or makes one this thread has to fill (mine). Null: there is no room.
// The threads working ahead never push out what is kept; a read that is needed now does.
inline FilePtr Claim(const Key& k, bool ahead, bool& mine)
{
    Table& t = Tab();
    mine = false;
    FilePtr f;
    AcquireSRWLockExclusive(&t.lock);
    auto it = t.files.find(k);
    if (it != t.files.end())
    {
        f = it->second;
        if (!ahead) f->last = ++t.clock;
        ReleaseSRWLockExclusive(&t.lock);
        return f;
    }
    while (!ahead && k.out <= t.cap && t.bytes + k.out > t.cap)
    {
        auto old = t.files.end();
        for (auto i = t.files.begin(); i != t.files.end(); ++i)
            if (i->second->state.load() && (old == t.files.end() || i->second->last < old->second->last)) old = i;
        if (old == t.files.end()) break;
        t.bytes -= old->first.out;
        t.files.erase(old);
    }
    if (t.bytes + k.out <= t.cap)
    {
        f = std::make_shared<File>();
        f->last = ++t.clock;
        t.files.emplace(k, f);
        t.bytes += k.out;
        mine = true;
    }
    ReleaseSRWLockExclusive(&t.lock);
    return f;
}

inline void Publish(const Key& k, const FilePtr& f, bool ok)
{
    Table& t = Tab();
    AcquireSRWLockExclusive(&t.lock);
    f->state = ok ? 1 : 2;
    if (!ok)
    {
        auto it = t.files.find(k);
        if (it != t.files.end() && it->second == f) { t.bytes -= k.out; t.files.erase(it); }
    }
    ReleaseSRWLockExclusive(&t.lock);
    WakeAllConditionVariable(&t.done);
}

// The unpacking another thread has begun is nearly always the shorter wait. Not endlessly:
// that thread may have lost its core to the game's.
inline bool WaitFor(const FilePtr& f, DWORD ms)
{
    Table& t = Tab();
    const uint64_t end = GetTickCount64() + ms;
    AcquireSRWLockShared(&t.lock);
    while (!f->state.load())
    {
        uint64_t now = GetTickCount64();
        if (now >= end || !SleepConditionVariableSRW(&t.done, &t.lock, static_cast<DWORD>(end - now), CONDITION_VARIABLE_LOCKMODE_SHARED)) break;
    }
    ReleaseSRWLockShared(&t.lock);
    return f->state.load() == 1;
}

inline uint64_t Ticks() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return static_cast<uint64_t>(q.QuadPart); }

// In place of the decoder call in ReadFromPack: same arguments, same results.
inline int HookDecode(unsigned char* out, size_t* outSize, const unsigned char* in, size_t* inSize, const unsigned char* props, unsigned propSize)
{
    const size_t n = *inSize, want = *outSize;
    g_lastUse = GetTickCount64();
    if (propSize != 5 || n <= Head || !want || want > MaxFile) return g_decode(out, outSize, in, inSize, props, propSize);
    const uint64_t t0 = Ticks();
    const Key k = MakeKey(in, n - Head, props, want);
    bool mine;
    FilePtr f = Claim(k, false, mine);
    if (f && !mine)
    {
        bool ready = f->state.load() == 1;
        if (!ready) { g_stats.waits++; ready = WaitFor(f, 400); }
        if (ready)
        {
            memcpy(out, f->data.get(), want);
            *outSize = want;
            *inSize = f->used;
            g_stats.hits++; g_stats.hitBytes += want; g_stats.hitTicks += Ticks() - t0;
            return 0;
        }
    }
    const int r = g_decode(out, outSize, in, inSize, props, propSize);
    g_stats.misses++; g_stats.missTicks += Ticks() - t0;
    if (mine)
    {
        bool ok = r == 0 && *outSize == want;
        if (ok) f->data.reset(new (std::nothrow) unsigned char[want]);
        ok = ok && f->data;
        if (ok) { memcpy(f->data.get(), out, want); f->used = *inSize; }
        Publish(k, f, ok);
    }
    return r;
}

// ---- working ahead -------------------------------------------------------------------------
struct Job { uint64_t offset; uint32_t packed, size; };
struct Run
{
    std::string path;
    std::vector<Job> jobs;
    std::atomic<size_t> next{ 0 };
    std::atomic<int> threads{ 0 };
    std::atomic<uint64_t> bytes{ 0 };
    uint64_t start = 0, id = 0;
};
inline std::atomic<uint64_t> g_runId;                // the pack being worked on; another value ends older runs
inline std::atomic<int> g_live;                      // threads of this header

inline bool MemoryShort()
{
    MEMORYSTATUSEX m{ sizeof m };
    return GlobalMemoryStatusEx(&m) && m.ullAvailPhys < (1ull << 30);
}

inline void Unpack(Run& r)
{
    HANDLE h = CreateFileA(r.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<unsigned char> in;
    while (g_runId == r.id)
    {
        size_t i = r.next.fetch_add(1);
        if (i >= r.jobs.size() || (i % 16 == 0 && MemoryShort())) break;
        const Job& j = r.jobs[i];
        in.assign(size_t(j.packed) + 64, 0);
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(j.offset);
        at.OffsetHigh = static_cast<DWORD>(j.offset >> 32);
        DWORD got = 0;
        if (!ReadFile(h, in.data(), j.packed, &got, &at) || got != j.packed || in[2] != 5 || in[3]) continue;
        const Key k = MakeKey(in.data() + Head, j.packed - Head, in.data() + 4, j.size);
        bool mine;
        FilePtr f = Claim(k, true, mine);
        if (!f) break;                               // the table is full
        if (!mine) continue;
        size_t out = j.size, used = j.packed;
        f->data.reset(new (std::nothrow) unsigned char[j.size]);
        bool ok = f->data && g_decode(f->data.get(), &out, in.data() + Head, &used, in.data() + 4, 5) == 0 && out == j.size;
        f->used = used;
        Publish(k, f, ok);
        if (ok) { g_stats.ahead++; r.bytes += j.size; }
    }
    CloseHandle(h);
}

inline void Report()
{
    LARGE_INTEGER q; QueryPerformanceFrequency(&q);
    const double ms = 1000.0 / static_cast<double>(q.QuadPart);
    if (g_log && g_stats.hits + g_stats.misses)
        g_log("pack cache: %llu reads answered (%.0f MB, %.0f ms, %llu waited), %llu unpacked by the game (%.0f ms), %llu files unpacked ahead",
              static_cast<unsigned long long>(g_stats.hits), static_cast<double>(g_stats.hitBytes) / 1048576.0, static_cast<double>(g_stats.hitTicks) * ms,
              static_cast<unsigned long long>(g_stats.waits), static_cast<unsigned long long>(g_stats.misses), static_cast<double>(g_stats.missTicks) * ms,
              static_cast<unsigned long long>(g_stats.ahead));
}

inline DWORD WINAPI Worker(LPVOID p)
{
    auto r = static_cast<Run*>(p);
    Unpack(*r);
    if (--r->threads == 0)
    {
        if (g_log && g_runId == r->id)
            g_log("pack cache: %.0f MB unpacked ahead in %llu ms (%zu compressed files in %s)", static_cast<double>(r->bytes) / 1048576.0,
                  static_cast<unsigned long long>(GetTickCount64() - r->start), r->jobs.size(), r->path.c_str());
        // The last one stays while this pack is the one being read and gives the memory back each time nothing was read for
        // two minutes: files unpacked after that are kept again, and freed after the next two quiet minutes. The time of
        // the last read is taken before the clock, so a read between the two cannot seem to lie in the future.
        uint64_t freedAfter = 0;   // the last read before the table was freed
        while (g_runId == r->id)
        {
            const uint64_t last = g_lastUse, now = GetTickCount64();
            if (last != freedAfter && now > last && now - last >= g_idleMs) { Report(); Clear(); freedAfter = last; }
            Sleep(500);
        }
        delete r;
    }
    g_live--;
    return 0;
}

inline void Start(const unsigned char* pack)
{
    auto name = *reinterpret_cast<const char* const*>(pack + OffName);
    auto entries = *reinterpret_cast<const PackEntry* const*>(pack + OffEntries);
    const int count = *reinterpret_cast<const int*>(pack + OffCount);
    const int64_t base = *reinterpret_cast<const int64_t*>(pack + OffBase);
    if (!name || !entries || count <= 0 || count > 65535) return;
    auto r = new Run;
    r->path = name;
    for (int i = 0; i < count; i++)
        if (entries[i].method == MethodLzma && entries[i].packed > Head && entries[i].size && entries[i].size <= MaxFile)
            r->jobs.push_back({ static_cast<uint64_t>(base) + entries[i].offset, entries[i].packed, entries[i].size });
    std::sort(r->jobs.begin(), r->jobs.end(), [](const Job& a, const Job& b) { return a.size > b.size; });   // the long ones first: a read never waits long
    r->id = ++g_runId;                               // older runs stop
    Report();
    Clear();
    g_stats.hits = g_stats.waits = g_stats.misses = g_stats.ahead = g_stats.hitBytes = g_stats.missTicks = g_stats.hitTicks = 0;
    MEMORYSTATUSEX m{ sizeof m };
    Table& t = Tab();
    AcquireSRWLockExclusive(&t.lock);
    t.cap = static_cast<size_t>(GlobalMemoryStatusEx(&m) ? (std::min)(uint64_t(768) << 20, m.ullAvailPhys / 6) : uint64_t(128) << 20);
    ReleaseSRWLockExclusive(&t.lock);
    r->start = g_lastUse = GetTickCount64();
    SYSTEM_INFO si; GetSystemInfo(&si);
    int n = (std::max)(1, (std::min)(8, static_cast<int>(si.dwNumberOfProcessors) / 2));
    r->threads = n;
    for (int i = 0; i < n; i++)
    {
        g_live++;
        HANDLE h = CreateThread(nullptr, 0, Worker, r, 0, nullptr);
        if (h) { SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(h); continue; }
        g_live--;
        if (--r->threads == 0) { delete r; return; }
    }
}

// In place of the raw read in ReadFromPack's compressed branch. The pack is in use by the
// caller, so it cannot go away here.
inline SRWLOCK g_seenLock = SRWLOCK_INIT;
inline const void* g_seen[2];
inline DWORD HookRaw(void* pack, int index, void* buf, int dest, int bytes, int64_t offset)
{
    auto p = static_cast<const unsigned char*>(pack);
    const void* table = *reinterpret_cast<const void* const*>(p + OffEntries);
    AcquireSRWLockExclusive(&g_seenLock);
    if (g_seen[0] != pack || g_seen[1] != table)
    {
        g_seen[0] = pack; g_seen[1] = table;
        Start(p);
    }
    ReleaseSRWLockExclusive(&g_seenLock);
    return g_raw(pack, index, buf, dest, bytes, offset);
}

// ---- the two calls -------------------------------------------------------------------------
inline unsigned char* g_fs;
inline unsigned char* g_stubs;

inline const char* Check(const unsigned char* fs)
{
    if (!fs) return "filesystem_stdio.dll not loaded";
    static const unsigned char read[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x44, 0x89, 0x4C, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0x90, 0x01, 0x00, 0x00 };
    static const unsigned char dec[] = { 0x48, 0x83, 0xEC, 0x68, 0x48, 0x8D, 0x05, 0xC5, 0x85, 0x08, 0x00, 0x48, 0x89, 0x44, 0x24, 0x40 };
    if (memcmp(fs + RvaRead, read, sizeof read) || memcmp(fs + RvaDecode, dec, sizeof dec)) return "file system differs from the known build";
    for (auto& c : { std::pair<size_t, size_t>(RvaRawCall, RvaRaw), std::pair<size_t, size_t>(RvaDecodeCall, RvaDecode) })
    {
        int rel; memcpy(&rel, fs + c.first + 1, 4);
        if (fs[c.first] != 0xE8 || c.first + 5 + rel != c.second) return "a call in the pack reader differs from the known build (or is already redirected)";
    }
    return nullptr;
}

// One aligned 8-byte write, so a thread running the call sees the old or the new target.
inline bool Retarget(unsigned char* call, const unsigned char* to)
{
    auto at = reinterpret_cast<unsigned char*>(reinterpret_cast<uintptr_t>(call + 1) & ~uintptr_t(7));
    const size_t in = static_cast<size_t>(call + 1 - at);
    if (in > 4) return false;
    LONG64 v; memcpy(&v, at, 8);
    const int rel = static_cast<int>(to - (call + 5));
    memcpy(reinterpret_cast<unsigned char*>(&v) + in, &rel, 4);
    DWORD old;
    if (!VirtualProtect(at, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(at), v);
    VirtualProtect(at, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 8);
    return true;
}

inline void Remove()
{
    if (!g_fs) return;
    Retarget(g_fs + RvaRawCall, g_fs + RvaRaw);
    Retarget(g_fs + RvaDecodeCall, g_fs + RvaDecode);
    g_fs = nullptr;                                  // the stubs stay: a thread may be in one
    ++g_runId;
    Report();
    Clear();
}

inline const char* Install(unsigned char* fs)
{
    if (const char* why = Check(fs)) return why;
    const uintptr_t home = reinterpret_cast<uintptr_t>(fs) & ~uintptr_t(0xFFFF);
    for (uintptr_t d = 0x10000; !g_stubs && d < 0x70000000; d += 0x10000)
        g_stubs = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(home - d), 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!g_stubs) return "no memory near the module";
    void* hooks[2] = { reinterpret_cast<void*>(&HookRaw), reinterpret_cast<void*>(&HookDecode) };
    for (int i = 0; i < 2; i++)
    {
        unsigned char* s = g_stubs + i * 16;         // mov rax, hook; jmp rax
        s[0] = 0x48; s[1] = 0xB8; memcpy(s + 2, &hooks[i], 8); s[10] = 0xFF; s[11] = 0xE0;
    }
    g_raw = reinterpret_cast<RawFn>(fs + RvaRaw);
    g_decode = reinterpret_cast<DecodeFn>(fs + RvaDecode);
    AcquireSRWLockExclusive(&g_seenLock);
    g_seen[0] = g_seen[1] = nullptr;
    ReleaseSRWLockExclusive(&g_seenLock);
    g_fs = fs;
    if (!Retarget(fs + RvaRawCall, g_stubs) || !Retarget(fs + RvaDecodeCall, g_stubs + 16)) { Remove(); return "could not write a call"; }
    return nullptr;
}
}
