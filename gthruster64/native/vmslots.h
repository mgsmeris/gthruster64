// Part of vmdiff.exe: GMod's own CLuaInterface code on both VMs. A minimal interface
// object takes the real CLuaInterface vtable from the stock lua_shared (rva 8D8C8, the
// ILuaBase slots 0-54 in the order of GMod's public LuaBase.h), with the state at +8 as
// the original keeps it. Each case runs on a stock state, then the exports are redirected
// (luavm.h) and it runs again on a new-VM state; the stacks they leave must be equal.
// Afterwards the stock VM is restored and must give the first results again.
#pragma once
#include "luavm.h"
#include <string>
#include <type_traits>
#include <vector>

namespace vmslots
{
struct Iface { void** vtbl; lua_State* L; unsigned char rest[0x10000]; };
static Iface g_if;
static bool g_trace = getenv("VMSLOTS_TRACE") != nullptr;

template <class R, class... A> static R V(int slot, A... a)
{
    return reinterpret_cast<R (*)(Iface*, A...)>(g_if.vtbl[slot])(&g_if, a...);
}
enum
{
    Top = 0, Push, Pop, GetTable, GetField, SetField, CreateTable, SetTable, SetMetaTable, GetMetaTable,
    Call, PCall, Equal, RawEqual, Insert, Remove, Next, NewUserdata, ThrowError, CheckType, ArgError,
    RawGet, RawSet, GetString, GetNumber, GetBool, GetCFunction, GetUserdata, PushNil, PushString,
    PushNumber, PushBool, PushCFunction, PushCClosure, PushUserdata, ReferenceCreate, ReferenceFree,
    ReferencePush, PushSpecial, IsType, GetType, GetTypeName, CreateMetaTableType, CheckString,
    CheckNumber, ObjLen, GetAngle, GetVector, PushAngle, PushVector, SetState, CreateMetaTable,
    PushMetaTable, PushUserType, SetUserType
};

// The exported API, through lua_shared's export addresses: stock code before the
// redirect, the new VM after it, as GMod's own code sees them.
struct Api
{
    lua_State* (*newstate)();
    void (*openlibs)(lua_State*);
    void (*close)(lua_State*);
    int (*gettop)(lua_State*);
    int (*type)(lua_State*, int);
    const char* (*tolstring)(lua_State*, int, size_t*);
    double (*tonumber)(lua_State*, int);
    int (*toboolean)(lua_State*, int);
    void* (*touserdata)(lua_State*, int);
    size_t (*objlen)(lua_State*, int);
    int (*next)(lua_State*, int);
    void (*settop)(lua_State*, int);
    void (*pushvalue)(lua_State*, int);
    void (*pushnil)(lua_State*);
    void (*pushlightuserdata)(lua_State*, void*);
    void (*pushcclosure)(lua_State*, lua_CFunction, int);
    int (*getmetatable)(lua_State*, int);
    void (*getfield)(lua_State*, int, const char*);
    int (*pcall)(lua_State*, int, int, int);
    int (*loadbuffer)(lua_State*, const char*, size_t, const char*);
    const char* (*typename3)(lua_State*, int, int);
    int (*newmetatable_type)(lua_State*, const char*, int);
};
static Api g_api;

static bool LoadApi(HMODULE m)
{
    bool ok = true;
    auto get = [&](auto& f, const char* n) { f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(GetProcAddress(m, n)); ok &= f != nullptr; };
    get(g_api.newstate, "luaL_newstate"); get(g_api.openlibs, "luaL_openlibs"); get(g_api.close, "lua_close");
    get(g_api.gettop, "lua_gettop"); get(g_api.type, "lua_type"); get(g_api.tolstring, "lua_tolstring");
    get(g_api.tonumber, "lua_tonumber"); get(g_api.toboolean, "lua_toboolean"); get(g_api.touserdata, "lua_touserdata");
    get(g_api.objlen, "lua_objlen"); get(g_api.next, "lua_next"); get(g_api.settop, "lua_settop");
    get(g_api.pushvalue, "lua_pushvalue"); get(g_api.pushnil, "lua_pushnil"); get(g_api.pushlightuserdata, "lua_pushlightuserdata");
    get(g_api.pushcclosure, "lua_pushcclosure"); get(g_api.getmetatable, "lua_getmetatable"); get(g_api.getfield, "lua_getfield");
    get(g_api.pcall, "lua_pcall"); get(g_api.loadbuffer, "luaL_loadbuffer"); get(g_api.typename3, "lua_typename");
    get(g_api.newmetatable_type, "luaL_newmetatable_type");
    return ok;
}

static void Load(lua_State* L, const char* chunk) { g_api.loadbuffer(L, chunk, strlen(chunk), "=slots"); }
static int CFn(lua_State*) { return 0; }

// The cases. Each leaves its results on the stack.
static void CaseStack(lua_State*)
{
    V<void>(PushNumber, 1.5); V<void>(PushString, "abc", 0u); V<void>(PushString, "a\0b", 3u);
    V<void>(PushBool, true); V<void>(PushNil);
    V<void>(PushNumber, (double)V<int>(Top));
    V<void>(Pop, 1); V<void>(PushNumber, (double)V<int>(Top));
}
static void CaseTable(lua_State*)
{
    V<void>(CreateTable); V<void>(PushNumber, 5.0); V<void>(SetField, -2, "x"); V<void>(GetField, -1, "x");
    V<void>(PushString, "k", 0u); V<void>(PushNumber, 7.0); V<void>(SetTable, -4);
    V<void>(PushString, "k", 0u); V<void>(GetTable, -3);
    V<void>(PushNumber, 1.0); V<void>(PushNumber, 2.0); V<void>(SetTable, -5);
    V<void>(PushNumber, (double)V<int>(ObjLen, -3));
}
static void CaseNext(lua_State*)
{
    V<void>(CreateTable);
    for (int i = 0; i < 5; i++) { V<void>(PushNumber, i * 1.0); V<void>(SetField, -2, std::to_string(i).c_str()); }
    double n = 0, sum = 0;
    V<void>(PushNil);
    while (V<int>(Next, -2)) { n++; sum += V<double>(GetNumber, -1); V<void>(Pop, 1); }
    V<void>(PushNumber, n); V<void>(PushNumber, sum);
}
static void CaseMove(lua_State*)
{
    V<void>(PushNumber, 1.0); V<void>(PushNumber, 2.0); V<void>(PushNumber, 3.0);
    V<void>(Insert, 1); V<void>(Remove, 2); V<void>(Push, 1);
    V<void>(PushNumber, 1.0); V<void>(PushString, "1", 0u);
    V<void>(PushBool, V<int>(Equal, 1, 4) != 0); V<void>(PushBool, V<int>(RawEqual, 4, 5) != 0);
    V<void>(PushBool, V<int>(Equal, 4, 5) != 0);
}
static void CaseRaw(lua_State*)
{
    V<void>(CreateTable); V<void>(PushString, "r", 0u); V<void>(PushNumber, 9.0); V<void>(RawSet, -3);
    V<void>(PushString, "r", 0u); V<void>(RawGet, -2);
}
static void CaseGetters(lua_State*)
{
    V<void>(PushString, "12", 0u);
    unsigned len = 0;
    const char* s = V<const char*>(GetString, -1, &len);
    V<void>(PushNumber, V<double>(GetNumber, -1)); V<void>(PushNumber, (double)len); V<void>(PushString, s, 0u);
    V<void>(PushBool, V<bool>(GetBool, 1)); V<void>(PushNil);
    V<void>(PushBool, V<const char*>(GetString, -1, nullptr) == nullptr);
    V<void>(PushBool, V<bool>(GetBool, -2));
    V<void>(PushCFunction, &CFn); V<void>(PushBool, V<lua_CFunction>(GetCFunction, -1) == &CFn);
}
static void CaseTypes(lua_State* L)
{
    V<void>(PushNil); V<void>(PushBool, false); V<void>(PushNumber, 0.0); V<void>(PushString, "", 0u);
    V<void>(CreateTable); V<void>(PushCFunction, &CFn); V<void*>(NewUserdata, 16u);
    g_api.pushlightuserdata(L, &g_if);
    int n = V<int>(Top);
    for (int i = 1; i <= n; i++)
    {
        int t = V<int>(GetType, i);
        V<void>(PushNumber, (double)t); V<void>(PushString, V<const char*>(GetTypeName, t), 0u);
        V<void>(PushBool, V<bool>(IsType, i, t)); V<void>(PushBool, V<bool>(IsType, i, 7));
    }
    V<void>(PushString, V<const char*>(GetTypeName, 30), 0u); V<void>(PushString, V<const char*>(GetTypeName, 99), 0u);
}
static void CaseRefs(lua_State*)
{
    V<void>(PushString, "refd", 0u);
    int r = V<int>(ReferenceCreate);
    V<void>(PushNumber, (double)V<int>(Top));
    V<void>(ReferencePush, r);
    V<void>(PushString, "second", 0u);
    int r2 = V<int>(ReferenceCreate);
    V<void>(ReferenceFree, r);
    V<void>(ReferencePush, r2);
    V<void>(PushBool, r > 0 && r2 > 0 && r != r2);
}
static void CaseSpecial(lua_State*)
{
    for (int k = 0; k < 3; k++) { V<void>(PushSpecial, k); V<void>(PushNumber, (double)V<int>(GetType, -1)); V<void>(Pop, 1); }
    V<void>(PushSpecial, 0); V<void>(GetField, -1, "_VERSION");
}
static void CaseCheckNumber(lua_State*) { V<void>(PushString, "x", 0u); V<double>(CheckNumber, 1); }
static void CaseCheckString(lua_State*) { V<void>(CreateTable); V<const char*>(CheckString, 1); }
static void CaseCheckOk(lua_State*) { V<void>(PushNumber, 4.0); V<void>(PushString, V<const char*>(CheckString, 1), 0u); V<void>(PushNumber, V<double>(CheckNumber, 1)); }
static void CaseThrow(lua_State*) { V<void>(ThrowError, "boom"); }
static void CaseArgError(lua_State*) { V<void>(PushNumber, 1.0); V<void>(ArgError, 1, "bad thing"); }
static void CaseCheckType(lua_State*) { V<void>(PushNumber, 1.0); V<void>(CheckType, 1, 5); }
static void CaseCalls(lua_State* L)
{
    Load(L, "return 1 + 1, ...");
    V<void>(PushNumber, 40.0);
    V<void>(Call, 1, 2);
    Load(L, "error('inside pcall')");
    V<void>(PushNumber, (double)V<int>(PCall, 0, 0, 0));
    Load(L, "local a = ... return a * 3");
    V<void>(PushNumber, 5.0);
    V<void>(PushNumber, (double)V<int>(PCall, 1, 1, 0));
}
// GMod's typed userdata. CreateMetaTable needs GMod's object factory (slot 79), which this
// minimal interface lacks, so the metatable comes from the exported luaL_newmetatable_type
// (what CreateMetaTable calls) and the slots then work on it.
static void CaseMeta(lua_State* L)
{
    int created = g_api.newmetatable_type(L, "TestType", 70);   // stack: 1 = metatable
    V<void>(PushNumber, (double)created);
    V<void>(GetField, 1, "MetaName"); V<void>(GetField, 1, "MetaID");
    V<void>(PushNumber, (double)g_api.newmetatable_type(L, "TestType", 71));
    V<void>(Pop, 1);
    V<void>(PushNumber, (double)V<int>(Top));
    auto ud = reinterpret_cast<unsigned char*>(V<void*>(NewUserdata, 16u));
    *reinterpret_cast<uintptr_t*>(ud) = 0x1234; ud[8] = 70;
    V<void>(Push, 1); V<void>(SetMetaTable, -2);
    int u = V<int>(Top);
    V<void>(PushNumber, (double)V<int>(GetType, u)); V<void>(PushString, V<const char*>(GetTypeName, V<int>(GetType, u)), 0u);
    V<void>(PushBool, V<bool>(IsType, u, 70)); V<void>(PushBool, V<bool>(IsType, u, 7));
    V<void>(SetUserType, u, reinterpret_cast<void*>(0x5678));
    V<void>(PushNumber, (double)*reinterpret_cast<uintptr_t*>(V<void*>(GetUserdata, u)));
    V<void>(PushString, g_api.typename3(L, 7, u), 0u); V<void>(PushString, g_api.typename3(L, 7, 0), 0u);
    V<void>(PushString, g_api.typename3(L, 5, u), 0u);
    V<void>(PushNumber, (double)V<int>(ObjLen, u));
    V<void>(PushBool, V<bool>(GetMetaTable, u));
    V<void*>(NewUserdata, 4u); V<void>(PushNumber, (double)V<int>(ObjLen, -1));
    V<void>(PushString, g_api.typename3(L, 7, -2), 0u);
}
static void CaseMetaTable(lua_State*)
{
    V<void>(CreateTable); V<void>(CreateTable); V<void>(PushString, "mt", 0u); V<void>(SetField, -2, "tag");
    V<void>(SetMetaTable, -2);
    V<void>(PushBool, V<bool>(GetMetaTable, -1)); V<void>(GetField, -2, "tag");
    V<void>(PushNumber, 1.0); V<void>(PushBool, V<bool>(GetMetaTable, -1));
}
static void CaseVector(lua_State*)
{
    float v[3] = { 1.5f, -2.0f, 3.25f }, a[3] = { 10.0f, 20.0f, 30.0f };
    V<void>(PushVector, v); V<void>(PushAngle, a);
    auto gv = V<const float*>(GetVector, -2); auto ga = V<const float*>(GetAngle, -1);
    for (int i = 0; i < 3; i++) { V<void>(PushNumber, (double)gv[i]); V<void>(PushNumber, (double)ga[i]); }
    V<void>(PushNumber, (double)V<int>(GetType, 1)); V<void>(PushNumber, (double)V<int>(GetType, 2));
}
static void CaseLua(lua_State* L)
{
    Load(L, "local p = newproxy(true) local m = getmetatable(p) m.__index = function() return 'idx' end "
            "local q = newproxy(p) "
            "local co = coroutine.create(function(x) coroutine.yield(x + 1) return 'done' end) "
            "local a, b = coroutine.resume(co, 1) local c, d = coroutine.resume(co) "
            "return type(p), p.anything, getmetatable(q) == m, newproxy() ~= nil, b, d, coroutine.status(co), "
            "select(2, pcall(newproxy, {}))");
    V<void>(Call, 0, -1);
    V<void>(PushBool, g_if.L == L);   // SetState(parent) after the coroutine was created
    Load(L, "local t = setmetatable({}, {__index = function(t, k) return k end}) "
            "local s = 0 for i = 1, 200 do for k, v in pairs({a = i, b = i}) do s = s + v end end "
            "return t.z, s, string.format('%q|%5.1f', 'a\\0b', 2.25), tostring(1/0), #('x'):rep(300), "
            "string.gfind == string.gmatch, math.mod == math.fmod, type(io), type(os.execute), type(require)");
    V<void>(Call, 0, -1);
}

// A finalizer that is a GMod binding: its prologue reads the ILuaBase* at L+0x78 and calls
// SetState(L), as every lua_CFunction in client.dll/server.dll does (the in-game crash of the
// first new-VM test: LuaJIT 2.1 runs __gc on its own VM thread, whose +0x78 was null).
static int g_gcRuns, g_gcNoBase;
static int GcBinding(lua_State* L)
{
    auto lb = *reinterpret_cast<Iface**>(reinterpret_cast<char*>(L) + 0x78);
    g_gcRuns++;
    if (!lb) { g_gcNoBase++; return 0; }
    reinterpret_cast<void (*)(Iface*, lua_State*)>(lb->vtbl[SetState])(lb, L);
    return 0;
}
static void CaseGcBinding(lua_State* L)
{
    g_gcRuns = g_gcNoBase = 0;
    V<void>(CreateTable); V<void>(PushCFunction, &GcBinding); V<void>(SetField, -2, "__gc");
    for (int i = 0; i < 3; i++) { V<void*>(NewUserdata, 16u); V<void>(Push, 1); V<void>(SetMetaTable, -2); V<void>(Pop, 1); }
    Load(L, "collectgarbage() collectgarbage()");
    V<void>(Call, 0, 0);
    V<void>(PushNumber, (double)g_gcRuns); V<void>(PushNumber, (double)g_gcNoBase);
    V<void>(PushBool, g_if.L == L);   // the interface is back on the thread that ran the GC
    // the same from a coroutine: the finalizers run while it is the running thread
    for (int i = 0; i < 2; i++) { V<void*>(NewUserdata, 16u); V<void>(Push, 1); V<void>(SetMetaTable, -2); V<void>(Pop, 1); }
    Load(L, "local co = coroutine.create(function() collectgarbage() collectgarbage() return 1 end) "
            "local ok, v = coroutine.resume(co) return ok, v");
    V<void>(Call, 0, 2);
    V<void>(PushNumber, (double)g_gcRuns); V<void>(PushNumber, (double)g_gcNoBase);
}

struct Case { const char* name; void (*fn)(lua_State*); };
static const Case Cases[] = {
    { "stack", CaseStack }, { "table", CaseTable }, { "next", CaseNext }, { "insert/remove/equal", CaseMove },
    { "rawget/rawset", CaseRaw }, { "getters", CaseGetters }, { "types", CaseTypes }, { "references", CaseRefs },
    { "PushSpecial", CaseSpecial }, { "CheckNumber error", CaseCheckNumber }, { "CheckString error", CaseCheckString },
    { "CheckString/Number", CaseCheckOk }, { "ThrowError", CaseThrow }, { "ArgError", CaseArgError },
    { "CheckType error", CaseCheckType }, { "Call/PCall", CaseCalls }, { "metatable types", CaseMeta },
    { "Set/GetMetaTable", CaseMetaTable }, { "Vector/Angle", CaseVector }, { "Lua: newproxy, coroutines, libs", CaseLua },
    { "__gc in a GMod binding", CaseGcBinding },

};

// Differences that are intended: the case, and why.
static const struct { const char* name; const char* why; } Known[] = {
    { "PushSpecial", "the registry holds _VMEVENTS, where LuaJIT 2.1 reports errors in __gc (GMod's VM rethrew them)" },
};
static const char* KnownWhy(const char* name)
{
    for (auto& k : Known) if (!strcmp(name, k.name)) return k.why;
    return nullptr;
}

static int Thunk(lua_State* L)
{
    auto c = reinterpret_cast<const Case*>(g_api.touserdata(L, lua_upvalueindex(1)));
    c->fn(L);
    return g_api.gettop(L);
}

static void Describe(lua_State* L, int i, std::string& out)
{
    char b[96];
    switch (g_api.type(L, i))
    {
    case LUA_TNIL: out += "nil"; break;
    case LUA_TBOOLEAN: out += g_api.toboolean(L, i) ? "true" : "false"; break;
    case LUA_TNUMBER: snprintf(b, sizeof b, "%.14g", g_api.tonumber(L, i)); out += b; break;
    case LUA_TSTRING:
    {
        size_t n; const char* s = g_api.tolstring(L, i, &n);
        out += '"';
        for (size_t k = 0; k < n; k++) if (s[k] >= 32 && s[k] < 127) out += s[k]; else { snprintf(b, sizeof b, "\\%d", (unsigned char)s[k]); out += b; }
        out += '"';
        break;
    }
    case LUA_TTABLE:
    {
        int n = 0;
        g_api.pushnil(L);
        while (g_api.next(L, i < 0 ? i - 1 : i)) { n++; g_api.settop(L, -2); }
        snprintf(b, sizeof b, "table(%d pairs, len %zu)", n, g_api.objlen(L, i)); out += b;
        break;
    }
    case LUA_TUSERDATA:
    {
        snprintf(b, sizeof b, "userdata(len %zu", g_api.objlen(L, i)); out += b;
        if (g_api.getmetatable(L, i))
        {
            g_api.getfield(L, -1, "MetaName");
            out += ", meta "; if (g_api.type(L, -1) == LUA_TSTRING) out += g_api.tolstring(L, -1, nullptr); else out += "(unnamed)";
            g_api.settop(L, -3);
        }
        out += ')';
        break;
    }
    default: out += lua_typename(nullptr, g_api.type(L, i));
    }
}

// pcall of one case on a fresh state; a crash in GMod's code is caught and reported.
static int RunGuarded(lua_State* L, const Case* c)
{
    __try
    {
        g_api.pushlightuserdata(L, const_cast<Case*>(c));
        g_api.pushcclosure(L, Thunk, 1);
        return g_api.pcall(L, 0, LUA_MULTRET, 0);
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
    {
        return -1;
    }
}

static std::string RunCase(const Case& c)
{
    if (g_trace) printf("[slots %s] ", c.name);
    lua_State* L = g_api.newstate();
    g_api.openlibs(L);
    memset(g_if.rest, 0, sizeof g_if.rest);
    g_if.L = L;
    *reinterpret_cast<Iface**>(reinterpret_cast<char*>(L) + 0x78) = &g_if;   // GMod's ILuaBase* in the state
    int r = RunGuarded(L, &c);
    if (r < 0) return "crash in GMod's code";   // state left as it is
    std::string out = r ? "error: " : "";
    int n = g_api.gettop(L);
    for (int i = 1; i <= n; i++) { if (i > 1) out += ", "; Describe(L, i, out); }
    if (!n) out += "(nothing)";
    g_api.close(L);
    return out;
}

static std::vector<std::string> RunAll()
{
    std::vector<std::string> r;
    for (const Case& c : Cases) r.push_back(RunCase(c));
    return r;
}

// Returns the number of failures.
static int Test(HMODULE stock, bool verbose)
{
    int bad = 0;
    auto expect = [&](bool ok, const char* what) { if (!ok) { printf("  FAIL: vm swap: %s\n", what); bad++; } };
    g_if.vtbl = reinterpret_cast<void**>(reinterpret_cast<char*>(stock) + 0x8D8C8);
    if (!LoadApi(stock)) { printf("  FAIL: vm swap: exports missing\n"); return 1; }
    char why[160];

    expect(!luavm::Mismatch(stock, why, sizeof why), why);
    std::vector<std::string> before = RunAll();

    // refusals: GMod has a state; a site with other bytes
    auto ifaces = reinterpret_cast<void**>(reinterpret_cast<char*>(stock) + luavm::SharedRva + luavm::SharedIfaces);
    void* saved = ifaces[2]; ifaces[2] = &g_if;
    expect(!luavm::Install(stock, why, sizeof why) && strstr(why, "Lua state"), "refuses while GMod has a Lua state");
    ifaces[2] = saved;
    auto site = reinterpret_cast<unsigned char*>(stock) + luavm::Sites[7].rva;
    DWORD old; VirtualProtect(site, 16, PAGE_EXECUTE_READWRITE, &old);
    unsigned char keep = site[3]; site[3] ^= 0xFF;
    expect(!luavm::Install(stock, why, sizeof why) && strstr(why, "other bytes"), "refuses a site with other bytes");
    site[3] = keep; VirtualProtect(site, 16, old, &old);
    expect(!luavm::g_on, "nothing changed after a refusal");

    expect(luavm::Install(stock, why, sizeof why), why);
    printf("vm swap: %s\n", why);
    std::vector<std::string> after = RunAll();
    lua_State* probe = g_api.newstate();
    g_api.openlibs(probe);
    Load(probe, "return jit.version");
    g_api.pcall(probe, 0, 1, 0);
    const char* ver = g_api.tolstring(probe, -1, nullptr);
    expect(ver && !strcmp(ver, LUAJIT_VERSION), "lua_shared's luaL_newstate makes a new-VM state");
    printf("vm swap: lua_shared's exports now run %s\n", ver ? ver : "?");
    g_api.close(probe);

    expect(luavm::Remove(why, sizeof why), why);
    expect(!luavm::Mismatch(stock, why, sizeof why), "stock bytes back after Remove");
    std::vector<std::string> restored = RunAll();

    int diff = 0;
    for (size_t i = 0; i < before.size(); i++)
    {
        bool same = before[i] == after[i], back = before[i] == restored[i];
        const char* why = same ? nullptr : KnownWhy(Cases[i].name);
        if (!same && !why) diff++;
        if (!back) bad++;
        if (!same || !back || verbose)
        {
            printf("%s slots: %s\n   stock: %s\n   new:   %s\n", same ? "same" : why ? "KNOWN" : "DIFF", Cases[i].name, before[i].c_str(), after[i].c_str());
            if (why) printf("   (%s)\n", why);
            if (!back) printf("   restored stock differs: %s\n", restored[i].c_str());
        }
    }
    printf("vm swap: %d of %zu GMod interface cases differ\n", diff, before.size());
    return bad + diff;
}
}
