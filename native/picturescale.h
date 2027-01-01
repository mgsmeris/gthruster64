// Scaling a picture while it is being decoded, and all its smaller sizes at once, with the bytes of resources.dll's
// FreeImage. Pixels are 32 bits. Used by pictures.h; needs AVX2.
//
// FreeImage scales with a triangle filter in two passes, one along the rows and one along the columns, and rounds to
// bytes after each. It sums weights in double precision, for every smaller size from the full picture again.
#pragma once
#include <immintrin.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "imgresize.h"
#include "picturestore.h"
#include "sharedwork.h"

namespace picturescale
{
using picturestore::Size;
using imgresize::WeightTable;

struct FreeMemory { void operator()(uint8_t* p) const { _aligned_free(p); } };
using Buffer = std::unique_ptr<uint8_t[], FreeMemory>;
inline Buffer Allocate(size_t n) { return Buffer(static_cast<uint8_t*>(_aligned_malloc(n, 64))); }

// FreeImage's CBilinearFilter: its virtual functions and the reach of the triangle.
struct TriangleFilter
{
    const void* functions;
    double width;
};

// ---- enlarging -----------------------------------------------------------------------------------
// Enlarging from S to T pixels, T a power of two, weighs at most two neighbours, by multiples of 1 / 2T that add up to
// 1. Integers give the exact sum. FreeImage's sum in double precision is off by less than 1e-9, and the nearest other
// fraction is 1 / 2T away from a half, so both round to the same byte unless the exact sum is a half. Then, and only
// then, FreeImage's own weights are used.
class Blend
{
public:
    struct Pair { uint32_t first; int weights; };                          // the two neighbours, and their weights as two 16-bit numbers

    // Empty for sizes the above does not cover.
    Blend() = default;
    Blend(uint32_t target, uint32_t source)
    {
        constexpr uint32_t LargestTarget = 8192;                           // for weights within 16 bits
        if (source < 2 || source >= target || target > LargestTarget || target & (target - 1)) return;
        whole_ = target * 2;
        pairs_.resize(target);
        for (uint32_t i = 0; i < target; i++)
        {
            // the target pixel's centre, from the centre of source pixel 0, in units of 1 / 2T
            const int64_t centre = (int64_t(i) * 2 + 1) * source - target;
            const int64_t at = std::clamp<int64_t>(centre, 0, int64_t(source - 1) * whole_);
            const uint32_t first = (std::min)(static_cast<uint32_t>(at / whole_), source - 2);
            const int second = static_cast<int>(at - int64_t(first) * whole_);
            pairs_[i] = { first, static_cast<int>(whole_) - second | second << 16 };
        }
    }
    explicit operator bool() const { return whole_ != 0; }

    // Target row y; `row0` is the source's row 0.
    void Column(const uint8_t* row0, ptrdiff_t pitch, uint32_t y, uint8_t* to, uint32_t width, const imgresize::Table& exact) const
    {
        const uint8_t* const a = row0 + static_cast<ptrdiff_t>(pairs_[y].first) * pitch;
        const uint8_t* const b = a + pitch;
        const __m256i weights = _mm256_set1_epi32(pairs_[y].weights), zero = _mm256_setzero_si256();
        const Rounding rounding(whole_);
        constexpr uint32_t Step = 8;
        const auto pixel = [&](uint32_t x) {
            const imgresize::Weights& l = exact.line[y];
            imgresize::OnePixel(row0 + static_cast<ptrdiff_t>(l.first) * pitch + size_t(x) * 4, pitch, l, to + size_t(x) * 4);
        };
        uint32_t x = 0;
        for (; x + Step <= width; x += Step)
        {
            const __m256i p = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + size_t(x) * 4)), q = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + size_t(x) * 4));
            const __m256i low = _mm256_unpacklo_epi8(p, q), high = _mm256_unpackhi_epi8(p, q);
            __m256i halves = zero;                                         // per 32-bit sum
            const auto sum = [&](__m256i words, int bit) {
                const __m256i s = _mm256_add_epi32(_mm256_madd_epi16(words, weights), rounding.half);
                halves = _mm256_or_si256(halves, _mm256_and_si256(_mm256_cmpeq_epi32(_mm256_and_si256(s, rounding.fraction), zero), _mm256_set1_epi32(bit)));
                return _mm256_srl_epi32(s, rounding.shift);
            };
            const __m256i s0 = sum(_mm256_unpacklo_epi8(low, zero), 1), s1 = sum(_mm256_unpackhi_epi8(low, zero), 2);
            const __m256i s2 = sum(_mm256_unpacklo_epi8(high, zero), 4), s3 = sum(_mm256_unpackhi_epi8(high, zero), 8);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(to + size_t(x) * 4), _mm256_packus_epi16(_mm256_packs_epi32(s0, s1), _mm256_packs_epi32(s2, s3)));
            if (_mm256_testz_si256(halves, halves)) continue;
            for (uint32_t i = 0; i < 4; i++)                               // sum i holds the pixels i and i + 4
            {
                const uint32_t found = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_slli_epi32(halves, static_cast<int>(7 - i)))) & 0x11111111u;
                if (found & 0xFFFF) pixel(x + i);
                if (found >> 16) pixel(x + i + 4);
            }
        }
        for (; x < width; x++) pixel(x);
    }

    // All target pixels of one row.
    void Row(const uint8_t* row, uint8_t* to, const imgresize::Table& exact) const
    {
        const Rounding rounding(whole_);
        const __m256i interleaved = _mm256_setr_epi8(0, -1, 4, -1, 1, -1, 5, -1, 2, -1, 6, -1, 3, -1, 7, -1, 0, -1, 4, -1, 1, -1, 5, -1, 2, -1, 6, -1, 3, -1, 7, -1);
        const uint32_t count = static_cast<uint32_t>(pairs_.size());       // a power of two, and not 1 or 2
        for (uint32_t x = 0; x < count; x += 4)
        {
            __m256i halves = _mm256_setzero_si256();
            const auto two = [&](uint32_t at, int shift) {
                const Pair &p = pairs_[at], &q = pairs_[at + 1];
                const auto load = [row](const Pair& pair) { return _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row + size_t(pair.first) * 4)); };
                const __m256i pixels = _mm256_inserti128_si256(_mm256_castsi128_si256(load(p)), load(q), 1);
                const __m256i weights = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_set1_epi32(p.weights)), _mm_set1_epi32(q.weights), 1);
                const __m256i s = _mm256_add_epi32(_mm256_madd_epi16(_mm256_shuffle_epi8(pixels, interleaved), weights), rounding.half);
                const __m256i half = _mm256_cmpeq_epi32(_mm256_and_si256(s, rounding.fraction), _mm256_setzero_si256());
                halves = _mm256_or_si256(halves, _mm256_slli_epi16(_mm256_abs_epi16(half), shift));
                return _mm256_srl_epi32(s, rounding.shift);
            };
            const __m256i words = _mm256_packs_epi32(two(x, 0), two(x + 2, 1));       // pixels 0 2 1 3
            const __m256i bytes = _mm256_packus_epi16(words, words);                  // 0 2 0 2 1 3 1 3
            _mm_storeu_si128(reinterpret_cast<__m128i*>(to + size_t(x) * 4), _mm_unpacklo_epi32(_mm256_castsi256_si128(bytes), _mm256_extracti128_si256(bytes, 1)));
            if (_mm256_testz_si256(halves, halves)) continue;
            const __m128i first = _mm256_castsi256_si128(halves), second = _mm256_extracti128_si256(halves, 1);
            const __m128i one = _mm_set1_epi16(1), other = _mm_set1_epi16(2);
            const auto fix = [&](__m128i found, __m128i bit, uint32_t at) {
                if (!_mm_testz_si128(found, bit)) imgresize::OnePixel(row + size_t(exact.line[at].first) * 4, 4, exact.line[at], to + size_t(at) * 4);
            };
            fix(first, one, x); fix(second, one, x + 1); fix(first, other, x + 2); fix(second, other, x + 3);
        }
    }

private:
    struct Rounding
    {
        __m256i half, fraction;
        __m128i shift;
        explicit Rounding(uint32_t whole)
            : half(_mm256_set1_epi32(static_cast<int>(whole / 2))), fraction(_mm256_set1_epi32(static_cast<int>(whole - 1))), shift(_mm_cvtsi32_si128(static_cast<int>(_tzcnt_u32(whole)))) {}
    };

    std::vector<Pair> pairs_;
    uint32_t whole_ = 0;                                                   // 2T
};

// Takes the rows of a picture from its decoder and makes the finished one from them: scaled up to the target's size and
// with the top row first. FreeImage sees pictures with the bottom row first, and so do the weights here.
class Enlarger
{
public:
    // False when there is no memory. `target`: rows of target.width pixels without gaps.
    bool Prepare(unsigned char* module, TriangleFilter& filter, Size real, Size size, uint8_t* target)
    {
        real_ = real;
        size_ = size;
        target_ = target;
        if (real == size) return true;
        blocks_ = (size.height + BlockRows - 1) / BlockRows;
        source_ = Allocate(real.Bytes());
        if (real.width != size.width) alongRows_ = WeightTable(module, &filter, size.width, real.width);
        if (real.height != size.height) alongColumns_ = WeightTable(module, &filter, size.height, real.height);
        rowBlend_ = Blend(size.width, real.width);
        columnBlend_ = Blend(size.height, real.height);
        return source_ && (real.width == size.width || alongRows_) && (real.height == size.height || alongColumns_);
    }

    // Where the decoder writes row y, counted from the top.
    uint8_t* Row(uint32_t y) const
    {
        const size_t pitch = size_t(real_.width) * 4;
        return source_ ? source_.get() + (real_.height - 1 - y) * pitch : target_ + y * pitch;
    }

    // Scales one block of rows if the decoded rows it needs are there. ready(from, to): whether rows from..to-1 are.
    template <class Ready>
    sharedwork::Turn Step(const Ready& ready)
    {
        uint32_t block = next_;
        if (block >= blocks_) return sharedwork::Turn::Over;
        const uint32_t top = block * BlockRows, rows = (std::min)(BlockRows, size_.height - top);
        const uint32_t to = size_.height - top, from = to - rows;          // the same rows counted from the bottom
        uint32_t sourceFrom = from, sourceTo = to;
        if (alongColumns_)
        {
            sourceFrom = alongColumns_.Get().line[from].first;
            sourceTo = alongColumns_.Get().line[to - 1].end;
        }
        if (!ready(real_.height - sourceTo, real_.height - sourceFrom) || !next_.compare_exchange_strong(block, block + 1)) return sharedwork::Turn::Nothing;
        Scale(from, to);
        return sharedwork::Turn::Worked;
    }

private:
    static constexpr uint32_t BlockRows = 16;

    void Scale(uint32_t from, uint32_t to) const
    {
        const ptrdiff_t sourcePitch = ptrdiff_t(real_.width) * 4, pitch = ptrdiff_t(size_.width) * 4;
        uint8_t* const last = target_ + (size_.height - 1 - from) * pitch; // the lowest row of the block
        const uint8_t* const source = source_.get();
        thread_local std::vector<uint8_t> between;                         // one row after the first pass
        between.resize(static_cast<size_t>(sourcePitch));
        for (uint32_t y = from; y < to; y++)
        {
            uint8_t* const finished = last - ptrdiff_t(y - from) * pitch;
            const uint8_t* row = source + y * sourcePitch;
            if (alongColumns_)
            {
                uint8_t* const scaled = alongRows_ ? between.data() : finished;
                if (columnBlend_) columnBlend_.Column(source, sourcePitch, y, scaled, real_.width, alongColumns_.Get());
                else imgresize::Columns(source, 0, sourcePitch, scaled, 0, alongColumns_.Get(), real_.width, y, y + 1);
                row = scaled;
            }
            if (!alongRows_) continue;
            if (rowBlend_) rowBlend_.Row(row, finished, alongRows_.Get());
            else imgresize::Rows(row, 0, finished, 0, alongRows_.Get(), 1);
        }
        _mm256_zeroupper();
    }

    Size real_ = {}, size_ = {};
    uint8_t* target_ = nullptr;
    Buffer source_;                                                        // the decoded picture, when it has to be scaled
    WeightTable alongRows_, alongColumns_;
    Blend rowBlend_, columnBlend_;
    uint32_t blocks_ = 0;
    std::atomic<uint32_t> next_{ 0 };
};

// ---- the smaller sizes ------------------------------------------------------------------------------
// For a side that is an exact 2^k times the target's, the weights are odd numbers over a power of two: pixel m of the
// rising half has (2m + 1), the falling half mirrors it. Sums over cells of 1, 2, 4... pixels give the results of all
// sizes in one pass over a row:
//     S = sum of p, M = sum of (2m + 1) p, m counted from the cell's first pixel
//     two cells of h pixels: S = S1 + S2, M = M1 + M2 + 2h S2
//     target pixel from its four cells a b c d: Ma + Mb + 2h Sb + 4h Sc - Mc + 2h Sd - Md, over 8h^2
// Double precision represents these sums exactly, so rounding the integer gives FreeImage's byte. The first and last
// pixel reach over the edge; their weights are divided by 7/8 or 3/4, which doubles cannot represent. The sum's error
// is far below the distance of any other fraction from a half, so only exact halves are left to FreeImage's arithmetic.
constexpr uint32_t MaxHalvings = 11;                                       // more would not fit 32 bits

// k when `source` is target * 2^k and the sums above apply, else 0.
inline uint32_t Halvings(uint32_t source, uint32_t target)
{
    for (uint32_t k = 1; k <= MaxHalvings; k++)
        if (source == target << k) return k;
    return 0;
}

class RowPyramid
{
public:
    // The cells of a row of `width` pixels, for targets of up to `halvings` halvings.
    RowPyramid(uint32_t width, uint32_t halvings) : width_(width), sums_(halvings + 1)
    {
        for (uint32_t k = 1; k <= halvings; k++) sums_[k].resize(size_t(width >> k) + 2);
    }

    // Level k from the row (k = 1) or from the cells below it. Call with k = 1, 2, 3... without a gap.
    void Level(uint32_t k, const uint8_t* row, uint8_t* to, const imgresize::Table& exact)
    {
        const uint32_t count = width_ >> k;
        if (k == 1) Halve(row, to, count); else FromCells(k, to, count);
        Edge(k, 0, row, to, exact);
        if (count > 1) Edge(k, count - 1, row, to, exact);
    }
    // The cells of 2^k pixels; needed for level k + 1 and above.
    void Combine(uint32_t k, const uint8_t* row)
    {
        Cell* const to = sums_[k].data() + 1;
        const uint32_t count = width_ >> k;
        if (k == 1)
        {
            const __m256i pairs = _mm256_setr_epi8(0, 4, 1, 5, 2, 6, 3, 7, 8, 12, 9, 13, 10, 14, 11, 15, 0, 4, 1, 5, 2, 6, 3, 7, 8, 12, 9, 13, 10, 14, 11, 15);
            const __m256i ones = _mm256_set1_epi8(1), moments = _mm256_set1_epi16(0x0301);
            uint32_t x = 0;
            for (; x + 4 <= count; x += 4)
            {
                const __m256i in = _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + size_t(x) * 8)), pairs);
                const __m256i s = _mm256_maddubs_epi16(in, ones), m = _mm256_maddubs_epi16(in, moments);
                const __m128i s0 = _mm256_castsi256_si128(s), s1 = _mm256_extracti128_si256(s, 1), m0 = _mm256_castsi256_si128(m), m1 = _mm256_extracti128_si256(m, 1);
                Put(to[x], s0, m0);
                Put(to[x + 1], _mm_srli_si128(s0, 8), _mm_srli_si128(m0, 8));
                Put(to[x + 2], s1, m1);
                Put(to[x + 3], _mm_srli_si128(s1, 8), _mm_srli_si128(m1, 8));
            }
            for (; x < count; x++)
            {
                const __m128i in = _mm_shuffle_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(row + size_t(x) * 8)), _mm256_castsi256_si128(pairs));
                Put(to[x], _mm_maddubs_epi16(in, _mm256_castsi256_si128(ones)), _mm_maddubs_epi16(in, _mm256_castsi256_si128(moments)));
            }
            return;
        }
        const Cell* const from = sums_[k - 1].data() + 1;
        for (uint32_t x = 0; x < count; x++)
        {
            const Cell& a = from[x * 2];
            const Cell& b = from[x * 2 + 1];
            to[x].sum = _mm_add_epi32(a.sum, b.sum);
            to[x].moment = _mm_add_epi32(_mm_add_epi32(a.moment, b.moment), _mm_slli_epi32(b.sum, static_cast<int>(k)));
        }
    }

private:
    struct Cell { __m128i sum, moment; };                                  // one 32-bit number per channel

    static void Put(Cell& cell, __m128i sum16, __m128i moment16) { cell = { _mm_cvtepu16_epi32(sum16), _mm_cvtepu16_epi32(moment16) }; }
    static __m128i Pixel(const uint8_t* p)
    {
        int bytes;
        memcpy(&bytes, p, 4);
        return _mm_cvtepu8_epi32(_mm_cvtsi32_si128(bytes));
    }

    // (a + 3b + 3c + d + 4) / 8 over pixels 2x - 1 .. 2x + 2; the edges are made again by Edge.
    static void Halve(const uint8_t* row, uint8_t* to, uint32_t count)
    {
        const auto wide = [](const uint8_t* p) { return _mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p))); };
        uint32_t x = 1;
        const __m256i half = _mm256_set1_epi16(4);
        for (; x + 9 <= count; x += 8)
        {
            __m256i sums[2];
            for (uint32_t i = 0; i < 2; i++)
            {
                const uint8_t* const p = row + size_t(x + i * 4) * 8;
                // pixels 2x-1..: outer a d and inner b c, each register four pixels, of which every second is used
                const __m256i outer0 = wide(p - 4), inner0 = wide(p), inner1 = wide(p + 4), outer1 = wide(p + 8);
                const __m256i inner2 = wide(p + 16), inner3 = wide(p + 20), outer2 = wide(p + 12), outer3 = wide(p + 24);
                const auto sum = [&half](__m256i a, __m256i b, __m256i c, __m256i d) {
                    const __m256i inner = _mm256_add_epi16(b, c);
                    return _mm256_srli_epi16(_mm256_add_epi16(_mm256_add_epi16(_mm256_add_epi16(a, d), half), _mm256_add_epi16(inner, _mm256_slli_epi16(inner, 1))), 3);
                };
                const __m256i low = sum(outer0, inner0, inner1, outer1), high = sum(outer2, inner2, inner3, outer3);
                // the wanted pixels are 0 and 2 of each: 64-bit lanes 0 and 2
                sums[i] = _mm256_permute4x64_epi64(_mm256_unpacklo_epi64(low, high), _MM_SHUFFLE(3, 1, 2, 0));
            }
            const __m256i packed = _mm256_permute4x64_epi64(_mm256_packus_epi16(sums[0], sums[1]), _MM_SHUFFLE(3, 1, 2, 0));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(to + size_t(x) * 4), packed);
        }
        for (; x + 1 < count; x++)
            for (uint32_t c = 0; c < 4; c++)
            {
                const uint8_t* const p = row + size_t(x) * 8 + c;
                to[size_t(x) * 4 + c] = static_cast<uint8_t>((p[-4] + 3 * (p[0] + p[4]) + p[8] + 4) >> 3);
            }
    }

    __m128i Sum(uint32_t k, uint32_t x) const                              // over 2^(2k+1); cells beyond the row are zero
    {
        const Cell* const c = sums_[k - 1].data() + size_t(x) * 2;
        const int h2 = static_cast<int>(k), h4 = h2 + 1;
        const __m128i rising = _mm_add_epi32(_mm_add_epi32(c[0].moment, c[1].moment), _mm_slli_epi32(c[1].sum, h2));
        const __m128i falling = _mm_sub_epi32(_mm_add_epi32(_mm_slli_epi32(c[2].sum, h4), _mm_slli_epi32(c[3].sum, h2)), _mm_add_epi32(c[2].moment, c[3].moment));
        return _mm_add_epi32(rising, falling);
    }
    void FromCells(uint32_t k, uint8_t* to, uint32_t count) const
    {
        const int shift = static_cast<int>(2 * k + 1);
        const __m128i half = _mm_set1_epi32(1 << (shift - 1));
        for (uint32_t x = 1; x + 1 < count; x++)
        {
            const __m128i rounded = _mm_srli_epi32(_mm_add_epi32(Sum(k, x), half), shift);
            const __m128i words = _mm_packs_epi32(rounded, rounded);
            const int bytes = _mm_cvtsi128_si32(_mm_packus_epi16(words, words));
            memcpy(to + size_t(x) * 4, &bytes, 4);
        }
    }
    void Edge(uint32_t k, uint32_t x, const uint8_t* row, uint8_t* to, const imgresize::Table& exact) const
    {
        const uint32_t count = width_ >> k;
        __m128i sum;
        if (k == 1)
        {
            const __m128i b = Pixel(row + size_t(x) * 8), c = Pixel(row + size_t(x) * 8 + 4);
            const __m128i inner = _mm_add_epi32(b, c);
            sum = _mm_add_epi32(inner, _mm_slli_epi32(inner, 1));
            if (x) sum = _mm_add_epi32(sum, Pixel(row + size_t(x) * 8 - 4));
            if (x + 1 < count) sum = _mm_add_epi32(sum, Pixel(row + size_t(x) * 8 + 8));
        }
        else sum = Sum(k, x);
        const double whole = static_cast<double>(1u << (2 * k + 1)), missing = whole / 8;
        const double divisor = whole - missing * ((x == 0) + (x + 1 == count));
        const __m256d value = _mm256_add_pd(_mm256_div_pd(_mm256_cvtepi32_pd(sum), _mm256_set1_pd(divisor)), _mm256_set1_pd(0.5));
        // a whole number here is an exact half before rounding
        constexpr double TooClose = 1e-9;
        const __m256d distance = _mm256_andnot_pd(_mm256_set1_pd(-0.0), _mm256_sub_pd(value, _mm256_round_pd(value, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC)));
        uint8_t* const pixel = to + size_t(x) * 4;
        if (_mm256_movemask_pd(_mm256_cmp_pd(distance, _mm256_set1_pd(TooClose), _CMP_LT_OQ)))
        {
            return imgresize::OnePixel(row + size_t(exact.line[x].first) * 4, 4, exact.line[x], pixel);
        }
        const __m128i words = _mm_packs_epi32(_mm256_cvttpd_epi32(value), _mm_setzero_si128());
        const int bytes = _mm_cvtsi128_si32(_mm_packus_epi16(words, words));
        memcpy(pixel, &bytes, 4);
    }

    uint32_t width_;
    std::vector<std::vector<Cell>> sums_;                                  // [k]: cells of 2^k pixels, with a zero cell at both ends
};

// A target row from the 2^(k+1) source rows from `first` on, with the weights 1, 3, 5 ... 5, 3, 1. Target row y starts
// at source row (y - 1/2) 2^k; not for the first and last one.
inline void ScaleColumns(const uint8_t* first, size_t sourcePitch, uint8_t* to, uint32_t width, uint32_t k)
{
    const uint32_t half = 1u << k;
    const __m256i round = _mm256_set1_epi32(1 << (2 * k));
    const __m128i shift = _mm_cvtsi32_si128(static_cast<int>(2 * k + 1));
    constexpr uint32_t Step = 8;                                           // pixels
    alignas(32) uint8_t lastSource[Step * 4], lastTarget[Step * 4];
    for (uint32_t x = 0; x < width; x += Step)
    {
        const uint32_t n = (std::min)(Step, width - x);
        __m256i sums[4] = { round, round, round, round };
        for (uint32_t i = 0; i < half * 2; i += 2)
        {
            const auto load = [&](uint32_t row) {
                const uint8_t* p = first + row * sourcePitch + size_t(x) * 4;
                if (n < Step)
                {
                    memcpy(lastSource, p, size_t(n) * 4);
                    p = lastSource;
                }
                return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
            };
            const auto weight = [half](uint32_t row) { return static_cast<int>(row < half ? 2 * row + 1 : 4 * half - 2 * row - 1); };
            const __m256i a = load(i), b = load(i + 1), zero = _mm256_setzero_si256();
            const __m256i weights = _mm256_set1_epi32(weight(i) | weight(i + 1) << 16);
            const __m256i low = _mm256_unpacklo_epi8(a, b), high = _mm256_unpackhi_epi8(a, b);
            sums[0] = _mm256_add_epi32(sums[0], _mm256_madd_epi16(_mm256_unpacklo_epi8(low, zero), weights));
            sums[1] = _mm256_add_epi32(sums[1], _mm256_madd_epi16(_mm256_unpackhi_epi8(low, zero), weights));
            sums[2] = _mm256_add_epi32(sums[2], _mm256_madd_epi16(_mm256_unpacklo_epi8(high, zero), weights));
            sums[3] = _mm256_add_epi32(sums[3], _mm256_madd_epi16(_mm256_unpackhi_epi8(high, zero), weights));
        }
        for (__m256i& sum : sums) sum = _mm256_srl_epi32(sum, shift);
        const __m256i bytes = _mm256_packus_epi16(_mm256_packs_epi32(sums[0], sums[1]), _mm256_packs_epi32(sums[2], sums[3]));
        if (n == Step) _mm256_storeu_si256(reinterpret_cast<__m256i*>(to + size_t(x) * 4), bytes);
        else
        {
            _mm256_store_si256(reinterpret_cast<__m256i*>(lastTarget), bytes);
            memcpy(to + size_t(x) * 4, lastTarget, size_t(n) * 4);
        }
    }
}

// All smaller sizes of a picture, the largest first. Each is made from the full picture, as FreeImage would.
//
// The first step of the job goes over the picture in blocks of rows. The three largest levels are finished there, from a
// few rows more than the block; for the others the rows are kept until all are there, and scaled along the columns then.
class SmallerSizes : public sharedwork::Job
{
public:
    struct Level
    {
        Size size;
        uint8_t* pixels;
    };

    // nullptr when there is no memory or a level is larger than the picture.
    static std::shared_ptr<SmallerSizes> Make(unsigned char* module, TriangleFilter& filter, const uint8_t* full, Size size, const std::vector<Level>& levels)
    {
        auto job = std::make_shared<SmallerSizes>(full, size);
        size_t between = 0;
        for (const Level& level : levels)
        {
            if (level.size.width > size.width || level.size.height > size.height || level.size == size) return nullptr;
            LevelWork work = { level };
            if (level.size.width != size.width)
            {
                work.alongRows = WeightTable(module, &filter, level.size.width, size.width);
                if (!work.alongRows) return nullptr;
            }
            if (level.size.height != size.height)
            {
                work.alongColumns = WeightTable(module, &filter, level.size.height, size.height);
                if (!work.alongColumns) return nullptr;
            }
            work.widthHalvings = Halvings(size.width, level.size.width);
            work.heightHalvings = Halvings(size.height, level.size.height);
            // The pyramid makes its levels in order; one that does not continue it is scaled on its own.
            if (work.widthHalvings == job->halvings_ + 1) job->halvings_++; else work.widthHalvings = 0;
            work.inBlocks = work.widthHalvings && work.heightHalvings && work.heightHalvings <= BlockHalvings;
            if (work.alongColumns && !work.inBlocks)
            {
                job->columnBlocks_ += Blocks(level.size.height);
                if (work.alongRows) work.betweenAt = between, between += size_t(level.size.width) * size.height * 4;
            }
            job->levels_.push_back(std::move(work));
        }
        job->between_ = Allocate(between + 1);
        if (!job->between_) return nullptr;
        for (LevelWork& work : job->levels_)
            work.scaledRows = !work.alongRows ? const_cast<uint8_t*>(full) : work.alongColumns ? job->between_.get() + work.betweenAt : work.pixels;
        return job;
    }
    SmallerSizes(const uint8_t* full, Size size) : full_(full), size_(size), rowBlocks_((size.height + RowsPerBlock - 1) / RowsPerBlock) {}

    uint32_t UsefulHelpers() const { return static_cast<uint32_t>((std::min)(size_.Bytes() >> 18, size_t(parallelfor::MaxHelpers()))); }

private:
    struct LevelWork : Level
    {
        WeightTable alongRows, alongColumns;
        size_t betweenAt = 0;
        uint8_t* scaledRows = nullptr;                                     // the picture after the first pass, for the second step
        uint32_t widthHalvings = 0, heightHalvings = 0;
        bool inBlocks = false;                                             // finished in the first step
    };
    static constexpr uint32_t RowsPerBlock = 64, TargetRowsPerBlock = 8;
    static constexpr uint32_t BlockHalvings = 3, BlockOverlap = 1u << (BlockHalvings - 1);
    static uint32_t Blocks(uint32_t rows) { return (rows + TargetRowsPerBlock - 1) / TargetRowsPerBlock; }

    sharedwork::Turn Step() override
    {
        if (nextRowBlock_.load(std::memory_order_relaxed) < rowBlocks_)
        {
            const uint32_t block = nextRowBlock_++;
            if (block < rowBlocks_)
            {
                if (!ScaleRows(block * RowsPerBlock, (std::min)(size_.height, (block + 1) * RowsPerBlock))) Fail();
                rowBlocksDone_++;
                return sharedwork::Turn::Worked;
            }
        }
        if (nextColumnBlock_.load(std::memory_order_relaxed) >= columnBlocks_) return sharedwork::Turn::Over;
        if (rowBlocksDone_ < rowBlocks_) return sharedwork::Turn::Nothing;
        uint32_t block = nextColumnBlock_++;
        if (block >= columnBlocks_) return sharedwork::Turn::Over;
        for (const LevelWork& level : levels_)
        {
            if (!level.alongColumns || level.inBlocks) continue;
            const uint32_t blocks = Blocks(level.size.height);
            if (block < blocks)
            {
                ScaleLevelColumns(level, level.scaledRows, 0, block * TargetRowsPerBlock, (std::min)(level.size.height, (block + 1) * TargetRowsPerBlock));
                break;
            }
            block -= blocks;
        }
        return sharedwork::Turn::Worked;
    }

    // False when there is no memory.
    bool ScaleRows(uint32_t from, uint32_t to) const
    {
        const size_t pitch = size_t(size_.width) * 4;
        const uint32_t first = from - (std::min)(from, BlockOverlap), end = (std::min)(size_.height, to + BlockOverlap);
        std::vector<Buffer> blocks(levels_.size());                        // rows first..end-1 of the levels finished here
        for (size_t i = 0; i < levels_.size(); i++)
            if (levels_[i].inBlocks && !(blocks[i] = Allocate(size_t(levels_[i].size.width) * 4 * (end - first)))) return false;
        RowPyramid pyramid(size_.width, halvings_);
        for (uint32_t y = first; y < end; y++)
        {
            const bool inside = y >= from && y < to;
            const uint8_t* const row = full_ + y * pitch;
            for (size_t i = 0; i < levels_.size(); i++)
            {
                const LevelWork& level = levels_[i];
                if (!level.alongRows || (!inside && !blocks[i])) continue;
                uint8_t* const target = blocks[i] ? blocks[i].get() + (y - first) * size_t(level.size.width) * 4 : level.scaledRows + y * size_t(level.size.width) * 4;
                if (!level.widthHalvings) imgresize::Rows(row, 0, target, 0, level.alongRows.Get(), 1);
                else
                {
                    pyramid.Level(level.widthHalvings, row, target, level.alongRows.Get());
                    if (level.widthHalvings < halvings_) pyramid.Combine(level.widthHalvings, row);
                }
            }
        }
        for (size_t i = 0; i < levels_.size(); i++)
            if (blocks[i]) ScaleLevelColumns(levels_[i], blocks[i].get(), first, from >> levels_[i].heightHalvings, to >> levels_[i].heightHalvings);
        _mm256_zeroupper();
        return true;
    }

    // Rows from..to-1 of a level. `rows`: the picture after the first pass, from its row `firstRow` on.
    static void ScaleLevelColumns(const LevelWork& level, const uint8_t* rows, uint32_t firstRow, uint32_t from, uint32_t to)
    {
        const size_t pitch = size_t(level.size.width) * 4;
        const uint32_t k = level.heightHalvings;
        for (uint32_t y = from; y < to; y++)
        {
            uint8_t* const row = level.pixels + y * pitch;
            if (k && y && y + 1 < level.size.height) ScaleColumns(rows + ((size_t(y) << k) - (size_t(1) << (k - 1)) - firstRow) * pitch, pitch, row, level.size.width, k);
            else imgresize::Columns(rows, firstRow, static_cast<ptrdiff_t>(pitch), row, 0, level.alongColumns.Get(), level.size.width, y, y + 1);
        }
        _mm256_zeroupper();
    }

    const uint8_t* const full_;
    const Size size_;
    std::vector<LevelWork> levels_;
    Buffer between_;
    uint32_t halvings_ = 0;                                                // of the rows, done by the pyramid
    const uint32_t rowBlocks_;
    uint32_t columnBlocks_ = 0;
    std::atomic<uint32_t> nextRowBlock_{ 0 }, rowBlocksDone_{ 0 }, nextColumnBlock_{ 0 };
};
}
