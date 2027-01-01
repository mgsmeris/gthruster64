// Scaling of image files that become materials (Material("x.png"), AddonMaterial), with AVX2
// and on several threads.
//
// resources.dll makes a material from a PNG or JPG with FreeImage: the picture is decoded and
// scaled to a power of two, and every mip level is then scaled again from the full picture.
// That scaling (CResizeEngine, 16FE0: a pass along the rows, 13200, and one along the columns,
// 17580) is scalar double arithmetic, one pixel after the other, on the thread that asks. It
// was the largest single cost in the hitches from Steam callbacks and network messages.
//
// The four calls of the two passes are redirected. For 32-bit pictures the passes here give
// the same bytes: the weights come from the game's own table (12E40), each channel is summed
// in the same order in double precision without fused multiply-adds, and rounded and clamped
// the same way. Only the order in which different pixels are computed differs. Every other
// picture goes to the game's function. The call returns when the picture is complete, as before.
#pragma once
#include <windows.h>
#include <immintrin.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <utility>

#include "parallelfor.h"

namespace imgresize
{
constexpr size_t RvaTable = 0x12E40, RvaRows = 0x13200, RvaColumns = 0x17580, RvaEnd = 0x1B453;
constexpr size_t RvaType = 0xAEA0, RvaBpp = 0xA7F0, RvaPitch = 0xB230, RvaBits = 0xA920, RvaFree = 0x8040;
constexpr size_t RvaCalls[4] = { 0x17435, 0x17540, 0x17486, 0x174F8 };     // two of the rows pass, two of the columns pass
constexpr uint64_t CodeHash = 0x1B6C8075FC206A54;

struct Weights { const double* w; uint32_t first, end; };                  // one target pixel: source pixels first..end-1
struct Table { Weights* line; uint32_t window, count; };
using TableFn = Table* (*)(Table* out, void* filter, uint32_t target, uint32_t source);
// rows: size = rows of the picture, source/target = widths. columns: size = width, source/target = heights.
using PassFn = void (*)(void* engine, void* src, uint32_t size, uint32_t source, uint32_t left, int top, const void* palette, void* dst, uint32_t target);

inline unsigned char* g_base;
inline unsigned char* g_stubs;
inline PassFn g_rows, g_columns;
inline std::atomic<uint64_t> g_passes, g_ticks, g_left;                    // left: passes left to the game

// ---- the passes ----------------------------------------------------------------------------
inline __m256d Load(const unsigned char* p)
{
    int v; memcpy(&v, p, 4);
    return _mm256_cvtepi32_pd(_mm_cvtepu8_epi32(_mm_cvtsi32_si128(v)));
}
inline void Store(unsigned char* p, __m256d sum)                           // (int)(sum + 0.5), clamped to 0..255
{
    __m128i i = _mm256_cvttpd_epi32(_mm256_add_pd(sum, _mm256_set1_pd(0.5)));
    i = _mm_packs_epi32(i, i);
    const int v = _mm_cvtsi128_si32(_mm_packus_epi16(i, i));
    memcpy(p, &v, 4);
}

// One target pixel from the pixels `step` bytes apart that its weights name, the first of them at `p`.
inline void OnePixel(const unsigned char* p, ptrdiff_t step, const Weights& l, unsigned char* to)
{
    __m256d a = _mm256_setzero_pd();
    for (uint32_t i = 0, n = l.end - l.first; i < n; i++, p += step) a = _mm256_add_pd(a, _mm256_mul_pd(Load(p), _mm256_broadcast_sd(l.w + i)));
    Store(to, a);
}

// `count` rows, each scaled to t.count pixels; four at a time, because each sum has to wait for the one before it.
inline void Rows(const unsigned char* src, ptrdiff_t sp, unsigned char* dst, ptrdiff_t dp, const Table& t, uint32_t count)
{
    uint32_t y = 0;
    for (; y + 4 <= count; y += 4, src += sp * 4, dst += dp * 4)
    {
        for (uint32_t x = 0; x < t.count; x++)
        {
            const Weights& l = t.line[x];
            const unsigned char* p = src + size_t(l.first) * 4;
            unsigned char* const d = dst + size_t(x) * 4;
            __m256d a = _mm256_setzero_pd(), b = a, c = a, e = a;
            for (uint32_t i = 0, n = l.end - l.first; i < n; i++, p += 4)
            {
                const __m256d w = _mm256_broadcast_sd(l.w + i);
                a = _mm256_add_pd(a, _mm256_mul_pd(Load(p), w));
                b = _mm256_add_pd(b, _mm256_mul_pd(Load(p + sp), w));
                c = _mm256_add_pd(c, _mm256_mul_pd(Load(p + sp * 2), w));
                e = _mm256_add_pd(e, _mm256_mul_pd(Load(p + sp * 3), w));
            }
            Store(d, a); Store(d + dp, b); Store(d + dp * 2, c); Store(d + dp * 3, e);
        }
    }
    for (; y < count; y++, src += sp, dst += dp)
        for (uint32_t x = 0; x < t.count; x++) OnePixel(src + size_t(t.line[x].first) * 4, 4, t.line[x], dst + size_t(x) * 4);
    _mm256_zeroupper();
}

// Rows y0..y1 of the target, the first of them at `dst`: source row after source row into sums for 64 pixels at a time,
// so memory is read along the rows. `src` is the picture's row `srcRow`.
inline void Columns(const unsigned char* src, uint32_t srcRow, ptrdiff_t sp, unsigned char* dst, ptrdiff_t dp, const Table& t, uint32_t width, uint32_t y0, uint32_t y1)
{
    constexpr uint32_t Block = 64;
    alignas(32) double sum[Block * 4];
    for (uint32_t y = y0; y < y1; y++, dst += dp)
    {
        const Weights& l = t.line[y];
        for (uint32_t x = 0; x < width; x += Block)
        {
            const uint32_t n = (std::min)(Block, width - x);
            for (uint32_t k = 0; k < n; k++) _mm256_store_pd(sum + k * 4, _mm256_setzero_pd());
            const unsigned char* p = src + static_cast<ptrdiff_t>(l.first - srcRow) * sp + size_t(x) * 4;
            for (uint32_t i = 0, rows = l.end - l.first; i < rows; i++, p += sp)
            {
                const __m256d w = _mm256_broadcast_sd(l.w + i);
                for (uint32_t k = 0; k < n; k++) _mm256_store_pd(sum + k * 4, _mm256_add_pd(_mm256_load_pd(sum + k * 4), _mm256_mul_pd(Load(p + k * 4), w)));
            }
            unsigned char* d = dst + size_t(x) * 4;
            for (uint32_t k = 0; k < n; k++) Store(d + k * 4, _mm256_load_pd(sum + k * 4));
        }
    }
    _mm256_zeroupper();
}

// The weights of one scaling along one axis, as the game's own code makes them. Empty when that fails.
class WeightTable
{
public:
    WeightTable() = default;
    WeightTable(unsigned char* module, void* filter, uint32_t target, uint32_t source) : module_(module)
    {
        reinterpret_cast<TableFn>(module + RvaTable)(&table_, filter, target, source);
        for (uint32_t i = 0; i < table_.count; i++)
        {
            valid_ &= table_.line[i].end >= table_.line[i].first && table_.line[i].end <= source;
            used_ += table_.line[i].end - table_.line[i].first;
        }
    }
    WeightTable(WeightTable&& o) noexcept { Swap(o); }
    WeightTable& operator=(WeightTable&& o) noexcept { Swap(o); return *this; }
    ~WeightTable()
    {
        if (!module_) return;
        const auto release = reinterpret_cast<void (*)(void*)>(module_ + RvaFree);
        for (uint32_t i = 0; i < table_.count; i++) release(const_cast<double*>(table_.line[i].w));
        release(table_.line);
    }
    explicit operator bool() const { return module_ && valid_; }
    const Table& Get() const { return table_; }
    uint64_t Used() const { return used_; }                                // weights of all target pixels together

private:
    void Swap(WeightTable& o)
    {
        std::swap(module_, o.module_);
        std::swap(table_, o.table_);
        std::swap(used_, o.used_);
        std::swap(valid_, o.valid_);
    }
    unsigned char* module_ = nullptr;
    Table table_ = {};
    uint64_t used_ = 0;
    bool valid_ = true;
};

// False: not a picture for this code; nothing was written.
inline bool Pass(void* engine, void* src, uint32_t size, uint32_t source, uint32_t left, int top, void* dst, uint32_t target, bool columns)
{
    auto u32 = [](size_t rva, void* bmp) { return reinterpret_cast<uint32_t (*)(void*)>(g_base + rva)(bmp); };
    auto bits = [](void* bmp) { return reinterpret_cast<unsigned char* (*)(void*)>(g_base + RvaBits)(bmp); };
    if (u32(RvaType, src) != 1 || u32(RvaType, dst) != 1 || (u32(RvaBpp, src) & 0xFFFF) != 32 || (u32(RvaBpp, dst) & 0xFFFF) != 32 || top < 0 || !size || !source || !target) return false;
    unsigned char* from = bits(src);
    unsigned char* to = bits(dst);
    if (!from || !to) return false;
    const WeightTable weights(g_base, static_cast<void**>(engine)[1], target, source);
    if (!weights) return false;
    const Table& t = weights.Get();
    const ptrdiff_t sp = u32(RvaPitch, src), dp = u32(RvaPitch, dst);
    const unsigned char* const first = from + top * sp + size_t(left) * 4;
    const uint32_t total = columns ? target : size;
    const uint64_t work = weights.Used() * size;                           // pixels times weights: about 1 ns each on one thread
    const uint32_t helpers = static_cast<uint32_t>((std::min)(uint64_t(parallelfor::MaxHelpers()), work / 50000));
    const uint32_t step = (std::max)(4u, (total / ((helpers + 1) * 8) + 3) & ~3u);
    parallelfor::Run(total, step, helpers, [&](uint32_t y0, uint32_t y1) {
        if (columns) Columns(first, 0, sp, to + y0 * dp, dp, t, size, y0, y1);
        else Rows(first + y0 * sp, sp, to + y0 * dp, dp, t, y1 - y0);
    });
    return true;
}

inline uint64_t Ticks() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return static_cast<uint64_t>(q.QuadPart); }
template <bool Cols> inline void Hook(void* engine, void* src, uint32_t size, uint32_t source, uint32_t left, int top, const void* palette, void* dst, uint32_t target)
{
    const uint64_t t0 = Ticks();
    if (!Pass(engine, src, size, source, left, top, dst, target, Cols))
    {
        g_left++;
        return (Cols ? g_columns : g_rows)(engine, src, size, source, left, top, palette, dst, target);
    }
    g_passes++; g_ticks += Ticks() - t0;
}

// ---- the four calls --------------------------------------------------------------------------
inline bool HasAvx2()
{
    int r[4];
    __cpuid(r, 0);
    if (r[0] < 7) return false;
    __cpuid(r, 1);
    if ((r[2] & (3 << 27)) != 3 << 27 || (_xgetbv(0) & 6) != 6) return false;    // AVX, and the system keeps its registers
    __cpuidex(r, 7, 0);
    return r[1] & (1 << 5);
}

inline uint64_t Hash(const unsigned char* p, size_t n)
{
    uint64_t h = 14695981039346656037ull;
    while (n--) h = (h ^ *p++) * 1099511628211ull;
    return h;
}
inline uint64_t HashCode(const unsigned char* r)                           // the passes with their callers, and the helpers called from here
{
    uint64_t h = Hash(r + RvaTable, RvaEnd - RvaTable);
    for (auto& f : { std::pair<size_t, size_t>(RvaType, 12), { RvaBpp, 48 }, { RvaPitch, 100 }, { RvaBits, 120 }, { RvaFree, 22 } }) h = h * 31 + Hash(r + f.first, f.second);
    return h;
}

inline const char* Check(const unsigned char* r)
{
    if (!r) return "resources.dll not loaded";
    if (!HasAvx2()) return "the processor has no AVX2";
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(r + reinterpret_cast<const IMAGE_DOS_HEADER*>(r)->e_lfanew);
    if (nt->OptionalHeader.SizeOfImage < RvaEnd || HashCode(r) != CodeHash) return "the image scaler differs from the known build (or is already redirected)";
    return nullptr;
}

// One 16-byte compare-exchange: two of the calls cross an 8-byte boundary, none a 16-byte one.
inline bool Retarget(unsigned char* call, const unsigned char* to)
{
    auto at = reinterpret_cast<LONG64*>(reinterpret_cast<uintptr_t>(call + 1) & ~uintptr_t(15));
    const size_t in = static_cast<size_t>(call + 1 - reinterpret_cast<unsigned char*>(at));
    const int64_t rel = to - (call + 5);
    if (in > 12 || rel != static_cast<int>(rel)) return false;
    const int r32 = static_cast<int>(rel);
    DWORD old;
    if (!VirtualProtect(at, 16, PAGE_EXECUTE_READWRITE, &old)) return false;
    alignas(16) LONG64 was[2]; memcpy(was, at, 16);
    LONG64 now[2];
    do { memcpy(now, was, 16); memcpy(reinterpret_cast<unsigned char*>(now) + in, &r32, 4); } while (!_InterlockedCompareExchange128(at, now[1], now[0], was));
    VirtualProtect(at, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 16);
    return true;
}

inline void Remove()
{
    if (!g_base) return;
    for (int i = 0; i < 4; i++) Retarget(g_base + RvaCalls[i], g_base + (i < 2 ? RvaRows : RvaColumns));
    // g_base and the stubs stay: a thread may be in one
}

inline const char* Install(unsigned char* r)
{
    if (const char* why = Check(r)) return why;
    const uintptr_t home = reinterpret_cast<uintptr_t>(r) & ~uintptr_t(0xFFFF);
    for (uintptr_t d = 0x10000; !g_stubs && d < 0x70000000; d += 0x10000)
        g_stubs = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(home - d), 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!g_stubs) return "no memory near the module";
    void* hooks[2] = { reinterpret_cast<void*>(&Hook<false>), reinterpret_cast<void*>(&Hook<true>) };
    for (int i = 0; i < 2; i++)
    {
        unsigned char* s = g_stubs + i * 16;                               // mov rax, hook; jmp rax
        s[0] = 0x48; s[1] = 0xB8; memcpy(s + 2, &hooks[i], 8); s[10] = 0xFF; s[11] = 0xE0;
    }
    g_rows = reinterpret_cast<PassFn>(r + RvaRows);
    g_columns = reinterpret_cast<PassFn>(r + RvaColumns);
    g_base = r;
    for (int i = 0; i < 4; i++)
        if (!Retarget(r + RvaCalls[i], g_stubs + (i < 2 ? 0 : 16))) { Remove(); return "could not write a call"; }
    return nullptr;
}
}
