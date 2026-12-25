// The helper client Lua functions return entities with.
//
// 129DD0 (192 call sites) pushes an entity: six virtual calls that end in lua_rawgeti from the
// registry, as described in entsgetall.h. For no entity it looks up the global NULL through a
// temporary CLuaObject, which takes a registry reference and gives it back.
//
// NULL is read raw from the globals table: when the table holds an entity there, that is the value
// the shipped lookup finds too. Taking and giving back a reference leaves the registry as it was if
// its free list has an entry (slot 0), and grows it if not, so without a free entry the shipped
// function runs. It also runs when NULL is missing or is something else.
#pragma once
#include "luac_env.h"

namespace luac::push
{
constexpr size_t RvaEntity = 0x129DD0, RvaEntityLen = 0xA7;
constexpr int FreeList = 0;   // luaL_ref's free list head in the registry

using EntityFn = void (*)(void* entity);
inline EntityFn g_origEntity;

// Pushes _G.NULL. False with the stack as it was when the shipped function has to do it.
inline bool Null(char* g)
{
    const void* globals = At<void*>(g, IfaceGlobals);
    if (!ReferencedTable(globals)) return false;
    lua_State* L = State(g);
    api.rawgeti(L, RegistryIndex, FreeList);
    const bool freeEntry = api.type(L, -1) == LuaNumber && api.tonumber(L, -1) > 0;
    api.settop(L, -2);
    if (!freeEntry) return false;
    api.rawgeti(L, RegistryIndex, At<int>(globals, ObjRef));
    api.pushstring(L, "NULL");
    api.rawget(L, -2);
    if (const int type = api.type(L, -1); GModType(L, -1, type) != TypeEntity)
    {
        api.settop(L, -3);
        return false;
    }
    api.remove(L, -2);
    return true;
}

inline void Entity(void* entity)
{
    char* g = ClientLua();
    if (g && At<void*>(g, IfaceGlobals))
    {
        if (!entity) { if (Null(g)) return; }
        else if (Slot(entity, 0x570) == g_cl + entsgetall::RvaEntPush && Slot(entity, 0x5F0) == g_cl + entsgetall::RvaLuaEntity)
            if (const void* obj = At<void*>(entity, entsgetall::EntLuaObj); Referenced(obj) && At<int>(obj, ObjType) == TypeEntity)
                return api.rawgeti(State(g), RegistryIndex, At<int>(obj, ObjRef));
    }
    g_origEntity(entity);
}
}
