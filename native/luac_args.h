// The two helpers nearly every client Lua function reads its arguments with.
//
// AB280 (915 call sites) reads a typed userdata argument: Vector, Angle, Panel, ProjectedTexture...
// 10CF00 (340 call sites) reads an entity argument.
//
// AB280 asks CLuaInterface::IsType (lua_type, GetUserdata, compare the type byte), then GetUserdata
// again, then compares the type byte again. The rewrite reads both once. An argument of another type
// goes to the shipped function, which raises the error. 10CF00 repeats itself the same way and gives
// null, never an error.
#pragma once
#include "luac_env.h"

namespace luac::args
{
constexpr size_t RvaTyped = 0xAB280, RvaTypedLen = 0x7B, RvaEntity = 0x10CF00, RvaEntityLen = 0x7D;
constexpr size_t RvaEntitySlots = 0x881F78;   // the client entity list as the handle lookup reads it
constexpr size_t MetaType = 0x18;             // the type id of a registered metatable
constexpr unsigned InvalidHandle = 0xFFFFFFFF, SlotMask = 0x3FFF, SerialShift = 14;
constexpr size_t SlotSize = 32, SlotEntity = 8, SlotSerial = 0x10;

using TypedFn = void* (*)(void* meta, int index);
using EntityFn = void* (*)(void* iface, int index);
inline TypedFn g_origTyped;
inline EntityFn g_origEntity;

inline void* Typed(void* meta, int index)
{
    if (char* g = ClientLua())
    {
        lua_State* L = State(g);
        const int type = At<int>(meta, MetaType);
        if (type > LuaUserdata && api.type(L, index) == LuaUserdata)
            if (void* block = api.touserdata(L, index); block && At<unsigned char>(block, BlockType) == type)
                return At<void*>(block, 0);
    }
    return g_origTyped(meta, index);
}

// The entity a handle stands for in the entity list of client.dll, mapped at `client`.
inline void* EntityOf(const unsigned char* client, const unsigned* handle)
{
    if (!handle || *handle == InvalidHandle) return nullptr;
    const char* slot = At<const char*>(client, RvaEntitySlots) + size_t(*handle & SlotMask) * SlotSize;
    return At<unsigned>(slot, SlotSerial) == *handle >> SerialShift ? At<void*>(slot, SlotEntity) : nullptr;
}

inline void* Entity(void* iface, int index)
{
    if (At<void*>(iface, 0) != g_ifaceVt) return g_origEntity(iface, index);
    lua_State* L = State(iface);
    if (api.type(L, index) != LuaUserdata) return nullptr;
    void* block = api.touserdata(L, index);
    if (!block || At<unsigned char>(block, BlockType) != TypeEntity) return nullptr;
    return EntityOf(g_cl, At<const unsigned*>(block, 0));
}
}
