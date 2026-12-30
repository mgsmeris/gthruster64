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
//
// In the game it goes in from a loader notification (ArmOnLoad): lua_shared.dll is mapped
// but its initialisation has not run yet, so the checks read the image itself (export
// table, vtable in .rdata) and use neither GetProcAddress nor CLuaShared's constructor.
#pragma once
#include <windows.h>
#include <winternl.h>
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
int gmod_hookflags(lua_State* L);
}
#include "obj/luajit/src/lj_gmodapi.h"
#include "engine/patch.h"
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
constexpr uint32_t GetLuaInterfaceRva = 0x13480;   // CLuaShared vtable slot 6

inline HMODULE g_mod;
inline bool g_on;
inline uint8_t g_saved[Count][JumpLen];
inline void* g_pcallTo;   // when set: lua_pcall's site goes here instead (the module's game-thread hook)

inline uint8_t* At(HMODULE m, uint32_t rva) { return reinterpret_cast<uint8_t*>(m) + rva; }

// ---- the game's type checks in compiled Lua (jit_type_checks) ------------------------------
// isstring, isnumber, istable, isfunction and isbool are C functions of client.dll, server.dll and
// menusystem.dll, each DLL with copies of its own. The VM records a call to one as its result
// when TypeCheck says the function is one of them (lj_ffrecord.c, recff_gmod_typecheck;
// lj_gmodapi.h says what such a function does). A copy is known by its place and all its bytes
// in the builds below, those that go with the lua_shared.dll of luavm_sites.h (link times
// 6B11EBA9, 6B11EBB0, 6B11EB8D). The bytes hold the type it asks for and the address of its
// DLL's interface pointer; the three methods of CLuaInterface it calls are known the same way.
// All of it is read each time the recorder asks, so another build of one of these DLLs, another
// function under the name, or a function or method somebody patched leaves the call as it was.
struct TypeCheckSite { enginepatch::FunctionSite code; int type; };   // rva, length, FNV-1a of the bytes; the LUA_T* argument 1 is tested for
struct TypeCheckDll { const wchar_t* name; uint32_t iface; TypeCheckSite sites[5]; };   // iface: rva of the DLL's interface pointer
inline constexpr TypeCheckDll TypeCheckDlls[] = {   // isstring, isnumber, istable, isfunction, isbool
    { L"client.dll", 0x8F96B0, {
        { { 0xCB2F0, 74, 0x3c53d8ce53f9fc21ull }, LUA_TSTRING }, { { 0xCB250, 74, 0x705e8e1eeec1b8aeull }, LUA_TNUMBER },
        { { 0xCB340, 74, 0xa17e521bb0354c9eull }, LUA_TTABLE }, { { 0xCB1B0, 74, 0x4829294d73e2745dull }, LUA_TFUNCTION },
        { { 0xCB110, 73, 0x7bed354b0e4891e5ull }, LUA_TBOOLEAN } } },
    { L"server.dll", 0xDA4DE8, {
        { { 0x1443F0, 74, 0xa82cd2a1b75fbb4dull }, LUA_TSTRING }, { { 0x144350, 74, 0x2c94da59f3889eaaull }, LUA_TNUMBER },
        { { 0x144440, 74, 0x8effdee20c1d7bd6ull }, LUA_TTABLE }, { { 0x1442B0, 74, 0xf74a023c95adb2d7ull }, LUA_TFUNCTION },
        { { 0x144210, 73, 0xd4ab3312670bffcdull }, LUA_TBOOLEAN } } },
    { L"menusystem.dll", 0x299DD8, {
        { { 0x261C0, 74, 0x57678dd764a097f7ull }, LUA_TSTRING }, { { 0x26120, 74, 0x882ca4739683f87cull }, LUA_TNUMBER },
        { { 0x26210, 74, 0xc9661065a2f81c88ull }, LUA_TTABLE }, { { 0x26080, 74, 0x9767c5f6e099488dull }, LUA_TFUNCTION },
        { { 0x25FE0, 73, 0xe53f3ccae3f62e15ull }, LUA_TBOOLEAN } } },
};

// CLuaInterface: its vtable, and the methods a type check calls on it.
constexpr uint32_t IfaceVtableRva = 0x8D8C8;
struct IfaceMethod { int slot; enginepatch::FunctionSite code; };
inline constexpr IfaceMethod IfaceMethods[] = {
    { 31, { 0xEA60, 12, 0x283b2a9471dd293cull } },    // PushBool: lua_pushboolean on its thread
    { 39, { 0xE5E0, 149, 0x80ff5978e8e17957ull } },   // IsType: lua_type(its thread, index) == type, for the types a Lua value can have
    { 50, { 0x10950, 5, 0x26ea643056567cc8ull } },    // SetState: the thread its calls work on
};
constexpr uint32_t StateIface = 0x78;   // lua_State: the interface of its state
constexpr uint32_t IfaceState = 8;      // CLuaInterface: the thread SetState stored

inline bool IfaceKnown(HMODULE m)
{
    auto vt = reinterpret_cast<uint8_t**>(At(m, IfaceVtableRva));
    for (const IfaceMethod& f : IfaceMethods)
        if (vt[f.slot] != At(m, static_cast<uint32_t>(f.code.rva)) || !enginepatch::MatchesBuild(reinterpret_cast<const unsigned char*>(m), f.code)) return false;
    return true;
}

// GmodTypeCheckFn (lj_gmodapi.h): the thread that records a trace asks whether the C function f, called on
// thread L, is a type check of the game.
inline int TypeCheck(lua_State* L, lua_CFunction f, GmodTypeCheck* tc)
{
    if (!g_on) return 0;
    auto at = reinterpret_cast<uint8_t*>(f);
    for (const TypeCheckDll& dll : TypeCheckDlls)
    {
        auto m = reinterpret_cast<uint8_t*>(GetModuleHandleW(dll.name));
        if (!m) continue;
        for (const TypeCheckSite& s : dll.sites)
        {
            if (at != m + s.code.rva) continue;
            // the state's interface must be a CLuaInterface of this lua_shared: then its methods are the three above
            auto iface = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(L) + StateIface);
            if (!iface || *reinterpret_cast<uint8_t**>(iface) != At(g_mod, IfaceVtableRva)) return 0;
            if (!enginepatch::MatchesBuild(m, s.code) || !IfaceKnown(g_mod)) return 0;
            tc->type = s.type;
            tc->iface = reinterpret_cast<void**>(m + dll.iface);
            tc->base = iface;
            tc->state = reinterpret_cast<lua_State**>(iface + IfaceState);
            return 1;
        }
    }
    return 0;
}

// An export's address from the image's export table (no loader call: works while the
// loader is still mapping the module).
inline uint8_t* Export(HMODULE m, const char* name)
{
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(At(m, dos->e_lfanew));
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress) return nullptr;
    auto ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(At(m, dir.VirtualAddress));
    auto names = reinterpret_cast<const uint32_t*>(At(m, ex->AddressOfNames));
    auto ords = reinterpret_cast<const uint16_t*>(At(m, ex->AddressOfNameOrdinals));
    auto funcs = reinterpret_cast<const uint32_t*>(At(m, ex->AddressOfFunctions));
    for (DWORD i = 0; i < ex->NumberOfNames; i++)
        if (!strcmp(reinterpret_cast<const char*>(At(m, names[i])), name)) return At(m, funcs[ords[i]]);
    return nullptr;
}

// Describes the first site that does not match this build, or returns false when all do.
inline bool Mismatch(HMODULE m, char* why, size_t n)
{
    // the vtable in .rdata names this build; the object points to it once constructed
    auto vt = reinterpret_cast<uint8_t**>(At(m, SharedVtableRva));
    if (vt[6] != At(m, GetLuaInterfaceRva)) { snprintf(why, n, "CLuaShared vtable at %X is not this build's", SharedVtableRva); return true; }
    auto shared = reinterpret_cast<void**>(At(m, SharedRva));
    if (shared[0] && shared[0] != vt) { snprintf(why, n, "CLuaShared not at %X", SharedRva); return true; }
    for (const Site& s : Sites)
    {
        if (Export(m, s.name) != At(m, s.rva)) { snprintf(why, n, "%s is not at %X", s.name, s.rva); return true; }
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
        void* target = g_pcallTo && !strcmp(Sites[i].name, "lua_pcall") ? g_pcallTo : Sites[i].to;
        auto to = reinterpret_cast<uint64_t>(target);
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

// Sends an export of the swapped VM somewhere else. Only the address its jump reads changes, so
// nothing has to be checked in the function itself.
inline void Redirect(const char* name, void* to)
{
    if (!g_on) return;
    for (const Site& s : Sites)
    {
        if (strcmp(s.name, name)) continue;
        uint8_t* p = At(g_mod, s.rva) + 6;
        DWORD old;
        if (!VirtualProtect(p, 8, PAGE_EXECUTE_READWRITE, &old)) return;
        *reinterpret_cast<void* volatile*>(p) = to;
        VirtualProtect(p, 8, old, &old);
    }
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

// True when lua_shared's exports already jump somewhere outside it: a VM swap made by
// another copy of the module in this process.
inline bool SwappedElsewhere(HMODULE m)
{
    if (g_on && m == g_mod) return false;
    auto p = Export(m, "lua_pcall");
    if (!p || p[0] != 0xFF || p[1] != 0x25) return false;
    auto to = *reinterpret_cast<uint8_t**>(p + 6);
    return to != reinterpret_cast<uint8_t*>(&lua_pcall) && to != g_pcallTo;
}

// ---- install while the loader maps lua_shared.dll ----------------------------------------
struct DllLoaded { ULONG flags; const UNICODE_STRING* fullName; const UNICODE_STRING* baseName; void* base; ULONG size; };
using DllNotify = VOID(CALLBACK*)(ULONG reason, const DllLoaded* data, void* ctx);
inline void (*g_report)(bool ok, const char* why);
inline void* g_cookie;

inline VOID CALLBACK OnDllLoaded(ULONG reason, const DllLoaded* d, void*)
{
    constexpr wchar_t name[] = L"lua_shared.dll";
    if (reason != 1 /* loaded */ || g_on || !d || !d->baseName) return;
    if (d->baseName->Length != (sizeof name - sizeof(wchar_t)) || _wcsnicmp(d->baseName->Buffer, name, _countof(name) - 1)) return;
    char why[200];
    bool ok = Install(static_cast<HMODULE>(d->base), why, sizeof why);
    if (g_report) g_report(ok, why);
}

// Installs the swap the moment lua_shared.dll is loaded. False (why says it) when it is
// loaded already, or the loader offers no notification.
inline bool ArmOnLoad(void (*report)(bool ok, const char* why), char* why, size_t n)
{
    if (GetModuleHandleW(L"lua_shared.dll")) { snprintf(why, n, "lua_shared.dll is loaded already"); return false; }
    using Register = LONG(NTAPI*)(ULONG, DllNotify, void*, void**);
    auto reg = reinterpret_cast<Register>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"));
    if (!reg) { snprintf(why, n, "no loader notification"); return false; }
    g_report = report;
    if (reg(0, OnDllLoaded, nullptr, &g_cookie) < 0) { snprintf(why, n, "loader notification refused"); return false; }
    snprintf(why, n, "waiting for lua_shared.dll");
    return true;
}
}
