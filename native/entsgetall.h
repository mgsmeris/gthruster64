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
// Fast() makes the table first, as shipped: that can start a collector step and with it the __gc
// functions of scripts, which may call ents.GetAll themselves or remove entities. From then on
// nothing runs Lua. It goes over the list and the entities, which changes nothing, and notes
// the registry reference each entity is pushed from. That needs the shipped push functions in the
// entity's vtable and a CLuaObject of the shipped class, current, typed Entity and referenced: then
// the chain above ends in lua_rawgeti from the registry. Should one entity differ, or the Lua
// interface not be the client's CLuaInterface, the shipped function runs whole (trampoline).
// Then the values are copied from the registry to the same keys.
//
// Most of the time is waiting for memory: an entity is read in two or three places, its CLuaObject
// in one, and each of them lies somewhere else. So the entities are fetched some places ahead.
//
// The list node an entity was found in is the one NextBaseEntity finds again from the entity's
// handle, whose index is the node's slot; so the walk follows the nodes, as long as GetBaseEntity
// and GetRefEHandle are the shipped ones.
//
// ents.FindByClass uses the same parts (entsfind.h).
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
using PushValue = void (*)(lua_State*, int);
using SetTop = void (*)(lua_State*, int);

inline unsigned char* g_cl;
inline unsigned char* g_lua;            // lua_shared.dll
inline RawGetI g_rawgeti;
inline RawSetI g_rawseti;
inline PushValue g_pushvalue;           // nullptr until BindStack: values then go through the Lua API one by one
inline SetTop g_settop;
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

// nullptr when everything but ents.GetAll itself is the known build, else why not.
inline const char* CheckShared(const unsigned char* cl, const unsigned char* lua, void* rawgeti)
{
    for (const Range& r : Ranges)
        if ((r.lua || r.rva != RvaFn) && Fnv((r.lua ? lua : cl) + r.rva, r.len) != r.hash) return "a function ents.GetAll calls differs from the known build";
    auto vt = reinterpret_cast<unsigned char* const*>(lua + RvaIfaceVt);
    if (vt[0x128 / 8] != lua + RvaRefPush || vt[0x1D0 / 8] != lua + RvaIfaceState || vt[0x190 / 8] != lua + RvaSetState) return "CLuaInterface vtable differs from the known build";
    if (rawgeti != lua + RvaRawGetI) return "lua_rawgeti is not the export ReferencePush calls";
    auto ov = reinterpret_cast<unsigned char* const*>(cl + RvaObjVt);
    if (ov[0x18 / 8] != cl + RvaObjType || ov[0x108 / 8] != cl + RvaObjPush || ov[0x250 / 8] != cl + RvaObjIsEnt) return "CLuaObject vtable differs from the known build";
    return nullptr;
}
inline const char* CheckEntry(const unsigned char* cl)
{
    return Fnv(cl + RvaFn, RvaFnLen) == Ranges[0].hash ? nullptr : "ents.GetAll differs from the known build (or is already rewritten)";
}
inline const char* CheckSite(const unsigned char* cl, const unsigned char* lua, void* rawgeti)
{
    const char* why = CheckEntry(cl);
    return why ? why : CheckShared(cl, lua, rawgeti);
}

inline void Bind(unsigned char* cl, unsigned char* lua, RawGetI rawgeti, RawSetI rawseti)
{
    g_cl = cl; g_lua = lua; g_rawgeti = rawgeti; g_rawseti = rawseti;
    g_ifaceVt = lua + RvaIfaceVt;
    g_handle = cl + RvaHandle; g_entPush = cl + RvaEntPush; g_luaEntity = cl + RvaLuaEntity; g_baseEnt = cl + RvaBaseEnt; g_objVt = cl + RvaObjVt;
}

// lua_pushvalue and lua_settop, with which Fill reaches the registry's array.
inline void BindStack(PushValue pushvalue, SetTop settop) { g_pushvalue = pushvalue; g_settop = settop; }

// The entities of one call and the registry references they are pushed from. Lua runs on one thread at a time.
constexpr int MaxEntities = 0x4000;     // the slots of the entity list
inline char* g_entities[MaxEntities];
inline int g_references[MaxEntities];

constexpr int FetchEntity = 16, FetchObject = 8;   // how many places ahead an entity and its CLuaObject are fetched
inline void Fetch(const char* p) { _mm_prefetch(p, _MM_HINT_T0); }

// The client's CLuaInterface with Lua running in it.
inline bool IsClientLua(const void* iface)
{
    return iface && At<void*>(iface, 0) == g_ifaceVt && At<void*>(g_cl, RvaGLua) == iface && At<void*>(iface, 0x1A0);
}

// What the list's nodes hold, in the order of FirstBaseEntity and NextBaseEntity, into g_entities. -1 for a list that is no such list.
inline int ListEntities()
{
    int n = 0;
    for (const char* node = At<char*>(At<char*>(g_cl, RvaEntList), 0x80008); node; node = At<char*>(node, 0x18))
        if (char* entity = At<char*>(node, 0))
        {
            if (n == MaxEntities) return -1;
            g_entities[n++] = entity;
        }
    return n;
}
// The walk takes this entity from its node and goes on from there.
inline bool IsPlainEntity(const char* entity) { return Slot(entity, 0x38) == g_baseEnt && Slot(entity, 0x10) == g_handle; }
inline bool IsHidden(const char* entity) { return At<unsigned char>(entity, EntFlags) & 1; }   // none of the searches returns it

// The registry reference the entity push ends in, or -1 if the push does anything else.
inline int ReferenceOf(const char* entity)
{
    if (Slot(entity, 0x570) != g_entPush || Slot(entity, 0x5F0) != g_luaEntity) return -1;
    const char* object = At<char*>(entity, EntLuaObj);
    if (!object || At<void*>(object, 0) != g_objVt || At<int>(object, ObjGen) != At<int>(g_cl, RvaGen) || At<int>(object, ObjType) != TypeEntity) return -1;
    return At<int>(object, ObjRef);
}
// The references of the first n of g_entities, all of them plain entities. False if one is pushed in another way.
inline bool ReferenceAll(int n)
{
    for (int i = 0; i < n; i++)
    {
        if (i + FetchEntity < n) Fetch(g_entities[i + FetchEntity] + EntLuaObj);
        if (i + FetchObject < n) Fetch(At<char*>(g_entities[i + FetchObject], EntLuaObj));
        if ((g_references[i] = ReferenceOf(g_entities[i])) == -1) return false;
    }
    return true;
}

// The entities of the list that are not hidden and that `hit` takes, moved to the front of g_entities, and their references.
// `fetch` brings what `hit` reads of an entity into the cache. Neither may run Lua or change an entity. -1 if an entity is not
// walked or pushed in the plain way.
template <class FetchFn, class Hit>
int Gather(FetchFn&& fetch, Hit&& hit)
{
    const int listed = ListEntities();
    int n = 0;
    for (int i = 0; i < listed; i++)
    {
        if (i + FetchEntity < listed)
        {
            const char* ahead = g_entities[i + FetchEntity];
            Fetch(ahead);
            Fetch(ahead + EntFlags);
            fetch(ahead);
        }
        char* const entity = g_entities[i];
        if (!IsPlainEntity(entity)) return -1;
        if (hit(entity) && !IsHidden(entity)) g_entities[n++] = entity;
    }
    return listed < 0 || !ReferenceAll(n) ? -1 : n;
}

// The array part of a Lua table, the same in GMod's VM and ours (GC64: a type in the upper 17 bits, an address below).
struct ArrayPart
{
    uint64_t* slots;
    uint32_t size;
};
constexpr size_t StateTop = 0x28, TableArray = 0x10, TableArraySize = 0x30;
constexpr int AddressBits = 47, TagTable = -12;
inline uint64_t TopValue(const lua_State* L) { return At<const uint64_t*>(L, StateTop)[-1]; }
inline ArrayPart ArrayOf(uint64_t value)
{
    if (static_cast<int64_t>(value) >> AddressBits != TagTable) return {};
    const void* table = reinterpret_cast<const void*>(value & ((1ull << AddressBits) - 1));
    return { At<uint64_t*>(table, TableArray), At<uint32_t>(table, TableArraySize) };
}

// t[i + 1] = registry[g_references[i]] for the new table on top of the stack.
//
// A key beyond the table's array goes through the Lua API and makes the table grow as shipped. Such a value also shows that
// both arrays are where they are taken to be; the keys the array has room for after it are copied. The table is new, so the
// collector has not seen it, and nothing here starts a collector step: no barrier.
inline void Fill(lua_State* L, int n)
{
    ArrayPart registry = {}, table = {};
    if (g_pushvalue)
    {
        g_pushvalue(L, RegistryIndex);
        registry = ArrayOf(TopValue(L));
        g_settop(L, -2);
    }
    for (int i = 0; i < n; i++)
    {
        const uint32_t key = static_cast<uint32_t>(i) + 1, reference = static_cast<uint32_t>(g_references[i]);
        if (key < table.size && reference < registry.size)
        {
            table.slots[key] = registry.slots[reference];
            continue;
        }
        g_rawgeti(L, RegistryIndex, g_references[i]);
        const uint64_t value = TopValue(L);
        g_rawseti(L, -2, static_cast<int>(key));
        table = ArrayOf(TopValue(L));
        const bool known = key < table.size && table.slots[key] == value && reference < registry.size && registry.slots[reference] == value;
        if (!known) table = {};
    }
}
inline void CreateTable(void* iface, int arraySize) { reinterpret_cast<void (*)(void*, int, int)>(Slot(iface, 0x3C8))(iface, arraySize, 0); }

inline int Fast(lua_State* L)
{
    unsigned char* const cl = g_cl;
    void* const iface = At<void*>(L, 0x78);
    if (!IsClientLua(iface)) return g_orig(L);

    reinterpret_cast<void (*)(void*, lua_State*)>(Slot(iface, 0x190))(iface, L);   // SetState
    char* prof = At<char*>(cl, RvaVprof);
    const int vprof = At<int>(prof, 0x100C);
    if (vprof)
        reinterpret_cast<void (*)(void*, const char*, int, const char*, bool, int)>(At<void*>(cl, RvaVprofEnter))(
            prof, reinterpret_cast<const char*>(cl + RvaScopeName), 0, reinterpret_cast<const char*>(cl + RvaBudget), false, 4);

    void* counter = At<char*>(cl, RvaEntList) + 0x80028;
    CreateTable(iface, reinterpret_cast<int (*)(void*, int)>(Slot(counter, 0x28))(counter, 0));
    const int n = IsClientLua(iface) && At<lua_State*>(iface, 8) == L ? Gather([](const char*) {}, [](const char*) { return true; }) : -1;
    if (n >= 0) Fill(L, n);

    if (vprof) reinterpret_cast<void (*)(void*)>(At<void*>(cl, RvaVprofExit))(At<char*>(cl, RvaVprof));
    return n >= 0 ? 1 : g_orig(L);   // the shipped function pushes a table of its own above the empty one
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
