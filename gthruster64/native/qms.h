// Queued material system (the engine's own render thread) for materialsystem.dll.
//
// In this build the thread mode is chosen at the end of every frame by
// CMaterialSystem::EndFrame (rva 1ACE0): the mode from mat_queue_mode (-2 -> 2, 1 -> 0),
// forced to 0 by a second GMod-only switch, -1 meaning the ideal mode; then forced to 0
// when the shader device cannot take uploads, when queued rendering is not allowed, when
// a single-threaded frame was asked for, or when threading is unavailable, and when
// deferred work is pending. AllowThreading (rva 184F0) sets the ideal mode and the allow
// flag. The car-scene capture of 13 Dec showed no queue thread at all.
//
// Read in game (13 Dec): ideal mode 2, allowed, device ready, nothing forced; the only
// gate at 0 is the GMod switch (gmod_mcore_test). EndFrame applies it at rva 1ADF3:
//     xor edi,edi; test eax,eax; cmovne edi,esi      (33 FF 85 C0 0F 45 FE)
// The render_thread option rewrites that to "mov edi,esi" (mode = queue mode) and keeps
// every later fallback of the engine: device not ready, not allowed, forced single,
// threading unavailable, deferred work pending, and the switch back at map load.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>

namespace qms
{
// CMaterialSystem fields (Dec 2026 build, from EndFrame and AllowThreading)
constexpr size_t OffMode = 0x2002EB4, OffIdeal = 0x2002EB8, OffUnavailable = 0x2002EBC,
                 OffForcedSingle = 0x2002FF8, OffAllow = 0x2002FF9, OffOwned = 0x2002FFA,
                 OffDeferred = 0x2003018;
// module rvas
constexpr size_t RvaEndFrame = 0x1ACE0, RvaAllowThreading = 0x184F0,
                 RvaQueueModeVar = 0x20EA368,   // ConVar* read as mat_queue_mode
                 RvaGmodGateVar = 0xE5818,      // ConVar* of the GMod-only switch
                 RvaShaderApi = 0x20F5548;      // IShaderAPI*

// The gate site and what it must look like around it: the switch is loaded from
// [rva E5818] at 1ADB6, the select is at 1ADF3, followed by "test edi,edi; jns".
constexpr size_t RvaGateLoad = 0x1ADB6, RvaGateSelect = 0x1ADF3;
inline const unsigned char GateLoad[] = { 0x48, 0x8B, 0x15 };                             // mov rdx,[rip+x]
inline const unsigned char GateSelect[] = { 0x33, 0xFF, 0x85, 0xC0, 0x0F, 0x45, 0xFE, 0x85, 0xFF, 0x79 };
inline const unsigned char GateNew[7] = { 0x89, 0xF7, 0x0F, 0x1F, 0x44, 0x00, 0x00 };   // mov edi,esi; nop5

// Checks the site; nullptr when it is the known build, else why not.
inline const char* CheckSite(const unsigned char* ms)
{
    if (memcmp(ms + RvaGateLoad, GateLoad, sizeof GateLoad)) return "switch load differs from the known build";
    int rel; memcpy(&rel, ms + RvaGateLoad + 3, 4);
    if (ms + RvaGateLoad + 7 + rel != ms + RvaGmodGateVar) return "switch load reads another variable";
    if (!memcmp(ms + RvaGateSelect, GateNew, sizeof GateNew)) return "already rewritten";
    if (memcmp(ms + RvaGateSelect, GateSelect, sizeof GateSelect)) return "mode select differs from the known build";
    return nullptr;
}

// Writes 7 bytes at the select; restore with the original bytes.
inline bool WriteSite(unsigned char* ms, const unsigned char* bytes)
{
    unsigned char* at = ms + RvaGateSelect;
    DWORD old;
    if (!VirtualProtect(at, 7, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, 7);
    VirtualProtect(at, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 7);
    return true;
}

struct Gates
{
    bool ok;
    int mode, ideal, deferred;
    bool unavailable, forcedSingle, allow, owned, deviceReady;
    const char* queueName; int queueValue;
    const char* gateName; int gateValue;
    int endFrameSlot, allowSlot;
};

// A ConVar as the engine lays it out: name at +18h, int value at +58h.
inline bool ReadVar(void* var, const char*& name, int& value)
{
    if (!var) return false;
    __try
    {
        name = *reinterpret_cast<const char**>(static_cast<char*>(var) + 0x18);
        value = *reinterpret_cast<int*>(static_cast<char*>(var) + 0x58);
        if (name) (void)name[0];
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { name = nullptr; return false; }
}

inline int SlotOf(void* obj, void* fn)
{
    void** vt = *static_cast<void***>(obj);
    for (int i = 0; i < 256; i++) if (vt[i] == fn) return i;
    return -1;
}

// Game thread. ms: materialsystem.dll base; sys: its VMaterialSystem080 interface.
inline Gates Read(unsigned char* ms, void* sys)
{
    Gates g{};
    if (!ms || !sys) return g;
    __try
    {
        g.endFrameSlot = SlotOf(sys, ms + RvaEndFrame);
        g.allowSlot = SlotOf(sys, ms + RvaAllowThreading);
        if (g.endFrameSlot < 0 || g.allowSlot < 0) return g;          // not the object EndFrame runs on
        auto at = [&](size_t off) { return static_cast<unsigned char*>(sys) + off; };
        g.mode = *reinterpret_cast<int*>(at(OffMode));
        g.ideal = *reinterpret_cast<int*>(at(OffIdeal));
        g.deferred = *reinterpret_cast<int*>(at(OffDeferred));
        g.unavailable = *at(OffUnavailable) != 0;
        g.forcedSingle = *at(OffForcedSingle) != 0;
        g.allow = *at(OffAllow) != 0;
        g.owned = *at(OffOwned) != 0;
        void* api = *reinterpret_cast<void**>(ms + RvaShaderApi);
        if (api) g.deviceReady = reinterpret_cast<bool (*)(void*)>((*static_cast<void***>(api))[0x580 / 8])(api);
        ReadVar(*reinterpret_cast<void**>(ms + RvaQueueModeVar), g.queueName, g.queueValue);
        ReadVar(*reinterpret_cast<void**>(ms + RvaGmodGateVar), g.gateName, g.gateValue);
        g.ok = true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { g.ok = false; }
    return g;
}
}
