/*
** gthruster64: exact call times in some frames only (lj_gmodcost.c, native/luacost.cpp).
** Samples are taken in every frame, whatever these say.
*/

#ifndef _LJ_GMODCOST_H
#define _LJ_GMODCOST_H

#include "lj_gmodapi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* While it is 0 no call is timed or counted. Game thread, changed only while no
** call of the engine into Lua goes on.
*/
extern int gmod_cost_exact;

LUA_API int gmod_cost_attached(lua_State *L);

#ifdef __cplusplus
}
#endif

#endif
