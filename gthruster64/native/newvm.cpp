// The module's side of the VM swap (lua_vm=1, docs/luajit-swap.md): arms luavm.h's
// install for the moment lua_shared.dll loads, and gives the rest of the module what it
// needs to know about the new VM. Kept apart from gthruster64_dll.cpp because LuaJIT's
// headers and the module's own Lua declarations do not belong in one file.
#include "luavm.h"
#include <atomic>

extern "C" void PcallPre(lua_State* L);   // gthruster64_dll.cpp: game-thread work

static std::atomic<bool> g_pre{true};

// lua_shared's lua_pcall export lands here under the new VM: the game-thread hook that
// the stock VM gets through a patched first instruction (PcallEntry, thunk.asm).
static int NewVmPcall(lua_State* L, int nargs, int nresults, int errfunc)
{
    if (g_pre.load(std::memory_order_relaxed)) PcallPre(L);
    return lua_pcall(L, nargs, nresults, errfunc);
}

// Called from DllMain. False when the swap cannot go in for this process (why says it).
extern "C" bool NewVmArm(void (*report)(bool ok, const char* why), char* why, size_t n)
{
    luavm::g_pcallTo = reinterpret_cast<void*>(&NewVmPcall);
    return luavm::ArmOnLoad(report, why, n);
}

extern "C" bool NewVmOn() { return luavm::g_on; }
extern "C" bool NewVmElsewhere(HMODULE lua) { return luavm::SwappedElsewhere(lua); }
extern "C" void NewVmPcallHook(bool on) { g_pre = on; }
extern "C" int NewVmHookFlags(lua_State* L) { return gmod_hookflags(L); }
extern "C" const char* NewVmVersion() { return LUAJIT_VERSION; }
