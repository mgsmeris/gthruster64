// JPEG files for picturestest.cpp: random coefficients written by an encoder of its own, so that every kind of scan, any
// sampling, restart intervals and values far beyond those of a photograph are there.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <numeric>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace testjpeg
{
using Bytes = std::vector<uint8_t>;

struct Kind
{
    uint32_t width, height;
    std::vector<std::pair<int, int>> sampling;                             // across and down, per component
    bool progressive = false, interleaved = true, jfif = true, lastBits = true;
    uint32_t restart = 0;                                                  // units between restart markers
    int largest = 60;                                                      // coefficient
    std::vector<uint8_t> ids = { 1, 2, 3 };
    int adobe = -1;                                                        // its transform, when there is such a marker
};

class Encoder
{
public:
    static Bytes Make(const Kind& kind, unsigned seed) { return Encoder(kind, seed).File(); }

private:
    struct Component { uint32_t across, down, wide, high, stride; std::vector<int> values; };     // values: in the file's order
    struct Scan { std::vector<size_t> components; int first, last, high, low; };

    Encoder(const Kind& kind, unsigned seed) : kind_(kind), random_(seed)
    {
        for (const auto& [across, down] : kind.sampling) { mostAcross_ = (std::max)(mostAcross_, uint32_t(across)); mostDown_ = (std::max)(mostDown_, uint32_t(down)); }
        unitsWide_ = Up(kind.width, mostAcross_ * 8);
        unitsHigh_ = Up(kind.height, mostDown_ * 8);
        for (const auto& [across, down] : kind.sampling)
        {
            Component c = { uint32_t(across), uint32_t(down), Up(kind.width * across, mostAcross_ * 8), Up(kind.height * down, mostDown_ * 8), unitsWide_ * across, {} };
            c.values.resize(size_t(c.stride) * unitsHigh_ * down * 64);
            int dc = 0;
            for (size_t at = 0; at < c.values.size(); at += 64)
            {
                dc = std::clamp(dc + Value(kind.largest), -1000, 1000);
                c.values[at] = dc;
                if (random_() % 4 == 0) continue;                          // blocks of one tone, and runs of them
                for (size_t k = 1; k < 64; k += 1 + random_() % (random_() % 8 ? 5 : 40)) c.values[at + k] = Value(kind.largest);
            }
            components_.push_back(std::move(c));
        }
        // Codes of 3 to 16 bits for all symbols of 8 bits, in a random order with the common ones first.
        std::iota(acSymbols_, acSymbols_ + 256, uint8_t(0));
        std::shuffle(acSymbols_, acSymbols_ + 256, random_);
        Number(AcLengths, acSymbols_, acCodes_);
        Number(DcLengths, DcSymbols, dcCodes_);
    }

    static uint32_t Up(uint32_t a, uint32_t b) { return (a + b - 1) / b; }
    int Value(int largest)
    {
        const int v = static_cast<int>(random_() % (2 * largest + 1)) - largest;
        return random_() % 3 ? v / 8 : v;
    }

    struct Code { uint32_t bits, length; };
    static void Number(const uint8_t* lengths, const uint8_t* symbols, Code* codes)
    {
        uint32_t next = 0;
        for (uint32_t n = 1; n <= 16; n++, next <<= 1)
            for (int i = 0; i < lengths[n - 1]; i++) codes[*symbols++] = { next++, n };
    }

    // ---- bits
    void Put(uint32_t bits, uint32_t n)
    {
        for (; n; n--)
        {
            byte_ = byte_ << 1 | (bits >> (n - 1) & 1);
            if (++filled_ < 8) continue;
            file_.push_back(static_cast<uint8_t>(byte_));
            if (static_cast<uint8_t>(byte_) == 0xFF) file_.push_back(0);
            filled_ = 0;
        }
    }
    void Flush() { while (filled_) Put(1, 1); }
    void Put(const Code& code) { Put(code.bits, code.length); }
    static uint32_t SizeOf(int v) { uint32_t n = 0; for (v = std::abs(v); v; v >>= 1) n++; return n; }
    void PutValue(int v, uint32_t size) { Put(static_cast<uint32_t>(v < 0 ? v + (1 << size) - 1 : v), size); }
    void PutDc(int difference)
    {
        const uint32_t size = SizeOf(difference);
        Put(dcCodes_[size]);
        PutValue(difference, size);
    }
    void PutAc(uint32_t run, int v)
    {
        for (; run > 15; run -= 16) Put(acCodes_[0xF0]);
        const uint32_t size = SizeOf(v);
        Put(acCodes_[run << 4 | size]);
        PutValue(v, size);
    }

    // ---- blocks
    void PutEndRun()
    {
        if (!endRun_) return;
        const uint32_t size = SizeOf(static_cast<int>(endRun_)) - 1;
        Put(acCodes_[size << 4]);
        Put(endRun_ - (1u << size), size);
        endRun_ = 0;
        for (const bool bit : endBits_) Put(bit, 1);
        endBits_.clear();
    }
    void Block(const Scan& scan, size_t index, const int* v)
    {
        if (!kind_.progressive)
        {
            PutDc(v[0] - lastDc_[index]);
            lastDc_[index] = v[0];
            uint32_t run = 0;
            for (int k = 1; k < 64; k++) if (v[k]) { PutAc(run, v[k]); run = 0; } else run++;
            if (run) Put(acCodes_[0]);
        }
        else if (!scan.first && scan.high) Put(static_cast<uint32_t>(v[0] >> scan.low) & 1, 1);
        else if (!scan.first)
        {
            const int dc = v[0] >> scan.low;
            PutDc(dc - lastDc_[index]);
            lastDc_[index] = dc;
        }
        else if (scan.high) Refine(scan, v);
        else
        {
            uint32_t run = 0;
            for (int k = scan.first; k <= scan.last; k++)
            {
                const int part = v[k] < 0 ? -(-v[k] >> scan.low) : v[k] >> scan.low;
                if (!part) { run++; continue; }
                PutEndRun();
                PutAc(run, part);
                run = 0;
            }
            if (run && ++endRun_ == 0x7FFF) PutEndRun();
        }
    }
    void Refine(const Scan& scan, const int* v)
    {
        int lastNew = 0;
        for (int k = scan.first; k <= scan.last; k++) if (std::abs(v[k]) >> scan.low == 1) lastNew = k;
        uint32_t run = 0;
        std::vector<bool> corrections;
        const auto putCorrections = [&] { for (const bool bit : corrections) Put(bit, 1); corrections.clear(); };
        for (int k = scan.first; k <= scan.last; k++)
        {
            const int size = std::abs(v[k]) >> scan.low;
            if (!size) { run++; continue; }
            while (run > 15 && k <= lastNew)
            {
                PutEndRun();
                Put(acCodes_[0xF0]);
                putCorrections();
                run -= 16;
            }
            if (size > 1) { corrections.push_back(size & 1); continue; }
            PutEndRun();
            Put(acCodes_[run << 4 | 1]);
            Put(v[k] > 0, 1);
            putCorrections();
            run = 0;
        }
        if (!run && corrections.empty()) return;
        endBits_.insert(endBits_.end(), corrections.begin(), corrections.end());
        if (++endRun_ == 0x7FFF) PutEndRun();
    }

    // ---- segments
    void Marker(uint8_t code, const Bytes& body)
    {
        const size_t n = body.size() + 2;
        file_.insert(file_.end(), { 0xFF, code, static_cast<uint8_t>(n >> 8), static_cast<uint8_t>(n) });
        file_.insert(file_.end(), body.begin(), body.end());
    }
    static void AddCodes(Bytes& body, uint8_t slot, const uint8_t* lengths, const uint8_t* symbols)
    {
        body.push_back(slot);
        body.insert(body.end(), lengths, lengths + 16);
        body.insert(body.end(), symbols, symbols + std::accumulate(lengths, lengths + 16, 0));
    }

    void PutScan(const Scan& scan)
    {
        Bytes body = { static_cast<uint8_t>(scan.components.size()) };
        for (const size_t i : scan.components) { body.push_back(kind_.ids[i]); body.push_back(0); }
        body.insert(body.end(), { static_cast<uint8_t>(scan.first), static_cast<uint8_t>(scan.last), static_cast<uint8_t>(scan.high << 4 | scan.low) });
        Marker(0xDA, body);
        const bool units = scan.components.size() > 1;
        const Component& only = components_[scan.components[0]];
        const uint32_t wide = units ? unitsWide_ : only.wide, high = units ? unitsHigh_ : only.high;
        std::fill_n(lastDc_, 3, 0);
        for (uint32_t unit = 0; unit < wide * high; unit++)
        {
            if (kind_.restart && unit && unit % kind_.restart == 0)
            {
                PutEndRun();
                Flush();
                file_.insert(file_.end(), { 0xFF, static_cast<uint8_t>(0xD0 + (unit / kind_.restart - 1) % 8) });
                std::fill_n(lastDc_, 3, 0);
            }
            const uint32_t x = unit % wide, y = unit / wide;
            for (const size_t i : scan.components)
            {
                const Component& c = components_[i];
                if (!units) Block(scan, i, &c.values[(size_t(y) * c.stride + x) * 64]);
                else
                    for (uint32_t down = 0; down < c.down; down++)
                        for (uint32_t across = 0; across < c.across; across++) Block(scan, i, &c.values[(size_t(y * c.down + down) * c.stride + x * c.across + across) * 64]);
            }
        }
        PutEndRun();
        Flush();
    }

    Bytes File()
    {
        file_ = { 0xFF, 0xD8 };
        if (kind_.jfif) Marker(0xE0, { 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 });
        if (kind_.adobe >= 0) Marker(0xEE, { 'A', 'd', 'o', 'b', 'e', 0, 100, 0, 0, 0, 0, static_cast<uint8_t>(kind_.adobe) });
        Bytes body = { 0 };
        for (int i = 0; i < 64; i++) body.push_back(static_cast<uint8_t>(1 + random_() % (4 + i)));
        Marker(0xDB, body);
        body = { 0x11 };                                                   // 16 bits a value
        for (int i = 0; i < 64; i++) { body.push_back(static_cast<uint8_t>(random_() % 40 == 0)); body.push_back(static_cast<uint8_t>(1 + random_() % 60)); }
        Marker(0xDB, body);
        const uint8_t count = static_cast<uint8_t>(components_.size());
        body = { 8, static_cast<uint8_t>(kind_.height >> 8), static_cast<uint8_t>(kind_.height), static_cast<uint8_t>(kind_.width >> 8), static_cast<uint8_t>(kind_.width), count };
        for (size_t i = 0; i < count; i++) body.insert(body.end(), { kind_.ids[i], static_cast<uint8_t>(components_[i].across << 4 | components_[i].down), static_cast<uint8_t>(i != 0) });
        Marker(kind_.progressive ? 0xC2 : 0xC0, body);
        body.clear();
        AddCodes(body, 0x00, DcLengths, DcSymbols);
        AddCodes(body, 0x10, AcLengths, acSymbols_);
        Marker(0xC4, body);
        if (kind_.restart) Marker(0xDD, { static_cast<uint8_t>(kind_.restart >> 8), static_cast<uint8_t>(kind_.restart) });

        std::vector<size_t> all(count);
        std::iota(all.begin(), all.end(), size_t(0));
        if (!kind_.progressive)
        {
            if (kind_.interleaved) PutScan({ all, 0, 63, 0, 0 });
            else for (const size_t i : all) PutScan({ { i }, 0, 63, 0, 0 });
        }
        else
        {
            PutScan({ all, 0, 0, 0, 1 });
            for (const size_t i : all) { PutScan({ { i }, 1, 5, 0, 2 }); PutScan({ { i }, 6, 63, 0, 2 }); }
            for (const size_t i : all) PutScan({ { i }, 1, 63, 2, 1 });
            PutScan({ all, 0, 0, 1, 0 });
            if (kind_.lastBits) for (const size_t i : all) PutScan({ { i }, 1, 63, 1, 0 });
        }
        file_.insert(file_.end(), { 0xFF, 0xD9 });
        return std::move(file_);
    }

    static constexpr uint8_t AcLengths[16] = { 0, 0, 2, 2, 3, 4, 6, 10, 16, 20, 30, 40, 0, 0, 0, 123 };
    static constexpr uint8_t DcLengths[16] = { 0, 0, 0, 0, 16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    static constexpr uint8_t DcSymbols[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };

    const Kind kind_;
    std::mt19937 random_;
    uint32_t mostAcross_ = 1, mostDown_ = 1, unitsWide_, unitsHigh_;
    std::vector<Component> components_;
    uint8_t acSymbols_[256];
    Code acCodes_[256] = {}, dcCodes_[256] = {};
    Bytes file_;
    uint32_t byte_ = 0, filled_ = 0, endRun_ = 0;
    std::vector<bool> endBits_;
    int lastDc_[3] = {};
};
}
