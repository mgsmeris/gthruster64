// JIT coverage of GMod-style Lua on the new VM (docs/luajit-swap.md, "JIT coverage").
// A small GMod-like world (entities, players, Vector userdata with a C __index, net,
// surface, sql, hooks and timers as GMod's own Lua writes them) runs representative
// workloads four ways:
//   interp   jit.off(): the reference results
//   jit      the VM as shipped before the coverage changes (gmod_set_jitcov(0))
//   jit+cov  with the coverage changes (gmod_set_jitcov(GMOD_JC_ALL))
//   +checks  and with calls to the game's type checks (isstring and the like) recorded as
//            their results (gmod_set_typecheck; jit_type_checks in the game)
// Each workload's result string and the hash of every C call it made (name and
// arguments, in order) must be identical in all four. The recorder events (trace
// stops, aborts by reason, stitches, C calls that end a trace and why, type checks
// recorded as results) are counted per workload, with the places that cost most.
// The hook.Call workloads give what one call costs with 1, 4 and 16 handlers, and with a server's 283.
//   jitcov.exe        run, print the summary; exit 0 when every result matches
//   jitcov.exe -v     also the top places per workload
//   jitcov.exe -r N   time the best of N runs (default 5)
//   jitcov.exe -w s   only the workloads whose name contains s
//   jitcov.exe -t     with -v: also where the compiled traces start
//   jitcov.exe -m M   jit+cov with only these changes (GMOD_JC_*: 1 varargs, 2 C metamethods,
//                     4 C results to *M, 8 call sites with many targets; default 15)
#define NOMINMAX
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <map>
#include <algorithm>
#include <cmath>

extern "C" {
#include "obj/luajit/src/lua.h"
#include "obj/luajit/src/lauxlib.h"
#include "obj/luajit/src/lualib.h"
#include "obj/luajit/src/luajit.h"
#include "obj/luajit/src/lj_gmodapi.h"
}

// ---- the C side: what GMod's bindings do, with every call hashed ------------------------
static uint64_t g_hash;
static void Mix(const void* p, size_t n)
{
    auto b = static_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; i++) g_hash = (g_hash ^ b[i]) * 0x100000001B3ull;
}
static void MixS(const char* s) { Mix(s, strlen(s) + 1); }
static void MixN(double d) { Mix(&d, sizeof d); }
static void MixArgs(lua_State* L, const char* fn)
{
    MixS(fn);
    int n = lua_gettop(L);
    for (int i = 1; i <= n; i++)
    {
        int t = lua_type(L, i);
        Mix(&t, sizeof t);
        if (t == LUA_TNUMBER) MixN(lua_tonumber(L, i));
        else if (t == LUA_TSTRING) MixS(lua_tostring(L, i));
        else if (t == LUA_TBOOLEAN) { int b = lua_toboolean(L, i); Mix(&b, sizeof b); }
    }
}

struct UD { void* data; uint8_t type; };   // GMod's userdata layout
enum { TEntity = 9, TVector = 10, TPlayer = 11 };

struct Ent
{
    int id; bool player, valid;
    double x, y, z, vx, vy;
    int hp, money, team;
    const char* cls;
    char nick[32];
    int udref, tabref, owner;
};
static std::vector<Ent> g_ents;
static int g_frame, g_nPlayers = 48, g_nEnts = 400;
static const char* const g_classes[] = { "prop_physics", "prop_dynamic", "npc_citizen", "func_door", "prop_physics", "ent_money", "prop_physics_multiplayer" };

static double* PushVector(lua_State* L, double x, double y, double z)
{
    auto ud = static_cast<UD*>(lua_newuserdata(L, sizeof(UD) + 3 * sizeof(double)));
    auto v = reinterpret_cast<double*>(ud + 1);
    ud->data = v; ud->type = TVector;
    v[0] = x; v[1] = y; v[2] = z;
    luaL_getmetatable(L, "Vector");
    lua_setmetatable(L, -2);
    return v;
}
static double* ToVector(lua_State* L, int i)
{
    auto ud = static_cast<UD*>(lua_touserdata(L, i));
    if (!ud || ud->type != TVector) luaL_typerror(L, i, "Vector");
    return static_cast<double*>(ud->data);
}
static void PushEnt(lua_State* L, int id)
{
    if (id < 0 || id >= static_cast<int>(g_ents.size())) { lua_pushnil(L); return; }   // NULL entity, simplified
    lua_rawgeti(L, LUA_REGISTRYINDEX, g_ents[id].udref);
}
static Ent* ToEnt(lua_State* L, int i)
{
    auto ud = static_cast<UD*>(lua_touserdata(L, i));
    if (!ud || (ud->type != TEntity && ud->type != TPlayer)) luaL_typerror(L, i, "Entity");
    return static_cast<Ent*>(ud->data);
}

// Entity methods
static int E_IsValid(lua_State* L) { MixArgs(L, "IsValid"); auto ud = static_cast<UD*>(lua_touserdata(L, 1)); lua_pushboolean(L, ud && static_cast<Ent*>(ud->data)->valid); return 1; }
static int E_GetPos(lua_State* L) { Ent* e = ToEnt(L, 1); MixS("GetPos"); PushVector(L, e->x, e->y, e->z); return 1; }
static int E_GetVelocity(lua_State* L) { Ent* e = ToEnt(L, 1); PushVector(L, e->vx, e->vy, 0); return 1; }
static int E_SetPos(lua_State* L) { Ent* e = ToEnt(L, 1); double* v = ToVector(L, 2); MixArgs(L, "SetPos"); MixN(v[0]); e->x = v[0]; e->y = v[1]; e->z = v[2]; return 0; }
static int E_GetClass(lua_State* L) { lua_pushstring(L, ToEnt(L, 1)->cls); return 1; }
static int E_EntIndex(lua_State* L) { lua_pushinteger(L, ToEnt(L, 1)->id + 1); return 1; }
static int E_Health(lua_State* L) { lua_pushinteger(L, ToEnt(L, 1)->hp); return 1; }
static int E_GetTable(lua_State* L) { lua_rawgeti(L, LUA_REGISTRYINDEX, ToEnt(L, 1)->tabref); return 1; }
static int E_GetOwner(lua_State* L) { PushEnt(L, ToEnt(L, 1)->owner); return 1; }
static int E_GetNWInt(lua_State* L)
{
    Ent* e = ToEnt(L, 1); const char* k = luaL_checkstring(L, 2);
    if (!strcmp(k, "money")) lua_pushinteger(L, e->money); else lua_pushinteger(L, static_cast<int>(luaL_optinteger(L, 3, 0)));
    return 1;
}
static int E_SetNWInt(lua_State* L) { MixArgs(L, "SetNWInt"); Ent* e = ToEnt(L, 1); if (!strcmp(luaL_checkstring(L, 2), "money")) e->money = static_cast<int>(luaL_checkinteger(L, 3)); return 0; }
// Player methods
static int P_Nick(lua_State* L) { lua_pushstring(L, ToEnt(L, 1)->nick); return 1; }
static int P_SteamID(lua_State* L) { char b[40]; snprintf(b, sizeof b, "STEAM_0:1:%d", ToEnt(L, 1)->id * 7919); lua_pushstring(L, b); return 1; }
static int P_Alive(lua_State* L) { lua_pushboolean(L, ToEnt(L, 1)->hp > 0); return 1; }
static int P_Team(lua_State* L) { lua_pushinteger(L, ToEnt(L, 1)->team); return 1; }
static int P_IsAdmin(lua_State* L) { lua_pushboolean(L, ToEnt(L, 1)->id % 9 == 0); return 1; }

// Vector: GMod's __index is a C function (fields x/y/z, 1/2/3, then the methods)
static int V_Index(lua_State* L)
{
    double* v = ToVector(L, 1);
    if (lua_type(L, 2) == LUA_TSTRING)
    {
        const char* k = lua_tostring(L, 2);
        if (k[0] && !k[1] && k[0] >= 'x' && k[0] <= 'z') { lua_pushnumber(L, v[k[0] - 'x']); return 1; }
        luaL_getmetatable(L, "Vector"); lua_pushvalue(L, 2); lua_rawget(L, -2);
        return 1;
    }
    if (lua_type(L, 2) == LUA_TNUMBER) { int i = static_cast<int>(lua_tointeger(L, 2)); if (i >= 1 && i <= 3) { lua_pushnumber(L, v[i - 1]); return 1; } }
    lua_pushnil(L); return 1;
}
static int V_NewIndex(lua_State* L)
{
    double* v = ToVector(L, 1); const char* k = luaL_checkstring(L, 2);
    if (k[0] && !k[1] && k[0] >= 'x' && k[0] <= 'z') v[k[0] - 'x'] = luaL_checknumber(L, 3);
    return 0;
}
static int V_Add(lua_State* L) { double* a = ToVector(L, 1); double* b = ToVector(L, 2); PushVector(L, a[0] + b[0], a[1] + b[1], a[2] + b[2]); return 1; }
static int V_Sub(lua_State* L) { double* a = ToVector(L, 1); double* b = ToVector(L, 2); PushVector(L, a[0] - b[0], a[1] - b[1], a[2] - b[2]); return 1; }
static int V_Mul(lua_State* L)
{
    if (lua_type(L, 1) == LUA_TNUMBER) { double s = lua_tonumber(L, 1); double* b = ToVector(L, 2); PushVector(L, s * b[0], s * b[1], s * b[2]); }
    else { double* a = ToVector(L, 1); double s = luaL_checknumber(L, 2); PushVector(L, s * a[0], s * a[1], s * a[2]); }
    return 1;
}
static int V_Eq(lua_State* L) { double* a = ToVector(L, 1); double* b = ToVector(L, 2); lua_pushboolean(L, a[0] == b[0] && a[1] == b[1] && a[2] == b[2]); return 1; }
static int V_ToString(lua_State* L) { double* a = ToVector(L, 1); lua_pushfstring(L, "%f %f %f", a[0], a[1], a[2]); return 1; }
static int V_Length(lua_State* L) { double* a = ToVector(L, 1); lua_pushnumber(L, sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2])); return 1; }
static int V_LengthSqr(lua_State* L) { double* a = ToVector(L, 1); lua_pushnumber(L, a[0] * a[0] + a[1] * a[1] + a[2] * a[2]); return 1; }
static int V_Distance(lua_State* L) { double* a = ToVector(L, 1); double* b = ToVector(L, 2); double x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2]; lua_pushnumber(L, sqrt(x * x + y * y + z * z)); return 1; }
static int V_DistToSqr(lua_State* L) { double* a = ToVector(L, 1); double* b = ToVector(L, 2); double x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2]; lua_pushnumber(L, x * x + y * y + z * z); return 1; }
static int V_Dot(lua_State* L) { double* a = ToVector(L, 1); double* b = ToVector(L, 2); lua_pushnumber(L, a[0] * b[0] + a[1] * b[1] + a[2] * b[2]); return 1; }
static int V_Unpack(lua_State* L) { double* a = ToVector(L, 1); lua_pushnumber(L, a[0]); lua_pushnumber(L, a[1]); lua_pushnumber(L, a[2]); return 3; }
static int V_GetNormalized(lua_State* L) { double* a = ToVector(L, 1); double l = sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]); if (l == 0) l = 1; PushVector(L, a[0] / l, a[1] / l, a[2] / l); return 1; }
static int G_Vector(lua_State* L) { PushVector(L, luaL_optnumber(L, 1, 0), luaL_optnumber(L, 2, 0), luaL_optnumber(L, 3, 0)); return 1; }

// Globals and libraries
static int G_CurTime(lua_State* L) { lua_pushnumber(L, g_frame * 0.015); return 1; }
static int G_FrameTime(lua_State* L) { lua_pushnumber(L, 0.015); return 1; }
static int G_SysTime(lua_State* L) { lua_pushnumber(L, g_frame * 0.016 + 100); return 1; }
// The type checks do what the game's do (luavm.h): the calling thread goes into the Lua interface of the state,
// then the interface answers. Of the interface there are two cells here: the pointer the game's DLL keeps to it,
// which is the state's own always, and the thread it works on.
static void* g_iface = &g_iface;
static lua_State* g_ifaceThread;
static int G_IsType(lua_State* L, int t) { g_ifaceThread = L; lua_pushboolean(L, lua_type(L, 1) == t); return 1; }
static int G_isstring(lua_State* L) { return G_IsType(L, LUA_TSTRING); }
static int G_isnumber(lua_State* L) { return G_IsType(L, LUA_TNUMBER); }
static int G_istable(lua_State* L) { return G_IsType(L, LUA_TTABLE); }
static int G_isfunction(lua_State* L) { return G_IsType(L, LUA_TFUNCTION); }
static int G_isbool(lua_State* L) { return G_IsType(L, LUA_TBOOLEAN); }
// A stand-in for the game's CompileString(text, name): the text as a function. GMod's base library has no loadstring.
static int G_CompileString(lua_State* L)
{
    size_t size;
    const char* text = luaL_checklstring(L, 1, &size);
    if (luaL_loadbuffer(L, text, size, luaL_optstring(L, 2, "=text"))) return lua_error(L);
    return 1;
}
// GmodTypeCheckFn: the five above, for the VM to record a call to one as its result.
static int KnownTypeCheck(lua_State*, lua_CFunction f, GmodTypeCheck* tc)
{
    tc->type = f == G_isstring ? LUA_TSTRING : f == G_isnumber ? LUA_TNUMBER : f == G_istable ? LUA_TTABLE
             : f == G_isfunction ? LUA_TFUNCTION : f == G_isbool ? LUA_TBOOLEAN : LUA_TNONE;
    tc->iface = &g_iface;
    tc->base = g_iface;
    tc->state = &g_ifaceThread;
    return tc->type != LUA_TNONE;
}
static int PushEntList(lua_State* L, bool players, double* c = nullptr, double r2 = 0)
{
    lua_createtable(L, players ? g_nPlayers : static_cast<int>(g_ents.size()), 0);
    int n = 0;
    for (const Ent& e : g_ents)
    {
        if (players && !e.player) continue;
        if (c) { double x = e.x - c[0], y = e.y - c[1], z = e.z - c[2]; if (x * x + y * y + z * z > r2) continue; }
        PushEnt(L, e.id); lua_rawseti(L, -2, ++n);
    }
    return 1;
}
static int G_PlayerGetAll(lua_State* L) { return PushEntList(L, true); }
static int G_EntsGetAll(lua_State* L) { return PushEntList(L, false); }
static int G_FindInSphere(lua_State* L) { double* c = ToVector(L, 1); double r = luaL_checknumber(L, 2); return PushEntList(L, false, c, r * r); }
static int G_Entity(lua_State* L) { PushEnt(L, static_cast<int>(luaL_checkinteger(L, 1)) - 1); return 1; }
// net.* calls are summed, not chained: pairs() order over string keys changes per state
// with lua_pairs_order=0 (-p 0), as LuaJIT 2.1 has it.
static uint64_t g_netsum;
static int N_Generic(lua_State* L)
{
    uint64_t h = g_hash; g_hash = 1469598103934665603ull;
    MixArgs(L, "net"); g_netsum += g_hash; g_hash = h;
    return 0;
}
static int N_WriteVector(lua_State* L) { double* v = ToVector(L, 1); MixS("WriteVector"); MixN(v[0]); MixN(v[1]); MixN(v[2]); return 0; }
static int N_WriteEntity(lua_State* L) { MixS("WriteEntity"); int id = lua_isnil(L, 1) ? -1 : ToEnt(L, 1)->id; Mix(&id, sizeof id); return 0; }
static int S_SetDrawColor(lua_State* L)
{
    if (lua_istable(L, 1)) { MixS("SetDrawColor(t)"); lua_getfield(L, 1, "r"); MixN(lua_tonumber(L, -1)); lua_pop(L, 1); return 0; }
    MixArgs(L, "SetDrawColor"); return 0;
}
static int S_Generic(lua_State* L) { MixArgs(L, "surface"); return 0; }
static int S_GetTextSize(lua_State* L) { size_t n; luaL_checklstring(L, 1, &n); lua_pushinteger(L, static_cast<int>(n) * 7); lua_pushinteger(L, 14); return 2; }
static int U_TraceLine(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_getfield(L, 1, "start"); double* s = ToVector(L, -1);
    lua_getfield(L, 1, "endpos"); double* e = ToVector(L, -1);
    double sx = s[0], sy = s[1], sz = s[2], ex = e[0], ey = e[1], ez = e[2];
    lua_pop(L, 2);
    MixS("TraceLine"); MixN(sx); MixN(ex);
    double f = fmod(fabs(sx * 0.37 + ey * 0.11), 1.0);
    lua_createtable(L, 0, 5);
    lua_pushboolean(L, f < 0.5); lua_setfield(L, -2, "Hit");
    lua_pushnumber(L, f); lua_setfield(L, -2, "Fraction");
    PushVector(L, sx + (ex - sx) * f, sy + (ey - sy) * f, sz + (ez - sz) * f); lua_setfield(L, -2, "HitPos");
    PushEnt(L, static_cast<int>(f * g_ents.size())); lua_setfield(L, -2, "Entity");
    return 1;
}
static int Q_Query(lua_State* L)
{
    const char* q = luaL_checkstring(L, 1); MixArgs(L, "sql");
    if (strncmp(q, "SELECT", 6)) { lua_pushnil(L); return 1; }
    lua_createtable(L, 3, 0);
    for (int i = 1; i <= 3; i++)
    {
        lua_createtable(L, 0, 2);
        lua_pushfstring(L, "%d", i * 17 + static_cast<int>(strlen(q))); lua_setfield(L, -2, "value");
        lua_pushfstring(L, "key%d", i); lua_setfield(L, -2, "infoid");
        lua_rawseti(L, -2, i);
    }
    return 1;
}
static int Q_SQLStr(lua_State* L) { lua_pushfstring(L, "'%s'", luaL_checkstring(L, 1)); return 1; }
static int G_MsgN(lua_State* L) { MixArgs(L, "MsgN"); return 0; }

// Edge cases for the coverage changes: a C function with a variable number of results,
// and a userdata whose C metamethods return 0, 1 or 2 values, throw, or call back into Lua.
static int G_Multi(lua_State* L)
{
    int n = static_cast<int>(luaL_checkinteger(L, 1));
    for (int i = 1; i <= n; i++) lua_pushinteger(L, i * 10 + n);
    return n;
}
static int O_Index(lua_State* L)
{
    MixArgs(L, "O.__index");
    if (lua_type(L, 2) == LUA_TNUMBER)
    {
        int k = static_cast<int>(lua_tointeger(L, 2));
        if (k % 7 == 0) return 0;                                         // no result: nil
        if (k % 5 == 0) { lua_pushinteger(L, k); lua_pushinteger(L, -1); return 2; }   // only the first counts
        if (k >= 1000000) luaL_error(L, "bad key %d", k);
        lua_pushinteger(L, k * 3); return 1;
    }
    const char* k = luaL_checkstring(L, 2);
    if (!strcmp(k, "cb")) { lua_getglobal(L, "jitcov_cb"); lua_pushvalue(L, 1); lua_call(L, 1, 1); return 1; }
    lua_pushstring(L, k); return 1;
}
static int O_NewIndex(lua_State* L) { MixArgs(L, "O.__newindex"); return 0; }
static int O_Arith(lua_State* L)
{
    MixArgs(L, "O.__arith");
    double a = lua_isnumber(L, 1) ? lua_tonumber(L, 1) : 1000, b = lua_isnumber(L, 2) ? lua_tonumber(L, 2) : 1000;
    lua_pushnumber(L, a * 2 + b);
    return 1;
}
static int O_Len(lua_State* L) { lua_pushinteger(L, 42); return 1; }
static int G_NewO(lua_State* L)
{
    auto ud = static_cast<UD*>(lua_newuserdata(L, sizeof(UD)));
    ud->data = nullptr; ud->type = 99;
    luaL_getmetatable(L, "O");
    lua_setmetatable(L, -2);
    return 1;
}

static void Reg(lua_State* L, const char* lib, const luaL_Reg* fns)
{
    if (lib) { lua_newtable(L); for (; fns->name; fns++) { lua_pushcfunction(L, fns->func); lua_setfield(L, -2, fns->name); } lua_setglobal(L, lib); }
    else for (; fns->name; fns++) { lua_pushcfunction(L, fns->func); lua_setglobal(L, fns->name); }
}

static void World(lua_State* L)
{
    g_ents.clear();
    luaL_newmetatable(L, "Entity");
    const luaL_Reg em[] = { { "IsValid", E_IsValid }, { "GetPos", E_GetPos }, { "SetPos", E_SetPos }, { "GetVelocity", E_GetVelocity },
        { "GetClass", E_GetClass }, { "EntIndex", E_EntIndex }, { "Health", E_Health }, { "GetTable", E_GetTable }, { "GetOwner", E_GetOwner },
        { "GetNWInt", E_GetNWInt }, { "SetNWInt", E_SetNWInt }, { nullptr, nullptr } };
    for (auto r = em; r->name; r++) { lua_pushcfunction(L, r->func); lua_setfield(L, -2, r->name); }
    lua_pop(L, 1);
    luaL_newmetatable(L, "Player");
    const luaL_Reg pm[] = { { "Nick", P_Nick }, { "SteamID", P_SteamID }, { "Alive", P_Alive }, { "Team", P_Team }, { "IsAdmin", P_IsAdmin }, { nullptr, nullptr } };
    for (auto r = pm; r->name; r++) { lua_pushcfunction(L, r->func); lua_setfield(L, -2, r->name); }
    lua_pop(L, 1);
    luaL_newmetatable(L, "Vector");
    const luaL_Reg vm[] = { { "__index", V_Index }, { "__newindex", V_NewIndex }, { "__add", V_Add }, { "__sub", V_Sub }, { "__mul", V_Mul },
        { "__eq", V_Eq }, { "__tostring", V_ToString }, { "Length", V_Length }, { "LengthSqr", V_LengthSqr }, { "Distance", V_Distance },
        { "DistToSqr", V_DistToSqr }, { "Dot", V_Dot }, { "Unpack", V_Unpack }, { "GetNormalized", V_GetNormalized }, { nullptr, nullptr } };
    for (auto r = vm; r->name; r++) { lua_pushcfunction(L, r->func); lua_setfield(L, -2, r->name); }
    lua_pop(L, 1);
    const luaL_Reg g[] = { { "CurTime", G_CurTime }, { "FrameTime", G_FrameTime }, { "SysTime", G_SysTime }, { "Vector", G_Vector },
        { "isstring", G_isstring }, { "isnumber", G_isnumber }, { "istable", G_istable }, { "isfunction", G_isfunction }, { "isbool", G_isbool },
        { "CompileString", G_CompileString }, { "Entity", G_Entity }, { "MsgN", G_MsgN }, { nullptr, nullptr } };
    Reg(L, nullptr, g);
    luaL_newmetatable(L, "O");
    const luaL_Reg om[] = { { "__index", O_Index }, { "__newindex", O_NewIndex }, { "__add", O_Arith }, { "__sub", O_Arith },
        { "__mul", O_Arith }, { "__div", O_Arith }, { "__mod", O_Arith }, { "__pow", O_Arith }, { "__unm", O_Arith }, { "__len", O_Len }, { nullptr, nullptr } };
    for (auto r = om; r->name; r++) { lua_pushcfunction(L, r->func); lua_setfield(L, -2, r->name); }
    lua_pop(L, 1);
    const luaL_Reg ex[] = { { "cmulti", G_Multi }, { "newo", G_NewO }, { nullptr, nullptr } };
    Reg(L, nullptr, ex);
    const luaL_Reg pl[] = { { "GetAll", G_PlayerGetAll }, { nullptr, nullptr } }; Reg(L, "player", pl);
    const luaL_Reg en[] = { { "GetAll", G_EntsGetAll }, { "FindInSphere", G_FindInSphere }, { nullptr, nullptr } }; Reg(L, "ents", en);
    const luaL_Reg nt[] = { { "Start", N_Generic }, { "WriteString", N_Generic }, { "WriteUInt", N_Generic }, { "WriteInt", N_Generic },
        { "WriteFloat", N_Generic }, { "WriteBool", N_Generic }, { "WriteVector", N_WriteVector }, { "WriteEntity", N_WriteEntity },
        { "Send", N_Generic }, { "Broadcast", N_Generic }, { nullptr, nullptr } }; Reg(L, "net", nt);
    const luaL_Reg sf[] = { { "SetDrawColor", S_SetDrawColor }, { "DrawRect", S_Generic }, { "SetFont", S_Generic }, { "SetTextPos", S_Generic },
        { "SetTextColor", S_Generic }, { "DrawText", S_Generic }, { "GetTextSize", S_GetTextSize }, { nullptr, nullptr } }; Reg(L, "surface", sf);
    const luaL_Reg ut[] = { { "TraceLine", U_TraceLine }, { nullptr, nullptr } }; Reg(L, "util", ut);
    const luaL_Reg sq[] = { { "Query", Q_Query }, { "SQLStr", Q_SQLStr }, { nullptr, nullptr } }; Reg(L, "sql", sq);

    int total = g_nPlayers + g_nEnts;
    g_ents.resize(total);
    for (int i = 0; i < total; i++)
    {
        Ent& e = g_ents[i];
        e.id = i; e.player = i < g_nPlayers; e.valid = i % 37 != 36;
        e.x = (i * 97) % 2000 - 1000; e.y = (i * 61) % 2000 - 1000; e.z = (i * 13) % 200;
        e.vx = i % 5; e.vy = -(i % 3);
        e.hp = i % 11 == 0 ? 0 : 100 - i % 50; e.money = i * 10; e.team = i % 4;
        e.cls = e.player ? "player" : g_classes[i % 7];
        snprintf(e.nick, sizeof e.nick, "Player%d", i);
        e.owner = e.player ? -1 : i % g_nPlayers;
        auto ud = static_cast<UD*>(lua_newuserdata(L, sizeof(UD)));
        ud->data = &e; ud->type = e.player ? TPlayer : TEntity;
        luaL_getmetatable(L, e.player ? "Player" : "Entity");
        lua_setmetatable(L, -2);
        e.udref = luaL_ref(L, LUA_REGISTRYINDEX);
        lua_newtable(L);
        if (i % 3 == 0) { lua_pushinteger(L, i); lua_setfield(L, -2, "customField"); }
        e.tabref = luaL_ref(L, LUA_REGISTRYINDEX);
    }
}
static void WorldStep()
{
    for (Ent& e : g_ents) { e.x += e.vx * 0.5; e.y += e.vy * 0.5; if (e.x > 1000) e.x -= 2000; if (e.y < -1000) e.y += 2000; }
}

// ---- GMod's own Lua layer, as the game ships it (shapes from lua/includes) ---------------
// entity.lua / player.lua __index, util.lua IsValid, hook.lua Call/Run/Add, timer-like
// table, Color and draw.SimpleText (Lua in GMod), table.Count, math.Clamp.
static const char* const GmodLua = R"LUA(
local E, P = ...
function E:__index( key )
	local val = E[ key ]
	if ( val != nil ) then return val end
	local tab = E.GetTable( self )
	if ( tab ) then
		local tabval = tab[ key ]
		if ( tabval != nil ) then return tabval end
	end
	if ( key == "Owner" ) then return E.GetOwner( self ) end
	return nil
end
function P:__index( key )
	local val = P[key]
	if ( val ~= nil ) then return val end
	local entval = E[key]
	if ( entval ~= nil ) then return entval end
	local tab = E.GetTable( self )
	if ( tab ) then
		return tab[ key ]
	end
	return nil
end
function IsValid( object )
	if ( !object ) then return false end
	local isvalid = object.IsValid
	if ( !isvalid ) then return false end
	return isvalid( object )
end
hook = {}
local Hooks = {}
function hook.Add( event_name, name, func )
	if ( Hooks[ event_name ] == nil ) then Hooks[ event_name ] = {} end
	Hooks[ event_name ][ name ] = func
end
function hook.Call( name, gm, ... )
	local HookTable = Hooks[ name ]
	if ( HookTable != nil ) then
		local a, b, c, d, e, f
		for k, v in pairs( HookTable ) do
			if ( isstring( k ) ) then
				a, b, c, d, e, f = v( ... )
			else
				if ( IsValid( k ) ) then
					a, b, c, d, e, f = v( k, ... )
				else
					HookTable[ k ] = nil
				end
			end
			if ( a != nil ) then
				return a, b, c, d, e, f
			end
		end
	end
	if ( !gm ) then return end
	local GamemodeFunction = gm[ name ]
	if ( GamemodeFunction == nil ) then return end
	return GamemodeFunction( gm, ... )
end
GAMEMODE = {}
function hook.Run( name, ... ) return hook.Call( name, GAMEMODE, ... ) end
local colormeta = {}
colormeta.__index = colormeta
function Color( r, g, b, a )
	a = a or 255
	return setmetatable( { r = math.min( tonumber(r), 255 ), g = math.min( tonumber(g), 255 ), b = math.min( tonumber(b), 255 ), a = math.min( tonumber(a), 255 ) }, colormeta )
end
function colormeta:Unpack() return self.r, self.g, self.b, self.a end
function math.Clamp( _in, low, high ) return math.min( math.max( _in, low ), high ) end
function table.Count( t ) local i = 0 for k in pairs( t ) do i = i + 1 end return i end
draw = {}
function draw.SimpleText( text, font, x, y, colour, xalign, yalign )
	text = tostring( text )
	font = font or "DermaDefault"
	x = x or 0
	y = y or 0
	xalign = xalign or 0
	yalign = yalign or 3
	surface.SetFont( font )
	local w, h = surface.GetTextSize( text )
	if ( xalign == 1 ) then x = x - w / 2 elseif ( xalign == 2 ) then x = x - w end
	if ( yalign == 1 ) then y = y - h / 2 elseif ( yalign == 4 ) then y = y - h end
	surface.SetTextPos( math.ceil( x ), math.ceil( y ) )
	if ( colour != nil ) then
		surface.SetTextColor( colour.r, colour.g, colour.b, colour.a )
	else
		surface.SetTextColor( 255, 255, 255, 255 )
	end
	surface.DrawText( text )
	return w, h
end
timer = {}
local Timers = {}
function timer.Create( name, delay, reps, func ) Timers[ name ] = { Delay = delay, Next = CurTime() + delay, Reps = reps, Func = func, n = 0 } end
function timer.Simple( delay, func ) Timers[ #Timers + 1 ] = { Delay = delay, Next = CurTime() + delay, Reps = 1, Func = func, n = 0 } end
function timer.Check()
	local now = CurTime()
	for k, t in pairs( Timers ) do
		if ( now >= t.Next ) then
			t.n = t.n + 1
			t.Next = now + t.Delay
			t.Func()
			if ( t.Reps > 0 and t.n >= t.Reps ) then Timers[ k ] = nil end
		end
	end
end
)LUA";

// ---- workloads: each body runs once per frame and returns a value folded into the result --
// calls: for the hook.Call workloads, how many calls a frame makes (the global hook_calls). Their result is the
// time per call, and they stay out of the totals.
struct Work { const char* name; const char* setup; const char* frame; int calls; };
static const char* const HookFrame = "for i = 1, hook_calls do hook.Call('Tick', GAMEMODE, i) end return acc";
static const Work Works[] = {
    { "think hooks", R"(
for i = 1, 30 do
  hook.Add("Think", "addon" .. i, function()
    local now = CurTime()
    local n = 0
    for _, ply in ipairs(player.GetAll()) do
      if ply:Alive() and ply:GetNWInt("money", 0) > i * 10 then n = n + 1 end
    end
    acc = acc + n + math.floor(now * 1000 + 0.5)
  end)
end )", "hook.Run('Think') return acc" },
    { "HUD paint", R"(
col = Color(255, 200, 100, 255)
hook.Add("HUDPaint", "names", function()
  local lp = Entity(1):GetPos()
  for _, ply in ipairs(player.GetAll()) do
    local pos = ply:GetPos()
    local d = pos:Distance(lp)
    if d < 1500 then
      local txt = string.format("%s [%d] %.1f", ply:Nick(), ply:Health(), d)
      draw.SimpleText(txt, "Trebuchet24", pos.x, pos.y, col, 1, 1)
      surface.SetDrawColor(col.r, col.g, col.b, col.a)
      surface.DrawRect(pos.x - 10, pos.y + 12, math.Clamp(ply:Health(), 0, 100) * 0.2, 4)
      acc = acc + #txt
    end
  end
end) )", "hook.Run('HUDPaint') return acc" },
    { "entity scan", "", R"(
local list = {}
for _, e in ipairs(ents.GetAll()) do
  if IsValid(e) and e:GetClass() == "prop_physics" then
    local p = e:GetPos()
    acc = acc + p.x * 0.001 + p.y * 0.001
    table.insert(list, e:EntIndex())
  end
end
return acc + #list )" },
    { "entity fields", "", R"(
for _, e in ipairs(ents.GetAll()) do
  local c = e.customField
  if c then acc = acc + c end
  local o = e.Owner
  if o and o:IsValid() then acc = acc + 1 end
end
return acc )" },
    { "pairs data", R"(
inv = {}
for i = 1, 200 do inv["item_" .. i] = { count = i % 7 + 1, price = i * 1.5, name = (i % 2 == 0 and "a" or "b") .. i } end )", R"(
local total, s = 0, {}
for k, v in pairs(inv) do
  total = total + v.count * v.price
  if v.name:sub(1, 1) == "a" then s[#s + 1] = k end
end
acc = acc + total + #table.concat(s, ",")
return acc )" },
    { "net send", R"(
nett = {}
for i = 1, 40 do nett["k" .. i] = i * 0.25 end )", R"(
for _, ply in ipairs(player.GetAll()) do
  net.Start("state")
  net.WriteString(ply:Nick())
  net.WriteUInt(table.Count(nett), 16)
  for k, v in pairs(nett) do net.WriteString(k) net.WriteFloat(v) end
  net.WriteEntity(ply:GetOwner())
  net.WriteVector(ply:GetPos())
  net.Send(ply)
end
return acc )" },
    { "hook.Run varargs", R"(
for i = 1, 20 do
  hook.Add("Ev", "l" .. i, function(...)
    local n = select('#', ...)
    local a, b = ...
    local t = {...}
    acc = acc + n + #t + (a or 0)
  end)
end )", R"(
for i = 1, 20 do hook.Run("Ev", i, "x", nil) end
return acc )" },
    { "vector math", "", R"(
local a = Vector(1, 2, 3)
for _, e in ipairs(ents.GetAll()) do
  local p = e:GetPos()
  local v = p + a * 0.5
  v.z = v.z + 1
  local d = v:Length()
  local x, y, z = v:Unpack()
  acc = acc + d * 0.001 + x * 0.0001 + v.y * 0.0001
end
return acc )" },
    { "timers", R"(
for i = 1, 60 do timer.Create("t" .. i, (i % 5 + 1) * 0.015, 0, function() acc = acc + i end) end )", R"(
timer.Check()
if g_frame % 10 == 0 then timer.Simple(0, function() acc = acc + 0.5 end) end
return acc )" },
    { "traces", "", R"(
for _, ply in ipairs(player.GetAll()) do
  local pos = ply:GetPos()
  local tr = util.TraceLine({ start = pos, endpos = pos + Vector(0, 0, -100), filter = ply })
  if tr.Hit and IsValid(tr.Entity) then acc = acc + tr.Fraction + tr.HitPos.z * 0.01 end
end
return acc )" },
    { "sql and strings", "", R"(
for _, ply in ipairs(player.GetAll()) do
  local id = ply:SteamID()
  local r = sql.Query("SELECT value FROM playerpdata WHERE infoid = " .. sql.SQLStr(id .. "[money]") .. " LIMIT 1")
  if r then
    for _, row in ipairs(r) do acc = acc + tonumber(row.value) end
  end
  local s = id:gsub("STEAM_", ""):upper()
  acc = acc + #string.format("%s:%s:%d", s, tostring(ply:Team()), ply:EntIndex())
end
return acc )" },
    { "nw writes", "", R"(
for _, ply in ipairs(player.GetAll()) do
  if ply:IsAdmin() then ply:SetNWInt("money", ply:GetNWInt("money") + 1) end
  local v = ply:GetVelocity()
  if v:LengthSqr() > 1 then ply:SetPos(ply:GetPos() + v * FrameTime()) end
end
return acc )" },
    // hook.Call by the number of handlers, each a function of its own as an addon's are; the game makes about
    // 150 calls a frame
    { "hook.Call, 1 handler", "hook.Add('Tick', 'h1', function(n) acc = acc + n end)", HookFrame, 150 },
    { "hook.Call, 4 handlers", "for i = 1, 4 do hook.Add('Tick', 'h' .. i, CompileString('return function(n) acc = acc + n end', 'h' .. i)()) end", HookFrame, 150 },
    { "hook.Call, 16 handlers", "for i = 1, 16 do hook.Add('Tick', 'h' .. i, CompileString('return function(n) acc = acc + n end', 'h' .. i)()) end", HookFrame, 150 },
    // As on a large server: 24 events with 1 to 69 handlers, 283 in all, and 111 calls a frame that run 735 of them. More
    // targets at one call than side traces are good for (lj_record.c, rec_call_manytargets).
    { "hook.Call, 283 handlers", R"(
local handlers = { 69, 56, 34, 13, 11, 11, 9, 8, 8, 8, 6, 6, 5, 5, 5, 4, 4, 3, 4, 4, 3, 3, 2, 2 }
local calls = { 1, 1, 2, 12, 1, 1, 1, 1, 1, 1, 2, 1, 1, 1, 4, 22, 22, 22, 5, 2, 1, 2, 1, 1 }
hook_order = {}
local bodies = { 'acc = acc + n', 'if n % 3 == 0 then acc = acc + 1 end', 'local s = 0 for i = 1, 4 do s = s + (i % 2) * n end acc = acc + s' }
for e, count in ipairs( handlers ) do
  for i = 1, count do
    hook.Add( 'Ev' .. e, 'h' .. i, CompileString( 'return function( n ) ' .. bodies[ i % 3 + 1 ] .. ' end', 'e' .. e .. 'h' .. i )() )
  end
  for i = 1, calls[ e ] do hook_order[ #hook_order + 1 ] = 'Ev' .. e end
end )", "for i = 1, hook_calls do hook.Call( hook_order[ i ], GAMEMODE, i ) end return acc", 111 },
    // edge cases, not timed for the summary
    { "edge: varargs", R"(
function vsum(...)
  local s = select('#', ...)
  for i = 1, s do local v = select(i, ...) if type(v) == "number" then s = s + v elseif v == nil then s = s + 0.5 end end
  return s
end
function vpass(...)
  local s = 0
  for i = 1, 30 do s = s + vsum(...) + #{...} end
  local t = {...}
  return s, ...
end
big = {} for i = 1, 200 do big[i] = i end )", R"(
local f = g_frame
local a, b, c = vpass()
acc = acc + a
acc = acc + vpass(f)
acc = acc + vpass(f, nil, 3)
if f % 3 == 0 then acc = acc + vpass(1, 2, 3, 4, 5, 6, 7) end
if f % 11 == 0 then acc = acc + vpass(unpack(big, 1, 60 + f % 7)) end
local x, y, z = vpass(nil, nil)
acc = acc + x + (y == nil and 1 or 0)
return acc )" },
    { "edge: C metamethods", R"(
jitcov_cb = function(o) local s = 0 for i = 1, 20 do s = s + i end return s end
objs = {} for i = 1, 30 do objs[i] = newo() end
function tryidx(o, k) return o[k] end )", R"(
local s = 0
for i, o in ipairs(objs) do
  local k = g_frame + i
  local v = o[k]
  if v == nil then s = s + 1 else s = s + v end
  s = s + #o.name + (o + 1) + (2 * o) + (o - o) + (o / 3) + (o % 4) + (o ^ 2) + (-o) + #o
  o.field = k
  o[k] = i
  if i % 10 == 0 then s = s + o.cb end
  local ok, err = pcall(tryidx, o, k % 3 == 0 and 1000000 + k or k)
  if not ok then s = s + #err else s = s + (err or 0) end
end
acc = acc + s
return acc )" },
    { "edge: C results to *M", R"(
function r(i, n) return i, cmulti(n) end
function rt(n) return select('#', cmulti(n)) end )", R"(
local s = 0
for i = 1, 60 do
  local n = (g_frame + i) % 4
  if g_frame > 300 then n = (g_frame + i) % 2 end
  local t = { cmulti(n) }
  s = s + #t + select('#', cmulti(n))
  s = s + math.max(0, cmulti(n + 1))
  local p, q = r(i, n)
  s = s + p + (q or 0)
  s = s + rt(n)
end
if g_frame == 400 then jit.flush() end
acc = acc + s
return acc )" },
};

// ---- the runner -------------------------------------------------------------------------
struct Count { uint64_t n; };
struct Site { std::string where; int kind, reason; };
static std::map<std::string, uint64_t> g_sites;
static uint64_t g_ev[GMOD_JE__MAX][64];
static const void* g_cfn[64]; static const char* g_cname[64]; static int g_ncname;

static const char* CName(const void* f)
{
    for (int i = 0; i < g_ncname; i++) if (g_cfn[i] == f) return g_cname[i];
    return "C";
}
static const char* const ErrName[] = { "RECERR", "TRACEUV", "TRACEOV", "STACKOV", "SNAPOV", "BLACKL", "RETRY", "NYIBC", "LLEAVE", "LINNER",
    "LUNROLL", "BADTYPE", "CJITOFF", "CUNROLL", "DOWNREC", "NYIFFU", "NYIRETL", "STORENN", "NOMM", "IDXLOOP", "NYITMIX", "NOCACHE", "NYICONV",
    "NYICALL", "GFAIL", "PHIOV", "TYPEINS", "MCODEAL", "MCODEOV", "MCODELM", "SPILLOV", "BADRA", "NYIIR", "NYIPHI", "NYICOAL" };
static const char* const LinkName[] = { "none", "root", "loop", "tailrec", "upref", "downrec", "interp", "return", "stitch" };
static const char* const CstopName[] = { "next op takes multres", "called from metamethod/C", "special builtin", "tail call in base frame" };

static bool g_traceSites;   // -t: count compiled traces by start place too
static void OnEvent(const GmodJitEvent* e)
{
    if (e->kind < 0 || e->kind >= GMOD_JE__MAX || e->reason < 0 || e->reason >= 64) return;
    g_ev[e->kind][e->reason]++;
    char b[256];
    if (e->kind == GMOD_JE_TRACE)
    {
        if (!g_traceSites) return;
        snprintf(b, sizeof b, "trace  %-26s %s:%d (start op %d)", e->reason < 9 ? LinkName[e->reason] : "?", e->chunk, e->line, e->aux);
        g_sites[b]++;
        return;
    }
    if (e->kind == GMOD_JE_TYPECHECK)
    {
        snprintf(b, sizeof b, "check  %-26s %s:%d -> %s", e->aux ? "recorded as true" : "recorded as false", e->chunk, e->line, CName(e->cfunc));
        g_sites[b]++;
        return;
    }
    if (e->kind == GMOD_JE_MANYCALL)
    {
        snprintf(b, sizeof b, "stitch %-26s %s:%d", "stitch (many targets)", e->chunk, e->line);
        g_sites[b]++;
        return;
    }
    const char* what = e->kind == GMOD_JE_ABORT ? (e->reason < 35 ? ErrName[e->reason] : "?")
                     : e->kind == GMOD_JE_STITCH ? (e->aux ? "stitch (metamethod)" : "stitch") : CstopName[e->reason];
    snprintf(b, sizeof b, "%-6s %-26s %s:%d%s%s", e->kind == GMOD_JE_ABORT ? (e->aux ? "abort*" : "abort") : e->kind == GMOD_JE_STITCH ? "stitch" : "cstop",
             what, e->chunk, e->line, e->cfunc ? " -> " : "", e->cfunc ? (e->ffid == 1 ? CName(e->cfunc) : "fastfunc") : "");
    g_sites[b]++;
}

struct Result { std::string value; uint64_t hash; double ms; uint32_t traces; uint64_t ev[GMOD_JE__MAX][64]; std::map<std::string, uint64_t> sites; };

static int g_frames = 600, g_warm = 60, g_reps = 5, g_covMask = GMOD_JC_ALL;

static Result RunWork(const Work& w, int mode)   // 0 interp, 1 jit, 2 jit + coverage changes, 3 and type checks recorded as results
{
    Result r{};
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    gmod_set_jitcov(mode >= 2 ? g_covMask : 0);
    gmod_set_typecheck(mode == 3 ? KnownTypeCheck : nullptr);
    World(L);
    luaL_getmetatable(L, "Entity"); luaL_getmetatable(L, "Player");
    if (luaL_loadbuffer(L, GmodLua, strlen(GmodLua), "=gmodlua") || (lua_insert(L, -3), lua_pcall(L, 2, 0, 0)))
    { r.value = std::string("error: ") + lua_tostring(L, -1); lua_close(L); return r; }
    std::string setup = "acc = 0 g_frame = 0 hook_calls = " + std::to_string(w.calls) + " " + w.setup;
    std::string frame = std::string("g_frame = ...\n") + w.frame;
    if (luaL_loadbuffer(L, setup.c_str(), setup.size(), "=setup") || lua_pcall(L, 0, 0, 0)) { r.value = std::string("error: ") + lua_tostring(L, -1); lua_close(L); return r; }
    if (luaL_loadbuffer(L, frame.c_str(), frame.size(), (std::string("=") + w.name).c_str())) { r.value = std::string("error: ") + lua_tostring(L, -1); lua_close(L); return r; }
    int fn = luaL_ref(L, LUA_REGISTRYINDEX);
    luaJIT_setmode(L, 0, mode ? (LUAJIT_MODE_ON | LUAJIT_MODE_FLUSH) : LUAJIT_MODE_OFF);
    // The module's limits in game (gthruster64_dll.cpp SetJitLimits)
    if (mode) { luaL_dostring(L, "jit.opt.start('maxtrace=20000', 'maxrecord=20000', 'maxmcode=65536')"); }
    g_hash = 1469598103934665603ull; g_netsum = 0;
    memset(g_ev, 0, sizeof g_ev); g_sites.clear();
    gmod_set_jitevent(mode ? OnEvent : nullptr);
    ULONG64 t0 = 0, t1 = 0;   // this thread's CPU cycles: other processes' load counts less than in wall time
    std::string out;
    for (int i = 1; i <= g_frames; i++)
    {
        if (i == g_warm + 1) QueryThreadCycleTime(GetCurrentThread(), &t0);
        g_frame = i;
        WorldStep();
        lua_rawgeti(L, LUA_REGISTRYINDEX, fn);
        lua_pushinteger(L, i);
        if (lua_pcall(L, 1, 1, 0)) { out = std::string("error: ") + lua_tostring(L, -1); lua_pop(L, 1); break; }
        if (i % 50 == 0) { char b[64]; snprintf(b, sizeof b, "%.17g;", lua_tonumber(L, -1)); out += b; }
        lua_pop(L, 1);
    }
    QueryThreadCycleTime(GetCurrentThread(), &t1);
    gmod_set_jitevent(nullptr);
    gmod_set_jitcov(GMOD_JC_ALL);   // the VM's defaults
    gmod_set_typecheck(nullptr);
    r.ms = (t1 - t0) / 1e6;   // million cycles
    r.value = out; r.hash = g_hash ^ g_netsum;
    GmodJitState js; gmod_jitstate(L, &js); r.traces = js.alive;
    memcpy(r.ev, g_ev, sizeof g_ev); r.sites = g_sites;
    lua_close(L);
    return r;
}

static void Names()
{
    struct { const void* f; const char* n; } t[] = { { E_IsValid, "Entity:IsValid" }, { E_GetPos, "Entity:GetPos" }, { E_GetClass, "Entity:GetClass" },
        { E_EntIndex, "Entity:EntIndex" }, { E_Health, "Entity:Health" }, { E_GetTable, "Entity:GetTable" }, { E_GetOwner, "Entity:GetOwner" },
        { E_GetNWInt, "Entity:GetNWInt" }, { E_SetNWInt, "Entity:SetNWInt" }, { E_SetPos, "Entity:SetPos" }, { E_GetVelocity, "Entity:GetVelocity" },
        { P_Nick, "Player:Nick" }, { P_SteamID, "Player:SteamID" }, { P_Alive, "Player:Alive" }, { P_Team, "Player:Team" }, { P_IsAdmin, "Player:IsAdmin" },
        { V_Index, "Vector.__index" }, { V_NewIndex, "Vector.__newindex" }, { V_Add, "Vector.__add" }, { V_Sub, "Vector.__sub" }, { V_Mul, "Vector.__mul" },
        { V_Length, "Vector:Length" }, { V_LengthSqr, "Vector:LengthSqr" }, { V_Distance, "Vector:Distance" }, { V_Unpack, "Vector:Unpack" },
        { G_Vector, "Vector" }, { G_CurTime, "CurTime" }, { G_FrameTime, "FrameTime" }, { G_isstring, "isstring" }, { G_isnumber, "isnumber" },
        { G_istable, "istable" }, { G_isfunction, "isfunction" }, { G_isbool, "isbool" }, { G_PlayerGetAll, "player.GetAll" },
        { G_EntsGetAll, "ents.GetAll" }, { G_Entity, "Entity" }, { N_Generic, "net.*" }, { N_WriteVector, "net.WriteVector" }, { N_WriteEntity, "net.WriteEntity" },
        { S_SetDrawColor, "surface.SetDrawColor" }, { S_Generic, "surface.*" }, { S_GetTextSize, "surface.GetTextSize" }, { U_TraceLine, "util.TraceLine" },
        { Q_Query, "sql.Query" }, { Q_SQLStr, "sql.SQLStr" } };
    for (auto& e : t) { g_cfn[g_ncname] = e.f; g_cname[g_ncname++] = e.n; }
}

static void Summ(const Result& r, char* b, size_t n)
{
    uint64_t ab = 0, st = 0, cs = 0, tr = 0, tc = 0;
    for (int i = 0; i < 64; i++)
    {
        ab += r.ev[GMOD_JE_ABORT][i]; st += r.ev[GMOD_JE_STITCH][i]; cs += r.ev[GMOD_JE_CSTOP][i]; tr += r.ev[GMOD_JE_TRACE][i];
        tc += r.ev[GMOD_JE_TYPECHECK][i];
    }
    snprintf(b, n, "%7.1f Mcyc %5u alive, %5llu compiled, %5llu aborts, %5llu stitches, %5llu C stops, %4llu type checks", r.ms, r.traces,
             (unsigned long long)tr, (unsigned long long)ab, (unsigned long long)st, (unsigned long long)cs, (unsigned long long)tc);
}

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    bool verbose = false;
    const char* only = nullptr;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-v")) verbose = true;
        else if (!strcmp(argv[i], "-r") && i + 1 < argc) g_reps = std::max(1, atoi(argv[++i]));
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "-t")) g_traceSites = true;
        else if (!strcmp(argv[i], "-m") && i + 1 < argc) g_covMask = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-p") && i + 1 < argc) gmod_set_pairsorder(atoi(argv[++i]));
    Names();
    int bad = 0;
    constexpr int Modes = 4;
    uint64_t tot[Modes][GMOD_JE__MAX][64] = {};
    double ms[Modes] = {};
    std::map<std::string, uint64_t> allSites[Modes];
    for (const Work& w : Works)
    {
        if (only && !strstr(w.name, only)) continue;
        Result r[Modes];
        for (int m = 0; m < Modes; m++) r[m] = RunWork(w, m);
        for (int rep = 1; rep < g_reps; rep++)   // timing: the best of g_reps runs, modes interleaved
            for (int m = 0; m < Modes; m++) { Result x = RunWork(w, m); r[m].ms = std::min(r[m].ms, x.ms); if (x.value != r[m].value || x.hash != r[m].hash) r[m].value += " (run differs)"; }
        bool same = r[0].value.find("error") == std::string::npos;
        for (int m = 1; m < Modes; m++) same = same && r[m].value == r[0].value && r[m].hash == r[0].hash;
        if (!same) bad++;
        printf("%-18s %s\n", w.name, same ? "same results" : "DIFFERENT RESULTS");
        if (!same) for (int m = 0; m < Modes; m++) printf("   mode %d: %016llx %s\n", m, (unsigned long long)r[m].hash, r[m].value.c_str());
        const char* label[Modes] = { "interp ", "jit    ", "jit+cov", "+checks" };
        for (int m = 0; m < Modes; m++)
        {
            char b[200]; Summ(r[m], b, sizeof b);
            printf("   %s %s\n", label[m], b);
            if (strncmp(w.name, "edge", 4) && !w.calls) ms[m] += r[m].ms;
            for (int k = 0; k < GMOD_JE__MAX; k++) for (int i = 0; i < 64; i++) tot[m][k][i] += r[m].ev[k][i];
            for (auto& s : r[m].sites) allSites[m][s.first] += s.second;
        }
        if (w.calls)
        {
            const double perCall = 1e6 / (double(g_frames - g_warm) * w.calls);   // million cycles over the timed frames, to cycles per call
            printf("   cycles per hook.Call: interp %.0f, jit %.0f, jit+cov %.0f, +checks %.0f\n", r[0].ms * perCall, r[1].ms * perCall,
                   r[2].ms * perCall, r[3].ms * perCall);
        }
        if (verbose)
            for (int m = 1; m < Modes; m++)
            {
                std::vector<std::pair<uint64_t, std::string>> v;
                for (auto& s : r[m].sites) v.push_back({ s.second, s.first });
                std::sort(v.rbegin(), v.rend());
                for (size_t i = 0; i < v.size() && i < (g_traceSites ? 40u : 6u); i++) printf("      %s %6llu  %s\n", m == 1 ? "jit" : m == 2 ? "cov" : "chk", (unsigned long long)v[i].first, v[i].second.c_str());
            }
    }
    for (int m = 1; m < Modes; m++)
    {
        printf("\n%s, all workloads: %.1f Mcyc (interpreter %.1f Mcyc)\n", m == 1 ? "jit" : m == 2 ? "jit+cov" : "jit+cov+checks", ms[m], ms[0]);
        printf("   aborts by reason:");
        for (int i = 0; i < 35; i++) if (tot[m][GMOD_JE_ABORT][i]) printf(" %s %llu,", ErrName[i], (unsigned long long)tot[m][GMOD_JE_ABORT][i]);
        printf("\n   calls stitched at sites with many targets: %llu", (unsigned long long)tot[m][GMOD_JE_MANYCALL][0]);
        printf("\n   C calls that ended a trace:");
        for (int i = 0; i < GMOD_CSTOP__MAX; i++) printf(" %s %llu,", CstopName[i], (unsigned long long)tot[m][GMOD_JE_CSTOP][i]);
        uint64_t checks = 0;
        for (int i = 0; i < 64; i++) checks += tot[m][GMOD_JE_TYPECHECK][i];
        printf(" stitched %llu; type checks recorded as results %llu\n   traces by link:", (unsigned long long)tot[m][GMOD_JE_STITCH][0], (unsigned long long)checks);
        for (int i = 0; i < 9; i++) if (tot[m][GMOD_JE_TRACE][i]) printf(" %s %llu,", LinkName[i], (unsigned long long)tot[m][GMOD_JE_TRACE][i]);
        printf("\n");
        std::vector<std::pair<uint64_t, std::string>> v;
        for (auto& s : allSites[m]) v.push_back({ s.second, s.first });
        std::sort(v.rbegin(), v.rend());
        for (size_t i = 0; i < v.size() && i < 20; i++) printf("   %6llu  %s\n", (unsigned long long)v[i].first, v[i].second.c_str());
    }
    printf("jitcov: %d of %zu workloads differ\n", bad, sizeof Works / sizeof *Works);
    return bad ? 1 : 0;
}
