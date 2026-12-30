// Render distance (gfx_view_distance, docs/far-view.md): the three places client.dll ends what a view shows by distance alone,
// rewritten in place. What the map's visibility (PVS) and the server's entity list hold is unchanged, and so is the fog a map or
// Lua sets: the far plane moves out to the distance chosen and the fade-outs by distance go.
//
//   FarPlane        CViewRender::SetUpViews (rva 2F5750) takes the far plane of the game's view, and of the view model, from
//                   GetZFar (2F3540: the map's env_fog_controller farz, else r_mapextents * sqrt(3), 28377) and then hands
//                   the view to g_pClientMode->OverrideView (2F5983), which gives Lua's CalcView hook that far plane as its
//                   zfar argument and takes the one it returns. The engine builds the frustum, and so culls the world, from
//                   what SetUpViews leaves in the view. The call of OverrideView is replaced by one of OverrideViewHook, which
//                   makes the stock call and afterwards moves both far planes out to the distance chosen where they still hold
//                   what GetZFar gives and that is less. So a CalcView hook is given the number the game gives it without
//                   this file, a far plane a script returns is kept (one equal to the number it was given counts as not
//                   returned), and a map's own far plane is never shortened. GetZFar is not written: its other caller (1C9284)
//                   gets what it always got. The distance changes without a write. What a script reads from the view after
//                   the set-up (render.GetViewSetup) is the far plane the frame is drawn with. The one path of SetUpViews
//                   without that call, the camera of a SourceTV relay (2F5868), keeps the map's far plane.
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
// back from the same arrays on Remove. The writes are made on the game thread, the only thread these functions run on.
#pragma once
#include <windows.h>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <atomic>
#include <initializer_list>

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

// CViewRender: its view (m_View, what OverrideView is handed) and that view's zFar and zFarViewmodel; g_pClientMode and the slot
// of OverrideView in its vtable.
constexpr size_t ViewSetup = 0x10, ViewZFar = 0x6C, ViewZFarViewmodel = 0x74;
constexpr size_t RvaClientMode = 0xA47C88, SlotOverrideView = 0x80 / 8;

// The far plane asked for (set from any thread, read on the game thread), and of the client.dll written to: its GetZFar, which
// reads the settings and the player's fog and writes nothing, and its g_pClientMode.
inline std::atomic<float> g_farZ{ 0.0f };
using ZFarFn = float (*)(void* viewRender);
inline ZFarFn g_stockZFar = nullptr;
inline void** g_clientMode = nullptr;

// In place of SetUpViews' g_pClientMode->OverrideView(&m_View).
inline void OverrideViewHook(unsigned char* viewRender)
{
    void* mode = *g_clientMode;
    using OverrideViewFn = void (*)(void* mode, unsigned char* view);
    (*reinterpret_cast<OverrideViewFn**>(mode))[SlotOverrideView](mode, viewRender + ViewSetup);
    const float stock = g_stockZFar(viewRender), want = g_farZ.load(std::memory_order_relaxed);
    if (want <= stock) return;
    for (size_t field : { ViewZFar, ViewZFarViewmodel })
    {
        float& plane = *reinterpret_cast<float*>(viewRender + field);
        if (plane == stock) plane = want;
    }
}

// client.dll, Dec 2026 build (sha256 405619a2...)
constexpr enginepatch::FunctionSite ZFarFunction = { 0x2F3540, 0xEE, 0x48198282FB353D69ull };   // GetZFar: called, not written
constexpr enginepatch::FunctionSite SetUpViews = { 0x2F5750, 0xA59, 0x364797686887879Cull };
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

// SetUpViews' call of OverrideView, 2F5983 to 2F5997, where r14 holds the view render from the function's entry to its end:
// mov rcx,[g_pClientMode]; lea rdx,[r14+10h]; mov rax,[rcx]; call [rax+80h]. In its place: mov rcx,r14; mov rax,OverrideViewHook;
// a five-byte nop; call rax. The call ends the span as the stock one does, so both return to 2F5997: Lua's CalcView runs inside
// that call and may be where the span is written or put back. No branch lands inside the span, and the code after it reads no
// register a call may change.
constexpr size_t RvaOverrideViewCall = 0x2F5983, OverrideViewCallSize = 20;
inline const unsigned char OverrideViewCall[OverrideViewCallSize] = { 0x48, 0x8B, 0x0D, 0xFE, 0x22, 0x75, 0x00, 0x49, 0x8D, 0x56,
                                                                      0x10, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0x80, 0x00, 0x00, 0x00 };

inline void HookCall(unsigned char out[OverrideViewCallSize])
{
    const uint64_t hook = reinterpret_cast<uint64_t>(&OverrideViewHook);
    const unsigned char head[] = { 0x49, 0x8B, 0xCE, 0x48, 0xB8 }, tail[] = { 0x0F, 0x1F, 0x44, 0x00, 0x00, 0xFF, 0xD0 };
    memcpy(out, head, sizeof head);
    memcpy(out + sizeof head, &hook, sizeof hook);
    memcpy(out + sizeof head + sizeof hook, tail, sizeof tail);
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
    if (!enginepatch::MatchesBuild(cl, ZFarFunction)) return "GetZFar differs from the known build";
    if (!enginepatch::MatchesBuild(cl, SetUpViews)) return "SetUpViews differs from the known build (or is already rewritten)";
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
        unsigned char call[OverrideViewCallSize];
        HookCall(call);
        g_stockZFar = reinterpret_cast<ZFarFn>(cl + ZFarFunction.rva);
        g_clientMode = reinterpret_cast<void**>(cl + RvaClientMode);
        if (!enginepatch::WriteCode(cl + RvaOverrideViewCall, call, OverrideViewCallSize)) return false;
    }
    for (const Write& w : Writes)
        if ((parts & w.part) && !enginepatch::WriteCode(cl + w.rva, w.replacement, w.size)) return false;
    return true;
}

// Puts back the original bytes of every part that is written.
inline void Remove(unsigned char* cl, unsigned parts)
{
    unsigned char call[OverrideViewCallSize];
    HookCall(call);
    if ((parts & FarPlane) && !memcmp(cl + RvaOverrideViewCall, call, OverrideViewCallSize))
        enginepatch::WriteCode(cl + RvaOverrideViewCall, OverrideViewCall, OverrideViewCallSize);
    for (const Write& w : Writes)
        if ((parts & w.part) && !memcmp(cl + w.rva, w.replacement, w.size)) enginepatch::WriteCode(cl + w.rva, w.original, w.size);
}
}
