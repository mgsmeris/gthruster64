// Records what the game's Lua costs, by hook, handler, file, function and C function
// (luacost_rows.h has the rows and the interface of the session recorder).
//
// Every call the engine makes into Lua goes through lua_shared's lua_pcall export, which newvm.cpp
// sends here while recording.
//
// Exact, in one frame of eight, chosen at random: two reads of the time stamp counter give the time of
// such a call; for calls shorter than about 1 us only one in 32 is timed (all are counted). In the other
// frames the samples below give the calls their time.
//
// Sampled: what runs inside. About every 2 ms a timer thread asks for a sample; the VM takes it on
// the game thread at its next change of function (lj_gmodcost.c). Machine code has no places to ask
// at, so a user APC notes the program counter and a few stack words of the game thread first. The
// timer thread reads nothing of a Lua state.
//
// Lua cannot see any of it: no hook, no Lua function, no value on a stack or in the registry, no
// string made. The states are told apart by CLuaShared's interface table (client, server, menu).
//
// Not taken: the names of timers and hook identifiers (they often hold a player's SteamID; source
// and line name the function), and the text of code that was loaded from a string.
#pragma once
#include "luacost_rows.h"

struct lua_State;

namespace luacost
{
extern bool g_on;
extern void (*g_route)(bool on);    // newvm.cpp: sends the exports of lua_shared here and back

// lua_pcall and lua_call while recording. returnSlot: where the caller's return address lies.
int Pcall(lua_State* L, int nargs, int nresults, int errfunc, const void* returnSlot);
void Call(lua_State* L, int nargs, int nresults);

// Tells which Lua state a realm has now, or nullptr. Default: lua_shared.dll's interfaces.
using StateOfRealm = lua_State* (*)(Realm realm);
void SetStates(StateOfRealm states);

// Tests: sampling as on a Windows without QueueUserAPC2.
void SampleBySuspending(bool on);

// Tests: exact times in every frame. Before Start.
void TimeEveryFrame(bool on);
}
