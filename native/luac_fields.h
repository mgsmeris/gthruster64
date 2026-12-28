// CLuaObject's readers of one table field, which client Lua functions read their table arguments with
// (util.TraceLine reads start, endpos, mask, collisiongroup, ignoreworld, whitelist, hitclientonly,
// filter and output this way) and Entity.__index reads the entity's own table with.
//
// AF250 reads a number as a float (polygons, views), AED30 one entry of a list.
//
// Each shipped reader is: IsTable (two virtual calls), push the table (two), push the key, GetTable,
// one or two type checks, read the value, Pop. The rewrites push the table from the registry,
// lua_getfield, check the type once, and restore the stack. Metamethods run once, at the same point.
// A key without a string, or an object that is not a referenced table of this session, goes to the
// shipped function.
#pragma once
#include <emmintrin.h>
#include "luac_env.h"

namespace luac::fields
{
constexpr size_t RvaTyped = 0xAF710, RvaTypedLen = 0x146;    // userdata of a given type
constexpr size_t RvaInt = 0xAF860, RvaIntLen = 0xD0;
constexpr size_t RvaFloat = 0xAF250, RvaFloatLen = 0xB4;
constexpr size_t RvaBool = 0xAEF40, RvaBoolLen = 0xDC;
constexpr size_t RvaObject = 0xAEE80, RvaObjectLen = 0xA2;   // any value, into another CLuaObject
constexpr size_t RvaEntry = 0xAED30, RvaEntryLen = 0x98;     // the same, by a number key
constexpr size_t RvaByStack = 0xAFD90, RvaByStackLen = 0x90; // key on the stack, value left on it
constexpr size_t RvaWrongType = 0x674CC0;                    // "GetTableMember: Invalid type %s, ..."
constexpr size_t ObjIsUserdata = 8;

using TypedFn = void* (*)(void* obj, const char* key, int type, void* fallback);
using IntFn = int (*)(void* obj, const char* key, int fallback);
using FloatFn = float (*)(void* obj, const char* key, float fallback);
using BoolFn = bool (*)(void* obj, const char* key, bool fallback);
using ObjectFn = void (*)(void* obj, const char* key, void* out);
using EntryFn = void (*)(void* obj, float key, void* out);
using ByStackFn = bool (*)(void* obj, int keyIndex);
inline TypedFn g_origTyped;
inline IntFn g_origInt;
inline FloatFn g_origFloat;
inline BoolFn g_origBool;
inline ObjectFn g_origObject;
inline EntryFn g_origEntry;
inline ByStackFn g_origByStack;

// The value of obj[key] on top of the table, on the state it was read with.
struct Lookup
{
    lua_State* pushedOn;
    lua_State* L;   // the interface's state after the lookup
};
inline Lookup Read(const void* obj, const char* key)
{
    char* g = RawLua();
    lua_State* L = State(g);
    api.rawgeti(L, RegistryIndex, At<int>(obj, ObjRef));
    api.getfield(L, -1, key);
    return { L, State(RawLua()) };
}
inline bool CanRead(const void* obj, const char* key) { return key && ClientLua() && ReferencedTable(obj); }

inline void* Typed(void* obj, const char* key, int type, void* fallback)
{
    if (!CanRead(obj, key)) return g_origTyped(obj, key, type, fallback);
    const Lookup at = Read(obj, key);
    const int luaType = api.type(at.L, -1);
    const int found = GModType(at.L, -1, luaType);
    if (found != TypeNil && found != type)
    {
        char* g = RawLua();
        void* expected = reinterpret_cast<void* (*)(void*, int)>(Slot(g, SlotTypeName))(g, type);
        g = RawLua();
        void* actual = reinterpret_cast<void* (*)(void*, int)>(Slot(g, SlotActualTypeName))(g, -1);
        g = RawLua();
        reinterpret_cast<void (*)(void*, const char*, ...)>(Slot(g, SlotErrorFormat))(g, reinterpret_cast<const char*>(g_cl + RvaWrongType), actual, expected);
        Pop(at.pushedOn, 2);
        return fallback;
    }
    if (luaType != LuaUserdata)
    {
        Pop(at.pushedOn, 2);
        return fallback;
    }
    void* block = api.touserdata(at.L, -1);
    Pop(at.pushedOn, 2);
    void* value = At<void*>(block, 0);
    return !value && At<unsigned char>(block, BlockType) == TypeEntity ? fallback : value;
}

inline int Int(void* obj, const char* key, int fallback)
{
    if (!CanRead(obj, key)) return g_origInt(obj, key, fallback);
    const Lookup at = Read(obj, key);
    int value = fallback;
    if (api.type(at.L, -1) == LuaNumber)
        value = static_cast<int>(_mm_cvttsd_si64(_mm_set_sd(api.tonumber(at.L, -1))));   // the low half of the 64-bit conversion
    Pop(at.pushedOn, 2);
    return value;
}

inline float Float(void* obj, const char* key, float fallback)
{
    if (!CanRead(obj, key)) return g_origFloat(obj, key, fallback);
    const Lookup at = Read(obj, key);
    float value = fallback;
    if (api.type(at.L, -1) == LuaNumber) value = static_cast<float>(api.tonumber(at.L, -1));
    Pop(at.pushedOn, 2);
    return value;
}

inline bool Bool(void* obj, const char* key, bool fallback)
{
    if (!CanRead(obj, key)) return g_origBool(obj, key, fallback);
    const Lookup at = Read(obj, key);
    bool value = fallback;
    if (api.type(at.L, -1) == LuaBoolean) value = api.toboolean(at.L, -1) != 0;
    Pop(at.pushedOn, 2);
    return value;
}

inline bool CanWrite(const void* out) { return out && (At<void*>(out, 0) == g_objVt || At<void*>(out, 0) == g_argVt); }

// Moves the value a lookup found into `out`, as CLuaObject::SetFromStack(-1) does: drop the old
// reference, then take one to the value.
inline void Store(const Lookup& at, void* out)
{
    if (At<int>(out, ObjRef) != -1) reinterpret_cast<void (*)(void*)>(Slot(out, SlotObjUnref))(out);
    const int luaType = api.type(at.L, -1);
    const int type = GModType(at.L, -1, luaType);
    At<bool>(out, ObjIsUserdata) = luaType == LuaUserdata;
    At<int>(out, ObjType) = type;
    At<int>(out, ObjGen) = At<int>(g_cl, entsgetall::RvaGen);
    if (type == TypeNil) At<int>(out, ObjRef) = -1;   // what luaL_ref answers for nil
    else
    {
        api.pushvalue(at.L, -1);
        At<int>(out, ObjRef) = api.ref(at.L, RegistryIndex);
    }
    Pop(at.pushedOn, 2);
}

inline void Object(void* obj, const char* key, void* out)
{
    if (!CanRead(obj, key) || !CanWrite(out)) return g_origObject(obj, key, out);
    Store(Read(obj, key), out);
}

inline void Entry(void* obj, float key, void* out)
{
    if (!ClientLua() || !ReferencedTable(obj) || !CanWrite(out)) return g_origEntry(obj, key, out);
    lua_State* L = State(RawLua());
    api.rawgeti(L, RegistryIndex, At<int>(obj, ObjRef));
    api.pushnumber(L, double(key));
    api.gettable(L, -2);
    Store({ L, State(RawLua()) }, out);
}

inline bool ByStack(void* obj, int keyIndex)
{
    if (!ClientLua() || !ReferencedTable(obj)) return g_origByStack(obj, keyIndex);
    lua_State* L = State(RawLua());
    api.rawgeti(L, RegistryIndex, At<int>(obj, ObjRef));
    api.pushvalue(L, keyIndex);
    api.gettable(L, -2);
    if (api.type(State(RawLua()), -1) != TypeNil) return true;
    Pop(L, 1);
    return false;
}
}
