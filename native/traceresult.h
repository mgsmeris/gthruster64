// The result table of util.TraceLine, TraceHull, TraceEntity and the other trace bindings
// (client.dll rva EAE20, called from six bindings), with the table pushed once.
//
// EAE20 writes about 23 fields (Hit, HitWorld, Fraction, Entity, HitPos, Normal, ...) into the
// output table through the table's CLuaObject: for every field a typed setter checks the object
// is a table (IsTable -> GetType), pushes the value, then CLuaInterface::SetMember (lua_shared
// 10830) checks again, pushes the table from the registry (CLuaObject::Push -> ReferencePush),
// pushes the key, copies the value, SetTable(-3) and pops two. That is about ten virtual calls
// and six Lua calls per field, every trace.
//
// Fast() pushes the table once and runs the shipped EAE20 on a copy of the CLuaObject whose
// vtable has those six setters replaced: each pushes the value with the shipped call
// (PushBool, PushNumber, PushString, the entity push, the Vector push) and stores it with
// lua_setfield into the pushed table, which is what SetMember's pushvalue/SetTable does (a
// string key, metamethods honoured). Every value, its order and the table's final state are
// the shipped ones. A setter runs the shipped code instead whenever the Lua interface or its
// state is no longer the one the table was pushed on, and Fast() runs the shipped function
// when the object is not the shipped CLuaObject of a current, referenced table.
#pragma once
#include "entsgetall.h"
#include <cstddef>

namespace traceresult
{
using entsgetall::At;
using entsgetall::Slot;
using entsgetall::Fnv;

constexpr size_t RvaFn = 0xEAE20, RvaFnLen = 0x4C6;
constexpr uint64_t HashFn = 0x7a37771a9be3fb3full;
constexpr size_t RvaSetStr = 0xB02E0, RvaSetBool = 0xB05B0, RvaSetFloat = 0xB0400, RvaSetDouble = 0xB06D0, RvaSetEnt = 0xB0790, RvaSetVec = 0xB0AB0;
constexpr size_t RvaSetTop = 0xB0350, RvaIsTable = 0xB1060, RvaVecPush = 0x14F880;
constexpr size_t RvaISetMember = 0x10830, RvaIPushString = 0xEDE0;   // lua_shared: CLuaInterface slots 0x288 and 0xE8
constexpr size_t ObjVtSlots = 95;
constexpr int TypeTable = 5;

struct Range { size_t rva, len; uint64_t hash; bool lua; };
inline const Range Ranges[] = {
    { RvaSetStr, 0x61, 0xa07adf2f9d6263b2ull, false }, { RvaSetBool, 0x59, 0xc2d0d84ca3d60554ull, false },
    { RvaSetFloat, 0x5B, 0xa2365e91006b7462ull, false }, { RvaSetDouble, 0x57, 0x9b41aafbaddc136full, false },
    { RvaSetEnt, 0x53, 0x8c0607d4a0e10d21ull, false }, { RvaSetVec, 0x53, 0xeb9e6ecb17fa6aafull, false },
    { RvaSetTop, 0x46, 0x70105cb44fe7a91aull, false }, { RvaIsTable, 0x15, 0x9923f968cd6d0f84ull, false },
    { RvaVecPush, 0x22, 0x611d82bf9d9306cfull, false },
    { RvaISetMember, 0x80, 0x4a8837b03bf3ed22ull, true }, { RvaIPushString, 0x26, 0xa35ef851cba53c9dull, true },
};
inline const unsigned char Entry[8] = { 0x41, 0x54, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x48 };   // push r12; push r14; sub rsp, 48h

using BuildFn = void (*)(const void* trace, void* out);
using GetTop = int (*)(lua_State*);
using RawGetI = void (*)(lua_State*, int, int);
using SetField = void (*)(lua_State*, int, const char*);
using Remove = void (*)(lua_State*, int);

inline unsigned char* g_cl;
inline void* g_ifaceVt;
inline void* g_objVt;
inline GetTop g_gettop; inline RawGetI g_rawgeti; inline SetField g_setfield; inline Remove g_remove;
inline BuildFn g_orig;
inline void* g_proxyVt[ObjVtSlots + 1];   // [0] is the RTTI locator slot, the vtable starts at [1]

// The CLuaObject copy EAE20 writes through: the shipped fields first (the shipped methods use them).
struct Proxy
{
    void* vt;
    unsigned char b8, pad[3];
    int type, ref, gen;
    void* iface;
    lua_State* L;
    int table;   // absolute index of the pushed table
};
static_assert(offsetof(Proxy, type) == 0x0C && offsetof(Proxy, ref) == 0x10 && offsetof(Proxy, gen) == 0x14 && offsetof(Proxy, iface) == 0x18);

inline const char* CheckSite(const unsigned char* cl, const unsigned char* lua)
{
    for (const Range& r : Ranges)
        if (Fnv((r.lua ? lua : cl) + r.rva, r.len) != r.hash)
            return "a function the trace result builder calls differs from the known build";
    if (Fnv(cl + RvaFn, RvaFnLen) != HashFn) return "trace result builder differs from the known build (or is already rewritten)";
    auto ov = reinterpret_cast<unsigned char* const*>(cl + entsgetall::RvaObjVt);
    if (ov[0x80 / 8] != cl + RvaSetStr || ov[0x88 / 8] != cl + RvaSetBool || ov[0x90 / 8] != cl + RvaSetFloat || ov[0x1A8 / 8] != cl + RvaSetDouble ||
        ov[0x240 / 8] != cl + RvaSetEnt || ov[0x278 / 8] != cl + RvaSetVec || ov[0xA0 / 8] != cl + RvaSetTop || ov[0x118 / 8] != cl + RvaIsTable ||
        ov[0x18 / 8] != cl + entsgetall::RvaObjType || ov[0x108 / 8] != cl + entsgetall::RvaObjPush)
        return "CLuaObject vtable differs from the known build";
    auto iv = reinterpret_cast<unsigned char* const*>(lua + entsgetall::RvaIfaceVt);
    if (iv[0x288 / 8] != lua + RvaISetMember || iv[0xE8 / 8] != lua + RvaIPushString || iv[0x128 / 8] != lua + entsgetall::RvaRefPush)
        return "CLuaInterface vtable differs from the known build";
    return nullptr;
}

// The table is still the one pushed, on the state SetMember would use, and IsTable holds.
inline bool Ready(const Proxy* p)
{
    unsigned char* cl = g_cl;
    void* g = At<void*>(cl, entsgetall::RvaGLua);
    return g == p->iface && At<lua_State*>(g, 8) == p->L && p->gen == At<int>(cl, entsgetall::RvaGen);
}
template <size_t Off, class... A> inline void Shipped(Proxy* p, A... a)
{
    reinterpret_cast<void (*)(Proxy*, A...)>(reinterpret_cast<void* const*>(g_cl + entsgetall::RvaObjVt)[Off / 8])(p, a...);
}
inline void* Lua() { return At<void*>(g_cl, entsgetall::RvaGLua); }
// After the value is pushed: into the pushed table, or, when the push ran Lua that moved the
// interface or its state, the shipped rest of the setter (SetMember through the interface,
// or first the object's own +A0 for the setters that go through it).
inline void Store(Proxy* p, const char* key, bool viaObject)
{
    if (Ready(p)) { g_setfield(p->L, p->table, key ? key : ""); return; }
    if (viaObject) { Shipped<0xA0>(p, key); return; }
    void* g = Lua();
    reinterpret_cast<void (*)(void*, Proxy*, const char*)>(Slot(g, 0x288))(g, p, key);
}

inline void SetString(Proxy* p, const char* key, const char* v)
{
    if (!Ready(p)) return Shipped<0x80>(p, key, v);
    void* g = Lua(); reinterpret_cast<void (*)(void*, const char*, unsigned)>(Slot(g, 0xE8))(g, v, 0u);
    Store(p, key, false);
}
inline void SetBool(Proxy* p, const char* key, bool v)
{
    if (!Ready(p)) return Shipped<0x88>(p, key, v);
    void* g = Lua(); reinterpret_cast<void (*)(void*, bool)>(Slot(g, 0xF8))(g, v);
    Store(p, key, true);
}
inline void SetFloat(Proxy* p, const char* key, float v)
{
    if (!Ready(p)) return Shipped<0x90>(p, key, v);
    void* g = Lua(); reinterpret_cast<void (*)(void*, double)>(Slot(g, 0xF0))(g, double(v));
    Store(p, key, true);
}
inline void SetDouble(Proxy* p, const char* key, double v)
{
    if (!Ready(p)) return Shipped<0x1A8>(p, key, v);
    void* g = Lua(); reinterpret_cast<void (*)(void*, double)>(Slot(g, 0xF0))(g, v);
    Store(p, key, true);
}
inline void SetEntity(Proxy* p, const char* key, void* ent)
{
    if (!Ready(p)) return Shipped<0x240>(p, key, ent);
    reinterpret_cast<void (*)(void*)>(g_cl + entsgetall::RvaPushEnt)(ent);
    Store(p, key, false);
}
inline void SetVector(Proxy* p, const char* key, const float* v)
{
    if (!Ready(p)) return Shipped<0x278>(p, key, v);
    reinterpret_cast<void (*)(const float*)>(g_cl + RvaVecPush)(v);
    Store(p, key, false);
}

inline void Fast(const void* trace, void* out)
{
    unsigned char* const cl = g_cl;
    void* g = At<void*>(cl, entsgetall::RvaGLua);
    if (!g || At<void*>(g, 0) != g_ifaceVt || !out || At<void*>(out, 0) != g_objVt || At<int>(out, 0x14) != At<int>(cl, entsgetall::RvaGen) ||
        At<int>(out, 0x0C) != TypeTable || At<int>(out, 0x10) == -1)
        return g_orig(trace, out);
    Proxy p;
    memcpy(&p, out, 0x18);
    p.vt = &g_proxyVt[1];
    p.iface = g;
    p.L = At<lua_State*>(g, 8);
    g_rawgeti(p.L, entsgetall::RegistryIndex, p.ref);   // what CLuaObject::Push does for this object
    p.table = g_gettop(p.L);
    g_orig(trace, &p);
    memcpy(static_cast<char*>(out) + 8, reinterpret_cast<char*>(&p) + 8, 0x10);   // a shipped method run on the copy wrote here
    g_remove(p.L, p.table);
}

inline void Bind(unsigned char* cl, unsigned char* lua, GetTop gettop, RawGetI rawgeti, SetField setfield, Remove remove)
{
    g_cl = cl; g_ifaceVt = lua + entsgetall::RvaIfaceVt; g_objVt = cl + entsgetall::RvaObjVt;
    g_gettop = gettop; g_rawgeti = rawgeti; g_setfield = setfield; g_remove = remove;
    memcpy(g_proxyVt, reinterpret_cast<void* const*>(cl + entsgetall::RvaObjVt) - 1, sizeof g_proxyVt);
    void** vt = &g_proxyVt[1];
    vt[0x80 / 8] = reinterpret_cast<void*>(&SetString);
    vt[0x88 / 8] = reinterpret_cast<void*>(&SetBool);
    vt[0x90 / 8] = reinterpret_cast<void*>(&SetFloat);
    vt[0x1A8 / 8] = reinterpret_cast<void*>(&SetDouble);
    vt[0x240 / 8] = reinterpret_cast<void*>(&SetEntity);
    vt[0x278 / 8] = reinterpret_cast<void*>(&SetVector);
}

inline bool HookSite(unsigned char* cl, unsigned char* mem)
{
    unsigned char* tramp = mem + 16;   // the 8 moved bytes, then jmp [rip] to the rest
    memcpy(tramp, Entry, 8);
    tramp[8] = 0xFF; tramp[9] = 0x25; memset(tramp + 10, 0, 4);
    void* rest = cl + RvaFn + 8; memcpy(tramp + 14, &rest, 8);
    g_orig = reinterpret_cast<BuildFn>(tramp);
    mem[0] = 0xFF; mem[1] = 0x25; memset(mem + 2, 0, 4);
    void* fn = reinterpret_cast<void*>(&Fast); memcpy(mem + 6, &fn, 8);
    FlushInstructionCache(GetCurrentProcess(), mem, 48);
    unsigned char jmp[5] = { 0xE9 };
    int rel = static_cast<int>(mem - (cl + RvaFn + 5)); memcpy(jmp + 1, &rel, 4);
    return entsgetall::Write(cl + RvaFn, jmp, 5);
}

inline bool Unhook(unsigned char* cl) { return entsgetall::Write(cl + RvaFn, Entry, 5); }
}
