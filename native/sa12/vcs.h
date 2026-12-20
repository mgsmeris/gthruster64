// .vcs shader files (versions 5 and 6, as written by Source's shader compiler): a header, a sorted
// record per static combo, alias records for duplicate static combos (version 6), then per
// static combo a run of blocks, each LZMA-compressed (Valve's header) or stored, holding
// {dynamic combo id, size, bytecode} entries. Format from the reference loader
// (materialsystem/shaderapidx9/vertexshaderdx8.cpp, public/materialsystem/shader_vcs_version.h).
// Version 4 (the assembled shader model 1 files in shaders/psh and shaders/vsh): the same header
// with a diff reference size where the static combo count is, then an {offset, size} entry per
// combo (offset -1: skipped) and the bytecode. Stock reads a diff reference of that size first;
// no shipped file has one, so a file with one is refused.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C"
{
#include "LzmaDec.h"
}

namespace sa12
{
class Vcs
{
public:
    struct Header { int32_t version, totalCombos, dynamicCombos; uint32_t flags, centroidMask, numStatic, crc; };
    struct Record { uint32_t id, offset; };
    Header h{};
    const char* error = nullptr;

    bool Load(std::vector<uint8_t>&& bytes)
    {
        data = std::move(bytes);
        if (data.size() < sizeof h) return Fail("shorter than the header");
        memcpy(&h, data.data(), sizeof h);
        if (h.version < 4 || h.version > 6) return Fail("not a version 4, 5 or 6 file");
        if (h.version == 4)
        {
            if (h.numStatic) return Fail("version 4 file with a diff reference");
            if (h.dynamicCombos <= 0 || h.totalCombos <= 0) return Fail("no combos");
            if (sizeof h + size_t(h.totalCombos) * 8 > data.size()) return Fail("combo entries past the end");
            return true;
        }
        if (h.dynamicCombos <= 0 || !h.numStatic) return Fail("no combos");
        size_t p = sizeof h;
        if (p + size_t(h.numStatic) * 8 > data.size()) return Fail("records past the end");
        recs.resize(h.numStatic);
        memcpy(recs.data(), &data[p], size_t(h.numStatic) * 8);
        p += size_t(h.numStatic) * 8;
        if (h.version == 6)
        {
            int32_t dups;
            if (p + 4 > data.size()) return Fail("alias count past the end");
            memcpy(&dups, &data[p], 4); p += 4;
            if (dups < 0 || p + size_t(dups) * 8 > data.size()) return Fail("aliases past the end");
            alias.resize(size_t(dups));
            if (dups) memcpy(alias.data(), &data[p], size_t(dups) * 8);
        }
        return true;
    }

    // Number of static combos stored (the sentinel record excluded).
    size_t StaticCount() const { return recs.empty() ? 0 : recs.size() - 1; }
    uint32_t StaticId(size_t i) const { return recs[i].id; }

    // The dynamic combos of the static combo a shader DLL selects with staticIndex (a multiple of
    // the dynamic combo count). out[d] is the bytecode of dynamic combo d, empty if not stored.
    bool Combos(uint32_t staticIndex, std::vector<std::vector<uint8_t>>& out)
    {
        out.assign(size_t(h.dynamicCombos), {});
        if (h.version == 4) return CombosV4(staticIndex, out);
        uint32_t id = staticIndex / uint32_t(h.dynamicCombos);
        int a = Search(alias.data(), alias.size(), id);
        if (a >= 0) id = alias[size_t(a)].offset;   // the combo it is the same as
        int r = Search(recs.data(), recs.size(), id);
        if (r < 0 || size_t(r) + 1 >= recs.size()) return Fail("static combo not in the file");
        size_t p = recs[size_t(r)].offset, end = recs[size_t(r) + 1].offset;
        if (end > data.size() || p > end) return Fail("combo data past the end");
        std::vector<uint8_t> block;
        for (;;)
        {
            if (p + 4 > data.size()) return Fail("block header past the end");
            uint32_t size; memcpy(&size, &data[p], 4); p += 4;
            if (size == 0xFFFFFFFF) break;
            uint32_t n = size & 0x3FFFFFFF;
            if (p + n > data.size()) return Fail("block past the end");
            switch (size & 0xC0000000)
            {
            case 0x80000000: block.assign(&data[p], &data[p] + n); break;
            case 0x40000000: if (!Unlzma(&data[p], n, block)) return false; break;
            default: return Fail("bzip2 block (not supported)");
            }
            p += n;
            size_t q = 0;
            while (q + 8 <= block.size())
            {
                uint32_t combo, len;
                memcpy(&combo, &block[q], 4); memcpy(&len, &block[q + 4], 4); q += 8;
                if (q + len > block.size()) return Fail("bytecode past the block");
                if (combo >= staticIndex) combo -= staticIndex;   // version 5 stores full combo numbers
                if (combo < out.size()) out[combo].assign(&block[q], &block[q] + len);
                q += len;
            }
        }
        return true;
    }

private:
    std::vector<uint8_t> data;
    std::vector<Record> recs, alias;

    bool Fail(const char* why) { error = why; return false; }

    // Version 4: the entries of combos staticIndex .. staticIndex + dynamicCombos - 1.
    bool CombosV4(uint32_t staticIndex, std::vector<std::vector<uint8_t>>& out)
    {
        if (uint64_t(staticIndex) + uint64_t(h.dynamicCombos) > uint64_t(h.totalCombos)) return Fail("static combo not in the file");
        for (size_t d = 0; d < out.size(); d++)
        {
            int32_t entry[2];   // offset, size
            memcpy(entry, &data[sizeof h + (size_t(staticIndex) + d) * 8], sizeof entry);
            if (entry[0] < 0 || entry[1] <= 0) continue;
            if (size_t(entry[0]) + size_t(entry[1]) > data.size()) return Fail("bytecode past the end");
            out[d].assign(&data[size_t(entry[0])], &data[size_t(entry[0])] + entry[1]);
        }
        return true;
    }

    // The reference's binary search over records sorted by id.
    static int Search(const Record* r, size_t n, uint32_t id)
    {
        size_t lo = 0, hi = n;
        while (lo < hi)
        {
            size_t m = (lo + hi) / 2;
            if (r[m].id < id) lo = m + 1;
            else if (r[m].id > id) hi = m;
            else return int(m);
        }
        return -1;
    }

    static void* Alloc(void*, size_t n) { return malloc(n); }
    static void Free(void*, void* p) { free(p); }

    bool Unlzma(const uint8_t* in, uint32_t n, std::vector<uint8_t>& out)
    {
        // Valve's header: 'LZMA', actual size, compressed size, 5 property bytes
        if (n < 17 || memcmp(in, "LZMA", 4)) return Fail("LZMA block without Valve's header");
        uint32_t actual, packed;
        memcpy(&actual, in + 4, 4); memcpy(&packed, in + 8, 4);
        if (packed + 17 > n || actual > (64u << 20)) return Fail("LZMA sizes out of range");
        out.resize(actual);
        SizeT outLen = actual, inLen = packed;
        ELzmaStatus st;
        static ISzAlloc alloc = { Alloc, Free };
        SRes r = LzmaDecode(out.data(), &outLen, in + 17, &inLen, in + 12, LZMA_PROPS_SIZE, LZMA_FINISH_END, &st, &alloc);
        if (r != SZ_OK || outLen != actual) return Fail("LZMA decode failed");
        return true;
    }
};
}  // namespace sa12
