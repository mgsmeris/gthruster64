// A decoder for the common JPEG files: 8 bits per sample, Huffman coded, baseline or progressive, grey or YCbCr. It
// writes the pixels that resources.dll makes of them with the IJG library (version 10, 2026) and FreeImage: 32-bit
// BGRA with alpha 255. FreeImage asks the library for its fast integer inverse transform (jidctfst) and for no
// smoothing of the colour samples; the transform here does the same 32-bit arithmetic on eight columns at a time.
//
// It takes only files that are correct in every checked respect: the order of the markers, complete scans, and, for a
// progressive file, every coefficient sent to its last bit (else the library smooths the blocks). For all others
// the decoder fails and the shipped decoder answers, so what a damaged or unusual file does stays the same.
//
// The stages overlap on several threads. The Huffman codes of one scan can only be read in order, but restart intervals
// are independent of each other, and a progressive scan follows the earlier scans of the same coefficients one row of
// blocks behind. Rows of blocks become pixels as soon as all scans have passed them, and finished rows are scaled.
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
#include <vector>

#include "picturescale.h"
#include "sharedwork.h"

namespace jpegfast
{
constexpr uint32_t MaxSide = 16384, MaxPixels = 64u << 20;
constexpr uint32_t BlockSide = 8, BlockValues = 64;

inline uint32_t BigEndian16(const uint8_t* p) { return static_cast<uint32_t>(p[0] << 8 | p[1]); }
inline uint32_t DivideUp(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

// Places in a block in the order of the file.
constexpr uint8_t ZigZag[BlockValues] = { 0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
                                          35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };

// ---- Huffman codes ------------------------------------------------------------------------------
// The low nibble of every symbol is the number of value bits that follow the code. An entry for the next IndexBits bits:
// bits 0-7 the bits to drop, 8-15 the symbol, 16-31 the value if it lies within the index (then it is never 0, and its
// bits are counted in the ones to drop). An entry of 0 is a longer code.
struct CodeTable
{
    static constexpr int IndexBits = 10;
    uint32_t entries[1 << IndexBits];
    uint64_t limits[18];                                                   // [n]: first 16-bit prefix that is no code of up to n bits
    int firstSymbol[17];                                                   // [n]: index of a code of n bits minus the code
    uint8_t symbols[256];

    // False for lengths that are no prefix code. `perLength[n - 1]`: number of codes with n bits.
    bool Build(const uint8_t* perLength, const uint8_t* symbolList, uint32_t count)
    {
        memset(this, 0, sizeof *this);
        memcpy(symbols, symbolList, count);
        uint32_t code = 0;
        int index = 0;
        for (int n = 1; n <= 16; n++, code <<= 1)
        {
            const uint32_t end = code + perLength[n - 1];
            if (end > 1u << n || (perLength[n - 1] && end == 1u << n)) return false;     // the library refuses a code of ones only
            firstSymbol[n] = index - static_cast<int>(code);
            for (int i = 0; i < perLength[n - 1]; i++, index++, code++)
                if (n <= IndexBits) Enter(code, n, symbols[index]);
            limits[n] = uint64_t(code) << (16 - n);
        }
        limits[17] = ~0ull;
        return true;
    }

private:
    void Enter(uint32_t code, int length, uint32_t symbol)
    {
        const int free = IndexBits - length, size = static_cast<int>(symbol & 15);
        for (uint32_t rest = 0; rest < 1u << free; rest++)
        {
            uint32_t entry = symbol << 8 | static_cast<uint32_t>(length);
            if (size && size <= free)
            {
                const int bits = static_cast<int>(rest >> (free - size));
                const int value = bits < 1 << (size - 1) ? bits - (1 << size) + 1 : bits;
                entry = static_cast<uint32_t>(value) << 16 | symbol << 8 | static_cast<uint32_t>(length + size);
            }
            entries[code << free | rest] = entry;
        }
    }
};

// The codes of one restart interval, without the zero bytes that follow an FF in the file.
class BitReader
{
public:
    BitReader(const uint8_t* begin, const uint8_t* end) : at_(begin), end_(end) {}

    void Refill()                                                          // to 56 bits or more
    {
        bits_ |= _byteswap_uint64(*reinterpret_cast<const uint64_t __unaligned*>(at_)) >> count_;
        at_ += (63 - count_) >> 3;
        count_ |= 56;
    }
    void Drop(uint32_t n) { bits_ <<= n; count_ -= n; }
    uint32_t Take(uint32_t n)                                              // 1 to 16
    {
        const uint32_t v = static_cast<uint32_t>(bits_ >> (64 - n));
        Drop(n);
        return v;
    }
    uint32_t Index() const { return static_cast<uint32_t>(bits_ >> (64 - CodeTable::IndexBits)); }

    // Drops the code of a symbol without its value bits. False for bits that are no code.
    bool Symbol(const CodeTable& table, uint32_t& symbol)
    {
        const uint32_t entry = table.entries[Index()];
        if (entry)
        {
            symbol = entry >> 8 & 0xFF;
            Drop((entry & 0xFF) - (entry >> 16 ? symbol & 15 : 0));
            return true;
        }
        const uint32_t prefix = static_cast<uint32_t>(bits_ >> 48);
        int n = CodeTable::IndexBits + 1;
        while (prefix >= table.limits[n]) n++;
        if (n > 16) return false;
        symbol = table.symbols[static_cast<uint8_t>(table.firstSymbol[n] + static_cast<int>(prefix >> (16 - n)))];
        Drop(static_cast<uint32_t>(n));
        return true;
    }
    // A symbol with its value; 31 bits at most.
    bool SymbolAndValue(const CodeTable& table, uint32_t& symbol, int& value)
    {
        const uint32_t entry = table.entries[Index()];
        if (entry >> 16)
        {
            symbol = entry >> 8 & 0xFF;
            value = static_cast<int>(entry) >> 16;
            Drop(entry & 0xFF);
            return true;
        }
        if (!Symbol(table, symbol)) return false;
        const uint32_t size = symbol & 15;
        value = size ? Extend(Take(size), size) : 0;
        return true;
    }
    static int Extend(uint32_t bits, uint32_t size)
    {
        return bits < 1u << (size - 1) ? static_cast<int>(bits) - (1 << size) + 1 : static_cast<int>(bits);
    }

    // Whether more was read than there is. To be asked often enough that reading stays within Slack.
    bool Overrun() const { return at_ - count_ / 8 > end_; }
    bool AtEnd() const                                                     // all read, apart from the bits that fill the last byte
    {
        const ptrdiff_t left = (end_ - at_) * 8 + static_cast<ptrdiff_t>(count_);
        return left >= 0 && left < 8;
    }

private:
    const uint8_t* at_;
    const uint8_t* const end_;
    uint64_t bits_ = 0;
    uint32_t count_ = 0;                                                   // valid bits in bits_, from the top
};
constexpr size_t Slack = 8192;                                             // more than one unit of ten blocks can take

// ---- the file --------------------------------------------------------------------------------------
struct Component
{
    uint8_t id, across, down, quantTable;                                  // across, down: blocks per unit
    uint32_t blocksWide, blocksHigh;                                       // that hold samples
    uint32_t stride;                                                       // blocks per row in memory, whole units
    int16_t* coefficients;                                                 // blocks in the order of their places, not of the file
    std::shared_ptr<const std::array<int32_t, BlockValues>> multipliers;   // from the component's first scan on
    int8_t bitsMissing[BlockValues];                                       // progressive: lowest bits still to come, -1 for all
};

struct Interval { const uint8_t *begin, *end; };                           // between restart markers

struct Scan
{
    uint32_t components[3], count;
    std::shared_ptr<const CodeTable> dc[3], ac[3];
    uint32_t first, last, high, low;                                       // coefficients, and the bit places of a progressive scan
    uint32_t unitsWide, unitsHigh, restart;                                // restart: units per interval, all when there are none
    std::vector<Interval> intervals;
};

struct Info { uint32_t width, height; };

class File
{
public:
    std::vector<Component> components;
    std::vector<Scan> scans;
    Info info = {};
    uint32_t mostAcross = 1, mostDown = 1, unitRows = 0;
    bool progressive = false;

    // False for anything that is not plain and whole.
    bool Read(const uint8_t* file, size_t size)
    {
        if (size < 4 || file[0] != 0xFF || file[1] != 0xD8) return false;
        codes_.reset(static_cast<uint8_t*>(malloc(size + Slack)));
        if (!codes_) return false;
        codesEnd_ = codes_.get();
        for (size_t at = 2;;)
        {
            if (size - at < 4 || file[at] != 0xFF)
            {
                return size - at >= 2 && file[at] == 0xFF && file[at + 1] == 0xD9 && Complete();
            }
            const uint8_t marker = file[at + 1];
            if (marker == 0xFF) { at++; continue; }
            if (marker == 0xD9) return Complete();
            const uint32_t length = BigEndian16(file + at + 2);
            if (length < 2 || length > size - at - 2) return false;
            const uint8_t* const body = file + at + 4;
            const uint32_t bodySize = length - 2;
            at += 2 + size_t(length);
            bool good = true;
            switch (marker)
            {
            case 0xC0: case 0xC1: case 0xC2: good = ReadFrame(marker, body, bodySize); break;
            case 0xC4: good = ReadCodeTables(body, bodySize); break;
            case 0xDB: good = ReadQuantTables(body, bodySize); break;
            case 0xDD: good = bodySize == 2; if (good) restart_ = BigEndian16(body); break;
            case 0xDA: good = ReadScan(body, bodySize) && ReadCodes(file, size, at); break;
            case 0xE0: jfif_ |= bodySize >= 14 && !memcmp(body, "JFIF", 5); break;
            case 0xEE: if (bodySize >= 12 && !memcmp(body, "Adobe", 5)) { adobe_ = true; adobeTransform_ = body[11]; } break;
            default: good = (marker > 0xE0 && marker <= 0xEF) || marker == 0xFE; break;
            }
            if (!good) return false;
        }
    }

private:
    bool ReadFrame(uint8_t marker, const uint8_t* p, uint32_t n)
    {
        if (!components.empty() || n < 6 || p[0] != 8 || (p[5] != 1 && p[5] != 3) || n != 6u + 3 * p[5]) return false;
        progressive = marker == 0xC2;
        info = { BigEndian16(p + 3), BigEndian16(p + 1) };
        if (info.width - 1 >= MaxSide || info.height - 1 >= MaxSide || uint64_t(info.width) * info.height > MaxPixels) return false;
        components.resize(p[5]);
        for (uint32_t i = 0; i < p[5]; i++)
        {
            Component& c = components[i];
            const uint8_t* const q = p + 6 + size_t(i) * 3;
            c.id = q[0];
            c.across = q[1] >> 4;
            c.down = q[1] & 15;
            c.quantTable = q[2];
            if (c.across - 1u > 3 || c.down - 1u > 3 || c.quantTable > 3) return false;
            for (uint32_t k = 0; k < i; k++) if (components[k].id == c.id) return false;
            mostAcross = (std::max)(mostAcross, uint32_t(c.across));
            mostDown = (std::max)(mostDown, uint32_t(c.down));
            memset(c.bitsMissing, -1, sizeof c.bitsMissing);
        }
        // ColourRow takes one grey sample per pixel and both colours with the same spacing.
        if (components.size() == 3 && (components[0].across != mostAcross || components[1].across != components[2].across)) return false;
        const uint32_t unitColumns = DivideUp(info.width, mostAcross * BlockSide);
        unitRows = DivideUp(info.height, mostDown * BlockSide);
        size_t blocks = 0;
        for (Component& c : components)
        {
            if (mostAcross % c.across || mostDown % c.down || mostAcross / c.across == 3) return false;
            c.blocksWide = DivideUp(info.width * c.across, mostAcross * BlockSide);
            c.blocksHigh = DivideUp(info.height * c.down, mostDown * BlockSide);
            c.stride = unitColumns * c.across;
            blocks += size_t(c.stride) * unitRows * c.down;
        }
        // Fresh pages are zero, and the thread that reads the codes touches them one after the other.
        coefficients_.reset(static_cast<int16_t*>(VirtualAlloc(nullptr, blocks * BlockValues * sizeof(int16_t), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
        if (!coefficients_) return false;
        int16_t* next = coefficients_.get();
        for (Component& c : components)
        {
            c.coefficients = next;
            next += size_t(c.stride) * unitRows * c.down * BlockValues;
        }
        return true;
    }

    bool ReadCodeTables(const uint8_t* p, uint32_t n)
    {
        while (n >= 17)
        {
            const uint8_t slot = p[0];
            uint32_t count = 0;
            for (int i = 1; i <= 16; i++) count += p[i];
            if ((slot & 0xEF) > 3 || count > 256 || count > n - 17) return false;
            auto table = std::make_shared<CodeTable>();
            if (!table->Build(p + 1, p + 17, count)) return false;
            const bool dc = !(slot >> 4);
            if (dc && std::any_of(p + 17, p + 17 + count, [](uint8_t symbol) { return symbol > 15; })) return false;   // the library fails here
            (dc ? dc_ : ac_)[slot & 15] = std::move(table);
            p += 17 + size_t(count);
            n -= 17 + count;
        }
        return !n;
    }

    // Multipliers of the fast transform: the table's value times this, in 1/4 steps (jddctmgr.c).
    static constexpr int32_t TransformScales[BlockValues] = {
        16384, 22725, 21407, 19266, 16384, 12873, 8867, 4520, 22725, 31521, 29692, 26722, 22725, 17855, 12299, 6270,
        21407, 29692, 27969, 25172, 21407, 16819, 11585, 5906, 19266, 26722, 25172, 22654, 19266, 15137, 10426, 5315,
        16384, 22725, 21407, 19266, 16384, 12873, 8867, 4520, 12873, 17855, 16819, 15137, 12873, 10114, 6967, 3552,
        8867, 12299, 11585, 10426, 8867, 6967, 4799, 2446, 4520, 6270, 5906, 5315, 4520, 3552, 2446, 1247 };
    bool ReadQuantTables(const uint8_t* p, uint32_t n)
    {
        while (n)
        {
            const uint32_t wide = p[0] >> 4, slot = p[0] & 15, tableSize = 1 + BlockValues * (wide + 1);
            if (wide > 1 || slot > 3 || n < tableSize) return false;
            auto table = std::make_shared<std::array<int32_t, BlockValues>>();
            for (uint32_t i = 0; i < BlockValues; i++)
            {
                const int32_t value = static_cast<int32_t>(wide ? BigEndian16(p + 1 + size_t(i) * 2) : p[1 + i]);
                const uint32_t place = ZigZag[i];
                if (!value) return false;
                (*table)[place] = (value * TransformScales[place] + (1 << 11)) >> 12;
            }
            quant_[slot] = std::move(table);
            p += tableSize;
            n -= tableSize;
        }
        return true;
    }

    bool ReadScan(const uint8_t* p, uint32_t n)
    {
        if (components.empty() || !n || n != 4u + 2 * p[0] || (p[0] != 1 && p[0] != components.size())) return false;
        if (scans.empty() && !KnownColours()) return false;
        Scan scan = {};
        scan.count = p[0];
        const uint8_t* const spectrum = p + 1 + size_t(scan.count) * 2;
        scan.first = spectrum[0];
        scan.last = spectrum[1];
        scan.high = spectrum[2] >> 4;
        scan.low = spectrum[2] & 15;
        if (progressive ? !ValidBand(scan) : scan.first || scan.last != 63 || spectrum[2]) return false;
        uint32_t blocksPerUnit = 0;
        for (uint32_t i = 0; i < scan.count; i++)
        {
            uint32_t at = 0;
            while (at < components.size() && components[at].id != p[1 + i * 2]) at++;
            if (at == components.size() || (i && at <= scan.components[i - 1])) return false;
            Component& c = components[at];
            const uint8_t tables = p[2 + i * 2];
            if ((tables >> 4) > 3 || (tables & 15) > 3) return false;
            scan.components[i] = at;
            if (!scan.first && !scan.high && !(scan.dc[i] = dc_[tables >> 4])) return false;
            if (scan.last && !(scan.ac[i] = ac_[tables & 15])) return false;
            if (!c.multipliers && !(c.multipliers = quant_[c.quantTable])) return false;
            blocksPerUnit += uint32_t(c.across) * c.down;
            if (!SendBits(c, scan)) return false;
        }
        const Component& only = components[scan.components[0]];
        const bool interleaved = scan.count > 1;
        if (interleaved && blocksPerUnit > 10) return false;
        scan.unitsWide = interleaved ? DivideUp(info.width, mostAcross * BlockSide) : only.blocksWide;
        scan.unitsHigh = interleaved ? unitRows : only.blocksHigh;
        scan.restart = restart_ ? restart_ : scan.unitsWide * scan.unitsHigh;
        scans.push_back(std::move(scan));
        return true;
    }
    static bool ValidBand(const Scan& s)
    {
        const bool band = s.first ? s.first <= s.last && s.last <= 63 && s.count == 1 : !s.last;
        return band && s.low <= 13 && (!s.high || s.high == s.low + 1);
    }
    // Keeps account of the coefficient bits a scan brings. False when it repeats or skips some.
    bool SendBits(Component& c, const Scan& scan) const
    {
        if (scan.first && c.bitsMissing[0] < 0) return false;
        for (uint32_t k = scan.first; k <= scan.last; k++)
        {
            if (c.bitsMissing[k] != (scan.high ? static_cast<int8_t>(scan.high) : -1)) return false;
            c.bitsMissing[k] = static_cast<int8_t>(scan.low);
        }
        return true;
    }
    bool Complete() const
    {
        for (const Component& c : components)
            for (const int8_t bits : c.bitsMissing) if (bits) return false;
        return !components.empty();
    }

    // Whether the library would take three components for YCbCr (default_decompress_parms).
    bool KnownColours() const
    {
        if (components.size() == 1) return true;
        const auto are = [this](uint8_t a, uint8_t b, uint8_t c) { return components[0].id == a && components[1].id == b && components[2].id == c; };
        if (are(1, 2, 3)) return true;
        if (are(1, 0x22, 0x23) || are('R', 'G', 'B') || are('r', 'g', 'b')) return false;
        return jfif_ || (adobe_ && adobeTransform_ == 1);
    }

    // Copies the codes of the scan just read without their stuffing and finds their restart markers; leaves `at` at the next marker.
    bool ReadCodes(const uint8_t* file, size_t size, size_t& at)
    {
        Scan& scan = scans.back();
        const uint32_t expected = DivideUp(scan.unitsWide * scan.unitsHigh, scan.restart);
        const uint8_t* in = file + at;
        const uint8_t* const end = file + size;
        uint8_t* out = codesEnd_;
        const uint8_t* begin = out;
        const __m256i ones = _mm256_set1_epi8(-1);
        for (;;)
        {
            if (end - in >= 32)
            {
                const __m256i bytes = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(in));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(out), bytes);
                const uint32_t found = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(bytes, ones)));
                const uint32_t plain = found ? _tzcnt_u32(found) : 32;
                in += plain;
                out += plain;
                if (!found) continue;
            }
            else if (end - in < 2) return false;
            else if (*in != 0xFF) { *out++ = *in++; continue; }

            if (end - in < 2) return false;
            const uint8_t next = in[1];
            if (next == 0xFF) { in++; continue; }
            if (!next) { *out++ = 0xFF; in += 2; continue; }
            scan.intervals.push_back({ begin, out });
            begin = out;
            if ((next & 0xF8) != 0xD0) break;
            if (scan.intervals.size() >= expected || next != 0xD0 + ((scan.intervals.size() - 1) & 7)) return false;
            in += 2;
        }
        _mm256_zeroupper();
        codesEnd_ = out;
        memset(out, 0, 32);
        at = static_cast<size_t>(in - file);
        return scan.intervals.size() == expected;
    }

    struct FreeCodes { void operator()(uint8_t* p) const { free(p); } };
    struct FreePages { void operator()(int16_t* p) const { VirtualFree(p, 0, MEM_RELEASE); } };
    std::unique_ptr<uint8_t[], FreeCodes> codes_;
    uint8_t* codesEnd_ = nullptr;
    std::unique_ptr<int16_t[], FreePages> coefficients_;
    std::shared_ptr<const CodeTable> dc_[4], ac_[4];
    std::shared_ptr<const std::array<int32_t, BlockValues>> quant_[4];
    uint32_t restart_ = 0;
    bool jfif_ = false, adobe_ = false;
    uint8_t adobeTransform_ = 0;
};

// ---- coefficients ---------------------------------------------------------------------------------
// Each function reads one block's part of a scan; false for codes the library would warn about.
inline bool ReadBlock(BitReader& bits, const CodeTable& dc, const CodeTable& ac, int& lastDc, int16_t* block)
{
    uint32_t symbol;
    int value;
    bits.Refill();
    if (!bits.SymbolAndValue(dc, symbol, value) || symbol > 15) return false;
    lastDc += value;
    block[0] = static_cast<int16_t>(lastDc);
    for (uint32_t k = 1; k < BlockValues; k++)
    {
        bits.Refill();
        if (!bits.SymbolAndValue(ac, symbol, value)) return false;
        k += symbol >> 4;
        if (!(symbol & 15))
        {
            if (symbol != 0xF0) return !symbol;                            // the end of the block; only zero is written for it
            if (k >= BlockValues) return false;
            continue;
        }
        if (k >= BlockValues) return false;
        block[ZigZag[k]] = static_cast<int16_t>(value);
    }
    return true;
}

inline bool ReadFirstAc(BitReader& bits, const CodeTable& ac, const Scan& scan, uint32_t& endRun, int16_t* block)
{
    if (endRun) { endRun--; return true; }
    for (uint32_t k = scan.first; k <= scan.last; k++)
    {
        uint32_t symbol;
        int value;
        bits.Refill();
        const uint32_t entry = ac.entries[bits.Index()];
        if (entry >> 16) bits.SymbolAndValue(ac, symbol, value);
        else
        {
            if (!bits.Symbol(ac, symbol)) return false;
            const uint32_t size = symbol & 15, run = symbol >> 4;
            if (!size && run < 15)
            {
                endRun = (1u << run) - 1 + (run ? bits.Take(run) : 0);
                return true;
            }
            value = size ? BitReader::Extend(bits.Take(size), size) : 0;
        }
        k += symbol >> 4;
        if (k > scan.last) return false;
        if (symbol & 15) block[ZigZag[k]] = static_cast<int16_t>(static_cast<uint32_t>(value) << scan.low);
    }
    return true;
}

inline bool ReadRefinedAc(BitReader& bits, const CodeTable& ac, const Scan& scan, uint32_t& endRun, int16_t* block)
{
    const int one = 1 << scan.low, minusOne = -one;
    const auto refine = [&](int16_t& c) {
        bits.Refill();
        if (bits.Take(1) && !(c & one)) c = static_cast<int16_t>(c + (c >= 0 ? one : minusOne));
    };
    uint32_t k = scan.first;
    for (; !endRun && k <= scan.last; k++)
    {
        uint32_t symbol;
        bits.Refill();
        if (!bits.Symbol(ac, symbol)) return false;
        uint32_t run = symbol >> 4;
        int value = 0;
        if (symbol & 15)
        {
            if ((symbol & 15) != 1) return false;
            value = bits.Take(1) ? one : minusOne;
        }
        else if (run != 15)
        {
            endRun = (1u << run) + (run ? bits.Take(run) : 0);
            break;
        }
        for (; k <= scan.last; k++)                                        // over `run` zeros, refining what lies between them
        {
            int16_t& c = block[ZigZag[k]];
            if (c) refine(c);
            else if (!run--) break;
        }
        if (k > scan.last) return false;
        if (value) block[ZigZag[k]] = static_cast<int16_t>(value);
    }
    if (endRun)
    {
        for (; k <= scan.last; k++)
            if (int16_t& c = block[ZigZag[k]]; c) refine(c);
        endRun--;
    }
    return true;
}

// ---- samples and pixels ------------------------------------------------------------------------------
inline void Transpose(__m256i (&r)[8])
{
    const __m256i a0 = _mm256_unpacklo_epi32(r[0], r[1]), a1 = _mm256_unpackhi_epi32(r[0], r[1]), a2 = _mm256_unpacklo_epi32(r[2], r[3]), a3 = _mm256_unpackhi_epi32(r[2], r[3]);
    const __m256i a4 = _mm256_unpacklo_epi32(r[4], r[5]), a5 = _mm256_unpackhi_epi32(r[4], r[5]), a6 = _mm256_unpacklo_epi32(r[6], r[7]), a7 = _mm256_unpackhi_epi32(r[6], r[7]);
    const __m256i b0 = _mm256_unpacklo_epi64(a0, a2), b1 = _mm256_unpackhi_epi64(a0, a2), b2 = _mm256_unpacklo_epi64(a1, a3), b3 = _mm256_unpackhi_epi64(a1, a3);
    const __m256i b4 = _mm256_unpacklo_epi64(a4, a6), b5 = _mm256_unpackhi_epi64(a4, a6), b6 = _mm256_unpacklo_epi64(a5, a7), b7 = _mm256_unpackhi_epi64(a5, a7);
    r[0] = _mm256_permute2x128_si256(b0, b4, 0x20); r[1] = _mm256_permute2x128_si256(b1, b5, 0x20);
    r[2] = _mm256_permute2x128_si256(b2, b6, 0x20); r[3] = _mm256_permute2x128_si256(b3, b7, 0x20);
    r[4] = _mm256_permute2x128_si256(b0, b4, 0x31); r[5] = _mm256_permute2x128_si256(b1, b5, 0x31);
    r[6] = _mm256_permute2x128_si256(b2, b6, 0x31); r[7] = _mm256_permute2x128_si256(b3, b7, 0x31);
}

// One pass of jidctfst.c over eight columns, with its products cut to 8 fraction bits one by one.
inline void TransformColumns(__m256i (&r)[8])
{
    const auto times = [](__m256i a, int factor) { return _mm256_srai_epi32(_mm256_mullo_epi32(a, _mm256_set1_epi32(factor)), 8); };
    const auto add = [](__m256i a, __m256i b) { return _mm256_add_epi32(a, b); };
    const auto sub = [](__m256i a, __m256i b) { return _mm256_sub_epi32(a, b); };
    const __m256i sum04 = add(r[0], r[4]), difference04 = sub(r[0], r[4]), sum26 = add(r[2], r[6]);
    const __m256i turned26 = sub(times(sub(r[2], r[6]), 362), sum26);      // 362 = sqrt(2) * 256
    const __m256i even0 = add(sum04, sum26), even3 = sub(sum04, sum26), even1 = add(difference04, turned26), even2 = sub(difference04, turned26);

    const __m256i z13 = add(r[5], r[3]), z10 = sub(r[5], r[3]), z11 = add(r[1], r[7]), z12 = sub(r[1], r[7]);
    const __m256i odd7 = add(z11, z13), z5 = times(add(z10, z12), 473);
    const __m256i odd6 = sub(sub(z5, times(z10, 669)), odd7);
    const __m256i odd5 = sub(times(sub(z11, z13), 362), odd6);
    const __m256i odd4 = sub(sub(z5, times(z12, 277)), odd5);

    r[0] = add(even0, odd7); r[7] = sub(even0, odd7);
    r[1] = add(even1, odd6); r[6] = sub(even1, odd6);
    r[2] = add(even2, odd5); r[5] = sub(even2, odd5);
    r[3] = add(even3, odd4); r[4] = sub(even3, odd4);
}

// The library rounds and centres with one constant, keeps 10 bits and looks the sample up in a table that clamps.
constexpr int Centre = 0x4010, SampleShift = 5, SampleMask = 0x3FF, TableStart = 384;

inline void BlockToSamples(const int16_t* block, const int32_t* multipliers, uint8_t* to, size_t pitch)
{
    const auto quarter = [block](int i) { return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(block) + i); };
    const __m256i low = quarter(0);
    const __m256i rest = _mm256_or_si256(_mm256_or_si256(_mm256_srli_si256(low, 2), _mm256_castsi128_si256(_mm256_extracti128_si256(low, 1))),
                                         _mm256_or_si256(quarter(1), _mm256_or_si256(quarter(2), quarter(3))));
    if (_mm256_testz_si256(rest, rest))                                    // one even tone
    {
        const int place = (static_cast<int>(static_cast<uint32_t>(block[0]) * static_cast<uint32_t>(multipliers[0]) + Centre) >> SampleShift) & SampleMask;
        const uint64_t samples = 0x0101010101010101ull * static_cast<uint8_t>(std::clamp(place - TableStart, 0, 255));
        for (uint32_t y = 0; y < BlockSide; y++) memcpy(to + y * pitch, &samples, sizeof samples);
        return;
    }
    __m256i r[8];
    for (int i = 0; i < 8; i++)
        r[i] = _mm256_mullo_epi32(_mm256_cvtepi16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block) + i)), _mm256_loadu_si256(reinterpret_cast<const __m256i*>(multipliers) + i));
    TransformColumns(r);
    Transpose(r);
    r[0] = _mm256_add_epi32(r[0], _mm256_set1_epi32(Centre));
    TransformColumns(r);
    Transpose(r);
    const __m256i mask = _mm256_set1_epi32(SampleMask), start = _mm256_set1_epi32(TableStart);
    for (__m256i& v : r) v = _mm256_sub_epi32(_mm256_and_si256(_mm256_srai_epi32(v, SampleShift), mask), start);
    for (int half = 0; half < 2; half++)
    {
        const __m256i* const q = r + half * 4;
        const __m256i bytes = _mm256_packus_epi16(_mm256_packs_epi32(q[0], q[1]), _mm256_packs_epi32(q[2], q[3]));
        const __m256i rows = _mm256_permutevar8x32_epi32(bytes, _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7));
        const __m128i firstTwo = _mm256_castsi256_si128(rows), lastTwo = _mm256_extracti128_si256(rows, 1);
        uint8_t* const line = to + half * 4 * pitch;
        _mm_storel_epi64(reinterpret_cast<__m128i*>(line), firstTwo);
        _mm_storeh_pd(reinterpret_cast<double*>(line + pitch), _mm_castsi128_pd(firstTwo));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(line + pitch * 2), lastTwo);
        _mm_storeh_pd(reinterpret_cast<double*>(line + pitch * 3), _mm_castsi128_pd(lastTwo));
    }
}

// Sixteen BGRA pixels from samples of 16 bits, with the library's tables as arithmetic (jdcolor.c, 16 fraction bits):
//     R = Y + (91881 Cr + half >> 16), B = Y + (116130 Cb + half >> 16), G = Y + (-22553 Cb - 46802 Cr + half >> 16)
inline void StorePixels(__m256i y, __m256i cb, __m256i cr, uint8_t* to)
{
    const __m256i one = _mm256_set1_epi16(1), centre = _mm256_set1_epi16(128);
    cb = _mm256_sub_epi16(cb, centre);
    cr = _mm256_sub_epi16(cr, centre);
    // x * f / 65536 rounded to the nearest: from the doubled product's high half, rounded once more
    const auto scaled = [&one](__m256i x, int f) {
        return _mm256_srai_epi16(_mm256_add_epi16(_mm256_mulhi_epi16(_mm256_add_epi16(x, x), _mm256_set1_epi16(static_cast<int16_t>(f))), one), 1);
    };
    const __m256i red = _mm256_add_epi16(_mm256_add_epi16(y, cr), scaled(cr, 91881 - 65536));
    const __m256i blue = _mm256_add_epi16(_mm256_add_epi16(y, _mm256_add_epi16(cb, cb)), scaled(cb, 116130 - 131072));
    const __m256i factors = _mm256_set1_epi32(static_cast<int>(static_cast<uint32_t>(65536 - 46802) << 16 | static_cast<uint16_t>(-22553)));
    const __m256i half = _mm256_set1_epi32(32768);
    const auto mixed = [&](__m256i pairs) { return _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(pairs, factors), half), 16); };
    const __m256i mix = _mm256_packs_epi32(mixed(_mm256_unpacklo_epi16(cb, cr)), mixed(_mm256_unpackhi_epi16(cb, cr)));
    const __m256i green = _mm256_add_epi16(_mm256_sub_epi16(y, cr), mix);

    const __m256i blueGreen = _mm256_packus_epi16(blue, green), redAlpha = _mm256_packus_epi16(red, _mm256_set1_epi16(255));
    const __m256i bg = _mm256_unpacklo_epi8(blueGreen, _mm256_srli_si256(blueGreen, 8)), ra = _mm256_unpacklo_epi8(redAlpha, _mm256_srli_si256(redAlpha, 8));
    const __m256i low = _mm256_unpacklo_epi16(bg, ra), high = _mm256_unpackhi_epi16(bg, ra);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(to), _mm256_permute2x128_si256(low, high, 0x20));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(to) + 1, _mm256_permute2x128_si256(low, high, 0x31));
}

// Sixteen samples for the pixels from x on, each used for 1, 2 or 4 pixels in a row.
template <uint32_t Repeat>
__m256i WideSamples(const uint8_t* row, uint32_t x)
{
    const uint8_t* const p = row + x / Repeat;
    if constexpr (Repeat == 1) return _mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
    else
    {
        __m128i samples = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(p));
        samples = _mm_unpacklo_epi8(samples, samples);
        if constexpr (Repeat == 4) samples = _mm_unpacklo_epi8(samples, samples);
        return _mm256_cvtepu8_epi16(samples);
    }
}

constexpr uint32_t PixelStep = 16;
template <uint32_t Repeat>
void ColourRow(const uint8_t* y, const uint8_t* cb, const uint8_t* cr, uint32_t width, uint8_t* to)
{
    uint32_t x = 0;
    for (; x + PixelStep <= width; x += PixelStep) StorePixels(WideSamples<1>(y, x), WideSamples<Repeat>(cb, x), WideSamples<Repeat>(cr, x), to + size_t(x) * 4);
    if (x == width) return;
    alignas(32) uint8_t last[PixelStep * 4];
    StorePixels(WideSamples<1>(y, x), WideSamples<Repeat>(cb, x), WideSamples<Repeat>(cr, x), last);
    memcpy(to + size_t(x) * 4, last, size_t(width - x) * 4);
}

inline void GreyRow(const uint8_t* y, uint32_t width, uint8_t* to)
{
    for (uint32_t x = 0; x < width; x++)
    {
        const uint32_t pixel = 0xFF000000u | y[x] * 0x010101u;
        memcpy(to + size_t(x) * 4, &pixel, 4);
    }
}

// ---- the job --------------------------------------------------------------------------------------
class Decoder : public sharedwork::Job
{
public:
    Decoder(std::unique_ptr<File> file, std::shared_ptr<picturescale::Enlarger> enlarger)
        : file_(std::move(file)), enlarger_(std::move(enlarger)), rowDone_(std::make_unique<std::atomic<bool>[]>(file_->unitRows))
    {
        for (uint32_t i = 0; i < file_->scans.size(); i++) SplitScan(i);
        for (Reader& reader : readers_)
            for (Reader& earlier : readers_)
            {
                if (&earlier == &reader) break;
                if (file_->progressive && ShareCoefficients(file_->scans[reader.scan], file_->scans[earlier.scan])) reader.follows.push_back(&earlier);
            }
    }

private:
    // A thread's share of reading codes: all intervals of a progressive scan, or a part of those of another one.
    struct Reader
    {
        uint32_t scan, firstInterval, endInterval;
        uint32_t firstRow, lastRow;                                        // rows of units that it writes to
        std::vector<const Reader*> follows;
        std::atomic<uint32_t> rowsPassed{ 0 };                             // rows before this one will not be touched by it again

        Reader(uint32_t scanIndex, uint32_t from, uint32_t to) : scan(scanIndex), firstInterval(from), endInterval(to), firstRow(0), lastRow(0) {}
        Reader(Reader&& o) noexcept : scan(o.scan), firstInterval(o.firstInterval), endInterval(o.endInterval), firstRow(o.firstRow), lastRow(o.lastRow) {}
        bool Passed(uint32_t row) const { return row < firstRow || row > lastRow || rowsPassed.load(std::memory_order_acquire) > row; }
    };

    static uint32_t RowsPerUnitRow(const File& file, const Scan& scan) { return scan.count > 1 ? 1 : file.components[scan.components[0]].down; }
    static bool ShareCoefficients(const Scan& a, const Scan& b)
    {
        if (a.first > b.last || b.first > a.last) return false;
        for (uint32_t i = 0; i < a.count; i++)
            for (uint32_t k = 0; k < b.count; k++) if (a.components[i] == b.components[k]) return true;
        return false;
    }

    void SplitScan(uint32_t index)
    {
        const Scan& scan = file_->scans[index];
        const uint32_t intervals = static_cast<uint32_t>(scan.intervals.size()), units = scan.unitsWide * scan.unitsHigh;
        constexpr uint32_t MostParts = 16;
        const uint32_t parts = file_->progressive ? 1 : (std::min)(intervals, MostParts);
        const uint32_t unitsPerRow = scan.unitsWide * RowsPerUnitRow(*file_, scan);
        for (uint32_t i = 0; i < parts; i++)
        {
            Reader reader(index, static_cast<uint32_t>(uint64_t(intervals) * i / parts), static_cast<uint32_t>(uint64_t(intervals) * (i + 1) / parts));
            reader.firstRow = static_cast<uint32_t>(uint64_t(reader.firstInterval) * scan.restart / unitsPerRow);
            reader.lastRow = static_cast<uint32_t>(((std::min)(uint64_t(units), uint64_t(reader.endInterval) * scan.restart) - 1) / unitsPerRow);
            readers_.push_back(std::move(reader));
        }
    }

    sharedwork::Turn Step() override
    {
        const sharedwork::Turn scaled = enlarger_->Step([this](uint32_t from, uint32_t to) { return RowsDone(from, to); });
        if (scaled == sharedwork::Turn::Worked) return scaled;
        uint32_t row = nextRow_;
        if (row < file_->unitRows && RowRead(row))
        {
            if (nextRow_.compare_exchange_strong(row, row + 1)) MakePixels(row);
            return sharedwork::Turn::Worked;
        }
        if (nextReader_.load(std::memory_order_relaxed) < readers_.size())
        {
            const uint32_t i = nextReader_++;
            if (i < readers_.size())
            {
                if (!ReadCodes(readers_[i])) Fail();
                return sharedwork::Turn::Worked;
            }
        }
        return row >= file_->unitRows && scaled == sharedwork::Turn::Over ? sharedwork::Turn::Over : sharedwork::Turn::Nothing;
    }

    bool RowRead(uint32_t row) const
    {
        for (const Reader& reader : readers_) if (!reader.Passed(row)) return false;
        return true;
    }
    bool RowsDone(uint32_t from, uint32_t to) const                        // rows of pixels
    {
        const uint32_t height = file_->mostDown * BlockSide;
        for (uint32_t row = from / height; row <= (to - 1) / height; row++) if (!rowDone_[row].load(std::memory_order_acquire)) return false;
        return true;
    }

    // ---- codes
    struct State                                                           // since the last restart
    {
        int lastDc[3] = {};
        uint32_t endRun = 0;
    };

    bool ReadCodes(Reader& reader)
    {
        const Scan& scan = file_->scans[reader.scan];
        const uint32_t units = scan.unitsWide * scan.unitsHigh, perRow = RowsPerUnitRow(*file_, scan);
        uint32_t ready = reader.follows.empty() ? ~0u : 0;                 // rows of units that the scans before have passed
        for (uint32_t i = reader.firstInterval; i < reader.endInterval; i++)
        {
            BitReader bits(scan.intervals[i].begin, scan.intervals[i].end);
            State state;
            uint32_t unit = i * scan.restart;
            const uint32_t end = units - unit < scan.restart ? units : unit + scan.restart;
            while (unit < end)
            {
                const uint32_t y = unit / scan.unitsWide, row = y / perRow;
                if (row >= ready)
                {
                    if (!WaitUntil([&] { return std::all_of(reader.follows.begin(), reader.follows.end(), [row](const Reader* r) { return r->Passed(row); }); })) return false;
                    ready = row + 1;
                }
                const uint32_t x = unit % scan.unitsWide, count = (std::min)(end - unit, scan.unitsWide - x);
                if (!ReadUnits(scan, bits, state, x, y, count)) return false;
                unit += count;
                if (x + count == scan.unitsWide && ((y + 1) % perRow == 0 || y + 1 == scan.unitsHigh)) reader.rowsPassed.store(row + 1, std::memory_order_release);
                if (Failed()) return false;
            }
            if (!bits.AtEnd()) return false;
        }
        reader.rowsPassed.store(reader.lastRow + 1, std::memory_order_release);
        return true;
    }

    // `count` units of row y, from x on.
    bool ReadUnits(const Scan& scan, BitReader& bits, State& state, uint32_t x, uint32_t y, uint32_t count) const
    {
        if (scan.count > 1)
        {
            for (const uint32_t end = x + count; x < end; x++)
            {
                for (uint32_t i = 0; i < scan.count; i++)
                {
                    const Component& c = file_->components[scan.components[i]];
                    for (uint32_t down = 0; down < c.down; down++)
                        for (uint32_t across = 0; across < c.across; across++)
                            if (!ReadPart(scan, i, bits, state, BlockAt(c, x * c.across + across, y * c.down + down))) return false;
                }
                if (bits.Overrun()) return false;
            }
            return true;
        }
        int16_t* block = BlockAt(file_->components[scan.components[0]], x, y);
        for (; count; count--, block += BlockValues)
            if (!ReadPart(scan, 0, bits, state, block) || bits.Overrun()) return false;
        return true;
    }
    static int16_t* BlockAt(const Component& c, uint32_t x, uint32_t y) { return c.coefficients + (size_t(y) * c.stride + x) * BlockValues; }

    bool ReadPart(const Scan& scan, uint32_t i, BitReader& bits, State& state, int16_t* block) const
    {
        if (!file_->progressive) return ReadBlock(bits, *scan.dc[i], *scan.ac[i], state.lastDc[i], block);
        if (scan.first) return scan.high ? ReadRefinedAc(bits, *scan.ac[i], scan, state.endRun, block) : ReadFirstAc(bits, *scan.ac[i], scan, state.endRun, block);
        bits.Refill();
        if (scan.high)
        {
            if (bits.Take(1)) block[0] = static_cast<int16_t>(block[0] | 1 << scan.low);
            return true;
        }
        uint32_t symbol;
        int value;
        if (!bits.SymbolAndValue(*scan.dc[i], symbol, value) || symbol > 15) return false;
        state.lastDc[i] += value;
        block[0] = static_cast<int16_t>(static_cast<uint32_t>(state.lastDc[i]) << scan.low);
        return true;
    }

    // ---- pixels
    void MakePixels(uint32_t unitRow)
    {
        const uint32_t height = file_->mostDown * BlockSide, width = file_->info.width;
        const uint8_t* planes[3];
        size_t pitches[3];
        size_t room = 0;
        constexpr size_t Spare = 32;                                       // read past the last sample of a row
        for (const Component& c : file_->components) room += (size_t(c.stride) * BlockSide + Spare) * c.down * BlockSide;
        thread_local std::vector<uint8_t> samples;
        samples.resize(room);
        uint8_t* plane = samples.data();
        for (size_t i = 0; i < file_->components.size(); i++)
        {
            const Component& c = file_->components[i];
            planes[i] = plane;
            pitches[i] = size_t(c.stride) * BlockSide + Spare;
            for (uint32_t y = 0; y < c.down; y++, plane += pitches[i] * BlockSide)
            {
                if (unitRow * c.down + y >= c.blocksHigh) continue;
                const int16_t* block = BlockAt(c, 0, unitRow * c.down + y);
                for (uint32_t x = 0; x < c.blocksWide; x++, block += BlockValues) BlockToSamples(block, c.multipliers->data(), plane + size_t(x) * BlockSide, pitches[i]);
            }
        }
        const uint32_t top = unitRow * height, rows = (std::min)(height, file_->info.height - top);
        for (uint32_t y = 0; y < rows; y++)
        {
            uint8_t* const to = enlarger_->Row(top + y);
            // the picture's samples of row y; a component with fewer rows gives each to several
            const auto line = [&](size_t i) { return planes[i] + y * file_->components[i].down / file_->mostDown * pitches[i]; };
            if (file_->components.size() == 1) { GreyRow(line(0), width, to); continue; }
            switch (file_->mostAcross / file_->components[1].across)
            {
            case 1: ColourRow<1>(line(0), line(1), line(2), width, to); break;
            case 2: ColourRow<2>(line(0), line(1), line(2), width, to); break;
            case 4: ColourRow<4>(line(0), line(1), line(2), width, to); break;
            }
        }
        _mm256_zeroupper();
        rowDone_[unitRow].store(true, std::memory_order_release);
    }

    const std::unique_ptr<File> file_;
    const std::shared_ptr<picturescale::Enlarger> enlarger_;
    std::vector<Reader> readers_;
    std::unique_ptr<std::atomic<bool>[]> rowDone_;                         // rows of units that are pixels
    std::atomic<uint32_t> nextRow_{ 0 }, nextReader_{ 0 };
};

// Starts on a picture that File::Read has taken. The pixels are there when Finish returns true; the caller keeps the
// enlarger's target until then.
inline std::shared_ptr<Decoder> Start(std::unique_ptr<File> file, std::shared_ptr<picturescale::Enlarger> enlarger)
{
    constexpr uint32_t PixelsPerHelper = 32768;                            // about a third of a millisecond
    const uint32_t helpers = file->info.width * file->info.height / PixelsPerHelper;
    auto decoder = std::make_shared<Decoder>(std::move(file), std::move(enlarger));
    sharedwork::Job::Start(decoder, helpers);
    return decoder;
}
}
