// Vector.__index (client 1510E0): vector.x and vector.Method.
//
// The shipped function first looks the key up in the vector's metatable (lua_shared 9F00,
// CLuaInterface::FindOnObjectsMetaTable), then answers x, y, z or 1, 2, 3. The rewrite makes the same
// Lua calls inline and reads the key's type once. The vector argument goes through the entry AB280,
// so a wrong one raises the same error; a key that is no string raises it in luaL_checklstring, as
// shipped.
//
// Rewriting 9F00 itself, for the other __index functions, was tried and measured: no gain, the time
// is in the Lua calls. The shipped one stays.
#pragma once
#include <emmintrin.h>
#include "luac_env.h"
#include "luac_args.h"

namespace luac::index
{
constexpr size_t RvaVector = 0x1510E0, RvaVectorLen = 0xA0;
constexpr size_t RvaVectorKey = 0x14F7B0, RvaVectorKeyLen = 0xCB;   // with its jump table; inlined below
constexpr size_t RvaVectorMeta = 0x93A240, RvaVectorCalls = 0x879530;   // the "Vector" type, the call counter

inline entsgetall::LuaFn g_origVector;

// 9F00. Leaves [metatable, value] and true, [metatable] and false, or nothing and false without a metatable.
inline bool FindOnMeta(void* iface, int object, int key)
{
    lua_State* L = State(iface);
    if (!api.getmetatable(L, object)) return false;
    api.pushvalue(L, key);
    api.gettable(L, -2);
    if (lua_State* now = State(iface); now != L)   // a metamethod left another state behind
    {
        if (api.type(now, -1) != TypeNil) return true;
        reinterpret_cast<void (*)(void*, int)>(Slot(iface, SlotPop))(iface, 1);
        return false;
    }
    if (api.type(L, -1) != TypeNil) return true;
    api.settop(L, -2);
    return false;
}

// 0, 1, 2 for x, y, z in either case; the first letter decides.
// r, g and b name the axes as well, in lower case only.
inline unsigned AxisOf(char letter)
{
    if (letter == 'r') return 0;
    if (letter == 'g') return 1;
    if (letter == 'b') return 2;
    const unsigned axis = static_cast<unsigned char>(letter | 0x20) - unsigned('x');
    return axis <= 2 ? axis : ~0u;
}

inline int Vector(lua_State* L)
{
    char* iface = At<char*>(L, 0x78);
    if (!iface || iface != ClientLua()) return g_origVector(L);
    State(iface) = L;
    ++At<int>(g_cl, RvaVectorCalls);
    if (FindOnMeta(iface, 1, 2)) return 1;

    const float* value = static_cast<const float*>(reinterpret_cast<args::TypedFn>(g_cl + args::RvaTyped)(g_cl + RvaVectorMeta, 1));
    L = State(iface);
    unsigned axis;
    if (const int type = api.type(L, 2); type == LuaNumber)
        axis = static_cast<unsigned>(_mm_cvttsd_si32(_mm_set_sd(api.tonumber(L, 2)))) - 1u;
    else
        axis = AxisOf(*api.checklstring(L, 2, nullptr));
    if (axis > 2) return 0;
    api.pushnumber(L, double(value[axis]));
    return 1;
}
}
