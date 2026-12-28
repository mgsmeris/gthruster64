// What the rewritten C functions of luac_args.h, luac_push.h, luac_fields.h, luac_index.h and
// luac_poly.h share.
//
// client.dll talks to Lua through CLuaInterface (lua_shared.dll) and CLuaObject (client.dll): every
// step is a virtual call that ends in one Lua API call, and many steps repeat work (a type is read,
// then read again by the next call). The rewrites make the Lua API calls the shipped code ends in,
// in the same order, without the steps in between and without reading the same thing twice.
//
// A lookup that can run a metamethod can also change the state the interface points at (a C function
// called on a coroutine calls SetState). The shipped code reads the state again for every call, so
// the rewrites read it again after every such lookup.
#pragma once
#include "entsgetall.h"

namespace luac
{
using entsgetall::At;
using entsgetall::Fnv;
using entsgetall::Slot;
using entsgetall::RegistryIndex;
using entsgetall::ObjType;
using entsgetall::ObjRef;
using entsgetall::ObjGen;
using entsgetall::TypeEntity;

// The type byte of a GMod userdata block { void* value; uint8 type; } and lua_type's numbers.
constexpr size_t BlockType = 8;
constexpr int LuaNil = 0, LuaBoolean = 1, LuaNumber = 3, LuaTable = 5, LuaUserdata = 7, LuaThread = 8;
constexpr int TypeNil = 0, TypeTable = 5;

struct Api
{
    int (*type)(lua_State*, int);
    void* (*touserdata)(lua_State*, int);
    int (*getmetatable)(lua_State*, int);
    void (*pushvalue)(lua_State*, int);
    void (*pushstring)(lua_State*, const char*);
    void (*pushnumber)(lua_State*, double);
    void (*gettable)(lua_State*, int);
    void (*getfield)(lua_State*, int, const char*);
    void (*rawget)(lua_State*, int);
    void (*rawgeti)(lua_State*, int, int);
    void (*settop)(lua_State*, int);
    void (*remove)(lua_State*, int);
    int (*ref)(lua_State*, int);
    double (*tonumber)(lua_State*, int);
    int (*toboolean)(lua_State*, int);
    const char* (*checklstring)(lua_State*, int, size_t*);
};
inline Api api;
inline unsigned char* g_cl;
inline void* g_ifaceVt;
inline void* g_objVt;
inline void* g_argVt;   // the class of CLuaObjects made to read an argument (AE9C0): the same functions in every slot

// CLuaInterface slots the rewrites still call.
constexpr size_t SlotPop = 0x10, SlotTypeName = 0x148, SlotErrorFormat = 0x388, SlotActualTypeName = 0x3C0;
constexpr size_t SlotObjUnref = 0x10;   // CLuaObject
constexpr size_t IfaceState = 0x08, IfaceGlobals = 0x1A0;

inline char* RawLua() { return At<char*>(g_cl, entsgetall::RvaGLua); }
// The client's Lua interface when it is GMod's CLuaInterface.
inline char* ClientLua()
{
    char* g = RawLua();
    return g && At<void*>(g, 0) == g_ifaceVt ? g : nullptr;
}
inline lua_State*& State(void* iface) { return At<lua_State*>(iface, IfaceState); }

// CLuaInterface::Pop. The virtual one checks the stack height, which only matters on another state
// than the one the values were pushed on.
inline void Pop(lua_State* pushedOn, int n)
{
    char* g = RawLua();
    if (State(g) == pushedOn) api.settop(pushedOn, -n - 1);
    else reinterpret_cast<void (*)(void*, int)>(Slot(g, SlotPop))(g, n);
}

// A shipped CLuaObject of this Lua session with a registry reference: CLuaObject::Push is
// lua_rawgeti(L, LUA_REGISTRYINDEX, ref) for it, without a warning.
inline bool Referenced(const void* obj)
{
    return obj && (At<void*>(obj, 0) == g_objVt || At<void*>(obj, 0) == g_argVt) && At<int>(obj, ObjGen) == At<int>(g_cl, entsgetall::RvaGen) && At<int>(obj, ObjRef) != -1;
}
inline bool ReferencedTable(const void* obj) { return Referenced(obj) && At<int>(obj, ObjType) == TypeTable; }

// luaL_ref keeps the freed registry entries as a list: entry 0 holds the first, each one the next.
// The entry that follows `reference` in it, or 0 at the end.
constexpr int FreeListHead = 0;
inline int NextFreeReference(lua_State* L, int reference)
{
    api.rawgeti(L, RegistryIndex, reference);
    const int next = api.type(L, -1) == LuaNumber ? static_cast<int>(api.tonumber(L, -1)) : 0;
    api.settop(L, -2);
    return next > 0 ? next : 0;
}
// Whether taking `count` references now and giving them back leaves the registry as it is.
inline bool HasFreeReferences(lua_State* L, int count)
{
    for (int reference = FreeListHead; count > 0; count--)
        if (!(reference = NextFreeReference(L, reference))) return false;
    return true;
}

// CLuaInterface::GetType: a userdata block's own type from 9 up, 0 for nil, none and unknown types.
inline int GModType(lua_State* L, int index, int luaType)
{
    if (luaType == LuaUserdata)
    {
        const unsigned char* block = static_cast<unsigned char*>(api.touserdata(L, index));
        return block && block[BlockType] >= 9 ? block[BlockType] : LuaUserdata;
    }
    return luaType >= LuaBoolean && luaType <= LuaThread ? luaType : TypeNil;
}
}
