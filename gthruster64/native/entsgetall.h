// ents.GetAll for client.dll (rva CF700), rewritten with the entity push inline.
//
// The binding opens a VProf scope, sizes a table by the entity count, then walks the client
// entity list (NextBaseEntity, 20E130) and for every entity without flag 1 at +1F8 calls
// PushNumber(i), the entity push (129DD0) and SetTable(-3). The push alone is six virtual
// calls: ILuaInterface +1D0, entity +570 (174DE0) and +5F0 (173300, which checks the entity's
// CLuaObject is an Entity through IsEntity/GetType), then CLuaObject::Push (AFD20), which ends
// in ReferencePush: lua_rawgeti(L, LUA_REGISTRYINDEX, ref). A large server has thousands of
// entities and addons call GetAll every frame.
//
// Fast() does the same walk, and for an entity whose vtable has the shipped push functions and
// whose CLuaObject is the shipped class, current, typed Entity and referenced, it does what that
// chain ends in: lua_rawgeti from the registry, then lua_rawseti into the table. The table is
// fresh (no metatable) and the key is the same integer, so the slot and the value are the ones
// SetTable writes. Every other entity takes the shipped calls, in the shipped order. When the
// Lua interface is not GMod's CLuaInterface or not the client's g_Lua, the shipped function
// runs whole (trampoline).
//
// The walk follows the list node it found the entity in when the node's object is the entity
// itself (GetBaseEntity and GetRefEHandle are the shipped ones): NextBaseEntity finds the same node again
// from the entity's handle, whose index is the node's slot. After a shipped push (which may run
// Lua), the walk asks NextBaseEntity like the original.
#pragma once
#include <windows.h>
#include <xmmintrin.h>
#include <cstdint>
#include <cstring>

struct lua_State;

namespace entsgetall
{
// client.dll
constexpr size_t RvaFn = 0xCF700, RvaFnLen = 0x11B;
constexpr size_t RvaPushEnt = 0x129DD0;      // PushEntity(C_BaseEntity*) on g_Lua
constexpr size_t RvaEntPush = 0x174DE0;      // C_BaseEntity vtable +570
constexpr size_t RvaLuaEntity = 0x173300;    // C_BaseEntity vtable +5F0: GetLuaEntity
constexpr size_t RvaObjPush = 0xAFD20, RvaObjType = 0xAFBB0, RvaObjIsEnt = 0xB0FB0;
constexpr size_t RvaNext = 0x20E130;         // CClientEntityList::NextBaseEntity
constexpr size_t RvaBaseEnt = 0x57FC0;       // GetBaseEntity: return this
constexpr size_t RvaHandle = 0x1B5080;       // GetRefEHandle: this + 100h
constexpr size_t RvaObjVt = 0x674640;        // CLuaObject vtable
constexpr size_t RvaGLua = 0x8F96B0, RvaGen = 0x8F96B8, RvaEntList = 0x881F70;
constexpr size_t RvaVprof = 0x63E7D8, RvaVprofExit = 0x63E7E0, RvaVprofEnter = 0x63E7E8;
constexpr size_t RvaScopeName = 0x67A180, RvaBudget = 0x66AEF8;
// lua_shared.dll: CLuaInterface vtable and the slots the fast path stands in for
constexpr size_t RvaIfaceVt = 0x8D8C8, RvaRefPush = 0xF230, RvaIfaceState = 0xAAC0, RvaSetState = 0x10950, RvaRawGetI = 0x18EF0;

constexpr size_t EntFlags = 0x1F8, EntLuaObj = 0x950;
constexpr size_t ObjType = 0x0C, ObjRef = 0x10, ObjGen = 0x14;
constexpr int TypeEntity = 9, RegistryIndex = -10000;

struct Range { size_t rva, len; uint64_t hash; bool lua; };
inline const Range Ranges[] = {
    { RvaFn, RvaFnLen, 0xeca0f35a51733614ull, false }, { RvaPushEnt, 0x3E, 0x242d6e1cbfe71d72ull, false },
    { RvaEntPush, 0x60, 0x1a9ef378018ac5e5ull, false }, { RvaLuaEntity, 0x180, 0xbf3dcffdb6a9b9d9ull, false },
    { RvaObjPush, 0x63, 0x0524126f45b387baull, false }, { RvaObjType, 0x4F, 0x974d2133cb4b232bull, false },
    { RvaObjIsEnt, 0x15, 0x6690355b01c2d9d0ull, false }, { RvaNext, 0x94, 0x55f34e856e4bbfc9ull, false },
    { RvaBaseEnt, 4, 0xcc8f62da6a2da724ull, false }, { RvaHandle, 8, 0xe052bb26ab6ab0d3ull, false },
    { RvaRefPush, 0x11, 0x9c9870c01d07c1e2ull, true }, { RvaIfaceState, 8, 0x5845b0c9a0b4db35ull, true },
    { RvaSetState, 5, 0x26ea643056567cc8ull, true },
};
inline const unsigned char Entry[5] = { 0x48, 0x89, 0x5C, 0x24, 0x08 };   // mov [rsp+8], rbx

using LuaFn = int (*)(lua_State*);
using RawGetI = void (*)(lua_State*, int, int);
using RawSetI = void (*)(lua_State*, int, int);

inline unsigned char* g_cl;
inline unsigned char* g_lua;            // lua_shared.dll
inline RawGetI g_rawgeti;
inline RawSetI g_rawseti;
inline LuaFn g_orig;                    // trampoline: the shipped function
inline void* g_ifaceVt;                 // CLuaInterface vtable
inline void* g_handle; inline void* g_entPush; inline void* g_luaEntity; inline void* g_baseEnt; inline void* g_objVt;

inline uint64_t Fnv(const unsigned char* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

template <class T> inline T& At(const void* p, size_t off) { return *reinterpret_cast<T*>(const_cast<char*>(static_cast<const char*>(p)) + off); }
inline void* Slot(const void* obj, size_t off) { return At<void**>(obj, 0)[off / 8]; }

// nullptr when both modules are the known build, else why not.
inline const char* CheckSite(const unsigned char* cl, const unsigned char* lua, void* rawgeti)
{
    for (const Range& r : Ranges)
        if (Fnv((r.lua ? lua : cl) + r.rva, r.len) != r.hash)
            return r.rva == RvaFn && !r.lua ? "ents.GetAll differs from the known build (or is already rewritten)" : "a function ents.GetAll calls differs from the known build";
    auto vt = reinterpret_cast<unsigned char* const*>(lua + RvaIfaceVt);
    if (vt[0x128 / 8] != lua + RvaRefPush || vt[0x1D0 / 8] != lua + RvaIfaceState || vt[0x190 / 8] != lua + RvaSetState) return "CLuaInterface vtable differs from the known build";
    if (rawgeti != lua + RvaRawGetI) return "lua_rawgeti is not the export ReferencePush calls";
    auto ov = reinterpret_cast<unsigned char* const*>(cl + RvaObjVt);
    if (ov[0x18 / 8] != cl + RvaObjType || ov[0x108 / 8] != cl + RvaObjPush || ov[0x250 / 8] != cl + RvaObjIsEnt) return "CLuaObject vtable differs from the known build";
    return nullptr;
}

inline void Bind(unsigned char* cl, unsigned char* lua, RawGetI rawgeti, RawSetI rawseti)
{
    g_cl = cl; g_lua = lua; g_rawgeti = rawgeti; g_rawseti = rawseti;
    g_ifaceVt = lua + RvaIfaceVt;
    g_handle = cl + RvaHandle; g_entPush = cl + RvaEntPush; g_luaEntity = cl + RvaLuaEntity; g_baseEnt = cl + RvaBaseEnt; g_objVt = cl + RvaObjVt;
}

inline int Fast(lua_State* L)
{
    unsigned char* const cl = g_cl;
    void* const iface = At<void*>(L, 0x78);
    if (!iface || At<void*>(iface, 0) != g_ifaceVt || At<void*>(cl, RvaGLua) != iface || !At<void*>(iface, 0x1A0))
        return g_orig(L);

    reinterpret_cast<void (*)(void*, lua_State*)>(Slot(iface, 0x190))(iface, L);   // SetState
    char* prof = At<char*>(cl, RvaVprof);
    const int vprof = At<int>(prof, 0x100C);
    if (vprof)
        reinterpret_cast<void (*)(void*, const char*, int, const char*, bool, int)>(At<void*>(cl, RvaVprofEnter))(
            prof, reinterpret_cast<const char*>(cl + RvaScopeName), 0, reinterpret_cast<const char*>(cl + RvaBudget), false, 4);

    char* list = At<char*>(cl, RvaEntList);
    void* counter = list + 0x80028;
    const int count = reinterpret_cast<int (*)(void*, int)>(Slot(counter, 0x28))(counter, 0);
    reinterpret_cast<void (*)(void*, int, int)>(Slot(iface, 0x3C8))(iface, count, 0);   // CreateTable(count, 0)

    auto next = reinterpret_cast<char* (*)(void*, void*)>(cl + RvaNext);
    auto pushEnt = reinterpret_cast<void (*)(void*)>(cl + RvaPushEnt);
    void* const baseEnt = g_baseEnt;

    // First entity: the list head and on, as FirstBaseEntity.
    char* node = At<char*>(list, 0x80008);
    char* ent = nullptr;
    for (; node; node = At<char*>(node, 0x18))
    {
        char* obj = At<char*>(node, 0);
        if (!obj) continue;
        ent = Slot(obj, 0x38) == baseEnt ? obj : reinterpret_cast<char* (*)(void*)>(Slot(obj, 0x38))(obj);
        if (ent) break;
    }
    int i = 1;
    while (ent)
    {
        bool byNode = node && At<char*>(node, 0) == ent && Slot(ent, 0x38) == baseEnt && Slot(ent, 0x10) == g_handle;
        if (byNode)   // the next node's entity: its lines start loading while this one is pushed
            if (char* ahead = At<char*>(node, 0x18))
                if (char* e = At<char*>(ahead, 0))
                {
                    _mm_prefetch(e, _MM_HINT_T0);
                    _mm_prefetch(e + EntFlags, _MM_HINT_T0);
                    _mm_prefetch(e + EntLuaObj, _MM_HINT_T0);
                }
        if (!(At<unsigned char>(ent, EntFlags) & 1))
        {
            void** vt = At<void**>(ent, 0);
            char* obj = At<char*>(ent, EntLuaObj);
            void* glua = At<void*>(cl, RvaGLua);
            if (vt[0x570 / 8] == g_entPush && vt[0x5F0 / 8] == g_luaEntity && obj && At<void*>(obj, 0) == g_objVt &&
                At<int>(obj, ObjGen) == At<int>(cl, RvaGen) && At<int>(obj, ObjType) == TypeEntity && At<int>(obj, ObjRef) != -1 &&
                glua == iface && At<void*>(iface, 0x1A0))
            {
                lua_State* S = At<lua_State*>(iface, 8);
                g_rawgeti(S, RegistryIndex, At<int>(obj, ObjRef));
                g_rawseti(S, -2, i);
            }
            else
            {
                reinterpret_cast<void (*)(void*, double)>(Slot(glua, 0xF0))(glua, double(i));   // PushNumber
                pushEnt(ent);
                reinterpret_cast<void (*)(void*, int)>(Slot(iface, 0x38))(iface, -3);         // SetTable
                byNode = false;
            }
            i++;
        }
        if (!byNode) { ent = next(list, ent); node = nullptr; continue; }
        ent = nullptr;
        for (node = At<char*>(node, 0x18); node; node = At<char*>(node, 0x18))
        {
            char* obj = At<char*>(node, 0);
            if (!obj) continue;
            ent = Slot(obj, 0x38) == baseEnt ? obj : reinterpret_cast<char* (*)(void*)>(Slot(obj, 0x38))(obj);
            if (ent) break;
        }
    }

    if (vprof) reinterpret_cast<void (*)(void*)>(At<void*>(cl, RvaVprofExit))(At<char*>(cl, RvaVprof));
    return 1;
}

inline bool Write(unsigned char* at, const void* bytes, size_t n)
{
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

// mem: 48 executable bytes within 2 GiB of client.dll (jump to Fast, then the trampoline).
inline bool HookSite(unsigned char* cl, unsigned char* mem)
{
    unsigned char* tramp = mem + 16;   // the 5 original bytes, then jmp [rip] to the rest
    memcpy(tramp, Entry, 5);
    tramp[5] = 0xFF; tramp[6] = 0x25; memset(tramp + 7, 0, 4);
    void* rest = cl + RvaFn + 5; memcpy(tramp + 11, &rest, 8);
    g_orig = reinterpret_cast<LuaFn>(tramp);
    mem[0] = 0xFF; mem[1] = 0x25; memset(mem + 2, 0, 4);
    void* fn = reinterpret_cast<void*>(&Fast); memcpy(mem + 6, &fn, 8);
    FlushInstructionCache(GetCurrentProcess(), mem, 48);
    unsigned char jmp[5] = { 0xE9 };
    int rel = static_cast<int>(mem - (cl + RvaFn + 5)); memcpy(jmp + 1, &rel, 4);
    return Write(cl + RvaFn, jmp, 5);
}

inline bool Unhook(unsigned char* cl) { return Write(cl + RvaFn, Entry, 5); }
}
