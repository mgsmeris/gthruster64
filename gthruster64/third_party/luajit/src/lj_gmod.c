/*
** gthruster64: API functions only GMod's lua_shared.dll has. See lj_gmod.h.
*/
#define lj_gmod_c
#define LUA_CORE

#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lj_obj.h"
#include "lj_gmod.h"

#if LUAJIT_GMOD

/* lua_typename with GMod's third argument (stock 19A40, 14460): a userdata
** with a stack index is named by its metatable's MetaName, else "UserData". */
LUA_API const char *gmod_lua_typename(lua_State *L, int t, int idx)
{
  static char name[0x80];
  if (t == LUA_TUSERDATA && idx != 0) {
    if (lua_getmetatable(L, idx)) {
      lua_pushstring(L, "MetaName");
      lua_gettable(L, -2);
      if (lua_isstring(L, -1)) {
	strncpy(name, lua_tolstring(L, -1, NULL), sizeof(name));
	name[sizeof(name)-1] = '\0';
	lua_settop(L, -3);
	return name;
      }
      lua_settop(L, -3);
    }
    return "UserData";
  }
  return lua_typename(L, t);
}

/* luaL_newmetatable_type (stock 178E0): luaL_newmetatable that stores this
** MetaID. The ID passes through a process-wide value, as in the original. */
int gmod_metaid;

/* Hook and finalizer flags (HOOK_ACTIVE, HOOK_GC) of the state's VM, for code that must
** not run Lua work inside a hook or a __gc call. */
LUA_API int gmod_hookflags(lua_State *L)
{
  return G(L)->hookmask & (HOOK_ACTIVE|HOOK_GC);
}

LUALIB_API int luaL_newmetatable_type(lua_State *L, const char *tname, int type)
{
  int r;
  gmod_metaid = type;
  r = luaL_newmetatable(L, tname);
  gmod_metaid = 0;
  return r;
}

/* lua_resume_real (stock 19120): GMod's name for lua_resume. */
LUA_API int lua_resume_real(lua_State *L, int nargs)
{
  return lua_resume(L, nargs);
}

#endif
