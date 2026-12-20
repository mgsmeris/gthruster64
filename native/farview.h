// Render distance (gfx_view_distance, docs/far-view.md): the three places client.dll ends what a view shows by distance alone,
// rewritten in place. What the map's visibility (PVS) and the server's entity list hold is unchanged, and so is the fog a map or
// Lua sets: the far plane moves out to the distance chosen and the fade-outs by distance go.
//
//   FarPlane        CViewRender::GetZFar (rva 2F3540, slot 28 of the view render vtable at 6F2710): the far plane of every
//                   game view; stock it is the map's env_fog_controller farz, else r_mapextents * sqrt(3) (28377). The engine
//                   builds the frustum, and so culls the world, from this value. The entry jumps to ZFarHook, which runs the
//                   stock function (its first three instructions moved to a trampoline) and returns the larger of its value
//                   and the distance chosen: a map's own far plane is never shortened. The distance changes without a write.
//   StaticPropFade  CRendering3dView::UpdateRenderablesOpacity, inlined at 307CBE: the factor it passes to the engine's
//                   IStaticPropMgrClient::ComputePropOpacity is -1 while cl_leveloverview is above 0, which the engine
//                   (221A08, below) reads as "every static prop fully opaque": no distance fade (m_FadeMinDist/m_FadeMaxDist)
//                   and no screen-space fade. The jbe that skips the -1 becomes two nops.
//   EntityFade      UTIL_ComputeEntityFade (209D20; called by C_BaseAnimating and the ragdolls): its first test returns 255
//                   while devshots are made; the jne becomes a jmp, so no model entity fades by fademindist/fademaxdist, by
//                   the map's screen-width fade or by the view's screen fade.
//
// What the static prop rewrite relies on in engine.dll, checked before it goes in: ComputePropOpacity (221C90) stores the factor,
// and the per-prop opacity (2219EF) gives a prop alpha 255 when that factor is below 0 (221A08 -> 221C57).
//
// Every site is compared with the installed build first (whole-function hashes and the bytes around each write) and written
// back from the same arrays on Remove. The writes are made on the game thread between frames, the only thread these functions run on.
#pragma once
#include <windows.h>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <atomic>

#include "engine/patch.h"

namespace farview
{
// MAX_TRACE_LENGTH (sqrt(3) * 2 * 16384): no two points of a map are farther apart, and it is the far plane the client already
// gives the 3D skybox view. Stock depth precision is set by the near plane (3 units), so the larger far plane costs the
// 24-bit depth buffer nothing near the viewer; with gfx_reversed_z the float depth stays exact out to it (docs/far-view.md).
constexpr float FarZ = 56755.84f;

enum Part : unsigned { FarPlane = 1u, StaticPropFade = 2u, EntityFade = 4u, AllParts = 7u };

// The distances the setting offers; gfx_view_distance holds the index. 0 is stock: nothing is written. `cost` colours the entry
// in the video options as the anti-aliasing methods are (0 light to 3 heavy): every step out adds the draws of what it uncovers.
struct DistanceStep { float units; const char* name; int cost; };
inline constexpr DistanceStep Steps[] = {
    { 0.0f, "Map default", 0 }, { 8000.0f, "8,000 units", 1 }, { 12000.0f, "12,000 units", 1 }, { 16000.0f, "16,000 units", 2 },
    { 24000.0f, "24,000 units", 2 }, { 32000.0f, "32,000 units", 3 }, { FarZ, "Unlimited", 3 },
};
constexpr int StepCount = int(sizeof Steps / sizeof Steps[0]);

// The far plane asked for (set from any thread, read by GetZFar on the game thread) and the stock GetZFar, through the trampoline.
inline std::atomic<float> g_farZ{ 0.0f };
using ZFarFn = float (*)(void* viewRender);
inline ZFarFn g_stockZFar = nullptr;
inline float ZFarHook(void* viewRender)
{
    const float stock = g_stockZFar(viewRender);
    const float want = g_farZ.load(std::memory_order_relaxed);
    return want > stock ? want : stock;
}

// client.dll, Dec 2026 build (sha256 405619a2...)
constexpr enginepatch::FunctionSite ZFarFunction = { 0x2F3540, 0xEE, 0x48198282FB353D69ull };
constexpr enginepatch::FunctionSite OpacityBlock = { 0x307CBE, 0x8D, 0x9F2B4CD747190B15ull };   // the inlined UpdateRenderablesOpacity
constexpr enginepatch::FunctionSite FadeHead = { 0x209D20, 0xBA, 0x3AA54638153A428Eull };       // UTIL_ComputeEntityFade up to the distance fade
constexpr size_t RvaFadeOpaque = 0x20A098;                                                      // mov al,0FFh: the return of 255
// engine.dll, Dec 2026 build (sha256 f65f5e99...)
constexpr enginepatch::FunctionSite PropOpacitySet = { 0x221C90, 0x23, 0x22E4566F2674E271ull };   // ComputePropOpacity
constexpr enginepatch::FunctionSite PropOpacityTest = { 0x2219EF, 0x2C, 0x0EA91B3CDA0B98D4ull };  // factor < 0 -> 221C57
constexpr size_t RvaPropOpaque = 0x221C57;

inline const unsigned char PropOpaqueCode[] = { 0x41, 0xC6, 0x46, 0x3C, 0xFF };                    // mov byte [r14+3Ch],0FFh
inline const unsigned char FadeOpaqueCode[] = { 0xB0, 0xFF };

struct Write
{
    Part part;
    size_t rva;
    unsigned char original[10];
    unsigned char replacement[10];
    size_t size;
};

// GetZFar's entry: sub rsp,38h; mov rax,[rip+7455BDh]; the first byte of mov rdx,[rax+78h] (2F354B), overwritten by
// mov rax,ZFarHook; jmp rax. The trampoline runs the three instructions (the load from its absolute address) and goes on at 2F354F.
constexpr size_t RvaZFarLoad = 0x2F3544, RvaZFarNext = 0x2F354B, RvaZFarResume = 0x2F354F, ZFarEntrySize = 12;
inline const unsigned char ZFarEntry[ZFarEntrySize] = { 0x48, 0x83, 0xEC, 0x38, 0x48, 0x8B, 0x05, 0xBD, 0x55, 0x74, 0x00, 0x48 };
inline unsigned char* g_trampoline = nullptr;   // one executable page for the process, never freed (a hook may be mid-call)

inline void ZFarJump(unsigned char out[ZFarEntrySize])
{
    const uint64_t hook = reinterpret_cast<uint64_t>(&ZFarHook);
    out[0] = 0x48; out[1] = 0xB8; memcpy(out + 2, &hook, 8); out[10] = 0xFF; out[11] = 0xE0;
}

// The trampoline for the GetZFar of the client.dll at `cl`; false when no executable page could be had.
inline bool MakeTrampoline(unsigned char* cl)
{
    if (!g_trampoline) g_trampoline = static_cast<unsigned char*>(VirtualAlloc(nullptr, 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!g_trampoline) return false;
    int32_t disp;
    memcpy(&disp, cl + RvaZFarLoad + 3, 4);
    const uint64_t loadFrom = reinterpret_cast<uint64_t>(cl + RvaZFarNext) + int64_t(disp), resume = reinterpret_cast<uint64_t>(cl + RvaZFarResume);
    unsigned char* p = g_trampoline;
    const unsigned char head[] = { 0x48, 0x83, 0xEC, 0x38, 0x48, 0xB8 };            // sub rsp,38h; mov rax,imm64
    memcpy(p, head, sizeof head); p += sizeof head; memcpy(p, &loadFrom, 8); p += 8;
    const unsigned char load[] = { 0x48, 0x8B, 0x00, 0x48, 0x8B, 0x50, 0x78, 0xFF, 0x25, 0, 0, 0, 0 };   // mov rax,[rax]; mov rdx,[rax+78h]; jmp [rip]
    memcpy(p, load, sizeof load); p += sizeof load; memcpy(p, &resume, 8);
    FlushInstructionCache(GetCurrentProcess(), g_trampoline, 64);
    g_stockZFar = reinterpret_cast<ZFarFn>(g_trampoline);
    return true;
}

inline constexpr Write Writes[] = {
    // jbe 307D24 (cl_leveloverview <= 0 keeps the zoom factor)  ->  nop; nop
    { StaticPropFade, 0x307D1A, { 0x76, 0x08 }, { 0x90, 0x90 }, 2 },
    // jne 20A098 (devshots)  ->  jmp 20A098; nop
    { EntityFade, 0x209D5B, { 0x0F, 0x85, 0x37, 0x03, 0x00, 0x00 }, { 0xE9, 0x38, 0x03, 0x00, 0x00, 0x90 }, 6 },
};

// nullptr when client.dll is the known build with every site unwritten, else why not.
inline const char* CheckClient(const unsigned char* cl)
{
    if (!enginepatch::MatchesBuild(cl, ZFarFunction)) return "GetZFar differs from the known build (or is already rewritten)";
    if (!enginepatch::MatchesBuild(cl, OpacityBlock)) return "the static prop opacity call differs from the known build (or is already rewritten)";
    if (!enginepatch::MatchesBuild(cl, FadeHead) || memcmp(cl + RvaFadeOpaque, FadeOpaqueCode, sizeof FadeOpaqueCode))
        return "UTIL_ComputeEntityFade differs from the known build (or is already rewritten)";
    return nullptr;
}

// nullptr when engine.dll gives every static prop full opacity for a negative factor, as the static prop rewrite needs.
inline const char* CheckEngine(const unsigned char* en)
{
    if (!enginepatch::MatchesBuild(en, PropOpacitySet) || !enginepatch::MatchesBuild(en, PropOpacityTest)
        || memcmp(en + RvaPropOpaque, PropOpaqueCode, sizeof PropOpaqueCode))
        return "engine.dll's static prop opacity differs from the known build";
    return nullptr;
}

// Writes the parts asked for; false when a page could not be unprotected (the parts written before stay, Remove undoes them).
inline bool Apply(unsigned char* cl, unsigned parts)
{
    if (parts & FarPlane)
    {
        unsigned char jump[ZFarEntrySize];
        ZFarJump(jump);
        if (!MakeTrampoline(cl) || !enginepatch::WriteCode(cl + ZFarFunction.rva, jump, ZFarEntrySize)) return false;
    }
    for (const Write& w : Writes)
        if ((parts & w.part) && !enginepatch::WriteCode(cl + w.rva, w.replacement, w.size)) return false;
    return true;
}

// Puts back the original bytes of every part that is written.
inline void Remove(unsigned char* cl, unsigned parts)
{
    unsigned char jump[ZFarEntrySize];
    ZFarJump(jump);
    if ((parts & FarPlane) && !memcmp(cl + ZFarFunction.rva, jump, ZFarEntrySize)) enginepatch::WriteCode(cl + ZFarFunction.rva, ZFarEntry, ZFarEntrySize);
    for (const Write& w : Writes)
        if ((parts & w.part) && !memcmp(cl + w.rva, w.replacement, w.size)) enginepatch::WriteCode(cl + w.rva, w.original, w.size);
}
}
