// A decoder for the common PNG files: 8 bits per channel, RGB or RGBA, not interlaced. It writes the pixels that
// resources.dll makes of them with libpng and FreeImage: 32-bit BGRA, alpha 255 for RGB.
//
// It takes only files that are correct in every checked respect (chunk order, every CRC, one complete zlib stream of
// exactly the right length, its Adler sum). For all others the decoder fails and the shipped decoder answers, so
// what a damaged or unusual file does stays the same.
//
// The whole stream is unpacked into one buffer with a 64-bit bit reader and wide copies, while a second thread
// undoes the row filters behind it and others scale the finished rows. The caller must have checked for AVX2.
#pragma once
#include <windows.h>
#include <immintrin.h>
#include <intrin.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "picturescale.h"
#include "sharedwork.h"

namespace pngfast
{
constexpr uint32_t MaxSide = 16384;
constexpr uint32_t MaxPixels = 64u << 20;

struct Info
{
    uint32_t width, height, channels;                                      // channels: 3 or 4
};

inline uint32_t BigEndian32(const uint8_t* p)
{
    return _byteswap_ulong(*reinterpret_cast<const unsigned long __unaligned*>(p));
}

// ---- check sums ---------------------------------------------------------------------------
inline const std::array<uint32_t, 256>& CrcTable()
{
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t = {};
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t c = i;
            for (int bit = 0; bit < 8; bit++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    return table;
}

// The CRC-32 of zlib and PNG. Blocks of 64 bytes are folded with carry-less multiplication (Intel, "Fast CRC
// Computation for Generic Polynomials Using PCLMULQDQ Instruction", bit-reflected constants).
inline uint32_t Crc32(const uint8_t* p, size_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    if (n >= 64)
    {
        const auto load = [&p](size_t i) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p) + i); };
        const auto fold = [](__m128i x, __m128i k, __m128i in) {
            return _mm_xor_si128(_mm_xor_si128(_mm_clmulepi64_si128(x, k, 0x00), _mm_clmulepi64_si128(x, k, 0x11)), in);
        };
        const __m128i by64 = _mm_set_epi64x(0x1C6E41596, 0x154442BD4), by16 = _mm_set_epi64x(0x0CCAA009E, 0x1751997D0);
        __m128i a = _mm_xor_si128(load(0), _mm_cvtsi32_si128(static_cast<int>(crc))), b = load(1), c = load(2), d = load(3);
        for (p += 64, n -= 64; n >= 64; p += 64, n -= 64)
        {
            a = fold(a, by64, load(0)); b = fold(b, by64, load(1)); c = fold(c, by64, load(2)); d = fold(d, by64, load(3));
        }
        a = fold(fold(fold(a, by16, b), by16, c), by16, d);
        for (; n >= 16; p += 16, n -= 16) a = fold(a, by16, load(0));
        // 128 to 64 bits, then Barrett reduction to 32
        const __m128i low32 = _mm_setr_epi32(-1, 0, -1, 0);
        a = _mm_xor_si128(_mm_srli_si128(a, 8), _mm_clmulepi64_si128(a, by16, 0x10));
        a = _mm_xor_si128(_mm_srli_si128(a, 4), _mm_clmulepi64_si128(_mm_and_si128(a, low32), _mm_set_epi64x(0, 0x163CD6124), 0x00));
        const __m128i polynomial = _mm_set_epi64x(0x1F7011641, 0x1DB710641);
        __m128i q = _mm_clmulepi64_si128(_mm_and_si128(a, low32), polynomial, 0x10);
        q = _mm_clmulepi64_si128(_mm_and_si128(q, low32), polynomial, 0x00);
        crc = static_cast<uint32_t>(_mm_extract_epi32(_mm_xor_si128(a, q), 1));
    }
    const std::array<uint32_t, 256>& table = CrcTable();
    for (; n; n--) crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

class Adler32
{
public:
    void Add(const uint8_t* p, size_t n)
    {
        constexpr uint32_t Prime = 65521;
        constexpr size_t MostBlocks = 5552 / 32;                           // before the 32-bit sums could overflow
        const __m256i weights = _mm256_setr_epi8(32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17,
                                                 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1);
        while (n >= 32)
        {
            const size_t blocks = (std::min)(n / 32, MostBlocks);
            __m256i sums = _mm256_setzero_si256(), before = sums, weighted = sums;
            for (size_t i = 0; i < blocks; i++, p += 32)
            {
                const __m256i in = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
                before = _mm256_add_epi32(before, sums);
                sums = _mm256_add_epi32(sums, _mm256_sad_epu8(in, _mm256_setzero_si256()));
                weighted = _mm256_add_epi32(weighted, _mm256_madd_epi16(_mm256_maddubs_epi16(in, weights), _mm256_set1_epi16(1)));
            }
            b_ = static_cast<uint32_t>((b_ + uint64_t(a_) * 32 * blocks + uint64_t(Sum(before)) * 32 + Sum(weighted)) % Prime);
            a_ = (a_ + Sum(sums)) % Prime;
            n -= blocks * 32;
        }
        _mm256_zeroupper();
        for (; n; n--) { a_ += *p++; b_ += a_; }
        a_ %= Prime; b_ %= Prime;
    }
    uint32_t Value() const { return b_ << 16 | a_; }

private:
    static uint32_t Sum(__m256i v)
    {
        __m128i s = _mm_add_epi32(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
        s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0x4E));
        s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0xB1));
        return static_cast<uint32_t>(_mm_cvtsi128_si32(s));
    }
    uint32_t a_ = 1, b_ = 0;
};

// ---- inflate --------------------------------------------------------------------------------
// Table entries: bits 0-7 the code's length in bits, 8-15 the number of extra bits that follow it (or, for a link,
// the index bits of the second table), 16-30 the literal, base length, base distance or second table's start.
constexpr uint32_t Literal = 0x80000000u;
constexpr uint32_t KindShift = 13;                                         // two kind bits above the 5 of the extra count
constexpr uint32_t Link = 1u << KindShift, EndOfBlock = 2u << KindShift, Invalid = 3u << KindShift, KindMask = 3u << KindShift;
constexpr uint32_t Entry(uint32_t value, uint32_t extra) { return value << 16 | extra << 8; }

template <int IndexBits, int Room>
struct CodeTable
{
    uint32_t entries[Room];

    uint32_t Find(uint64_t bits) const
    {
        const uint32_t e = entries[bits & ((1u << IndexBits) - 1)];
        if ((e & (Literal | KindMask)) != Link) return e;
        return entries[(e >> 16) + ((bits >> IndexBits) & ((1u << (e >> 8 & 31)) - 1))];
    }

    // False for a set of lengths that is not a complete code. `symbols` gives each symbol's entry without its length.
    // A code of one symbol, which deflate allows for distances, is complete here too: its other half is Invalid.
    bool Build(const uint8_t* lengths, int count, const uint32_t* symbols, bool mayBeSmall)
    {
        uint16_t perLength[16] = {}, first[16], sorted[288];
        for (int i = 0; i < count; i++) perLength[lengths[i]]++;
        const int used = count - perLength[0];
        perLength[0] = 0;
        int left = 1;
        for (int n = 1; n < 16; n++)
        {
            left = left * 2 - perLength[n];
            if (left < 0) return false;
        }
        if (left && !(mayBeSmall && (used == 0 || (used == 1 && perLength[1])))) return false;
        first[1] = 0;
        for (int n = 1; n < 15; n++) first[n + 1] = static_cast<uint16_t>(first[n] + perLength[n]);
        for (int i = 0; i < count; i++) if (lengths[i]) sorted[first[lengths[i]]++] = static_cast<uint16_t>(i);

        constexpr uint32_t Size = 1u << IndexBits;
        if (left) std::fill_n(entries, Size, Invalid | 1);
        uint32_t code = 0, room = Size, second = 0, secondBits = 0, secondOf = ~0u;   // code: bit-reversed
        for (int n = 1, at = 0; n < 16; n++)
            for (int k = perLength[n]; k; k--, at++)
            {
                const uint32_t entry = symbols[sorted[at]] | static_cast<uint32_t>(n);
                if (n <= IndexBits)
                    for (uint32_t i = code; i < Size; i += 1u << n) entries[i] = entry;
                else
                {
                    if ((code & (Size - 1)) != secondOf)
                    {
                        // the second table must hold the longest code that starts with these bits
                        secondOf = code & (Size - 1);
                        secondBits = static_cast<uint32_t>(n - IndexBits);
                        int open = (1 << secondBits) - k;
                        for (int m = n; open > 0 && m < 15; secondBits++) open = open * 2 - perLength[++m];
                        second = room;
                        room += 1u << secondBits;
                        if (room > Room) return false;
                        entries[secondOf] = Entry(second, secondBits) | Link;
                    }
                    for (uint32_t i = code >> IndexBits; i < 1u << secondBits; i += 1u << (n - IndexBits)) entries[second + i] = entry;
                }
                // the next code: add one at the top of the reversed code
                uint32_t bit = 1u << (n - 1);
                while (code & bit) bit >>= 1;
                code = bit ? (code & (bit - 1)) | bit : 0;
            }
        return true;
    }
};

struct SymbolEntries
{
    uint32_t literalOrLength[288], distance[32], codeLength[19];
};
inline const SymbolEntries& Symbols()
{
    static const SymbolEntries entries = [] {
        SymbolEntries s = {};
        for (uint32_t i = 0; i < 256; i++) s.literalOrLength[i] = Literal | i << 16;
        s.literalOrLength[256] = EndOfBlock;
        for (uint32_t i = 0, base = 3; i < 28; i++)
        {
            const uint32_t extra = i < 8 ? 0 : i / 4 - 1;
            s.literalOrLength[257 + i] = Entry(base, extra);
            base += 1u << extra;
        }
        s.literalOrLength[285] = Entry(258, 0);
        s.literalOrLength[286] = s.literalOrLength[287] = Invalid;
        for (uint32_t i = 0, base = 1; i < 30; i++)
        {
            const uint32_t extra = i < 4 ? 0 : i / 2 - 1;
            s.distance[i] = Entry(base, extra);
            base += 1u << extra;
        }
        s.distance[30] = s.distance[31] = Invalid;
        for (uint32_t i = 0; i < 19; i++) s.codeLength[i] = Entry(i, 0);
        return s;
    }();
    return entries;
}

constexpr size_t InputSlack = 64;                                          // readable bytes after the stream
constexpr size_t OutputSlack = 320;                                        // writable bytes after the result

class Inflater
{
public:
    // `n` bytes of a zlib stream, InputSlack readable behind them; exactly `size` bytes must come out.
    Inflater(const uint8_t* in, size_t n, uint8_t* out, size_t size) : in_(in), inEnd_(in + n), begin_(out), out_(out), outEnd_(out + size) {}

    // Calls progress(bytes ready) after every block of codes and about every 64 KB. True only for a whole, correct stream
    // that ends with the input; the Adler sum it carries is left in Adler().
    template <class Progress>
    bool Run(const Progress& progress)
    {
        if (inEnd_ - in_ < 6) return false;
        const unsigned method = in_[0], flags = in_[1];
        if ((method & 15) != 8 || method >> 4 > 7 || flags & 32 || (method << 8 | flags) % 31) return false;
        window_ = size_t(256) << (method >> 4);
        inEnd_ -= 4;
        in_ += 2;
        for (bool last = false; !last;)
        {
            Refill();
            last = Take(1);
            const uint32_t kind = Take(2);
            if (kind == 0 ? !Stored() : !(kind == 1 ? FixedCodes() : kind == 2 && DynamicCodes()) || !Codes(progress)) return false;
            progress(static_cast<size_t>(out_ - begin_));
        }
        return in_ - count_ / 8 == inEnd_ && out_ == outEnd_;
    }
    uint32_t Adler() const { return BigEndian32(inEnd_); }

private:
    void Refill()                                                          // to 56 bits or more
    {
        bits_ |= *reinterpret_cast<const uint64_t __unaligned*>(in_) << count_;
        in_ += (63 - count_) >> 3;
        count_ |= 56;
    }
    bool InputOverrun() const { return in_ > inEnd_ + 8; }
    void Drop(uint32_t n) { bits_ >>= n; count_ -= n; }
    uint32_t Take(uint32_t n)
    {
        const uint32_t v = static_cast<uint32_t>(bits_) & ((1u << n) - 1);
        Drop(n);
        return v;
    }

    bool Stored()
    {
        Drop(count_ & 7);
        in_ -= count_ / 8;
        bits_ = 0;
        count_ = 0;
        if (inEnd_ - in_ < 4) return false;
        const uint32_t n = in_[0] | in_[1] << 8;
        if ((n ^ 0xFFFF) != static_cast<uint32_t>(in_[2] | in_[3] << 8)) return false;
        in_ += 4;
        if (inEnd_ - in_ < static_cast<ptrdiff_t>(n) || outEnd_ - out_ < static_cast<ptrdiff_t>(n)) return false;
        memcpy(out_, in_, n);
        in_ += n;
        out_ += n;
        return true;
    }

    bool FixedCodes()
    {
        uint8_t lengths[288 + 32];
        std::fill_n(lengths, 144, uint8_t(8));
        std::fill_n(lengths + 144, 112, uint8_t(9));
        std::fill_n(lengths + 256, 24, uint8_t(7));
        std::fill_n(lengths + 280, 8, uint8_t(8));
        std::fill_n(lengths + 288, 32, uint8_t(5));
        return codes_.Build(lengths, 288, Symbols().literalOrLength, false) && distances_.Build(lengths + 288, 32, Symbols().distance, false);
    }

    bool DynamicCodes()
    {
        static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
        const uint32_t literals = Take(5) + 257, distances = Take(5) + 1, lengthCodes = Take(4) + 4;
        if (literals > 286 || distances > 30) return false;
        uint8_t lengths[286 + 30] = {}, ofLengths[19] = {};
        for (uint32_t i = 0; i < lengthCodes; i++)
        {
            Refill();
            ofLengths[order[i]] = static_cast<uint8_t>(Take(3));
        }
        CodeTable<7, 128> table;
        if (!table.Build(ofLengths, 19, Symbols().codeLength, false)) return false;
        for (uint32_t i = 0; i < literals + distances;)
        {
            Refill();
            if (InputOverrun()) return false;
            const uint32_t e = table.Find(bits_), symbol = e >> 16;
            Drop(e & 0xFF);
            if (symbol < 16) { lengths[i++] = static_cast<uint8_t>(symbol); continue; }
            if (symbol == 16 && !i) return false;
            const uint8_t value = symbol == 16 ? lengths[i - 1] : 0;
            const uint32_t repeat = symbol == 16 ? 3 + Take(2) : symbol == 17 ? 3 + Take(3) : 11 + Take(7);
            if (repeat > literals + distances - i) return false;
            memset(lengths + i, value, repeat);
            i += repeat;
        }
        return lengths[256] && codes_.Build(lengths, static_cast<int>(literals), Symbols().literalOrLength, false)
            && distances_.Build(lengths + literals, static_cast<int>(distances), Symbols().distance, true);
    }

    // `length` bytes from `distance` back; writes up to 31 bytes too many.
    static void CopyMatch(uint8_t* to, size_t distance, uint32_t length)
    {
        uint8_t* const end = to + length;
        const uint8_t* from = to - distance;
        if (distance >= 16)
        {
            do
            {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(to), _mm_loadu_si128(reinterpret_cast<const __m128i*>(from)));
                to += 16;
                from += 16;
            } while (to < end);
            return;
        }
        // The pattern repeats within 16 bytes: spread it over a register and step by a whole number of repeats.
        alignas(16) uint8_t pattern[16];
        for (size_t i = 0; i < 16; i++) pattern[i] = from[i % distance];
        const __m128i repeated = _mm_load_si128(reinterpret_cast<const __m128i*>(pattern));
        const size_t step = 16 - 16 % distance;
        do
        {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(to), repeated);
            to += step;
        } while (to < end);
    }

    template <class Progress>
    bool Codes(const Progress& progress)
    {
        constexpr ptrdiff_t ReportEvery = 1 << 16;
        const uint8_t* report = out_ + ReportEvery;
        for (;;)
        {
            // A round writes at most 2 literals and one match of 258 bytes, 31 too many: OutputSlack covers it.
            if (out_ > outEnd_ || InputOverrun()) return false;
            if (out_ >= report)
            {
                progress(static_cast<size_t>(out_ - begin_));
                report = out_ + ReportEvery;
            }
            Refill();
            uint32_t e = codes_.Find(bits_);
            for (int literals = 0; e & Literal; literals++)                // three codes of 15 bits fit into one filling
            {
                *out_++ = static_cast<uint8_t>(e >> 16);
                Drop(e & 0xFF);
                if (literals == 2) break;
                e = codes_.Find(bits_);
            }
            if (e & Literal) continue;
            Refill();
            Drop(e & 0xFF);
            if (e & KindMask)
            {
                if ((e & KindMask) == EndOfBlock) return out_ <= outEnd_;
                return false;
            }
            const uint32_t length = (e >> 16) + Take(e >> 8 & 31);
            e = distances_.Find(bits_);
            if (e & KindMask) return false;
            Drop(e & 0xFF);
            const size_t distance = (e >> 16) + Take(e >> 8 & 31);
            if (distance > static_cast<size_t>(out_ - begin_) || distance > window_) return false;
            CopyMatch(out_, distance, length);
            out_ += length;
        }
    }

    const uint8_t* in_;
    const uint8_t* inEnd_;
    uint8_t* const begin_;
    uint8_t* out_;
    uint8_t* const outEnd_;
    size_t window_ = 0;
    uint64_t bits_ = 0;
    uint32_t count_ = 0;                                                   // valid bits in bits_
    CodeTable<11, 2048 + 1024> codes_;
    CodeTable<9, 512 + 512> distances_;
};

// ---- row filters ------------------------------------------------------------------------------
// One row: its filter undone and its pixels written as BGRA in the same step. `above` is the finished row above it,
// nullptr for the first. For RGB the alpha lane is arithmetic on leftovers and is set to 255 at the end.
// Reads up to 15 bytes behind the row; the caller's buffer has them.
template <uint32_t Channels>
bool UnfilterRow(const uint8_t* row, const uint8_t* above, uint8_t* to, uint32_t width)
{
    const __m128i order = Channels == 3 ? _mm_setr_epi8(2, 1, 0, 3, 5, 4, 3, 6, 8, 7, 6, 9, 11, 10, 9, 12)
                                        : _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
    const __m128i opaque = Channels == 3 ? _mm_set1_epi32(static_cast<int>(0xFF000000u)) : _mm_setzero_si128();
    const uint8_t filter = *row++;
    const uint32_t wide = width & ~3u;
    const auto four = [&](uint32_t x) { return _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(row + size_t(x) * Channels)), order); };
    const auto one = [&](uint32_t x) {
        int bytes;
        memcpy(&bytes, row + size_t(x) * Channels, 4);
        return _mm_shuffle_epi8(_mm_cvtsi32_si128(bytes), order);
    };
    const auto up = [&](uint32_t x) {
        int bytes;
        memcpy(&bytes, above + size_t(x) * 4, 4);
        return _mm_cvtsi32_si128(bytes);
    };
    const auto put = [&](uint32_t x, __m128i pixel) {
        const int bytes = _mm_cvtsi128_si32(_mm_or_si128(pixel, opaque));
        memcpy(to + size_t(x) * 4, &bytes, 4);
    };
    const auto putFour = [&](uint32_t x, __m128i pixels) { _mm_storeu_si128(reinterpret_cast<__m128i*>(to + size_t(x) * 4), _mm_or_si128(pixels, opaque)); };

    // Without a row above, zeros stand in its place: Up is None, and Paeth, which then always picks the left pixel, is Sub.
    __m128i left = _mm_setzero_si128();
    switch (above ? filter : filter == 2 ? 0 : filter == 4 ? 1 : filter)
    {
    case 0:
        for (uint32_t x = 0; x < wide; x += 4) putFour(x, four(x));
        for (uint32_t x = wide; x < width; x++) put(x, one(x));
        return true;
    case 1:
        for (uint32_t x = 0; x < wide; x += 4)
        {
            __m128i sum = four(x);
            sum = _mm_add_epi8(sum, _mm_slli_si128(sum, 4));
            sum = _mm_add_epi8(sum, _mm_slli_si128(sum, 8));
            sum = _mm_add_epi8(sum, left);
            putFour(x, sum);
            left = _mm_shuffle_epi32(sum, 0xFF);
        }
        for (uint32_t x = wide; x < width; x++) put(x, left = _mm_add_epi8(left, one(x)));
        return true;
    case 2:
        for (uint32_t x = 0; x < wide; x += 4) putFour(x, _mm_add_epi8(four(x), _mm_loadu_si128(reinterpret_cast<const __m128i*>(above + size_t(x) * 4))));
        for (uint32_t x = wide; x < width; x++) put(x, _mm_add_epi8(one(x), up(x)));
        return true;
    case 3:
        for (uint32_t x = 0; x < width; x++)
        {
            const __m128i b = above ? up(x) : _mm_setzero_si128();
            // rounded down: pavgb rounds up, by the lowest bit of the difference
            const __m128i mean = _mm_sub_epi8(_mm_avg_epu8(left, b), _mm_and_si128(_mm_xor_si128(left, b), _mm_set1_epi8(1)));
            put(x, left = _mm_add_epi8(one(x), mean));
        }
        return true;
    case 4:
    {
        const __m128i zero = _mm_setzero_si128();
        __m128i a = zero, c = zero;                                        // left and upper left, 16 bits a channel
        for (uint32_t x = 0; x < width; x++)
        {
            const __m128i b = _mm_unpacklo_epi8(up(x), zero);
            const __m128i towardsA = _mm_sub_epi16(b, c), towardsB = _mm_sub_epi16(a, c);
            const __m128i pa = _mm_abs_epi16(towardsA), pb = _mm_abs_epi16(towardsB), pc = _mm_abs_epi16(_mm_add_epi16(towardsA, towardsB));
            const __m128i least = _mm_min_epi16(pc, _mm_min_epi16(pa, pb));
            const __m128i nearest = _mm_blendv_epi8(_mm_blendv_epi8(c, b, _mm_cmpeq_epi16(least, pb)), a, _mm_cmpeq_epi16(least, pa));
            const __m128i pixel = _mm_add_epi8(one(x), _mm_packus_epi16(nearest, nearest));
            put(x, pixel);
            a = _mm_unpacklo_epi8(pixel, zero);
            c = b;
        }
        return true;
    }
    default: return false;
    }
}

// ---- the file ---------------------------------------------------------------------------------
struct FreeMemory { void operator()(uint8_t* p) const { free(p); } };
using Buffer = std::unique_ptr<uint8_t[], FreeMemory>;
inline Buffer Allocate(size_t n) { return Buffer(static_cast<uint8_t*>(malloc(n))); }

// The size of a picture this decoder may take, from the file's first 33 bytes; the rest of the file is not looked at.
inline bool ReadInfo(const uint8_t* file, size_t size, Info& info)
{
    static const uint8_t start[16] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R' };
    if (size < 57 || memcmp(file, start, sizeof start)) return false;
    info.width = BigEndian32(file + 16);
    info.height = BigEndian32(file + 20);
    const uint8_t depth = file[24], colour = file[25];
    info.channels = colour == 2 ? 3 : 4;
    return info.width - 1 < MaxSide && info.height - 1 < MaxSide && uint64_t(info.width) * info.height <= MaxPixels
        && depth == 8 && (colour == 2 || colour == 6) && !file[26] && !file[27] && !file[28];
}

// Chunks that change no pixel in the shipped decoder. A tRNS, bKGD, sBIT, PLTE or unknown chunk leaves the file to it, and
// so does a gamma other than 1/2.2 (45455), the only one for which it corrects no colours.
inline bool HarmlessChunk(uint32_t type, const uint8_t* body, uint32_t size)
{
    switch (type)
    {
    case 'pHYs': case 'tEXt': case 'zTXt': case 'iTXt': case 'tIME': case 'cHRM': case 'sRGB': case 'iCCP': case 'eXIf': return true;
    case 'gAMA': return size == 4 && BigEndian32(body) == 45455;
    default: return false;
    }
}

// The IDAT data joined into one buffer; nullptr when anything in the file is out of the ordinary.
inline Buffer JoinImageData(const uint8_t* file, size_t size, size_t& joined)
{
    constexpr uint32_t MaxOtherSize = 1 << 20, MaxOtherChunks = 64;
    Buffer data = Allocate(size + InputSlack);
    if (!data) return nullptr;
    enum { Before, Inside, After } place = Before;
    uint32_t others = 0;
    joined = 0;
    for (size_t at = 8; size - at >= 12;)
    {
        const uint32_t n = BigEndian32(file + at), type = BigEndian32(file + at + 4);
        if (n > size - at - 12) return nullptr;
        const uint8_t* const body = file + at + 8;
        if (Crc32(body - 4, size_t(n) + 4) != BigEndian32(body + n)) return nullptr;
        if (type == 'IDAT')
        {
            if (place == After) return nullptr;
            place = Inside;
            memcpy(data.get() + joined, body, n);
            joined += n;
        }
        else if (type == 'IEND')
        {
            if (n || place == Before) return nullptr;
            memset(data.get() + joined, 0, InputSlack);
            return data;
        }
        else if (at != 8)                                                  // the first one is the IHDR that ReadInfo checked
        {
            if (place == Inside) place = After;
            if (n > MaxOtherSize || ++others > MaxOtherChunks || !HarmlessChunk(type, body, n)) return nullptr;
        }
        at += size_t(n) + 12;
    }
    return nullptr;
}

// ---- the job --------------------------------------------------------------------------------------
// One step unpacks the stream, one undoes the filters behind it, and the finished rows are scaled behind that.
class Decoder : public sharedwork::Job
{
public:
    Decoder(const Info& info, Buffer stream, size_t streamSize, Buffer raw, size_t rawSize, std::shared_ptr<picturescale::Enlarger> enlarger)
        : info_(info), rowSize_(1 + size_t(info.width) * info.channels), stream_(std::move(stream)), raw_(std::move(raw)),
          enlarger_(std::move(enlarger)), inflater_(std::make_unique<Inflater>(stream_.get(), streamSize, raw_.get(), rawSize)) {}

private:
    sharedwork::Turn Step() override
    {
        const sharedwork::Turn scaled = enlarger_->Step([this](uint32_t, uint32_t to) { return rowsDone_.load(std::memory_order_acquire) >= to; });
        if (scaled == sharedwork::Turn::Worked) return scaled;
        if (!unpackTaken_.exchange(true))
        {
            if (!inflater_->Run([this](size_t bytes) { unpacked_.store(bytes, std::memory_order_release); })) Fail();
            return sharedwork::Turn::Worked;
        }
        if (!rowsTaken_.exchange(true))
        {
            if (!ReadRows()) Fail();
            return sharedwork::Turn::Worked;
        }
        return scaled;
    }

    bool ReadRows()
    {
        Adler32 adler;
        for (uint32_t y = 0; y < info_.height;)
        {
            uint32_t available = 0;
            if (!WaitUntil([&] { return (available = static_cast<uint32_t>(unpacked_.load(std::memory_order_acquire) / rowSize_)) > y; })) return false;
            constexpr uint32_t MostAtOnce = 16;                            // so that scaling can follow closely
            available = (std::min)(available, y + MostAtOnce);
            adler.Add(raw_.get() + y * rowSize_, (available - y) * rowSize_);
            for (; y < available; y++) if (!Row(y)) return false;
            rowsDone_.store(y, std::memory_order_release);
        }
        return adler.Value() == inflater_->Adler();
    }
    bool Row(uint32_t y) const
    {
        uint8_t* const to = enlarger_->Row(y);
        const uint8_t* const above = y ? enlarger_->Row(y - 1) : nullptr;
        const uint8_t* const row = raw_.get() + y * rowSize_;
        return info_.channels == 3 ? UnfilterRow<3>(row, above, to, info_.width) : UnfilterRow<4>(row, above, to, info_.width);
    }

    const Info info_;
    const size_t rowSize_;
    const Buffer stream_, raw_;
    const std::shared_ptr<picturescale::Enlarger> enlarger_;
    const std::unique_ptr<Inflater> inflater_;                             // on its own: it is written all the time, and the rest is read by other threads
    std::atomic<size_t> unpacked_{ 0 };                                    // bytes of raw_
    std::atomic<uint32_t> rowsDone_{ 0 };
    std::atomic<bool> unpackTaken_{ false }, rowsTaken_{ false };
};

// Starts on a picture that ReadInfo has taken; nullptr when the shipped decoder has to answer. The pixels are there when
// Finish returns true; the caller keeps the enlarger's target until then.
inline std::shared_ptr<Decoder> Start(const uint8_t* file, size_t size, const Info& info, std::shared_ptr<picturescale::Enlarger> enlarger)
{
    size_t packed;
    Buffer stream = JoinImageData(file, size, packed);
    if (!stream) return nullptr;
    const size_t rawSize = (1 + size_t(info.width) * info.channels) * info.height;
    Buffer raw = Allocate(rawSize + OutputSlack);
    if (!raw) return nullptr;
    auto decoder = std::make_shared<Decoder>(info, std::move(stream), packed, std::move(raw), rawSize, std::move(enlarger));
    constexpr size_t BytesPerHelper = 256 << 10;
    sharedwork::Job::Start(decoder, static_cast<uint32_t>(rawSize / BytesPerHelper));
    return decoder;
}
}
