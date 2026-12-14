// The VM swap: every function export of GMod's lua_shared.dll jumps to LuaJIT 2.1, which
// this module links statically (third_party/luajit, with GMod's VM changes ported, see
// lj_gmod.h). GMod's own Lua layer in lua_shared (CLuaShared, CLuaInterface, CLuaConVars,
// the binary module loader) stays as it is: the audit in docs/luajit-swap.md shows it
// reaches the VM only through these exports, so it then runs on the new VM unchanged.
// Binary modules (gmcl_/gmsv_) import the same exports and follow.
//
// Install checks every site against the bytes recorded for this lua_shared build before
// it changes any, because a partial swap would mix two VMs. It refuses while GMod has a
// Lua state, since a state cannot move between VMs: the swap belongs before the engine
// creates its first state, and Remove only while none exists.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
extern "C" {
#include "obj/luajit/src/lua.h"
#include "obj/luajit/src/lauxlib.h"
#include "obj/luajit/src/lualib.h"
#include "obj/luajit/src/luajit.h"
const char* gmod_lua_typename(lua_State* L, int t, int idx);
int luaL_newmetatable_type(lua_State* L, const char* tname, int type);
int lua_resume_real(lua_State* L, int nargs);
}
#include "luavm_sites.h"

namespace luavm
{
struct Site { const char* name; void* to; uint32_t rva; uint8_t orig[16]; };
#define LUAVM_SITE(n, t, rva, ...) { #n, reinterpret_cast<void*>(&t), rva, { __VA_ARGS__ } },
inline const Site Sites[] = { LUAVM_SITES(LUAVM_SITE) };
#undef LUAVM_SITE
constexpr size_t Count = sizeof(Sites) / sizeof(Sites[0]);
constexpr size_t JumpLen = 14;   // jmp qword [rip+0]; dq target

// CLuaShared (the LUASHARED003 object) and where it keeps the interface of each realm:
// GetLuaInterface (vtable slot 6, rva 13480) returns [this+0x78+realm*8].
constexpr uint32_t SharedRva = 0xB2C10, SharedVtableRva = 0x8FCF8, SharedIfaces = 0x78;

inline HMODULE g_mod;
inline bool g_on;
inline uint8_t g_saved[Count][JumpLen];

inline uint8_t* At(HMODULE m, uint32_t rva) { return reinterpret_cast<uint8_t*>(m) + rva; }

// Describes the first site that does not match this build, or returns false when all do.
inline bool Mismatch(HMODULE m, char* why, size_t n)
{
    auto shared = reinterpret_cast<void**>(At(m, SharedRva));
    if (shared[0] != At(m, SharedVtableRva)) { snprintf(why, n, "CLuaShared vtable not at %X", SharedVtableRva); return true; }
    for (const Site& s : Sites)
    {
        if (reinterpret_cast<uint8_t*>(GetProcAddress(m, s.name)) != At(m, s.rva)) { snprintf(why, n, "%s is not at %X", s.name, s.rva); return true; }
        if (memcmp(At(m, s.rva), s.orig, sizeof s.orig)) { snprintf(why, n, "%s at %X has other bytes", s.name, s.rva); return true; }
    }
    return false;
}

// True when GMod has created a Lua interface for any realm (client, server, menu).
inline bool StatesExist(HMODULE m)
{
    auto ifaces = reinterpret_cast<void**>(At(m, SharedRva + SharedIfaces));
    return ifaces[0] || ifaces[1] || ifaces[2];
}

inline bool Write(uint8_t* p, const uint8_t* bytes)
{
    DWORD old;
    if (!VirtualProtect(p, JumpLen, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(p, bytes, JumpLen);
    VirtualProtect(p, JumpLen, old, &old);
    return true;
}

// Returns true when the swap is in place; why says what stopped it otherwise.
inline bool Install(HMODULE m, char* why, size_t n)
{
    if (g_on) return true;
    if (Mismatch(m, why, n)) return false;
    if (StatesExist(m)) { snprintf(why, n, "GMod already has a Lua state"); return false; }
    for (size_t i = 0; i < Count; i++)
    {
        uint8_t* p = At(m, Sites[i].rva);
        memcpy(g_saved[i], p, JumpLen);
        uint8_t jmp[JumpLen] = { 0xFF, 0x25, 0, 0, 0, 0 };
        auto to = reinterpret_cast<uint64_t>(Sites[i].to);
        memcpy(jmp + 6, &to, 8);
        if (!Write(p, jmp))
        {
            for (size_t k = 0; k < i; k++) Write(At(m, Sites[k].rva), g_saved[k]);
            snprintf(why, n, "cannot write %s", Sites[i].name);
            return false;
        }
    }
    FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    g_mod = m;
    g_on = true;
    snprintf(why, n, "%zu exports on LuaJIT 2.1", Count);
    return true;
}

inline bool Remove(char* why, size_t n)
{
    if (!g_on) return true;
    if (StatesExist(g_mod)) { snprintf(why, n, "GMod has a Lua state on the new VM"); return false; }
    for (size_t i = 0; i < Count; i++) Write(At(g_mod, Sites[i].rva), g_saved[i]);
    FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    g_on = false;
    snprintf(why, n, "stock VM restored");
    return true;
}
}
