// Outside-the-game test for the GC timing thunks: loads GMod's lua_shared.dll, runs a
// GC-heavy script unpatched, patches the GC call sites through perpscope-ingame.dll,
// runs it again, and checks both runs produce the same results.
//
//   selftest.exe <dir with perpscope-ingame.dll and perpscope-gc-sites.txt>

#include <windows.h>
#include <cstdio>
#include <string>

struct lua_State;
static lua_State* (*p_newstate)();
static void (*p_openlibs)(lua_State*);
static int (*p_loadbuffer)(lua_State*, const char*, size_t, const char*);
static int (*p_pcall)(lua_State*, int, int, int);
static const char* (*p_tolstring)(lua_State*, int, size_t*);
static void (*p_settop)(lua_State*, int);
static void (*p_close)(lua_State*);

static const char* Script = R"LUA(
local acc = 0
local weak = setmetatable({}, { __mode = "k" })
local keep = {}
for round = 1, 60 do
  local t = {}
  for i = 1, 20000 do
    local s = "k" .. i .. ":" .. round
    t[i] = { s, i * 2, function() return i end }
    if i % 7 == 0 then weak[t[i]] = s end
    if i % 97 == 0 then keep[#keep + 1] = t[i] end
  end
  for i = 1, #t, 13 do acc = acc + t[i][2] + t[i][3]() + #t[i][1] end
  if round % 10 == 0 then collectgarbage("collect") else collectgarbage("step", 200) end
  if #keep > 3000 then keep = {} end
end
local n = 0 for _ in pairs(weak) do n = n + 1 end
return tostring(acc) .. " keep=" .. #keep .. " kb=" .. math.floor(collectgarbage("count"))
)LUA";

// Userdata relink: plain proxies (shared metatable, no __gc) get moved off the udata
// list; proxies with __gc are whitelisted too but must stay (the nomm gate) and every
// one of them must still be finalized.
static const char* RelinkScript = R"LUA(
local relink = perpscope_native_setup ~= nil
-- metatables made the way GMod makes them (luaL_newmetatable_type: registry[name]); the
-- native setup must relink Vector (no __gc) and leave Angle (given a __gc here) alone
if relink and perpscope_native_setup() ~= "not ready" then error("setup ran without a Vector metatable") end
local pmt = mkmeta("Vector")
pmt.__index = function(u, k) return 2 end
local fmt = mkmeta("Angle")
local finals = 0
fmt.__gc = function() finals = finals + 1 end
if relink then
  local r = perpscope_native_setup()
  if r ~= "ok" then error("native setup: " .. tostring(r)) end
  if collectgarbage("setpause", 200) ~= 200 then error("gc pause not set") end
  for k in pairs(_G) do if type(k) == "string" and k:find("^gThruster") then error("global added: " .. k) end end
end
local acc, keep, created = 0, {}, 0
for round = 1, 40 do
  for i = 1, 20000 do
    local p = mkud(pmt); acc = acc + p.x
    if i % 10 == 0 then
      local f = mkud(fmt); created = created + 1
      if i % 1000 == 0 then keep[#keep + 1] = f end
    end
    if i % 500 == 0 then keep[#keep + 1] = p end
    if relink and i % 2000 == 0 then perpscope_gc_pass() end
  end
  if round % 8 == 0 then collectgarbage("collect") else collectgarbage("step", 300) end
  if #keep > 500 then keep = {} end
end
for _, p in ipairs(keep) do if getmetatable(p) == pmt then acc = acc + p.y end end
keep = nil
collectgarbage("collect"); collectgarbage("collect")
return tostring(acc) .. " created=" .. created .. " finals=" .. finals ..
  (finals == created and " (all finalized)" or " (FINALIZERS MISSING)") .. " kb=" .. math.floor(collectgarbage("count"))
)LUA";

static int (*p_register)(lua_State*);
static void* (*p_newuserdata)(lua_State*, size_t);
static void (*p_pushvalue)(lua_State*, int);
static int (*p_setmetatable)(lua_State*, int);
static void (*p_pushcclosure)(lua_State*, int (*)(lua_State*), int);
static void (*p_setfield)(lua_State*, int, const char*);

// mkud(mt): a 12-byte userdata (like GMod's Vector) with metatable mt
static int MkUd(lua_State* L)
{
    float* v = static_cast<float*>(p_newuserdata(L, 12));
    v[0] = v[1] = v[2] = 1.0f;
    p_pushvalue(L, 1);
    p_setmetatable(L, -2);
    return 1;
}

static void (*p_newmetatable_type)(lua_State*, const char*, int);

// mkmeta(name): GMod's way of creating a type's metatable (stored in the registry by name)
static int MkMeta(lua_State* L)
{
    const char* name = p_tolstring(L, 1, nullptr);
    p_newmetatable_type(L, name, 100);
    return 1;
}

static int (*p_testPcall)(lua_State*, int);

static std::string Run(const char* script = Script, bool reg = false, bool hookTasks = false)
{
    lua_State* L = p_newstate();
    p_openlibs(L);
    if (hookTasks && p_testPcall(L, 1) < 0) return "ERROR pcall hook";
    p_pushcclosure(L, MkUd, 0); p_setfield(L, -10002, "mkud");
    p_pushcclosure(L, MkMeta, 0); p_setfield(L, -10002, "mkmeta");
    if (reg) p_register(L);
    std::string out;
    if (p_loadbuffer(L, script, strlen(script), "=selftest") != 0 || p_pcall(L, 0, 1, 0) != 0)
        out = std::string("ERROR ") + (p_tolstring(L, -1, nullptr) ? p_tolstring(L, -1, nullptr) : "?");
    else
        out = p_tolstring(L, -1, nullptr);
    if (hookTasks) p_testPcall(nullptr, 0);
    p_close(L);
    return out;
}

template <class T> static bool Get(HMODULE m, const char* n, T& f)
{
    f = reinterpret_cast<T>(GetProcAddress(m, n));
    if (!f) printf("missing %s\n", n);
    return f != nullptr;
}

int wmain(int argc, wchar_t** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) { printf("usage: selftest <module dir>\n"); return 2; }
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    HMODULE lua = LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\lua_shared.dll");
    if (!lua) { printf("lua_shared load failed %lu\n", GetLastError()); return 2; }
    bool ok = Get(lua, "luaL_newstate", p_newstate) & Get(lua, "luaL_openlibs", p_openlibs) &
              Get(lua, "luaL_loadbuffer", p_loadbuffer) & Get(lua, "lua_pcall", p_pcall) &
              Get(lua, "lua_tolstring", p_tolstring) & Get(lua, "lua_settop", p_settop) & Get(lua, "lua_close", p_close) &
              Get(lua, "lua_newuserdata", p_newuserdata) & Get(lua, "lua_pushvalue", p_pushvalue) &
              Get(lua, "lua_setmetatable", p_setmetatable) & Get(lua, "lua_pushcclosure", p_pushcclosure) &
              Get(lua, "lua_setfield", p_setfield) & Get(lua, "luaL_newmetatable_type", p_newmetatable_type);
    if (!ok) return 2;

    std::string before = Run();
    printf("unpatched: %s\n", before.c_str());
    std::string relBefore = Run(RelinkScript);
    printf("relink off: %s\n", relBefore.c_str());

    std::wstring dll = std::wstring(argv[1]) + L"\\perpscope-ingame.dll";
    HMODULE mod = LoadLibraryW(dll.c_str());
    if (!mod) { printf("module load failed %lu\n", GetLastError()); return 2; }
    auto selftest = reinterpret_cast<int (*)(lua_State*, int)>(GetProcAddress(mod, "PerpScopeSelfTest"));
    auto report = reinterpret_cast<void (*)()>(GetProcAddress(mod, "PerpScopeSelfTestReport"));
    lua_State* probe = p_newstate();
    int n = selftest(probe, 0);
    printf("patched %d sites\n", n);

    std::string after = Run();
    printf("patched:   %s\n", after.c_str());
    p_register = reinterpret_cast<int (*)(lua_State*)>(GetProcAddress(mod, "PerpScopeRegister"));
    auto relinked = reinterpret_cast<unsigned long long (*)()>(GetProcAddress(mod, "PerpScopeRelinked"));
    std::string relAfter = Run(RelinkScript, true);
    unsigned long long moved = relinked();
    printf("relink on:  %s  (%llu userdata moved)\n", relAfter.c_str(), moved);
    report();
    selftest(nullptr, 1);
    // lua_pcall entry hook: queued work must run on the calling thread, results unchanged
    p_testPcall = reinterpret_cast<int (*)(lua_State*, int)>(GetProcAddress(mod, "PerpScopeSelfTestPcall"));
    auto stats = reinterpret_cast<long long (*)(long long*)>(GetProcAddress(mod, "PerpScopePcallStats"));
    std::string hooked = Run(Script, false, true);
    long long taskRuns = 0, calls = stats(&taskRuns);
    printf("pcall hook: %s  (%lld lua_pcall calls seen, %lld task runs)\n", hooked.c_str(), calls, taskRuns);
    bool pcallOk = hooked == before && taskRuns >= 1;
    std::string again = Run();
    printf("restored:  %s\n", again.c_str());

    auto cut = [](const std::string& x) { return x.substr(0, x.find(" kb=")); };
    auto kb = [](const std::string& x) { auto i = x.find(" kb="); return i == std::string::npos ? -1 : atoi(x.c_str() + i + 4); };
    bool relinkOk = cut(relBefore) == cut(relAfter) && kb(relAfter) <= kb(relBefore) + 16 && relAfter.find("(all finalized)") != std::string::npos && moved > 0;
    printf("relink: %s\n", relinkOk ? "same results, finalizers intact" : "MISMATCH");
    bool same = before == after && after == again && before.rfind("ERROR", 0) != 0 && relinkOk && pcallOk;
    printf("pcall hook: %s\n", pcallOk ? "same results, work ran on the game thread" : "FAILED");

    // large-block allocator: install into this process's tier0, then the same script must
    // still give the same result and blocks of every kind must round-trip. Last, because
    // it cannot be removed.
    auto bigInstall = reinterpret_cast<const char* (*)()>(GetProcAddress(mod, "PerpScopeSelfTestBigAlloc"));
    const char* why = bigInstall();
    bool bigOk = !why;
    if (why) printf("large-block allocator: not installed: %s\n", why);
    else
    {
        auto mem = *reinterpret_cast<void***>(GetProcAddress(GetModuleHandleW(L"tier0.dll"), "g_pMemAlloc"));
        auto vt = *reinterpret_cast<void***>(mem);
        auto alloc = reinterpret_cast<void* (*)(void*, size_t)>(vt[0]);
        auto realloc_ = reinterpret_cast<void* (*)(void*, void*, size_t)>(vt[2]);
        auto free_ = reinterpret_cast<void (*)(void*, void*)>(vt[4]);
        auto size = reinterpret_cast<size_t (*)(void*, void*)>(vt[8]);
        for (size_t sz : { size_t(64), size_t(3000), size_t(100000), size_t(3u << 20), size_t(9u << 20) })
        {
            auto p = static_cast<unsigned char*>(alloc(mem, sz));
            bigOk = bigOk && p && size(mem, p) >= sz;
            if (!p) break;
            memset(p, 0x5A, sz);
            p = static_cast<unsigned char*>(realloc_(mem, p, sz * 2));
            bigOk = bigOk && p && p[0] == 0x5A && p[sz - 1] == 0x5A;
            free_(mem, p);
        }
        bigOk = bigOk && bigInstall() != nullptr;   // a second install must refuse
        std::string withBig = Run();
        std::string relBig = Run(RelinkScript, true);
        bigOk = bigOk && withBig == before && cut(relBig) == cut(relAfter);
        printf("large-block allocator: %s\n", bigOk ? "installed, same results" : "FAILED");
    }
    printf(same && bigOk ? "PASS\n" : "FAIL\n");
    return same && bigOk && n > 0 ? 0 : 1;
}
