// Offline benchmark of the engine's memory allocator (tier0.dll, g_pMemAlloc) against the
// Windows heap. Loads the shipped tier0.dll from the game's bin folder; nothing is patched.
//   allocbench "C:\...\GarrysMod\bin\win64"
#include <windows.h>
#include "bigalloc.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

struct Allocator
{
    const char* name;
    void* (*alloc)(size_t);
    void (*free)(void*);
};

static void** g_mem;   // IMemAlloc*: vtable slot 0 Alloc(size), slot 4 Free(ptr)
static void* EngineRealloc(void* p, size_t n) { return reinterpret_cast<void* (*)(void*, void*, size_t)>((*reinterpret_cast<void***>(g_mem))[2])(g_mem, p, n); }
static size_t EngineSize(void* p) { return reinterpret_cast<size_t (*)(void*, void*)>((*reinterpret_cast<void***>(g_mem))[8])(g_mem, p); }
static void* EngineAlloc(size_t n) { return reinterpret_cast<void* (*)(void*, size_t)>((*reinterpret_cast<void***>(g_mem))[0])(g_mem, n); }
static void EngineFree(void* p) { reinterpret_cast<void (*)(void*, void*)>((*reinterpret_cast<void***>(g_mem))[4])(g_mem, p); }
static HANDLE g_heap;
static void* WinAlloc(size_t n) { return HeapAlloc(g_heap, 0, n); }
static void WinFree(void* p) { HeapFree(g_heap, 0, p); }

static uint32_t Rng(uint32_t& s) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }

// Keeps `live` blocks alive and replaces random ones: sizes in [lo, hi].
static double Churn(const Allocator& a, int ops, int live, uint32_t lo, uint32_t hi, uint32_t seed)
{
    std::vector<void*> slots(live, nullptr);
    uint32_t s = seed;
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < ops; i++)
    {
        uint32_t k = Rng(s) % live;
        if (slots[k]) a.free(slots[k]);
        size_t n = lo + Rng(s) % (hi - lo + 1);
        auto p = static_cast<unsigned char*>(a.alloc(n));
        p[0] = 1; p[n - 1] = 1;
        slots[k] = p;
    }
    auto t1 = std::chrono::steady_clock::now();
    for (void* p : slots) if (p) a.free(p);
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / ops;
}

static double Threads(const Allocator& a, int threads, int ops, int live, uint32_t lo, uint32_t hi)
{
    std::vector<double> ns(threads);
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; t++) pool.emplace_back([&, t] { ns[t] = Churn(a, ops, live, lo, hi, 1234 + t * 77); });
    for (auto& th : pool) th.join();
    double sum = 0; for (double v : ns) sum += v;
    return sum / threads;
}

// ---- Correctness tests, run through the patched engine vtable ------------------------------
static int g_failed;
#define CHECK(c, ...) do { if (!(c)) { g_failed++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static void Stamp(unsigned char* p, size_t n)
{
    unsigned char v = static_cast<unsigned char>(n * 31 + 7);
    if (n < 65536) memset(p, v, n);
    else for (size_t i = 0; i < n; i += 4096) p[i] = v;
    p[n - 1] = v;
    if (n >= 16) memcpy(p, &n, sizeof n);
}

static bool Verify(const unsigned char* p, size_t n)
{
    unsigned char v = static_cast<unsigned char>(n * 31 + 7);
    if (n >= 16) { size_t got; memcpy(&got, p, sizeof got); if (got != n) return false; }
    if (p[n - 1] != v) return false;
    if (n < 65536) { for (size_t i = (n >= 16 ? 8 : 0); i < n; i++) if (p[i] != v) return false; }
    else for (size_t i = 4096; i < n; i += 4096) if (p[i] != v) return false;
    return true;
}

struct Block { unsigned char* p; size_t n; };

// Reads the TailPad bytes after a block; true if that faults.
static bool TailFaults(const unsigned char* p, size_t n)
{
    volatile unsigned sum = 0;
    __try { for (size_t i = 0; i < bigalloc::TailPad; i++) sum += p[n + i]; }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) { return true; }
    return false;
}

// The largest block of every class can be read TailPad bytes past its end, as Source's
// word-sized buffer reads do. Run on a fresh arena: big slots are committed one by one, so
// the slot after the first block of a class is uncommitted and, without the pad, the read
// after a slot-filling block faults.
static void TestTailPad()
{
    for (int c = 0; c < bigalloc::NumClasses; c++)
        for (size_t less : { size_t(0), size_t(1), size_t(3), bigalloc::TailPad })
        {
            size_t n = bigalloc::ClassSize(c) - less;
            if (n < bigalloc::MinSize) continue;
            auto p = static_cast<unsigned char*>(EngineAlloc(n));
            CHECK(p && EngineSize(p) >= n, "class %d: %zu byte block", c, n);
            if (!p) continue;
            CHECK(!TailFaults(p, n), "class %d: reading past the end of a %zu byte block faults", c, n);
            EngineFree(p);
        }
}

static void RunTests()
{
    // size classes: every size fits its class, and would not fit the class below
    for (size_t n = bigalloc::MinSize; n <= bigalloc::MaxSize; n += (n < 70000 ? 1 : 257))
    {
        int c = bigalloc::ClassOf(n);
        CHECK(c >= 0 && c < bigalloc::NumClasses && bigalloc::ClassSize(c) >= n && (c == 0 || bigalloc::ClassSize(c - 1) < n),
            "class of %zu is %d", n, c);
    }
    CHECK(bigalloc::ClassOf(bigalloc::MaxSize) == bigalloc::NumClasses - 1, "last class");

    // ownership and sizes at the borders
    for (size_t n : { size_t(1), size_t(2048), size_t(2049), size_t(4096), size_t(65536), size_t(4u << 20), size_t((4u << 20) + 1), size_t(20u << 20) })
    {
        auto p = static_cast<unsigned char*>(EngineAlloc(n));
        bool ours = n >= bigalloc::MinSize && n + bigalloc::TailPad <= bigalloc::MaxSize;
        CHECK(p && bigalloc::Owns(p) == ours, "ownership of a %zu byte block", n);
        CHECK(EngineSize(p) >= n, "GetSize of a %zu byte block is %zu", n, EngineSize(p));
        CHECK((reinterpret_cast<uintptr_t>(p) & 15) == 0, "alignment of a %zu byte block", n);
        Stamp(p, n); CHECK(Verify(p, n), "contents of a %zu byte block", n);
        EngineFree(p);
    }

    // realloc across the engine/ours borders keeps the contents
    {
        size_t steps[] = { 100, 3000, 3100, 100000, 120000, 90000, 300000, 2600, 4000000, 5000000, 9000000, 3000, 2600, 100, 70000, 0 };
        unsigned char* p = nullptr; size_t have = 0;
        for (size_t n : steps)
        {
            p = static_cast<unsigned char*>(EngineRealloc(p, n));
            if (!n) { have = 0; p = nullptr; continue; }
            CHECK(p, "realloc to %zu", n);
            size_t keep = have < n ? have : n;
            for (size_t i = 0; i < keep; i += 97) if (p[i] != static_cast<unsigned char>(i * 13)) { CHECK(false, "realloc %zu -> %zu lost byte %zu", have, n, i); break; }
            for (size_t i = 0; i < n; i++) p[i] = static_cast<unsigned char>(i * 13);
            have = n;
        }
    }

    // 8 threads allocate, stamp, pass blocks to each other, verify and free
    {
        static std::atomic<Block*> shared[512];
        std::atomic<int> bad{0};
        std::vector<std::thread> pool;
        for (int t = 0; t < 8; t++) pool.emplace_back([&, t] {
            uint32_t s = 4242 + t * 991;
            for (int i = 0; i < 150000; i++)
            {
                uint32_t r = Rng(s) % 100;
                size_t n = r < 50 ? 1 + Rng(s) % 8192 : r < 85 ? 1 + Rng(s) % 300000 : r < 99 ? 1 + Rng(s) % (4u << 20) : 1 + Rng(s) % (6u << 20);
                auto b = new Block{ static_cast<unsigned char*>(EngineAlloc(n)), n };
                if (!b->p) { bad++; delete b; continue; }
                Stamp(b->p, n);
                Block* other = shared[Rng(s) % 512].exchange(b);
                if (other)
                {
                    if (!Verify(other->p, other->n)) bad++;
                    if (EngineSize(other->p) < other->n) bad++;
                    EngineFree(other->p); delete other;
                }
            }
        });
        for (auto& th : pool) th.join();
        for (auto& slot : shared) if (Block* b = slot.exchange(nullptr)) { if (!Verify(b->p, b->n)) bad++; EngineFree(b->p); delete b; }
        CHECK(bad == 0, "%d blocks corrupted or failed across threads", bad.load());
    }

    // unused big blocks are given back beyond the budget, and come back usable
    {
        std::vector<unsigned char*> v;
        for (int i = 0; i < 300; i++) { v.push_back(static_cast<unsigned char*>(EngineAlloc(1u << 20))); Stamp(v.back(), 1u << 20); }
        for (auto p : v) EngineFree(p);
        auto st = bigalloc::Stats();
        CHECK(bigalloc::g_warmBytes.load() <= bigalloc::WarmBudget, "kept %lld bytes, budget %lld", bigalloc::g_warmBytes.load(), bigalloc::WarmBudget);
        CHECK(st.coldBytes >= (200u << 20), "only %llu bytes given back", st.coldBytes);
        CHECK(st.liveBytes == 0, "%llu bytes still counted live", st.liveBytes);
        v.clear();
        for (int i = 0; i < 300; i++) { v.push_back(static_cast<unsigned char*>(EngineAlloc(1u << 20))); Stamp(v.back(), 1u << 20); }
        for (auto p : v) { CHECK(Verify(p, 1u << 20), "reused block contents"); EngineFree(p); }
    }
    auto st = bigalloc::Stats();
    printf("tests: %s  (%llu blocks served, %llu given back, %llu taken back, %llu fallbacks, %llu MB kept unused)\n",
        g_failed ? "FAILED" : "PASS", st.allocs, st.decommits, st.recommits, st.fallbacks, st.warmBytes >> 20);
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: allocbench <game bin/win64 folder>\n"); return 2; }
    SetDllDirectoryA(argv[1]);
    HMODULE tier0 = LoadLibraryA((std::string(argv[1]) + "/tier0.dll").c_str());
    if (!tier0) { printf("could not load tier0.dll (%lu)\n", GetLastError()); return 1; }
    auto pp = reinterpret_cast<void***>(GetProcAddress(tier0, "g_pMemAlloc"));
    if (!pp || !*pp) { printf("g_pMemAlloc not found\n"); return 1; }
    g_mem = *pp;
    g_heap = GetProcessHeap();
    Allocator all[] = { { "engine (tier0)", EngineAlloc, EngineFree }, { "Windows heap", WinAlloc, WinFree } };

    struct { const char* what; int ops, live; uint32_t lo, hi; } tests[] = {
        { "tiny 16-64 B, 2k live", 4000000, 2000, 16, 64 },
        { "small 16-512 B, 50k live", 4000000, 50000, 16, 512 },
        { "medium 512-2048 B, 20k live", 2000000, 20000, 512, 2048 },
        { "large 4-256 KB, 200 live", 200000, 200, 4096, 262144 },
        { "huge 1-8 MB, 16 live", 4000, 16, 1 << 20, 8 << 20 },
    };
    printf("%-30s %-16s %10s %12s %12s\n", "test", "allocator", "1 thread", "4 threads", "8 threads");
    auto run = [&](const Allocator& a) {
        for (auto& t : tests)
        {
            double one = Churn(a, t.ops, t.live, t.lo, t.hi, 99);
            double four = Threads(a, 4, t.ops / 4, t.live, t.lo, t.hi);
            double eight = Threads(a, 8, t.ops / 8, t.live, t.lo, t.hi);
            printf("%-30s %-16s %7.0f ns %9.0f ns %9.0f ns   (per alloc+free)\n", t.what, a.name, one, four, eight);
        }
    };
    run(all[0]); run(all[1]);
    if (!bigalloc::Install(g_mem)) { printf("install failed: unexpected allocator vtable\n"); return 1; }
    TestTailPad();
    Allocator patched = { "engine + ours", EngineAlloc, EngineFree };
    run(patched);
    RunTests();
    return g_failed ? 1 : 0;
}
