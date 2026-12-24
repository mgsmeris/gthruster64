// World and decal batches (full_batches): three loops of engine.dll that drop what does not fit their batch list, made to draw
// the list and go on. All three already do that when the index or vertex buffer is full; the full list now takes the same way.
//
//   World   the pass that draws surfaces in leaf order, in its normal and depth-only modes (FAA70). Each change of world mesh
//           takes an entry of a list of 255; past that it warned "Too many vertex format changes in frame, whole world not
//           rendered" and left out every surface that needed another entry. The full list now goes where a full index buffer goes
//           (FB245): the list is drawn and the loop starts again at the same surface.
//   Decals  the two decal loops (13D5E0 and the one with a decal list, near 141300). Each change of decal material takes an entry
//           of a list of 128; past that they warned "R_DrawDecalsAll: overflowing m_aBatches" and left out all further decals.
//           The full list now goes where a full vertex buffer goes (13DAF5, 14142C), with the registers and locals that way
//           reads the same as when the buffer fills at the first decal of a material.
//
// Each write changes the target of one conditional jump. The code between the jump and its new target is compared with the
// known build first, and the write is undone from the same table. Game thread, between frames: no loop is running.
#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "engine/patch.h"

namespace fullbatches
{
// A six-byte conditional jump (0F xx rel32) and where it goes, before and after.
struct Site
{
    enginepatch::FunctionSite loop;     // the code the change relies on
    size_t jump;
    unsigned char condition;            // the second opcode byte
    size_t dropsAt, drawsAt;
};

// engine.dll, Dec 2026 build (sha256 f65f5e99...)
inline constexpr Site Sites[] = {
    { { 0xFAE40, 0x41B, 0x525DBE4C06FCF382ull }, 0xFAF01, 0x8D, 0xFB06A, 0xFB245 },
    { { 0x13DAB1, 0x4F0, 0xF7A30C047806CBAEull }, 0x13DEF9, 0x8F, 0x13EA12, 0x13DAF5 },
    { { 0x1413E4, 0x4DF, 0xC8E8CA130742AD9Bull }, 0x14181E, 0x8F, 0x142675, 0x14142C },
};
constexpr size_t JumpSize = 6;

struct Jump { unsigned char bytes[JumpSize]; };
inline Jump JumpTo(const Site& site, size_t target)
{
    Jump out = { { 0x0F, site.condition } };
    const int32_t rel = static_cast<int32_t>(static_cast<ptrdiff_t>(target) - static_cast<ptrdiff_t>(site.jump + JumpSize));
    memcpy(out.bytes + 2, &rel, sizeof rel);
    return out;
}

// nullptr when every loop is the known build's, unwritten; else why not.
inline const char* Check(const unsigned char* en)
{
    for (const Site& site : Sites)
        if (!enginepatch::MatchesBuild(en, site.loop) || memcmp(en + site.jump, JumpTo(site, site.dropsAt).bytes, JumpSize))
            return "a batch loop differs from the known build (or is already rewritten)";
    return nullptr;
}

inline void Remove(unsigned char* en)
{
    for (const Site& site : Sites)
        enginepatch::RestoreCode(en + site.jump, JumpTo(site, site.drawsAt).bytes, JumpTo(site, site.dropsAt).bytes, JumpSize);
}

// All or nothing: false when a page could not be unprotected.
inline bool Apply(unsigned char* en)
{
    for (const Site& site : Sites)
        if (!enginepatch::WriteCode(en + site.jump, JumpTo(site, site.drawsAt).bytes, JumpSize)) { Remove(en); return false; }
    return true;
}
}
