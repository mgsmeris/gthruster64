// The order of a panel among its siblings (spawn_menu): VPanel::SetZPos of vgui2.dll without its search through all of them.
//
// SetZPos (1E900) stores the new depth and moves the panel past the neighbours that are now on the wrong side. To learn where
// the panel stands it asks the parent for one child after the other, from the first, with a virtual call each. The game's tile
// list (the spawn menu's icons) sets the depth of every icon it adds, and of every icon left when one is removed: with thousands
// of icons the search was half of a 1.5 s frame. A panel just added stands at the end, so the search here starts there and
// reads the parent's array directly. The moves and the resulting order are the game's.
//
// The function is reached only through the one VPanel vtable, so its slot is replaced. Game thread only, as in the game.
#pragma once
#include "engine/patch.h"
#include <atomic>

namespace panelorder
{
using namespace enginepatch;

constexpr FunctionSite SetZPosSite = { 0x1E900, 0x2BE, 0x54A0AB0161DA24D5 };
constexpr FunctionSite ChildAtSite = { 0x1DFD0, 0xB, 0xBA4F554579735B4A };       // the two accessors the search called: they prove
constexpr FunctionSite ChildCountSite = { 0x1DFE0, 0x4, 0x1D394EF6FF61CED8 };    // where the parent keeps its children
constexpr size_t RvaSetZPosSlot = 0x66C28;

struct VPanel
{
    void** vtable;
    VPanel** children;
    unsigned char allocation[8];
    int childCount;
    unsigned char between[0xC];
    VPanel* parent;
    unsigned char geometry[0x18];
    int16_t depth;
};
static_assert(offsetof(VPanel, children) == 0x8 && offsetof(VPanel, childCount) == 0x18 && offsetof(VPanel, parent) == 0x28 &&
              offsetof(VPanel, depth) == 0x48);

inline std::atomic<uint64_t> g_calls, g_passedOver;   // passed over: siblings the game's search would have asked for

inline void SetZPos(VPanel* panel, int depth)
{
    panel->depth = static_cast<int16_t>(depth);
    const VPanel* parent = panel->parent;
    if (!parent) return;

    VPanel** const children = parent->children;
    const int last = parent->childCount - 1;
    int at = last;
    while (at >= 0 && children[at] != panel) at--;
    if (at < 0) return;
    g_calls.fetch_add(1, std::memory_order_relaxed);
    g_passedOver.fetch_add(static_cast<uint64_t>(at), std::memory_order_relaxed);

    for (; at > 0 && children[at - 1] && children[at - 1]->depth > panel->depth; at--) children[at] = children[at - 1];
    for (; at < last && children[at + 1] && children[at + 1]->depth < panel->depth; at++) children[at] = children[at + 1];
    children[at] = panel;
}

inline void** Slot(unsigned char* vgui2) { return reinterpret_cast<void**>(vgui2 + RvaSetZPosSlot); }

inline const char* CheckSite(unsigned char* vgui2)   // nullptr: the known build, not patched yet
{
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(vgui2 + reinterpret_cast<const IMAGE_DOS_HEADER*>(vgui2)->e_lfanew);
    if (nt->OptionalHeader.SizeOfImage < RvaSetZPosSlot + sizeof(void*)) return "vgui2.dll differs from the known build";
    if (!MatchesBuild(vgui2, SetZPosSite) || !MatchesBuild(vgui2, ChildAtSite) || !MatchesBuild(vgui2, ChildCountSite))
        return "vgui2.dll differs from the known build";
    return *Slot(vgui2) == vgui2 + SetZPosSite.rva ? nullptr : "the panel vtable is already patched";
}

inline bool Hook(unsigned char* vgui2)
{
    void* const ours = reinterpret_cast<void*>(&SetZPos);
    return WriteCode(Slot(vgui2), &ours, sizeof ours);
}

inline const char* Unhook(unsigned char* vgui2)   // nullptr when restored
{
    void* const ours = reinterpret_cast<void*>(&SetZPos);
    void* const original = vgui2 + SetZPosSite.rva;
    return RestoreWhy(RestoreCode(reinterpret_cast<unsigned char*>(Slot(vgui2)), &ours, &original, sizeof ours),
                      "the panel vtable was rewritten by another module since");
}
}
