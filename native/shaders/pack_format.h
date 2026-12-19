// Layout of the pack of compiled shaders (resource G64PACK of g64shaders.dll), written by
// tools/buildshaders.py and read by ShaderLibrary. Little endian. After the header come
// `entryCount` PackEntry records sorted by (program, stage, combo), then the data they point at.
#pragma once
#include <cstdint>

namespace g64
{
struct PackHeader
{
    static constexpr char Magic[8] = { 'G', '6', '4', 'P', 'A', 'C', 'K', '1' };
    char magic[8];
    uint32_t entryCount;
    uint32_t rootSignatureOffset;
    uint32_t rootSignatureSize;
    uint32_t reserved;
};

struct PackEntry
{
    uint32_t program;
    uint32_t stage;
    uint64_t combo;      // only the bits the stage reads
    uint32_t offset;     // from the start of the pack
    uint32_t size;
};

inline bool PackEntryLess(const PackEntry& a, const PackEntry& b)
{
    if (a.program != b.program) return a.program < b.program;
    if (a.stage != b.stage) return a.stage < b.stage;
    return a.combo < b.combo;
}
}   // namespace g64
