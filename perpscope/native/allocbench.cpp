// Offline benchmark of the engine's memory allocator (tier0.dll, g_pMemAlloc) against the
// Windows heap. Loads the shipped tier0.dll from the game's bin folder; nothing is patched.
//   allocbench "C:\...\GarrysMod\bin\win64"
#include <windows.h>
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
    for (auto& t : tests)
        for (auto& a : all)
        {
            double one = Churn(a, t.ops, t.live, t.lo, t.hi, 99);
            double four = Threads(a, 4, t.ops / 4, t.live, t.lo, t.hi);
            double eight = Threads(a, 8, t.ops / 8, t.live, t.lo, t.hi);
            printf("%-30s %-16s %7.0f ns %9.0f ns %9.0f ns   (per alloc+free)\n", t.what, a.name, one, four, eight);
        }
    return 0;
}
