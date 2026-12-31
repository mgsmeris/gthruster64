#include <limits>
// Outside-the-game test for the GC timing thunks: loads GMod's lua_shared.dll, runs a
// GC-heavy script unpatched, patches the GC call sites through gthruster64-ingame.dll,
// runs it again, and checks both runs produce the same results.
//
//   selftest.exe <dir with gthruster64-ingame.dll and gthruster64-gc-sites.txt>

#include <windows.h>
#include <cstdio>
#include <share.h>
#include <string>
#include <thread>
#include <atomic>
#include <vector>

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
local relink = gthruster64_native_setup ~= nil
-- metatables made the way GMod makes them (luaL_newmetatable_type: registry[name]); the
-- native setup must relink Vector (no __gc) and leave Angle (given a __gc here) alone
if relink and gthruster64_native_setup() ~= "not ready" then error("setup ran without a Vector metatable") end
local pmt = mkmeta("Vector")
pmt.__index = function(u, k) return 2 end
local fmt = mkmeta("Angle")
local finals = 0
fmt.__gc = function() finals = finals + 1 end
if relink then
  local r = gthruster64_native_setup()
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
    if relink and i % 2000 == 0 then gthruster64_gc_pass() end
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
// Parts left out because what they need is not on every PC that has the game (a map pack a server sent, a CPU feature). Each
// says so in its own line, their number is given at the end of the run, and they do not fail it; a missing game does
// (lua_shared.dll, at the start).
static int g_optionalSkips;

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

// ---- lookup cache: its answers against the real file system, on a temporary tree -----------
#include "lookupcache.h"
static bool OnDisk(const std::string& p) { return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
static void Touch(const std::string& p) { HANDLE h = CreateFileA(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr); if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }

static bool TestLookupCache()
{
    char tmp[MAX_PATH];
    GetTempPathA(MAX_PATH, tmp);
    char longTmp[MAX_PATH];
    if (!GetLongPathNameA(tmp, longTmp, MAX_PATH)) return false;
    std::string root = std::string(longTmp) + "gthruster_lookup_test";
    auto mk = [&](const char* rel) { CreateDirectoryA((root + rel).c_str(), nullptr); };
    mk(""); mk("\\game"); mk("\\game\\materials"); mk("\\game\\materials\\Models"); mk("\\game\\addons"); mk("\\game\\addons\\a1");
    mk("\\game\\addons\\a1\\materials"); mk("\\game\\data"); mk("\\game\\models");
    Touch(root + "\\game\\materials\\Models\\Wood.vtf"); Touch(root + "\\game\\materials\\a.vmt"); Touch(root + "\\game\\data\\x.txt");
    lookupcache::SetRoot(root.c_str());
    int bad = 0;
    auto check = [&](const char* rel, int expectAbsent)   // -1: only require "never wrong"
    {
        std::string p = root + rel;
        bool absent = lookupcache::Absent(p.c_str());
        if (absent && OnDisk(p)) { bad++; printf("lookup cache: WRONG, says absent but exists: %s\n", rel); }
        if (expectAbsent >= 0 && absent != (expectAbsent != 0)) { bad++; printf("lookup cache: %s: absent=%d expected %d\n", rel, absent, expectAbsent); }
    };
    check("\\game\\materials\\a.vmt", 0);
    check("\\game\\materials\\A.VMT", 0);
    check("\\game/materials/models/wood.vtf", 0);
    check("\\game\\materials\\b.vmt", 1);
    check("\\game\\materials\\models\\stone.vtf", 1);
    check("\\game\\materials\\zdir\\deep\\x.vtf", 1);
    check("\\game\\addons\\a1\\models\\props\\c.mdl", 1);
    check("\\game\\addons\\a2\\materials\\x.vmt", 1);
    check("\\game\\data\\missing.txt", 0);                 // volatile folder: never answered
    check("\\game\\materials\\..\\materials\\b.vmt", 0);     // unusual path: never answered
    check("\\game\\materials\\b~1.vmt", 0);
    check("\\game\\materials\\", 0);
    if (lookupcache::Absent("C:\\somewhere\\else\\x.vtf")) { bad++; printf("lookup cache: answered outside the root\n"); }
    // a file the game creates must be visible at once (a write-mode open forgets the folders)
    lookupcache::Forget((root + "\\game\\addons\\a2\\materials\\x.vmt").c_str());
    mk("\\game\\addons\\a2"); mk("\\game\\addons\\a2\\materials"); Touch(root + "\\game\\addons\\a2\\materials\\x.vmt");
    check("\\game\\addons\\a2\\materials\\x.vmt", 0);
    check("\\game\\addons\\a2\\materials\\y.vmt", 1);
    // a file created behind our back may stay invisible only until the listing expires
    Touch(root + "\\game\\materials\\late.vmt");
    bool stale = lookupcache::Absent((root + "\\game\\materials\\late.vmt").c_str());
    // ...unless the game renamed something or made a folder: that drops every listing
    lookupcache::ForgetAll();
    if (stale && lookupcache::Absent((root + "\\game\\materials\\late.vmt").c_str())) { printf("  still absent after ForgetAll\n"); bad++; }
    // random probes: the cache must never call an existing path absent
    uint32_t s = 77;
    const char* parts[] = { "game", "materials", "models", "addons", "a1", "a2", "a.vmt", "wood.vtf", "x.vmt", "zope", "data" };
    for (int i = 0; i < 20000; i++)
    {
        std::string rel;
        s = s * 1664525 + 1013904223;
        int depth = 1 + (s >> 8) % 5;
        for (int d = 0; d < depth; d++) { s = s * 1664525 + 1013904223; rel += "\\"; rel += parts[(s >> 8) % 11]; }
        check(rel.c_str(), -1);
    }
    printf("lookup cache: %s (%llu asked, %llu answered absent, %llu listings; unseen new file %s)\n", bad ? "FAILED" : "never wrong",
        (unsigned long long)lookupcache::g_asked, (unsigned long long)lookupcache::g_absent, (unsigned long long)lookupcache::g_listings,
        stale ? "hidden until the listing expires" : "seen");
    std::string del = "cmd /c rmdir /s /q \"" + root + "\"";
    system(del.c_str());
    return bad == 0;
}

// ---- texture tracking (texstream.h) against stand-in texture objects -----------------------
#include "texstream.h"
namespace faketex
{
struct Tex { void** vt; unsigned char pad[0x80]; int downloads; };
static int& Refs(void* t) { return texstream::Field<int>(t, 0x20); }
static void AddRef(void* t) { Refs(t)++; }
static void Release(void* t) { Refs(t)--; }
static void Download(void* t, void*, int)
{
    static_cast<Tex*>(t)->downloads++;
    texstream::HookMipSkip(t, false, nullptr);                                  // what a real load does
    texstream::Field<unsigned short>(t, 0x40) = texstream::Field<unsigned short>(t, texstream::OffLimit);
}
static void Bind(void*, int, int, int) {}
static int MipSkip(void*, bool, void*) { return 0; }
static void* g_vt[31];
static Tex* Make(unsigned short w, unsigned short h, unsigned flags)
{
    Tex* t = new Tex();
    g_vt[10] = reinterpret_cast<void*>(&AddRef); g_vt[11] = reinterpret_cast<void*>(&Release);
    g_vt[13] = reinterpret_cast<void*>(&Download); g_vt[30] = reinterpret_cast<void*>(&Bind);
    t->vt = g_vt;
    texstream::Field<unsigned>(t, texstream::OffFlags) = flags;
    texstream::Field<unsigned short>(t, texstream::OffWidth) = w;
    texstream::Field<unsigned short>(t, texstream::OffHeight) = h;
    texstream::Field<unsigned short>(t, texstream::OffDepth) = 1;
    texstream::Field<unsigned short>(t, texstream::OffFrames) = 1;
    Refs(t) = 1;                                                                // the material's reference
    return t;
}
static uint64_t g_clock;
static uint64_t Now() { return g_clock++; }
}

static bool TestTexStream()
{
    using namespace faketex;
    using texstream::Field;
    int bad = 0;
    auto expect = [&](bool ok, const char* what) { if (!ok) { bad++; printf("textures: FAILED: %s\n", what); } };
    texstream::g_origMipSkip = &MipSkip;
    texstream::g_origBind = &Bind;
    auto limit = [](Tex* t) { return Field<unsigned short>(t, texstream::OffLimit); };

    Tex* big = Make(1024, 1024, 0), * tiny = Make(64, 64, 0), * nomip = Make(1024, 1024, texstream::FlagNoMip), * cube = Make(512, 512, texstream::FlagEnvMap);
    for (Tex* t : { big, tiny, nomip, cube }) Download(t, nullptr, 0);
    expect(limit(big) == texstream::g_lowLimit && Refs(big) == 2, "a large plain texture starts small and is referenced");
    expect(limit(tiny) == 0 && limit(nomip) == 0 && limit(cube) == 0, "small, mip-less and cube textures are left alone");
    expect(Refs(tiny) == 1 && Refs(nomip) == 1, "untouched textures get no reference");

    expect(texstream::Promote(1000, Now) == 0 && big->downloads == 1, "nothing is reloaded before it is drawn");
    texstream::HookBind(big, 0, 0, 0); texstream::HookBind(big, 1, 0, 0); texstream::HookBind(tiny, 0, 0, 0);
    expect(texstream::g_wanted == 1, "drawing a small texture asks for it once");
    expect(texstream::Promote(1000, Now) == 1 && big->downloads == 2 && limit(big) == 0 && Refs(big) == 1, "it is reloaded at full size and the reference returned");
    texstream::HookBind(big, 0, 0, 0);
    expect(texstream::Promote(1000, Now) == 0 && big->downloads == 2, "a full-size texture is not reloaded again");

    // a reload by the engine (limit already lifted) must not make it small again while drawn... it may be limited anew:
    Download(big, nullptr, 0);
    expect(limit(big) == texstream::g_lowLimit && Refs(big) == 2, "an engine reload starts small again with one reference");
    texstream::HookBind(big, 0, 0, 0);
    expect(texstream::Promote(1000, Now) == 1 && Refs(big) == 1 && limit(big) == 0, "and is brought back when drawn");

    // unused: only our reference is left
    Tex* idle = Make(2048, 2048, 0);
    Download(idle, nullptr, 0);
    Refs(idle)--;                                                               // its material went away
    texstream::Sweep();
    expect(Refs(idle) == 0 && limit(idle) == texstream::g_lowLimit, "a texture nothing uses gives its reference back");
    Refs(idle)++;                                                               // used again by a new material, still small
    texstream::HookBind(idle, 0, 0, 0);
    expect(Refs(idle) == 2, "drawing an untracked small texture takes a reference at once");
    expect(texstream::Promote(1000, Now) == 1 && limit(idle) == 0 && Refs(idle) == 1, "and it is brought to full size");

    // budget: many wanted, a budget that is spent after one
    Tex* many[40];
    for (Tex*& t : many) { t = Make(1024, 1024, 0); Download(t, nullptr, 0); texstream::HookBind(t, 0, 0, 0); }
    int first = texstream::Promote(1, Now), total = first;
    for (int i = 0; i < 100 && texstream::g_wanted > 0; i++) total += texstream::Promote(1, Now);
    expect(first >= 1 && first < 40 && total == 40, "the per-frame budget spreads reloads over frames");
    int refs = 0; for (Tex* t : many) refs += Refs(t);
    expect(refs == 40, "every reference is returned");

    // removal gives back what is still held
    Tex* held = Make(512, 512, 0);
    Download(held, nullptr, 0);
    texstream::ReleaseAll();
    expect(Refs(held) == 1, "removing the hooks returns held references");
    printf("textures: %s\n", bad ? "FAILED" : "tracking, promotion, budget and references correct");
    return bad == 0;
}

#include "meshstage.h"
// A stand-in for the engine's static mesh: its lock hands out a buffer it owns, laid out
// like the game's vertex descriptor, and its unlock records what it was given.
namespace fakemesh
{
struct Mesh
{
    void** vt;
    unsigned char gpu[64 * 32];
    unsigned char dummy[64];
    int stride = 32, normalSize = 32;
    int compression = 0, userOffset = -1;                              // user data: -1 absent
    int unlocks = 0;
    bool pointersRestored = false;
};
static uint64_t Lock(void* m, int verts, int, void* desc, uint64_t)
{
    Mesh* me = static_cast<Mesh*>(m);
    memset(desc, 0, 0x100);
    using namespace meshstage;
    *reinterpret_cast<int*>(static_cast<char*>(desc) + OffVertexSize) = me->stride;
    for (int i = 0; i < Components; i++) PtrOf(desc, i) = me->dummy;
    SizeOf(desc, 0) = me->stride; PtrOf(desc, 0) = me->gpu;           // position
    SizeOf(desc, 3) = me->normalSize; PtrOf(desc, 3) = me->gpu + 12;  // normal
    SizeOf(desc, 6) = me->stride; PtrOf(desc, 6) = me->gpu + 24;      // texture coordinate 0
    *reinterpret_cast<int*>(static_cast<char*>(desc) + OffCompression) = me->compression;
    if (me->userOffset >= 0) { SizeOf(desc, UserData) = me->stride; PtrOf(desc, UserData) = me->gpu + me->userOffset; }
    memset(me->gpu, 0xEE, sizeof me->gpu);                             // what the driver happens to hold
    (void)verts;
    return 0;
}
static uint64_t Unlock(void* m, int, int, void* desc, uint64_t)
{
    Mesh* me = static_cast<Mesh*>(m);
    me->unlocks++;
    me->pointersRestored = meshstage::PtrOf(desc, 0) == me->gpu && meshstage::PtrOf(desc, 3) == me->gpu + 12 &&
                           meshstage::PtrOf(desc, 1) == me->dummy;
    return 0;
}
static void* g_vt[32];
// the engine's fill: one position, normal and texture coordinate per vertex, through the descriptor
static void Fill(void* desc, int verts)
{
    using namespace meshstage;
    int stride = SizeOf(desc, 0);
    for (int v = 0; v < verts; v++)
    {
        float* pos = reinterpret_cast<float*>(PtrOf(desc, 0) + v * stride);
        pos[0] = float(v); pos[1] = float(v * 2); pos[2] = float(v * 3);
        *reinterpret_cast<unsigned*>(PtrOf(desc, 3) + v * stride) = 0xA0000000u | v;
        float* uv = reinterpret_cast<float*>(PtrOf(desc, 6) + v * stride);
        uv[0] = 0.5f; uv[1] = float(v) / 64;
    }
}
}

static bool TestMeshStage()
{
    using namespace fakemesh;
    int bad = 0;
    auto expect = [&](bool ok, const char* what) { if (!ok) { bad++; printf("model meshes: FAILED: %s\n", what); } };
    g_vt[meshstage::SlotLock] = reinterpret_cast<void*>(&Lock);
    g_vt[meshstage::SlotUnlock] = reinterpret_cast<void*>(&Unlock);
    alignas(16) unsigned char desc[0x100];

    // reference: the stock fill straight into the buffer
    Mesh stock; stock.vt = g_vt;
    Lock(&stock, 64, 0, desc, 0); Fill(desc, 64);
    unsigned char expected[sizeof stock.gpu]; memcpy(expected, stock.gpu, sizeof expected);

    Mesh m; m.vt = g_vt;
    meshstage::HookLock(&m, 64, 0, desc, 0);
    expect(meshstage::PtrOf(desc, 0) != m.gpu, "the lock moves the vertex pointers out of the buffer");
    expect(meshstage::PtrOf(desc, 1) == m.dummy, "absent components keep their pointers");
    Fill(desc, 64);
    expect(m.gpu[0] == 0xEE, "nothing is written to the buffer during the fill");
    meshstage::HookUnlock(&m, 64, 0, desc, 0);
    expect(m.unlocks == 1 && m.pointersRestored, "the unlock sees the original pointers");
    // bytes no component covers (20..23 of each vertex) are not compared: the stage holds zero there
    bool same = true;
    for (int v = 0; v < 64; v++)
        for (int b = 0; b < 32; b++)
            if ((b < 16 || b >= 24) && m.gpu[v * 32 + b] != expected[v * 32 + b]) same = false;
    expect(same, "the filled vertices arrive in the buffer unchanged");

    // a layout that does not match is filled the stock way
    Mesh odd; odd.vt = g_vt; odd.normalSize = 16;
    uint64_t stockBefore = meshstage::g_stock.load(), sizeRejects = meshstage::g_reject[meshstage::RejSize].load();
    meshstage::HookLock(&odd, 64, 0, desc, 0);
    expect(meshstage::PtrOf(desc, 0) == odd.gpu && meshstage::g_stock.load() == stockBefore + 1, "an unexpected layout is left alone");
    expect(meshstage::g_reject[meshstage::RejSize].load() == sizeRejects + 1 && meshstage::g_sample[meshstage::RejSize].ready &&
           meshstage::g_sample[meshstage::RejSize].component == 3 && meshstage::g_sample[meshstage::RejSize].sizes[3] == 16,
           "the reject is counted under its reason and the descriptor is kept");
    Fill(desc, 64);
    meshstage::HookUnlock(&odd, 64, 0, desc, 0);
    expect(odd.unlocks == 1 && odd.pointersRestored && *reinterpret_cast<float*>(odd.gpu + 32) == 1.0f, "and still works");

    // compressed vertices: the user-data element points one past the vertex and is left alone
    Mesh packed; packed.vt = g_vt; packed.compression = 1; packed.userOffset = 32;
    uint64_t stagedBefore = meshstage::g_staged.load();
    meshstage::HookLock(&packed, 64, 0, desc, 0);
    expect(meshstage::g_staged.load() == stagedBefore + 1 && meshstage::PtrOf(desc, 0) != packed.gpu &&
           meshstage::PtrOf(desc, meshstage::UserData) == packed.gpu + 32, "compressed vertices are staged, user data keeps its pointer");
    Fill(desc, 64);
    meshstage::HookUnlock(&packed, 64, 0, desc, 0);
    expect(packed.unlocks == 1 && packed.pointersRestored && *reinterpret_cast<float*>(packed.gpu + 32) == 1.0f &&
           meshstage::PtrOf(desc, meshstage::UserData) == packed.gpu + 32, "and arrive in the buffer");
    for (auto [comp, off] : { std::pair{ 0, 32 }, std::pair{ 1, 40 }, std::pair{ 1, 36 } })
    {
        Mesh bad2; bad2.vt = g_vt; bad2.compression = comp; bad2.userOffset = off;
        uint64_t outside = meshstage::g_reject[meshstage::RejOutside].load();
        meshstage::HookLock(&bad2, 64, 0, desc, 0);
        expect(meshstage::PtrOf(desc, 0) == bad2.gpu && meshstage::g_reject[meshstage::RejOutside].load() == outside + 1,
               "user data outside the vertex is only accepted for compressed vertices, one vertex along");
        meshstage::HookUnlock(&bad2, 64, 0, desc, 0);
    }

    // a second staged mesh after the first reuses the stage buffer
    Mesh again; again.vt = g_vt;
    meshstage::HookLock(&again, 64, 0, desc, 0); Fill(desc, 64); meshstage::HookUnlock(&again, 64, 0, desc, 0);
    expect(memcmp(again.gpu, m.gpu, sizeof m.gpu) == 0, "a later mesh is staged the same way");
    printf("model meshes: %s\n", bad ? "FAILED" : "staged fill matches the stock fill, layout checks hold");
    return bad == 0;
}

#include "qms.h"
// The render thread gate reader against a stand-in module and material system laid out
// like the game's: it must find EndFrame and AllowThreading in the object's vtable,
// decode each gate, and read nothing from an object whose vtable lacks them.
namespace fakeqms
{
static bool g_deviceReady = true;
static bool CanDownload(void*) { return g_deviceReady; }
}
static bool TestQms()
{
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: render thread gates: %s\n", what); bad++; } };
    using namespace qms;
    auto ms = static_cast<unsigned char*>(VirtualAlloc(nullptr, RvaShaderApi + 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto sys = static_cast<unsigned char*>(VirtualAlloc(nullptr, OffDeferred + 0x100, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!ms || !sys) { printf("  FAIL: render thread gates: no memory\n"); return false; }
    static void* vt[256]; static void* apiVt[256]; static void* api = apiVt;
    vt[40] = ms + RvaAllowThreading; vt[45] = ms + RvaEndFrame;
    apiVt[0x580 / 8] = reinterpret_cast<void*>(&fakeqms::CanDownload);
    *reinterpret_cast<void***>(sys) = vt;
    *reinterpret_cast<int*>(sys + OffMode) = 0; *reinterpret_cast<int*>(sys + OffIdeal) = 2; *reinterpret_cast<int*>(sys + OffDeferred) = 3;
    sys[OffAllow] = 1; sys[OffForcedSingle] = 0; sys[OffUnavailable] = 1;
    static char var[0x80], gate[0x80];
    *reinterpret_cast<const char**>(var + 0x18) = "mat_queue_mode"; *reinterpret_cast<int*>(var + 0x58) = -1;
    *reinterpret_cast<const char**>(gate + 0x18) = "gmod_switch"; *reinterpret_cast<int*>(gate + 0x58) = 0;
    *reinterpret_cast<void**>(ms + RvaQueueModeVar) = var;
    *reinterpret_cast<void**>(ms + RvaGmodGateVar) = gate;
    *reinterpret_cast<void**>(ms + RvaShaderApi) = &api;
    Gates g = Read(ms, sys);
    expect(g.ok && g.endFrameSlot == 45 && g.allowSlot == 40, "finds EndFrame and AllowThreading in the vtable");
    expect(g.mode == 0 && g.ideal == 2 && g.deferred == 3 && g.allow && !g.forcedSingle && g.unavailable && g.deviceReady, "decodes the gates");
    expect(g.queueName && !strcmp(g.queueName, "mat_queue_mode") && g.queueValue == -1 && g.gateName && !strcmp(g.gateName, "gmod_switch") && g.gateValue == 0, "reads both switches");
    vt[45] = nullptr;
    expect(!Read(ms, sys).ok, "reads nothing from an object without EndFrame");
    VirtualFree(ms, 0, MEM_RELEASE); VirtualFree(sys, 0, MEM_RELEASE);

    // the rewrite site against the installed materialsystem.dll, on a private copy of its image
    HMODULE img = LoadLibraryExW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\materialsystem.dll",
                                 nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    auto base = reinterpret_cast<unsigned char*>(reinterpret_cast<uintptr_t>(img) & ~uintptr_t(3));
    if (!img) { expect(false, "installed materialsystem.dll maps"); }
    else
    {
        auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
        size_t size = nt->OptionalHeader.SizeOfImage;
        auto copy = static_cast<unsigned char*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        for (size_t off = 0; off < size; off += 0x1000)
        {
            MEMORY_BASIC_INFORMATION mi;
            if (VirtualQuery(base + off, &mi, sizeof mi) && mi.State == MEM_COMMIT && !(mi.Protect & PAGE_NOACCESS)) memcpy(copy + off, base + off, 0x1000);
        }
        const char* why = CheckSite(copy);
        expect(!why, why ? why : "");
        expect(WriteSite(copy, GateNew) && !memcmp(copy + RvaGateSelect, GateNew, 7), "the select is rewritten");
        why = CheckSite(copy);
        expect(why && !strcmp(why, "already rewritten"), "a rewritten site is not rewritten again");
        expect(WriteSite(copy, GateSelect) && !CheckSite(copy), "restoring gives back the original bytes");
        VirtualFree(copy, 0, MEM_RELEASE);
        FreeLibrary(img);
    }
    printf("render thread gates: %s\n", bad ? "FAILED" : "slots found, gates decoded, rewrite site matches the installed build");
    return bad == 0;
}

#include <algorithm>
#include "vprofrec.h"
// The profiler recording against the real tier0 in this process. A synthetic game frame (about
// 3000 nodes, 1700 scopes a frame, names spread over memory, caches emptied between frames) runs
// on tier0's own code and on ours: with both recording at once the two trees must be the same,
// and the cost per frame of each is printed.
namespace fakevprof
{
struct Api
{
    char* prof;
    vprofrec::EnterFn enter; vprofrec::ProfFn exit, mark, start, stop;
    void* (*root)(void*); void* (*child)(void*); void* (*sibling)(void*); const char* (*name)(void*);
    double (*total)(void*); double (*prev)(void*); double (*prevLess)(void*); int (*calls)(void*); int (*prevCalls)(void*);
    void (*clearPrev)(void*); void (*setThread)(void*, uint64_t);
};
static Api g;
static bool Load(HMODULE t)
{
    auto get = [&](auto& f, const char* n) { f = reinterpret_cast<std::decay_t<decltype(f)>>(GetProcAddress(t, n)); return f != nullptr; };
    return get(g.prof, "g_VProfCurrentProfile") & get(g.enter, "?EnterScope@CVProfile@@QEAAXPEBDH0_NH@Z") & get(g.exit, "?ExitScope@CVProfile@@QEAAXXZ")
        & get(g.mark, "?MarkFrame@CVProfile@@QEAAXXZ") & get(g.start, "?Start@CVProfile@@QEAAXXZ") & get(g.stop, "?Stop@CVProfile@@QEAAXXZ")
        & get(g.root, "?GetRoot@CVProfile@@QEAAPEAVCVProfNode@@XZ") & get(g.child, "?GetChild@CVProfNode@@QEAAPEAV1@XZ")
        & get(g.sibling, "?GetSibling@CVProfNode@@QEAAPEAV1@XZ") & get(g.name, "?GetName@CVProfNode@@QEAAPEBDXZ")
        & get(g.total, "?GetTotalTime@CVProfNode@@QEAANXZ") & get(g.prev, "?GetPrevTime@CVProfNode@@QEAANXZ")
        & get(g.prevLess, "?GetPrevTimeLessChildren@CVProfNode@@QEAANXZ") & get(g.calls, "?GetTotalCalls@CVProfNode@@QEAAHXZ")
        & get(g.prevCalls, "?GetPrevCalls@CVProfNode@@QEAAHXZ") & get(g.clearPrev, "?ClearPrevTime@CVProfNode@@QEAAXXZ")
        & get(g.setThread, "?SetTargetThreadId@CVProfile@@QEAAX_K@Z");
}
// engine.dll 232A00: the budget panel's walk, run every frame while the profiler is on
static double Budget(void* n)
{
    double t = g.prevLess(n);
    if (void* s = g.sibling(n)) t += Budget(s);
    if (void* c = g.child(n)) t += Budget(c);
    g.clearPrev(n);
    return t;
}
static char g_names[96 * 64];
static const char* N(int i) { return g_names + size_t(i % 96) * 64; }
static void Scope(int name) { g.enter(g.prof, N(name), 1, "Other", false, 4); }
static void End() { g.exit(g.prof); }
static int g_scopes;
// 40 systems; each has 12 children of which a few run per frame, with leaves below; all of
// them have been seen after a while, only part of them runs in any one frame.
static void Frame(int f)
{
    g_scopes = 0;
    Scope(0); g_scopes++;
    for (int s = 1; s <= 40; s++)
    {
        Scope(s); g_scopes++;
        for (int k = 0; k < 3; k++)
        {
            Scope(41 + (f * 5 + s + k * 5) % 12); g_scopes++;
            for (int l = 0; l < 12; l++)
            {
                const int leaf = 60 + (f + l / 4) % 5;
                Scope(leaf); g_scopes++;
                if (l == 5) { Scope(leaf); Scope(leaf); End(); End(); g_scopes += 2; }   // direct recursion
                End();
            }
            End();
        }
        End();
    }
    End();
}
static int Count(void* n) { int c = 0; for (void* k = g.child(n); k; k = g.sibling(k)) c += 1 + Count(k); return c; }
// Every node of tier0's tree against ours: same children, same calls, time within 2 us a call.
static int g_diff, g_seen;
static bool AtRoot() { g.mark(g.prof); vprofrec::Sync(); return vprofrec::g_cur == vprofrec::g_nodes && vprofrec::g_w.depth == 0; }
static void Same(void* a, void* b, double rate)
{
    for (void* k = g.child(a); k; k = g.sibling(k))
    {
        void* m = vprofrec::Child(b);
        while (m && static_cast<vprofrec::Node*>(m)->name != g.name(k)) m = vprofrec::Sibling(m);
        g_seen++;
        if (!m) { g_diff++; continue; }
        if (vprofrec::TotalCalls(m) != g.calls(k) || vprofrec::PrevCalls(m) != g.prevCalls(k)) g_diff++;
        if (abs(vprofrec::PrevMs(m) - g.prev(k) * rate) > 0.002 * (g.prevCalls(k) + 50)) g_diff++;
        Same(k, m, rate);
    }
}
}

static bool TestVprofRec()
{
    using namespace fakevprof;
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: profiler recording: %s\n", what); bad++; } };
    HMODULE t0 = GetModuleHandleW(L"tier0.dll");
    if (!t0 || !Load(t0)) { printf("profiler recording: FAILED (no tier0)\n"); return false; }
    vprofrec::Sites at;
    const char* why = vprofrec::Find(t0, at);
    expect(!why, why ? why : "");
    if (why) return false;
    for (int i = 0; i < 96; i++) sprintf_s(g_names + i * 64, 64, "scope %d", i);
    unsigned char before[3][16];
    unsigned char* fn[3] = { at.enter, at.exit, at.mark };
    for (int i = 0; i < 3; i++) memcpy(before[i], fn[i], 16);
    unsigned char* mem = nullptr;
    for (uintptr_t a = (reinterpret_cast<uintptr_t>(t0) & ~uintptr_t(0xFFFF)) - 0x10000; !mem && a > reinterpret_cast<uintptr_t>(t0) - 0x70000000ull; a -= 0x10000)
        mem = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(a), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    LARGE_INTEGER fq, q0, q1; QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&q0); uint64_t c0 = __rdtsc(); Sleep(100); QueryPerformanceCounter(&q1);
    const double perMs = double(__rdtsc() - c0) / (double(q1.QuadPart - q0.QuadPart) * 1000.0 / double(fq.QuadPart));

    std::vector<char> big(24 << 20);
    bool cold = true;
    auto evict = [&] { if (cold) for (size_t i = 0; i < big.size(); i += 64) big[i]++; };
    // per frame: the scopes, the end of the frame, the engine's walk over tier0's tree
    struct Cost { double scopes, mark, walk; double All() const { return scopes + mark + walk; } };
    auto run = [&](int frames)
    {
        std::vector<double> t[3];
        for (int f = 0; f < frames; f++)
        {
            evict();
            uint64_t a = __rdtsc(); Frame(f);
            uint64_t b = __rdtsc(); g.mark(g.prof);
            evict();
            uint64_t c = __rdtsc(); if (void* n = g.child(g.root(g.prof))) Budget(n);
            uint64_t d = __rdtsc();
            evict();
            t[0].push_back((b - a) / perMs); t[1].push_back((c - b) / perMs); t[2].push_back((d - c) / perMs);
        }
        // the eviction between mark and walk is not part of either
        for (auto& v : t) std::sort(v.begin(), v.end());
        return Cost{ t[0][frames / 2], 0, t[2][frames / 2] };
    };
    auto runMark = [&](int frames)
    {
        std::vector<double> t;
        for (int f = 0; f < frames; f++)
        {
            Frame(f); evict();
            uint64_t a = __rdtsc(); g.mark(g.prof);
            t.push_back((__rdtsc() - a) / perMs);
        }
        std::sort(t.begin(), t.end());
        return t[frames / 2];
    };

    g.setThread(g.prof, GetCurrentThreadId());
    expect(g.child(g.root(g.prof)) == nullptr, "tier0's tree is empty at first");
    why = mem ? vprofrec::Install(t0, mem, perMs) : "no memory";
    expect(!why, why ? why : "");
    if (why) return false;
    expect(vprofrec::Find(t0, at) != nullptr, "an installed recorder is not installed again");
    vprofrec::g_w.own = 1;
    g.start(g.prof);
    for (int f = 0; f < 60; f++) { Frame(f); g.mark(g.prof); }
    const int scopes = g_scopes;
    vprofrec::Sync();
    Cost ours = run(200);
    ours.mark = runMark(200);
    cold = false;
    Cost oursWarm = run(400);
    oursWarm.mark = runMark(400);
    cold = true;
    expect(g.child(g.root(g.prof)) == nullptr, "tier0's tree stays empty");
    expect(vprofrec::Frames(nullptr) == 1260, "frames are counted");
    expect(AtRoot(), "scopes balance");
    const int oursNodes = int(vprofrec::g_count) - 1;

    // a scope that spans the end of a frame, and one other thread's scopes
    {
        Scope(80); g.mark(g.prof); End();
        void* n = vprofrec::Child(vprofrec::g_nodes);
        while (n && static_cast<vprofrec::Node*>(n)->name != N(80)) n = vprofrec::Sibling(n);
        expect(n && vprofrec::PrevCalls(n) == 1 && vprofrec::PrevMs(n) == 0, "a scope spanning two frames");
        std::thread([] { Scope(81); End(); End(); }).join();
        expect(AtRoot() && vprofrec::g_count == uint32_t(oursNodes + 2), "other threads are ignored");
        End();
        expect(AtRoot(), "an end without a beginning is ignored");
    }

    // Somebody else switches it on too, inside a scope: from the next outermost scope on both
    // trees record. Both start empty, so they must agree node by node.
    vprofrec::Uninstall();
    expect(!memcmp(before[0], fn[0], 16) && !memcmp(before[1], fn[1], 16) && !memcmp(before[2], fn[2], 16), "uninstalling gives back the original code");
    expect(!vprofrec::Install(t0, mem, perMs), "installs again");
    Scope(82);
    g.start(g.prof);
    Scope(83); End();
    End();
    expect(g.child(g.root(g.prof)) == nullptr, "a scope that began earlier is not passed on");
    vprofrec::Uninstall();
    vprofrec::Install(t0, mem, perMs);
    for (int f = 0; f < 60; f++)
    {
        Frame(f);
        if (f == 30) { Scope(84); g.mark(g.prof); End(); }
        if (f == 59)   // a slow frame
        {
            QueryPerformanceCounter(&q0);
            Scope(88); Sleep(20); End();
            QueryPerformanceCounter(&q1);
        }
        g.mark(g.prof);
    }
    {
        void* n = vprofrec::Child(vprofrec::g_nodes);
        while (n && static_cast<vprofrec::Node*>(n)->name != N(88)) n = vprofrec::Sibling(n);
        const double slept = double(q1.QuadPart - q0.QuadPart) * 1000.0 / double(fq.QuadPart);
        expect(n && abs(vprofrec::PrevMs(n) / slept - 1) < 0.02 && vprofrec::PrevMs(vprofrec::g_nodes) >= vprofrec::PrevMs(n), "a slow scope is reported with its real time");
    }
    // tier0 converts with the clock rate it measured at its start, which is off when the machine
    // was busy then: compared relative to the root's time.
    const double rate = vprofrec::PrevMs(vprofrec::g_nodes) / g.prev(g.root(g.prof));
    Same(g.root(g.prof), vprofrec::g_nodes, rate);
    expect(g_seen > 1000 && g_seen == int(vprofrec::g_count) - 1 && g_diff == 0, "same tree, calls and times as tier0's own");
    printf("  %d nodes compared, %d differ (clock rate against tier0's %.3f)\n", g_seen, g_diff, rate);

    // The watched scope: its time of the last frame without reading the tree, wherever it ran
    {
        double sum = 0;
        auto all = [&](auto& self, void* n) -> void { if (static_cast<vprofrec::Node*>(n)->name == N(60)) sum += vprofrec::PrevMs(n); for (void* k = vprofrec::Child(n); k; k = vprofrec::Sibling(k)) self(self, k); };
        uint32_t at60 = 1;
        while (vprofrec::g_nodes[at60].name != N(60)) at60++;
        vprofrec::Watch(&vprofrec::g_nodes[at60]);
        Frame(5); g.mark(g.prof);
        const double watched = vprofrec::PrevMs(&vprofrec::g_nodes[at60]);
        vprofrec::g_watchNode = nullptr;
        all(all, vprofrec::g_nodes);
        expect(watched > 0 && abs(watched - sum) < 1e-9, "the watched scope's time is the sum over the tree");
    }

    // Removed while a scope that tier0 knows is open, then tier0's own recording alone.
    Scope(85);
    vprofrec::Uninstall();
    End();
    expect(*reinterpret_cast<char**>(g.prof + vprofrec::OffCurNode) == g.prof + vprofrec::OffRoot, "tier0 is back at its root");
    // ... and installed while one is open
    Scope(86);
    vprofrec::Install(t0, mem, perMs);
    Scope(87); End(); End();
    expect(*reinterpret_cast<char**>(g.prof + vprofrec::OffCurNode) == g.prof + vprofrec::OffRoot && AtRoot(), "a scope open at the install ends in tier0's tree");
    vprofrec::Uninstall();
    const int stockNodes = Count(g.root(g.prof));
    Cost stock = run(200);
    stock.mark = runMark(200);
    cold = false;
    Cost stockWarm = run(400);
    stockWarm.mark = runMark(400);
    cold = true;
    vprofrec::g_w.own = 0;
    g.stop(g.prof); g.stop(g.prof);
    expect(*reinterpret_cast<int*>(g.prof + vprofrec::OffEnabled) == 0, "the profiler is off again");
    printf("  per frame: %d scopes, %d nodes (ours %d)\n", scopes, stockNodes, oursNodes);
    auto show = [](const char* what, const Cost& c)
    { printf("    %-32s %.3f ms (scopes %.3f, end of frame %.3f, engine's walk %.3f)\n", what, c.All(), c.scopes, c.mark, c.walk); };
    show("tier0, caches emptied", stock); show("ours,  caches emptied", ours);
    show("tier0, caches warm", stockWarm); show("ours,  caches warm", oursWarm);
    expect(ours.All() < stock.All() * 0.5, "less than half of tier0's cost");
    printf("profiler recording: %s\n", bad ? "FAILED" : "same tree as tier0's, removable");
    return bad == 0;
}

#include "jobpool.h"
// The job pool grower against the real vstdlib in this process: the known build is
// recognised, Start called again appends workers to a running pool, and a busy pool is left alone.
static bool TestJobPool()
{
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: job pool: %s\n", what); bad++; } };
    HMODULE vs = LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\vstdlib.dll");
    auto pp = vs ? reinterpret_cast<void**>(GetProcAddress(vs, "g_pThreadPool")) : nullptr;
    jobpool::Pool pool;
    const char* why = jobpool::Resolve(reinterpret_cast<unsigned char*>(vs), pp ? *pp : nullptr, pool);
    expect(!why, why ? why : "");
    if (why) return false;
    int before, after;
    int start = pool.threads(pool.pool);
    expect(jobpool::Grow(pool, start + 2, before, after) == jobpool::Grown && after == start + 2, "grows a pool");
    for (int i = 0; i < 200 && pool.idle(pool.pool) != pool.threads(pool.pool); i++) Sleep(5);
    expect(jobpool::Grow(pool, start + 5, before, after) == jobpool::Grown && before == start + 2 && after == start + 5, "a second Start appends to the running pool");
    expect(jobpool::Grow(pool, start + 5, before, after) == jobpool::AlreadyEnough, "stops at the wanted count");
    expect(jobpool::Wanted(8) == 6 && jobpool::Wanted(2) == 3 && jobpool::Cores() > 0, "wanted count from cores");
    printf("job pool: %s (%d -> %d workers, %d cores here)\n", bad ? "FAILED" : "known build, grows by appending", start, pool.threads(pool.pool), jobpool::Cores());
    return bad == 0;
}

#include "bones.h"
#include "ikguard.h"
#include <thread>
#include <vector>
// Threaded bones: the sites match the installed client.dll (on a private copy of its
// image), the worker hook sends entities with Lua callbacks or a manipulator back, and
// no position that Lua has a function for is resolved during the pass.
namespace fakebones
{
static void* g_manip;
static void* Manip(void*, int) { return g_manip; }
static int g_forwarded;
static void Orig(void**) { g_forwarded++; }
}
static unsigned char* CopyImage(const wchar_t* path, HMODULE& img)
{
    img = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    if (!img) return nullptr;
    auto base = reinterpret_cast<unsigned char*>(reinterpret_cast<uintptr_t>(img) & ~uintptr_t(3));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    size_t size = nt->OptionalHeader.SizeOfImage;
    auto copy = static_cast<unsigned char*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    for (size_t off = 0; copy && off < size; off += 0x1000)
    {
        MEMORY_BASIC_INFORMATION mi;
        if (VirtualQuery(base + off, &mi, sizeof mi) && mi.State == MEM_COMMIT && !(mi.Protect & PAGE_NOACCESS)) memcpy(copy + off, base + off, 0x1000);
    }
    return copy;
}
static bool TestBones()
{
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: threaded bones: %s\n", what); bad++; } };
    HMODULE img;
    unsigned char* cl = CopyImage(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\client.dll", img);
    expect(cl != nullptr, "installed client.dll maps");
    if (cl)
    {
        const char* why = bones::CheckSites(cl);
        expect(!why, why ? why : "");
        expect(bones::HookPositionSite(cl) && bones::HookSetupCount(cl) && bones::CheckSites(cl), "a patched position resolution and setup call are not patched again");
        expect(!bones::UnhookSetupCount() && !bones::UnhookPositionSite() && !bones::CheckSites(cl), "both patches come out and leave the known build");
        int toStub = 0;
        expect(bones::HookSetupEntry(cl) && cl[bones::RvaSetupEntry] == 0xE9 && bones::CheckSites(cl), "a patched entry of SetupBones is not patched again");
        memcpy(&toStub, cl + bones::RvaSetupEntry + 1, sizeof toStub);
        expect(cl + bones::RvaSetupResume + toStub == bones::Stubs(cl) + bones::PositionStubSize, "the entry jumps to its stub");
        expect(!bones::UnhookSetupEntry() && !memcmp(cl + bones::RvaSetupEntry, bones::SetupEntryCode, sizeof bones::SetupEntryCode) && !bones::CheckSites(cl),
               "the patch at the entry comes out and leaves the known build");
        expect(bones::HookCallbackLoop(cl) && cl[bones::RvaCallbackLoop] == 0xE9 && bones::CheckSites(cl), "a patched loop of the Lua bone callbacks is not patched again");
        memcpy(&toStub, cl + bones::RvaCallbackLoop + 1, sizeof toStub);
        expect(cl + bones::RvaCallbackLoop + 5 + toStub == bones::Stubs(cl) + bones::PositionStubSize + bones::SetupStubSize, "the test of the callback count jumps to its stub");
        expect(!bones::UnhookCallbackLoop() && !memcmp(cl + bones::RvaCallbackLoop, bones::CallbackLoopCode, sizeof bones::CallbackLoopCode) && !bones::CheckSites(cl),
               "the patch at the loop comes out and leaves the known build");
        expect(bones::Write(cl + bones::RvaFlagTest, bones::FlagNew, 2) && bones::CheckSites(cl), "a rewritten switch is not rewritten again");
        VirtualFree(cl, 0, MEM_RELEASE); FreeLibrary(img);
    }
    static void* vt[0x800 / 8 + 1];
    vt[bones::SlotManipulator / 8] = reinterpret_cast<void*>(&fakebones::Manip);
    alignas(16) static char ent[0x2000];
    *reinterpret_cast<void***>(ent) = vt;
    // a model of 60 bones, attached, with a bone array to match
    alignas(8) static char hdr[0x200], fewer[0x200];
    const void* studio[2] = { hdr, nullptr };
    *reinterpret_cast<int*>(hdr + bones::HdrBones) = 60; *reinterpret_cast<int*>(fewer + bones::HdrBones) = 24;
    *reinterpret_cast<const void**>(ent + bones::OffStudio) = studio;
    *reinterpret_cast<int*>(ent + bones::OffBoneCount) = 60;
    void* item = ent;
    bones::g_origWorker = &fakebones::Orig;
    bones::HookWorker(&item);
    expect(fakebones::g_forwarded == 1, "a plain entity runs on the worker");
    *reinterpret_cast<int*>(ent + bones::OffCallbacks) = 1;
    bones::HookWorker(&item);
    expect(fakebones::g_forwarded == 1, "an entity with a Lua bone callback stays on the game thread");
    *reinterpret_cast<int*>(ent + bones::OffCallbacks) = 0; fakebones::g_manip = ent;
    bones::HookWorker(&item);
    expect(fakebones::g_forwarded == 1 && bones::g_leftToGame == 2, "an entity with a bone manipulator stays on the game thread");
    fakebones::g_manip = nullptr;
    // the model changes between listing and the pass
    studio[0] = fewer;
    bones::HookWorker(&item);
    expect(fakebones::g_forwarded == 1, "an entity whose new model has fewer bones than its array stays on the game thread");
    studio[0] = hdr; *reinterpret_cast<int*>(ent + bones::OffBoneCount) = 24;
    bones::HookWorker(&item);
    expect(fakebones::g_forwarded == 1, "an entity whose new model has more bones than its array stays on the game thread");
    *reinterpret_cast<const void**>(ent + bones::OffStudio) = nullptr;
    bones::HookWorker(&item);
    expect(fakebones::g_forwarded == 1 && bones::g_leftToGame == 5, "an entity whose model is not attached stays on the game thread");
    *reinterpret_cast<const void**>(ent + bones::OffStudio) = studio; *reinterpret_cast<int*>(ent + bones::OffBoneCount) = 60;
    bones::HookWorker(&item);
    expect(fakebones::g_forwarded == 2, "and runs on the worker again once model and array agree");

    // an unresolved position keeps the entity on the game thread only when Lua has a function for it
    *reinterpret_cast<uint32_t*>(ent + bones::OffMoveParent) = bones::NoEntity;
    *reinterpret_cast<uint32_t*>(ent + bones::OffFlags) = bones::UnresolvedPosition;
    bones::HookWorker(&item);
    expect(fakebones::g_forwarded == 3, "an entity with an unresolved position that Lua has no function for runs on the worker");
    *reinterpret_cast<int*>(ent + bones::OffLuaPosition + bones::LuaObjectTypeAt) = bones::LuaFunction;
    bones::HookWorker(&item);
    expect(fakebones::g_forwarded == 3 && bones::g_leftLuaPosition == 1, "an entity whose unresolved position Lua has a function for stays on the game thread");
    *reinterpret_cast<uint32_t*>(ent + bones::OffFlags) = 0;
    bones::HookWorker(&item);
    expect(fakebones::g_forwarded == 4, "and runs on the worker once the position is resolved");

    // positions asked for during the pass and the setups counted outside it: a client of zeroes with a list of two entities
    auto client = static_cast<unsigned char*>(VirtualAlloc(nullptr, bones::RvaInPass + 1, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    alignas(16) static char parent[0x2000], list[2 * bones::ListEntrySize];
    expect(client != nullptr, "memory for a client image");
    if (client)
    {
        *reinterpret_cast<void***>(parent) = vt;
        *reinterpret_cast<uint32_t*>(parent + bones::OffMoveParent) = bones::NoEntity;
        *reinterpret_cast<const char**>(list + bones::ListEntrySize + bones::ListEntryEntity) = parent;   // entry 1, serial 5
        *reinterpret_cast<uint32_t*>(list + bones::ListEntrySize + bones::ListEntrySerial) = 5;
        *reinterpret_cast<const char**>(client + bones::RvaEntityList) = list;
        bones::g_client = client;
        bones::g_gameThread = 0;   // the test's thread asks as a worker does
        const uint32_t toParent = (5u << bones::HandleIndexBits) | 1;
        uint32_t& flags = *reinterpret_cast<uint32_t*>(ent + bones::OffFlags);
        uint32_t& handle = *reinterpret_cast<uint32_t*>(ent + bones::OffMoveParent);
        flags = bones::UnresolvedPosition;   // Lua has a function for ent since the case above
        expect(!bones::PositionWaits(ent), "outside the pass every position is resolved");
        client[bones::RvaInPass] = 1;
        expect(bones::PositionWaits(ent) && bones::g_positionsKept == 1, "in the pass a position that Lua has a function for waits");
        bones::g_gameThread = GetCurrentThreadId();
        expect(!bones::PositionWaits(ent) && bones::g_positionsKept == 1, "what the game thread asks for in the pass is resolved, with the Lua call");
        bones::g_gameThread = 0;
        *reinterpret_cast<int*>(ent + bones::OffLuaPosition + bones::LuaObjectTypeAt) = 0;
        expect(!bones::PositionWaits(ent), "in the pass a position without a Lua function is resolved");
        handle = toParent;
        *reinterpret_cast<int*>(parent + bones::OffLuaPosition + bones::LuaObjectTypeAt) = bones::LuaFunction;
        expect(!bones::PositionWaits(ent), "a resolved move parent is not computed again, so its Lua function is not asked");
        *reinterpret_cast<uint32_t*>(parent + bones::OffFlags) = bones::UnresolvedPosition;
        expect(bones::PositionWaits(ent), "a position computed from an unresolved move parent that Lua has a function for waits");
        handle = (6u << bones::HandleIndexBits) | 1;
        expect(!bones::PositionWaits(ent), "a handle with an old serial number names no move parent");
        handle = toParent;
        *reinterpret_cast<uint32_t*>(parent + bones::OffFlags) = 0;
        ent[bones::OffParentAttachment] = 1;
        expect(bones::PositionWaits(ent), "a position taken from an attachment of the move parent waits");
        ent[bones::OffParentAttachment] = 0; *reinterpret_cast<uint32_t*>(ent + bones::OffEffects) = bones::FollowBone;
        expect(bones::PositionWaits(ent), "and so does one taken from a bone of the move parent");
        handle = bones::NoEntity;
        expect(!bones::PositionWaits(ent), "without a move parent no bones are followed");
        *reinterpret_cast<uint32_t*>(ent + bones::OffEffects) = 0;

        static int called;
        bones::g_setupCallee = [](char*) { called++; };
        auto counted = [&](std::atomic<uint64_t>& reason) { const uint64_t before = reason; bones::CountSetup(ent); return reason == before + 1; };
        client[bones::RvaInPass] = 0; flags = 0; handle = bones::NoEntity;
        expect(counted(bones::g_outsideOther), "a setup the pass could have taken is counted as not prepared");
        handle = toParent;
        expect(counted(bones::g_outsideParent), "a setup of an entity with a move parent is counted as such");
        *reinterpret_cast<int*>(ent + bones::OffBoneCount) = 12;
        expect(counted(bones::g_outsideSmall), "fewer than 16 bones come before the move parent, as in the game's test");
        *reinterpret_cast<int*>(ent + bones::OffCallbacks) = 1;
        expect(counted(bones::g_outsideLuaBones), "a Lua bone callback comes first");
        client[bones::RvaInPass] = 1;
        const uint64_t all = bones::g_outsideLuaBones + bones::g_outsideSmall + bones::g_outsideParent + bones::g_outsideOther;
        bones::CountSetup(ent);
        expect(all == bones::g_outsideLuaBones + bones::g_outsideSmall + bones::g_outsideParent + bones::g_outsideOther && called == 5,
               "a setup of the pass is not counted, and the game's function is called every time");

        // the stub at the entry of SetupBones, entered as the game enters the function; the rest of SetupBones is a function that tells
        // whether the arguments arrived
        static int entered;
        using SetupFn = bool(char* renderable, void* bonesOut, int maxBones, int boneMask, double time);
        SetupFn* const rest = [](char* renderable, void* bonesOut, int maxBones, int boneMask, double time) {
            entered += renderable == ent + bones::OffRenderable && bonesOut == parent && maxBones == 128 && boneMask == 0x7FF00 && time == 2.5;
            return true;
        };
        enginepatch::WriteAbsoluteJump(client + bones::RvaSetupResume, reinterpret_cast<const void*>(rest));
        bones::WriteSetupStub(client, client);
        FlushInstructionCache(GetCurrentProcess(), client, bones::RvaSetupResume + enginepatch::AbsoluteJumpSize);
        const auto setup = reinterpret_cast<SetupFn*>(client);
        int wrong = 0;
        for (int pass = 0; pass < 2; pass++)
            for (int game = 0; game < 2; game++)
                for (int lua = 0; lua < 3; lua++)   // none, a bone callback, a manipulator
                {
                    client[bones::RvaInPass] = static_cast<unsigned char>(pass);
                    bones::g_gameThread = game ? GetCurrentThreadId() : 0;
                    *reinterpret_cast<int*>(ent + bones::OffCallbacks) = lua == 1;
                    fakebones::g_manip = lua == 2 ? ent : nullptr;
                    const bool refuse = pass && !game && lua;
                    const int before = entered;
                    wrong += setup(ent + bones::OffRenderable, parent, 128, 0x7FF00, 2.5) == refuse || entered != before + !refuse;
                }
        expect(!wrong && bones::g_nestedRefused == 2,
               "only a worker in the pass is refused the setup of an entity with a Lua bone callback or a manipulator; every other setup enters SetupBones with its arguments");
        fakebones::g_manip = nullptr;

        // the stub at the loop of the Lua bone callbacks, entered as BuildTransformations reaches it: with the entity in r14 and the stack on
        // a 16-byte boundary. What it goes on to tells where it went: the loop's own jump with the flags of the test, or behind the loop.
        static const unsigned char enter[] = { 0x41, 0x56, 0x4C, 0x8B, 0xF1 };                          // push r14; mov r14,rcx
        static const unsigned char resumed[] = { 0x0F, 0x96, 0xC0, 0x04, 0x01, 0x41, 0x5E, 0xC3 };      // setbe al; add al,1; pop r14; ret
        static const unsigned char behind[] = { 0xB0, 0x03, 0x41, 0x5E, 0xC3 };                         // mov al,3; pop r14; ret
        enum : unsigned char { EntersLoop = 1, NoCallbacks = 2, Skipped = 3 };
        unsigned char* const loop = client + 0x80;   // behind the stub of the entry
        memcpy(loop, enter, sizeof enter);
        bones::WriteCallbackStub(loop + sizeof enter, client);
        memcpy(client + bones::RvaCallbackResume, resumed, sizeof resumed);
        memcpy(client + bones::RvaCallbackAfter, behind, sizeof behind);
        FlushInstructionCache(GetCurrentProcess(), client, bones::RvaCallbackAfter + sizeof behind);
        const auto reach = reinterpret_cast<unsigned char (*)(char* ent)>(loop);
        wrong = 0;
        for (int pass = 0; pass < 2; pass++)
            for (int game = 0; game < 2; game++)
                for (int callbacks = 0; callbacks < 2; callbacks++)
                {
                    client[bones::RvaInPass] = static_cast<unsigned char>(pass);
                    bones::g_gameThread = game ? GetCurrentThreadId() : 0;
                    *reinterpret_cast<int*>(ent + bones::OffCallbacks) = callbacks;
                    wrong += reach(ent) != (pass && !game ? Skipped : callbacks ? EntersLoop : NoCallbacks);
                }
        expect(!wrong && bones::g_callbacksSkipped == 1,
               "only the game thread and a setup outside the pass reach the test of the Lua bone callbacks; a worker in the pass goes on behind the loop and its callbacks are counted");
        bones::g_client = nullptr;
        VirtualFree(client, 0, MEM_RELEASE);
    }
    printf("threaded bones: %s\n", bad ? "FAILED" : "sites match the installed build, Lua guard, model and position re-checked on the worker, no entity with Lua bones set up on the way of another");
    return bad == 0;
}

// IK lock check: the installed client.dll runs its own CalcAutoplaySequences (AddAutoplayLocks,
// then SolveAutoplayLocks) on a model whose include was replaced by a file without IK locks.
// The numbers are those of the crash: lock list of 4 built from the game's m_anm.mdl, a new
// file with none, where the first "lock" reads chain 10039 of 4. The shipped code must fault on
// it, the hooked code must leave the pose alone, and a sound model must come out bit for bit
// the same with and without the hook, on one thread and on several.
namespace fakeik
{
constexpr int Bones = 12, Chains = 4, BadChain = 10039;
constexpr int ChainAt = 0x1000, LinksAt = 0x2000, LocksAt = 0x38CC;
static int NoAutoplay(void*, int, unsigned short** list) { *list = nullptr; return 0; }
static void* g_cacheVt[64];
static void* g_cache[1] = { g_cacheVt };
struct Model
{
    std::vector<char> hdr, inc;      // the model and the file its locks come from
    char vm[0x100] = {};
    int locks[2 * Chains];           // { group, index }
    const char* groups[2];
    int counter = 1;
    int flags[Bones], parents[Bones];
    alignas(8) char studio[0x100] = {};
    static void Put(std::vector<char>& b, size_t at, int v) { memcpy(b.data() + at, &v, 4); }
    static void PutF(std::vector<char>& b, size_t at, float v) { memcpy(b.data() + at, &v, 4); }
    Model() : hdr(0x40000), inc(0x6000)
    {
        strcpy(hdr.data() + 0x0C, "player/test.mdl"); strcpy(inc.data() + 0x0C, "m_anm.mdl");
        Put(hdr, 0x9C, Bones); Put(hdr, 0x11C, Chains); Put(hdr, 0x120, ChainAt);
        for (int c = 0; c < Chains; c++)   // chain c: bones 3c, 3c+1, 3c+2
        {
            int at = ChainAt + 16 * c, links = LinksAt + 0x54 * c;
            Put(hdr, at + 8, 3); Put(hdr, at + 12, links - at);
            for (int k = 0; k < 3; k++) Put(hdr, links + 0x1C * k, 3 * c + k);
            if (c & 1) PutF(hdr, links + 4, 1.0f);   // a knee direction on every other chain
        }
        // what the crash read at chain 10039: first bone 1.275 as an integer, last bone 0
        int at = ChainAt + 16 * BadChain, links = at + 0x100;
        Put(hdr, at + 12, 0x100); PutF(hdr, links, 1.275007963f); PutF(hdr, links + 4, 1.0f);
        Locks(4);
        for (int i = 0; i < Chains; i++) { locks[2 * i] = 1; locks[2 * i + 1] = i; }
        groups[0] = hdr.data(); groups[1] = inc.data();
        for (int i = 0; i < Bones; i++) { flags[i] = 0x100; parents[i] = i % 3 ? i - 1 : -1; }
        Set(vm, 0xD0, locks); memcpy(vm + 0xE0, &Four, 4);
        Set(studio, 0, hdr.data()); Set(studio, 8, vm); Set(studio, 0x10, groups);
        int two = 2; memcpy(studio + 0x20, &two, 4); memcpy(studio + 0x30, &counter, 4); Set(studio, 0x38, &counter);
        Set(studio, 0x50, flags); Set(studio, 0x70, parents);
    }
    static constexpr int Four = 4;
    template <class T> static void Set(char* b, size_t at, T* p) { const void* v = p; memcpy(b + at, &v, 8); }
    void Locks(int n)   // the include's file: n locks, or the replacement with none
    {
        Put(inc, 0x140, n); Put(inc, 0x144, LocksAt);
        for (int i = 0; i < 4; i++)
        {
            Put(inc, LocksAt + 32 * i, n ? i : i ? 0 : BadChain);
            PutF(inc, LocksAt + 32 * i + 4, 1.0f); PutF(inc, LocksAt + 32 * i + 8, 0.25f * i);
        }
    }
};
struct Pose { float pos[256][3], q[256][4]; };
static void Start(Pose& p, int seed)
{
    memset(&p, 0, sizeof p);
    for (int i = 0; i < Bones; i++)
    {
        p.pos[i][0] = 10.0f + i; p.pos[i][1] = float((seed + i) % 5); p.pos[i][2] = 1.5f * (i % 3);
        float a = 0.1f * (i + seed % 7); p.q[i][2] = sinf(a); p.q[i][3] = cosf(a);
    }
}
using CalcFn = void (*)(void* setup, float (*pos)[3], float (*q)[4], float time, char* ctx);
static CalcFn g_calc;
struct Ctx { alignas(16) char b[0x1200]; };
static void Run(Model& m, Pose& p, Ctx& c)
{
    int none = 0, mask = 0x100; void* setup[4] = { m.studio };
    float one = 1.0f;
    memcpy(c.b + 0x1128, &none, 4);
    Model::Set(c.b, 0x10F0, m.studio); memcpy(c.b + 0x1178, &mask, 4);
    for (int i = 0; i < 3; i++) memcpy(c.b + 0x1138 + 20 * i, &one, 4);   // root transform: identity
    g_calc(setup, p.pos, p.q, 1.0f, c.b);
}
static void* g_faultAt;
static int Filter(EXCEPTION_POINTERS* e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    g_faultAt = e->ExceptionRecord->ExceptionAddress;
    return EXCEPTION_EXECUTE_HANDLER;
}
static bool Faults(Model& m, Pose& p, Ctx& c)
{
    __try { Run(m, p, c); return false; }
    __except (Filter(GetExceptionInformation())) { return true; }
}
}
static bool TestIkGuard()
{
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: IK lock check: %s\n", what); bad++; } };
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    auto cl = reinterpret_cast<unsigned char*>(LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\client.dll"));
    SetDllDirectoryW(nullptr);
    if (!cl) { printf("IK lock check: FAILED (client.dll does not load)\n"); return false; }
    const char* why = ikguard::CheckSites(cl);
    expect(!why, why ? why : "");
    unsigned char* mem = nullptr;
    for (uintptr_t at = (reinterpret_cast<uintptr_t>(cl) - 0x10000000) & ~uintptr_t(0xFFFF); !mem && at < reinterpret_cast<uintptr_t>(cl); at += 0x10000)
        mem = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    expect(mem != nullptr, "memory near client.dll");
    if (bad) { printf("IK lock check: FAILED\n"); return false; }

    void** cacheSlot = reinterpret_cast<void**>(cl + 0x954648);   // the client's model cache interface
    void* savedCache = *cacheSlot;
    fakeik::g_cacheVt[0x120 / 8] = reinterpret_cast<void*>(&fakeik::NoAutoplay);
    *cacheSlot = fakeik::g_cache;
    fakeik::g_calc = reinterpret_cast<fakeik::CalcFn>(cl + 0x187AE0);

    static fakeik::Model good, stale;
    stale.Locks(0);
    static fakeik::Ctx ctx;
    static fakeik::Pose want[16], got, start;
    int moved = 0;
    for (int i = 0; i < 16; i++)
    {
        fakeik::Start(want[i], i); start = want[i];
        fakeik::Run(good, want[i], ctx);
        moved += memcmp(&want[i], &start, sizeof start) != 0;
    }
    expect(moved == 16, "the shipped code solves the IK locks of a sound model");
    fakeik::Start(got, 1);
    static fakeik::Ctx lost;
    expect(fakeik::Faults(stale, got, lost) && fakeik::g_faultAt == cl + 0x4334F0, "the shipped code faults at client+4334F0 when the include was replaced (the crash)");

    expect(ikguard::HookSite(cl, mem) && ikguard::CheckSites(cl), "hook goes in once");
    int same = 0;
    for (int i = 0; i < 16; i++) { fakeik::Start(got, i); fakeik::Run(good, got, ctx); same += !memcmp(&got, &want[i], sizeof got); }
    expect(same == 16 && ikguard::g_skipped == 0, "a sound model comes out bit for bit the same");
    fakeik::Start(got, 1); start = got;
    expect(!fakeik::Faults(stale, got, ctx), "a replaced include does not fault any more");
    expect(!memcmp(&got, &start, sizeof got) && ikguard::g_skipped == 1, "its pose is left alone and counted");
    expect(ikguard::g_named == 2 && !strcmp(ikguard::g_name, "player/test.mdl"), "and the model is noted for the log");

    // each way a list can lead outside: more than the crash had
    auto rejects = [&](const char* what, auto change)
    {
        auto m = std::make_unique<fakeik::Model>();
        expect(ikguard::ListValid(m->studio), "a sound model passes");
        change(*m);
        expect(!ikguard::ListValid(m->studio), what);
    };
    using M = fakeik::Model;
    rejects("fewer locks than the list expects", [](M& m) { M::Put(m.inc, 0x140, 3); });
    rejects("a chain past the model's chains", [](M& m) { M::Put(m.inc, fakeik::LocksAt + 32, 4); });
    rejects("a negative chain", [](M& m) { M::Put(m.inc, fakeik::LocksAt + 64, -1); });
    rejects("a model with fewer chains", [](M& m) { M::Put(m.hdr, 0x11C, 2); });
    rejects("a first chain bone past the model's bones", [](M& m) { M::Put(m.hdr, fakeik::LinksAt, fakeik::Bones); });
    rejects("a negative middle chain bone", [](M& m) { M::Put(m.hdr, fakeik::LinksAt + 0x1C, -1); });
    {
        auto m = std::make_unique<M>();
        M::Put(m->hdr, fakeik::LinksAt + 0x38, fakeik::Bones); M::Put(m->hdr, fakeik::LinksAt, -5);
        expect(ikguard::ListValid(m->studio), "a chain the engine skips itself is left to it");
        M::Put(m->hdr, 0x11C, 0); M::Put(m->inc, 0x140, 0);
        expect(ikguard::ListValid(m->studio), "a model without chains is left to the engine");
    }

    // as on the bone workers: several threads, sound and stale models mixed
    std::atomic<int> wrong{0};
    uint64_t before = ikguard::g_skipped;
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; t++) threads.emplace_back([&, t]
    {
        auto c = std::make_unique<fakeik::Ctx>(); auto p = std::make_unique<fakeik::Pose>(); auto s = std::make_unique<fakeik::Pose>();
        memset(c.get(), 0, sizeof *c);
        for (int i = 0; i < 4000; i++)
        {
            int k = (i + t) % 16;
            fakeik::Start(*p, k); *s = *p;
            bool useStale = i % 3 == 0;
            if (fakeik::Faults(useStale ? stale : good, *p, *c)) { wrong++; break; }
            if (memcmp(p.get(), useStale ? s.get() : &want[k], sizeof *p)) wrong++;
        }
    });
    for (auto& t : threads) t.join();
    expect(wrong == 0 && ikguard::g_skipped - before == 6 * 1334, "the same on six threads at once");

    LARGE_INTEGER f, a, b, c; QueryPerformanceFrequency(&f);
    volatile int pass = 0;
    QueryPerformanceCounter(&a);
    for (int i = 0; i < 1000000; i++) pass = pass + ikguard::ListValid(good.studio);
    QueryPerformanceCounter(&b);
    for (int i = 0; i < 100000; i++) { fakeik::Start(got, 1); fakeik::Run(good, got, ctx); }
    QueryPerformanceCounter(&c);
    double checkNs = (b.QuadPart - a.QuadPart) * 1e3 / f.QuadPart, allNs = (c.QuadPart - b.QuadPart) * 1e4 / f.QuadPart;

    ikguard::Unhook(cl);
    expect(!ikguard::CheckSites(cl), "undone");
    *cacheSlot = savedCache;
    printf("IK lock check: %s (check %.0f ns, add and solve of 4 locks %.0f ns)\n",
        bad ? "FAILED" : "the shipped code crashes on a replaced include, the checked code does not; sound models unchanged", checkNs, allNs);
    return bad == 0;
}

#include "shadowstat.h"
// Shadow counters: the RenderShadows entry matches the installed engine.dll (on a private
// copy of its image), the hook goes in and comes out byte for byte, and the counters see
// the queued decals and sort orders of a fake manager.
namespace fakeshadow { static int g_forwarded; static void Orig(char*, const void*) { g_forwarded++; } }
static bool TestShadowStat()
{
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: shadow counters: %s\n", what); bad++; } };
    HMODULE img;
    unsigned char* en = CopyImage(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll", img);
    expect(en != nullptr, "installed engine.dll maps");
    if (en)
    {
        const char* why = shadowstat::CheckSite(en);
        expect(!why, why ? why : "");
        auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(en + reinterpret_cast<IMAGE_DOS_HEADER*>(en)->e_lfanew);
        unsigned char* mem = en + nt->OptionalHeader.SizeOfImage - 64;   // our copy's last bytes stand in for the stub page
        expect(!why && shadowstat::HookSite(en, mem), "hook goes in");
        expect(en[shadowstat::RvaRender] == 0xE9 && shadowstat::CheckSite(en), "entry jumps to the stub and is not hooked twice");
        expect(!memcmp(mem, shadowstat::RenderCode, 7) && mem[7] == 0xFF && mem[8] == 0x25, "trampoline runs the moved bytes, then resumes");
        expect(shadowstat::Unhook(en) && !shadowstat::CheckSite(en), "removal restores the original bytes");
        VirtualFree(en, 0, MEM_RELEASE); FreeLibrary(img);
    }
    static char mgr[shadowstat::OffDecalsToRender + 16];
    uint16_t queue[3] = { 5, 0xFFFF, 7 };
    *reinterpret_cast<uint16_t**>(mgr + shadowstat::OffQueue) = queue;
    *reinterpret_cast<int*>(mgr + shadowstat::OffQueueCount) = 3;
    *reinterpret_cast<int*>(mgr + shadowstat::OffDecalsToRender) = 12;
    shadowstat::g_orig = &fakeshadow::Orig;
    shadowstat::g_calls = shadowstat::g_busyCalls = shadowstat::g_decals = shadowstat::g_lists = 0;
    shadowstat::Hook(mgr, nullptr);
    queue[0] = queue[2] = 0xFFFF; *reinterpret_cast<int*>(mgr + shadowstat::OffDecalsToRender) = 0;
    shadowstat::Hook(mgr, nullptr);
    expect(fakeshadow::g_forwarded == 2, "every call reaches the original");
    expect(shadowstat::g_calls == 2 && shadowstat::g_busyCalls == 1, "calls and calls with work counted");
    expect(shadowstat::g_decals == 12 && shadowstat::g_lists == 2 && shadowstat::g_maxDecals == 12, "queued decals and sort orders counted");
    printf("shadow counters: %s\n", bad ? "FAILED" : "site matches the installed build, hook in and out, decals counted");
    return bad == 0;
}

#include "gcworker.h"
// The collector worker's hook in a copy of the installed engine.dll: the frame limiter's own two
// calls, reached from the main loop's return address through a frame like CEngine::Frame's, offer
// the state; the same calls from elsewhere, for no time or from another thread do not.
namespace fakesleep
{
static int g_sleeps, g_ready; static unsigned g_ms;
static void Sleep(unsigned ms) { g_sleeps++; g_ms = ms; }
static lua_State* State() { return reinterpret_cast<lua_State*>(16); }
static int Ready(lua_State*) { g_ready++; return 1; }
static int Step(lua_State*) { return 0; }
}
static bool TestGcWorkerHook()
{
    using namespace gcworker;
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: GC worker: %s\n", what); bad++; } };
    HMODULE img;
    unsigned char* en = CopyImage(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll", img);
    expect(en != nullptr, "installed engine.dll maps");
    if (!en) return false;
    void* sleep = reinterpret_cast<void*>(&fakesleep::Sleep);
    expect(CheckSite(en, sleep) != nullptr, "refused while the import is not ThreadSleep");
    expect(WriteSlot(en, sleep), "import slot written");
    const char* why = CheckSite(en, sleep);
    expect(!why, why ? why : "");
    expect(Start({ fakesleep::State, fakesleep::Ready, fakesleep::Step }, 3e6) && Hook(en, sleep), "worker starts, hook goes in");
    expect(CheckSite(en, sleep) != nullptr, "not hooked twice");
    DWORD old; VirtualProtect(en + 0x1000, 0x390000, PAGE_EXECUTE_READWRITE, &old);
    auto jump = [&](size_t from, unsigned char op, size_t to) { en[from] = op; int rel = int(to - (from + 5)); memcpy(en + from + 1, &rel, 4); };
    const unsigned char leave[] = { 0x48, 0x81, 0xC4, 0x80, 0, 0, 0, 0x5F, 0xC3 };   // add rsp,80h; pop rdi; ret
    const unsigned char in[] = { 0x48, 0x83, 0xEC, 0x28 }, out[] = { 0x48, 0x83, 0xC4, 0x28, 0xC3 };
    // each caller: sub rsp,28h; call CEngine::Frame; add rsp,28h; ret
    auto caller = [&](size_t ret) { memcpy(en + ret - 9, in, 4); jump(ret - 5, 0xE8, RvaFrame); memcpy(en + ret, out, 5); return reinterpret_cast<void (*)(unsigned)>(en + ret - 9); };
    auto loop = caller(RvaLoopRet), other = caller(RvaLoopRet + 0x40);
    auto limiter = [&](size_t ret) { memcpy(en + ret, leave, sizeof leave); jump(RvaFrame + sizeof FrameCode, 0xE9, ret - 6); FlushInstructionCache(GetCurrentProcess(), nullptr, 0); };
    for (size_t ret : { RvaRet2, RvaRet1 })   // the second first: its call lies behind the first one's return
    {
        limiter(ret);
        const uint64_t offers = g_offers; const int sleeps = fakesleep::g_sleeps;
        loop(5);  expect(g_offers == offers + 1 && fakesleep::g_sleeps == sleeps + 1 && fakesleep::g_ms == 5, "the limiter's sleep offers the state and sleeps as long");
        loop(0);  expect(g_offers == offers + 1 && fakesleep::g_sleeps == sleeps + 2, "a sleep of 0 does not");
        other(5); expect(g_offers == offers + 1 && fakesleep::g_sleeps == sleeps + 3, "nor one not called from the main loop");
        g_tid++; loop(5); g_tid--;
        expect(g_offers == offers + 1 && fakesleep::g_sleeps == sleeps + 4, "nor one on another thread");
        expect(g_turn == Game, "the state is back");
    }
    expect(Unhook() && *reinterpret_cast<void**>(en + RvaSleepSlot) == sleep, "removal restores the import");
    Stop();
    VirtualFree(en, 0, MEM_RELEASE); FreeLibrary(img);
    printf("GC worker: %s\n", bad ? "FAILED" : "limiter matches the installed build, only its sleeps under the main loop offer the state");
    return bad == 0;
}

#include "dispshadow.h"
// Displacement shadow vertices: the installed engine.dll is loaded, its own step (D8980) and
// the rewrite run on the same fake decals, fragments and mesh builder (fade clamped at both
// ends, a NaN, index stride 1, every component pointer advanced), and every byte written
// and every builder field must match. Then the step is hooked in the loaded engine, called
// through its entry, and removed.
namespace fakedisp
{
static float g_o[8] = { 0.25f, -0.5f, 1.0f / 3.0f, 2.5f, 10.0f, 1.0f / 7.0f, 300.0f, -3.0f };
static uint16_t g_lastShadow;
static void TexInfo(void*, float* o, uint16_t shadow) { memcpy(o, g_o, sizeof g_o); g_lastShadow = shadow; }
static void* g_vt[0x108 / 8 + 1];

// A mesh that takes kept vertices as the material system's does: it notes the blocks, and `Finish` writes the batch as the
// render thread would, over what the builder wrote.
struct KeptMesh
{
    unsigned char* memory = nullptr;
    std::vector<g64ms::KeptSpan> spans;
    int blocks = 0;
    void Finish(std::vector<unsigned char>& batch)
    {
        std::vector<unsigned char> out(batch.size());
        const int vertices = static_cast<int>(batch.size() / g64ms::kKeptMeshStride);
        g64ms::CopyWithKeptVertices(out.data(), batch.data(), vertices, spans.data(), static_cast<int>(spans.size()));
        memcpy(batch.data(), out.data(), size_t(vertices) * g64ms::kKeptMeshStride);
    }
};
static KeptMesh g_mesh;
static g64ms::KeptVertices* MakeKept(const g64ms::KeptVertex* v, int count)
{
    auto* copy = new g64ms::KeptVertex[size_t(count)];
    memcpy(copy, v, size_t(count) * sizeof *v);
    g_mesh.blocks++;
    return new g64ms::KeptVertices{ 1, count, copy };
}
static void ReleaseKept(g64ms::KeptVertices* b)
{
    if (--b->users) return;
    delete[] b->vertices;
    delete b;
    g_mesh.blocks--;
}
static bool TakeKept(g64ms::KeptVertices* b, void* destination)
{
    g_mesh.spans.push_back({ static_cast<int>((static_cast<unsigned char*>(destination) - g_mesh.memory) / g64ms::kKeptMeshStride), b });
    return true;
}
static constexpr g64ms::KeptVerticesApi g_keptApi{ &MakeKept, &ReleaseKept, &TakeKept };
static void** g_objVt = g_vt;          // the object: its first field is its vtable
static void* g_obj = &g_objVt;
}
static bool TestDispShadow()
{
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: displacement shadows: %s\n", what); bad++; } };
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    auto en = reinterpret_cast<unsigned char*>(LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll"));
    SetDllDirectoryW(nullptr);
    expect(en != nullptr, "installed engine.dll loads");
    if (!en) { printf("displacement shadows: FAILED\n"); return false; }
    const char* why = dispshadow::CheckSite(en);
    expect(!why, why ? why : "");
    if (why) { printf("displacement shadows: FAILED\n"); return false; }
    dispshadow::g_engine = en;

    // Fake decal and fragment tables, put into the loaded engine's globals.
    fakedisp::g_vt[0x108 / 8] = reinterpret_cast<void*>(&fakedisp::TexInfo);
    static char decals[4 * 0x1C], frags[6 * 0x18];
    static float verts[64 * 6];
    for (int i = 0; i < 64; i++)
    {
        float* v = verts + i * 6;
        v[0] = i * 1.5f; v[1] = -i * 0.75f; v[2] = 100.0f + i;   // position
        v[3] = i * 0.125f; v[4] = 1.0f - i * 0.0625f;              // shadow texture s, t
        v[5] = -20.0f + i * 3.7f;                                  // distance: fade below 0, inside, above 255
    }
    verts[9 * 6 + 5] = std::numeric_limits<float>::quiet_NaN();
    struct F { int n, first; uint16_t next; } fl[] = { { 3, 0, 1 }, { 7, 3, 2 }, { 4, 10, 3 }, { 12, 14, 0xFFFF }, { 5, 26, 0xFFFF } };
    for (int f = 0; f < 5; f++)
    {
        *reinterpret_cast<int*>(frags + f * 0x18) = fl[f].n;
        *reinterpret_cast<float**>(frags + f * 0x18 + 8) = verts + fl[f].first * 6;
        *reinterpret_cast<uint16_t*>(frags + f * 0x18 + 0x12) = fl[f].next;
    }
    *reinterpret_cast<uint16_t*>(decals + 1 * 0x1C + 0x14) = 77; *reinterpret_cast<uint16_t*>(decals + 1 * 0x1C + 0x16) = 0;
    *reinterpret_cast<uint16_t*>(decals + 2 * 0x1C + 0x14) = 78; *reinterpret_cast<uint16_t*>(decals + 2 * 0x1C + 0x16) = 4;
    *reinterpret_cast<uint16_t*>(decals + 3 * 0x1C + 0x14) = 79; *reinterpret_cast<uint16_t*>(decals + 3 * 0x1C + 0x16) = 0xFFFF;
    void* saved[3];
    const size_t g[3] = { dispshadow::RvaShadowMgr, dispshadow::RvaDecals, dispshadow::RvaFragments };
    void* fake[3] = { fakedisp::g_obj, decals, frags };
    for (int k = 0; k < 3; k++)
    {
        DWORD old; VirtualProtect(en + g[k], 8, PAGE_READWRITE, &old);
        memcpy(&saved[k], en + g[k], 8); memcpy(en + g[k], &fake[k], 8);
    }

    // Mesh builder and its buffers: everything goes through one arena so one compare covers all writes.
    static unsigned char arena[16384];
    alignas(16) static unsigned char mb[0x300];
    bool shadowLayout = false;   // the shadow material's own vertex: 32 bytes of position, colour, texcoord 0 and padding
    auto reset = [&]()
    {
        // The engine leaves the padding alone and the cache writes zeros there, so it starts as zeros.
        memset(arena, shadowLayout ? 0 : 0xCD, sizeof arena); memset(mb, 0, sizeof mb);
        const int strides[11] = { 36, 12, 4, 8, 8, 8, 8, 8, 8, 8, 0 };   // last texcoord pointer: a stride-0 dummy
        for (int k = 0; k < 11; k++)
        {
            *reinterpret_cast<unsigned char**>(mb + dispshadow::PtrOff[k]) = arena + 1024 * k + (k == 2 ? 2 : 0);
            *reinterpret_cast<int*>(mb + dispshadow::StrideOff[k]) = strides[k];
        }
        if (shadowLayout)
            for (int k = 0; k < 11; k++)
            {
                const bool present = k == 0 || k == 2 || k == 3;
                *reinterpret_cast<unsigned char**>(mb + dispshadow::PtrOff[k]) = k == 0 ? arena : k == 2 ? arena + 12 : k == 3 ? arena + 16 : arena + 15 * 1024;
                *reinterpret_cast<int*>(mb + dispshadow::StrideOff[k]) = present ? 32 : 0;
            }
        *reinterpret_cast<unsigned char**>(mb + dispshadow::MbIndexPtr) = arena + 12 * 1024;
        mb[dispshadow::MbIndexStride] = 1;
        *reinterpret_cast<uint16_t*>(mb + dispshadow::MbIndexBase) = 7;
        *reinterpret_cast<int*>(mb + dispshadow::MbIndexCur) = 3;
        *reinterpret_cast<int*>(mb + dispshadow::MbVertCur) = 5;
        *reinterpret_cast<int*>(mb + dispshadow::MbVertCount) = 9;
    };
    using Step = int (*)(void*, uint16_t, int);
    auto orig = reinterpret_cast<Step>(en + dispshadow::RvaStep);
    static unsigned char wantArena[sizeof arena], wantMb[sizeof mb];
    int same = 0, cases = 0;
    for (uint16_t decal : { uint16_t(1), uint16_t(2), uint16_t(3) })
        for (int first : { 0, 40, 65530 })
        {
            cases++;
            reset(); int r1 = orig(mb, decal, first); uint16_t s1 = fakedisp::g_lastShadow;
            memcpy(wantArena, arena, sizeof arena); memcpy(wantMb, mb, sizeof mb);
            reset(); fakedisp::g_lastShadow = 0; int r2 = dispshadow::Fast(reinterpret_cast<char*>(mb), decal, first);
            if (r1 == r2 && s1 == fakedisp::g_lastShadow && !memcmp(wantArena, arena, sizeof arena) && !memcmp(wantMb, mb, sizeof mb)) same++;
        }
    expect(same == cases, "every byte written and every builder field match the engine's own step");

    // The vertex cache: a decal is seen, then cached on its second unchanged draw, then copied out. Every draw must match
    // the engine's step, also after the shadow manager's 8 floats change.
    const auto matchesEngine = [&](uint16_t decal, int first)
    {
        reset(); const int r1 = orig(mb, decal, first);
        memcpy(wantArena, arena, sizeof arena); memcpy(wantMb, mb, sizeof mb);
        reset(); const int r2 = dispshadow::Fast(reinterpret_cast<char*>(mb), decal, first);
        return r1 == r2 && !memcmp(wantArena, arena, sizeof arena) && !memcmp(wantMb, mb, sizeof mb);
    };
    dispshadow::g_cache.clear();
    dispshadow::g_cacheOn = true;
    const uint64_t cachedBefore = dispshadow::g_cachedDecals.load();
    int cacheSame = 0, cacheCases = 0;
    for (int draw = 0; draw < 4; draw++)
    {
        shadowLayout = draw >= 2;
        for (uint16_t decal : { uint16_t(1), uint16_t(2), uint16_t(3) })
            for (int first : { 0, 40, 65530 }) { cacheCases++; cacheSame += matchesEngine(decal, first); }
    }
    shadowLayout = false;
    expect(cacheSame == cacheCases, "every draw through the cache writes what the engine's step writes");
    expect(dispshadow::g_cachedDecals.load() - cachedBefore == 2 * (4 * 3 - 1), "decals 1 and 2 come from the cache from their second draw on");
    const float savedO4 = fakedisp::g_o[4];
    fakedisp::g_o[4] = 12.5f;
    const uint64_t cachedMid = dispshadow::g_cachedDecals.load();
    expect(matchesEngine(1, 0) && dispshadow::g_cachedDecals.load() == cachedMid, "a changed fade is not answered from the cache");
    fakedisp::g_o[4] = savedO4;
    dispshadow::g_cacheOn = false;
    dispshadow::g_cache.clear();

    // The generation stub on the engine's own fragment allocation (D8140) and free (D8670), with the engine's real fragment
    // pool: fragments rebuilt into the same handle with other vertices must not be answered from the cache.
    unsigned char* cacheStub = nullptr;
    for (uintptr_t at = (reinterpret_cast<uintptr_t>(en) - 0x10000000) & ~uintptr_t(0xFFFF); !cacheStub && at < reinterpret_cast<uintptr_t>(en); at += 0x10000)
        cacheStub = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    expect(!dispshadow::CheckCacheSite(en), "the fragment allocation is the known build");
    expect(cacheStub && dispshadow::HookCache(en, cacheStub), "generation stub goes in");
    expect(dispshadow::CheckCacheSite(en) != nullptr, "the allocation is not hooked twice");
    {
        using AllocFragment = char* (*)(void*, uint16_t, int);
        using FreeFragments = void (*)(void*, uint16_t);
        const auto alloc = reinterpret_cast<AllocFragment>(en + dispshadow::RvaFragmentAlloc);
        const auto freeAll = reinterpret_cast<FreeFragments>(en + 0xD8670);
        memcpy(en + dispshadow::RvaFragments, &saved[2], 8);   // the engine's own pool
        uint16_t* head = reinterpret_cast<uint16_t*>(decals + 2 * 0x1C + 0x16);
        const uint16_t oldHead = *head;
        *head = 0xFFFF;
        const uint32_t gen0 = dispshadow::g_fragmentGeneration[2];
        char* fr = alloc(nullptr, 2, 3);
        memcpy(*reinterpret_cast<char**>(fr + 8), verts, 3 * 0x18);
        const uint16_t firstHandle = *head;
        expect(dispshadow::g_fragmentGeneration[2] == gen0 + 1, "the allocation counts a generation for its decal");
        dispshadow::g_cacheOn = true;
        int abaSame = 0;
        for (int draw = 0; draw < 3; draw++) abaSame += matchesEngine(2, 7);
        freeAll(nullptr, 2);
        expect(*head == 0xFFFF, "the engine's free leaves the decal without fragments");
        fr = alloc(nullptr, 2, 3);
        memcpy(*reinterpret_cast<char**>(fr + 8), verts + 20 * 6, 3 * 0x18);
        expect(*head == firstHandle, "the rebuilt fragment reuses the freed handle (the case a handle key cannot see)");
        const uint64_t cachedNow = dispshadow::g_cachedDecals.load();
        abaSame += matchesEngine(2, 7);
        expect(dispshadow::g_cachedDecals.load() == cachedNow, "the rebuilt decal is generated, not copied");
        for (int draw = 0; draw < 2; draw++) abaSame += matchesEngine(2, 7);
        expect(abaSame == 6, "every draw before and after the rebuild matches the engine's step");
        freeAll(nullptr, 2);
        *head = oldHead;
        memcpy(&saved[2], en + dispshadow::RvaFragments, 8);   // the pool grew: its new memory is what the engine frees at exit
        memcpy(en + dispshadow::RvaFragments, &fake[2], 8);
    }
    expect(!dispshadow::UnhookCache(en) && !dispshadow::CheckCacheSite(en), "removal restores the allocation's bytes");
    expect(!dispshadow::g_cacheOn && dispshadow::g_cache.empty(), "removal turns the cache off and frees it");
    if (cacheStub) VirtualFree(cacheStub, 0, MEM_RELEASE);

    // Speed on the 12-vertex fragment chain, the shape that dominates in the skybox.
    LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f);
    static unsigned char mb0[sizeof mb];
    auto time = [&](Step fn) { reset(); memcpy(mb0, mb, sizeof mb); QueryPerformanceCounter(&a); for (int i = 0; i < 20000; i++) { memcpy(mb, mb0, sizeof mb); fn(mb, 1, 0); } QueryPerformanceCounter(&b); return double(b.QuadPart - a.QuadPart) * 1e9 / f.QuadPart / 20000; };
    double tOrig = time(orig), tFast = time([](void* m, uint16_t d, int s) { return dispshadow::Fast(static_cast<char*>(m), d, s); });

    // Hooked in the loaded engine: a call through the engine's entry gives the same result.
    unsigned char* mem = nullptr;
    for (uintptr_t at = (reinterpret_cast<uintptr_t>(en) - 0x10000000) & ~uintptr_t(0xFFFF); !mem && at < reinterpret_cast<uintptr_t>(en); at += 0x10000)
        mem = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    expect(mem && dispshadow::HookSite(en, mem), "hook goes in");
    expect(dispshadow::CheckSite(en) != nullptr, "a rewritten step is not rewritten again");
    reset(); orig(mb, 2, 40); memcpy(wantArena, arena, sizeof arena);
    reset(); dispshadow::Fast(reinterpret_cast<char*>(mb), 2, 40);
    expect(!memcmp(wantArena, arena, sizeof arena), "a call through the engine's entry runs the rewrite");
    expect(!dispshadow::Unhook(en) && !dispshadow::CheckSite(en), "removal restores the original bytes");
    // An entry another module hooked after us is left to it, and the removal says so.
    expect(dispshadow::HookSite(en, mem), "hook goes in again");
    const unsigned char foreign[5] = { 0xE9, 0x10, 0x20, 0x30, 0x40 };
    dispshadow::Write(en + dispshadow::RvaStep, foreign, sizeof foreign);
    expect(dispshadow::Unhook(en) != nullptr && !memcmp(en + dispshadow::RvaStep, foreign, sizeof foreign), "a foreign jump at the entry is left and reported");
    dispshadow::Write(en + dispshadow::RvaStep, dispshadow::StepCode, sizeof foreign);

    // A skybox frame as shadow_stats measured it (202 decals, 22,000 fragments, 66,700 vertices): 200 decals of 110
    // three-vertex fragments, each fragment's vertices an allocation of its own between other allocations, drawn into the
    // shadow material's 32-byte vertex. Timed with warm caches and with the caches flushed before every frame, as after the rest
    // of a frame; the whole frame written through the cache must equal the engine's.
    constexpr int SkyDecals = 200, SkyFragments = 110, SkyFragmentsAll = SkyDecals * SkyFragments, SkyVertices = SkyFragmentsAll * 3, Stride = 32;
    std::vector<char> skyDecals(size_t(SkyDecals) * 0x1C), skyFrags(size_t(SkyFragmentsAll) * 0x18);
    std::vector<void*> allocations;
    uint32_t seed = 12345;
    const auto random = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    for (int f = 0; f < SkyFragmentsAll; f++)
    {
        allocations.push_back(malloc(64 + random() % 448));   // what the heap holds between the fragments
        auto* fv = static_cast<float*>(malloc(3 * 0x18));
        allocations.push_back(fv);
        for (int i = 0; i < 18; i++) fv[i] = float(random() % 100000) * 0.01f - 300.0f;
        char* rec = skyFrags.data() + size_t(f) * 0x18;
        *reinterpret_cast<int*>(rec) = 3;
        *reinterpret_cast<float**>(rec + 8) = fv;
        *reinterpret_cast<uint16_t*>(rec + 0x12) = (f % SkyFragments == SkyFragments - 1) ? uint16_t(0xFFFF) : uint16_t(f + 1);
    }
    for (int d = 0; d < SkyDecals; d++)
    {
        *reinterpret_cast<uint16_t*>(skyDecals.data() + d * 0x1C + 0x14) = uint16_t(d);
        *reinterpret_cast<uint16_t*>(skyDecals.data() + d * 0x1C + 0x16) = uint16_t(d * SkyFragments);
    }
    void* skyFake[2] = { skyDecals.data(), skyFrags.data() };
    memcpy(en + dispshadow::RvaDecals, &skyFake[0], 8); memcpy(en + dispshadow::RvaFragments, &skyFake[1], 8);
    std::vector<unsigned char> skyVb(size_t(SkyVertices) * Stride + 64), skyIb(size_t(SkyVertices) * 2 + 64), flush(64u << 20);
    alignas(16) static unsigned char skyMb[0x300];
    const auto skyReset = [&]
    {
        memset(skyMb, 0, sizeof skyMb);
        const int offsets[11] = { 0, 0, 12, 16, 0, 0, 0, 0, 0, 0, 0 };
        for (int k = 0; k < 11; k++)
        {
            *reinterpret_cast<unsigned char**>(skyMb + dispshadow::PtrOff[k]) = skyVb.data() + offsets[k];
            *reinterpret_cast<int*>(skyMb + dispshadow::StrideOff[k]) = k == 0 || k == 2 || k == 3 ? Stride : 0;
        }
        *reinterpret_cast<unsigned char**>(skyMb + dispshadow::MbIndexPtr) = skyIb.data();
        skyMb[dispshadow::MbIndexStride] = 1;
    };
    const auto skyFrame = [&](Step fn) { skyReset(); int first = 0; for (int d = 0; d < SkyDecals; d++) first = fn(skyMb, uint16_t(d), first) & 0x7FFF; };
    const auto fastStep = [](void* m, uint16_t d, int s) { return dispshadow::Fast(static_cast<char*>(m), d, s); };
    const auto skyTime = [&](Step fn, bool cold)
    {
        constexpr int Frames = 40;
        double total = 0;
        for (int i = 0; i < Frames; i++)
        {
            if (cold) for (size_t at = 0; at < flush.size(); at += 64) flush[at]++;
            QueryPerformanceCounter(&a); skyFrame(fn); QueryPerformanceCounter(&b);
            total += double(b.QuadPart - a.QuadPart);
        }
        return total * 1000.0 / f.QuadPart / Frames;
    };
    skyFrame(orig);
    const std::vector<unsigned char> wantVb = skyVb, wantIb = skyIb;
    dispshadow::g_cache.clear();
    dispshadow::g_cacheOn = true;
    int framesSame = 0;
    for (int frame = 0; frame < 3; frame++)
    {
        std::fill(skyVb.begin(), skyVb.end(), 0); std::fill(skyIb.begin(), skyIb.end(), 0);
        skyFrame(fastStep);
        framesSame += skyVb == wantVb && skyIb == wantIb;
    }
    expect(framesSame == 3, "a whole skybox frame through the cache equals the engine's (seen, cached, copied)");
    const double skyCachedWarm = skyTime(fastStep, false), skyCachedCold = skyTime(fastStep, true);

    // The same frames with the mesh keeping the vertices: what the render thread writes, the indices and the builder must match.
    unsigned char wantSkyMb[sizeof skyMb];
    std::fill(skyVb.begin(), skyVb.end(), 0);
    skyFrame(fastStep);
    memcpy(wantSkyMb, skyMb, sizeof skyMb);
    dispshadow::g_keptApi = &fakedisp::g_keptApi;
    fakedisp::g_mesh.memory = skyVb.data();
    int keptSame = 0;
    const uint64_t keptBefore = dispshadow::g_keptDecals.load();
    for (int frame = 0; frame < 3; frame++)
    {
        std::fill(skyVb.begin(), skyVb.end(), static_cast<unsigned char>(0)); std::fill(skyIb.begin(), skyIb.end(), static_cast<unsigned char>(0));
        if (frame == 1) dispshadow::g_fragmentGeneration[7]++;       // one decal rebuilt: written by the builder between kept ones
        fakedisp::g_mesh.spans.clear();
        skyFrame(fastStep);
        fakedisp::g_mesh.Finish(skyVb);
        keptSame += skyVb == wantVb && skyIb == wantIb && !memcmp(wantSkyMb, skyMb, sizeof skyMb);
    }
    expect(keptSame == 3, "a skybox frame whose vertices the mesh keeps gives the same vertices, indices and builder");
    expect(dispshadow::g_keptDecals.load() - keptBefore == 3 * SkyDecals - 1, "every decal but the rebuilt one is kept, not copied");
    const auto keptStep = [](void* m, uint16_t d, int s) { if (!d) fakedisp::g_mesh.spans.clear(); return dispshadow::Fast(static_cast<char*>(m), d, s); };
    const double skyKeptWarm = skyTime(keptStep, false), skyKeptCold = skyTime(keptStep, true);
    fakedisp::g_mesh.spans.clear();
    dispshadow::ClearCache();
    expect(fakedisp::g_mesh.blocks == 0, "clearing the cache gives every block back");
    dispshadow::g_keptApi = nullptr;
    dispshadow::g_cacheOn = false;
    const double skyOrigWarm = skyTime(orig, false), skyOrigCold = skyTime(orig, true);
    const double skyFastWarm = skyTime(fastStep, false), skyFastCold = skyTime(fastStep, true);
    for (void* p : allocations) free(p);

    for (int k = 0; k < 3; k++) memcpy(en + g[k], &saved[k], 8);
    printf("displacement shadows: %s (%d/%d cases identical; %.0f ns -> %.0f ns per decal)\n", bad ? "FAILED" : "engine step and rewrite write the same bytes", same, cases, tOrig, tFast);
    printf("  skybox frame (200 decals, 22,000 fragments, 66,000 vertices), ms warm / cold: engine %.3f / %.3f, rewrite %.3f / %.3f, cached %.3f / %.3f, kept %.3f / %.3f\n",
           skyOrigWarm, skyOrigCold, skyFastWarm, skyFastCold, skyCachedWarm, skyCachedCold, skyKeptWarm, skyKeptCold);
    return bad == 0;
}

#include "modelrefresh.h"
// Model refresh after an addon mount: the installed engine.dll's own function and the rewrite run against
// the same recording model cache and client/server objects, for an error model, a loaded model and a name
// the cache does not give a handle for; the cache calls from the lock on must be the same, and the entity
// walks may only come before the flush, and only for the error model. The walks of the installed client.dll
// and server.dll must be the known build, and their own __RTDynamicCast must accept an animating entity and
// refuse a plain one. The narrowed walk is checked on synthetic entities: it drops exactly those holding the
// model (own model, include in the virtual model, cached header), and is timed against the shipped walk
// shape (every animating entity dropped once per model of the mount).
namespace fakerefresh
{
static std::string g_log;
static void Note(const char* format, ...)
{
    char line[96];
    va_list args; va_start(args, format); vsnprintf(line, sizeof line, format, args); va_end(args);
    g_log += line; g_log += ' ';
}
constexpr uint16_t ErrorHandle = 7, LoadedHandle = 8;
static char g_header[16];
static uint16_t FindMdl(void*, const char* name)
{
    const uint16_t h = !strcmp(name, "models/err.mdl") ? ErrorHandle : !strcmp(name, "models/ok.mdl") ? LoadedHandle : 0;
    Note("find=%u", h); return h;
}
static int Release(void*, unsigned h) { Note("release(%u)", h); return 0; }
static void* GetStudioHdr(void*, unsigned h) { Note("hdr(%u)", h); return g_header; }
static void* GetVCollide(void*, unsigned h) { Note("vcollide(%u)", h); return nullptr; }
static bool IsErrorModel(void*, unsigned h) { Note("error(%u)", h); return h == ErrorHandle; }
static void Flush(void*, unsigned h, int flags) { Note("flush(%u,%x)", h, flags); }
static void BeginLock(void*) { Note("lock"); }
static void EndLock(void*) { Note("unlock"); }
static bool IsDataLoaded(void*, unsigned h, int type) { Note("loaded(%u,%d)", h, type); return true; }
static void ResetError(void*, unsigned h) { Note("reset(%u)", h); }
static void* g_cacheVt[46];
static void** g_cache = g_cacheVt;
static void ClientDrop(void*, const char* name) { Note("client(%s)", name); }
static void ServerDrop(void*, const char* name) { Note("server(%s)", name); }
static void* g_clientVt[66], *g_serverVt[36];
static void** g_client = g_clientVt, **g_server = g_serverVt;

// Synthetic entities for the narrowed walk: a list, a cast that knows which are animating, a drop that does what
// InvalidateMdlCache does to the two fields.
struct Studio { const void* root; const char* virtualModel; const void** headers; char pad[8]; int count; };
// What an entity is depends on its class, as with the game's; `vftable` is only an address. An odd class has its animating part
// behind the start of the object, where the fields are then read.
struct Class { alignas(16) bool animating; ptrdiff_t offset; };
static Class g_animating = { true, 0 }, g_plain = { false, 0 };
struct Entity { const Class* vftable; uint16_t handle; Studio* studio; bool dropped; };
static std::vector<Entity>* g_entities;
static void* Next(void*, void* previous)
{
    Entity* e = previous ? static_cast<Entity*>(previous) + 1 : g_entities->data();
    return e < g_entities->data() + g_entities->size() ? e : nullptr;
}
static size_t g_casts;
static void* Cast(void* object, long, void*, void*, int)
{
    g_casts++;
    const Class* c = *static_cast<const Class**>(object);
    return c->animating ? static_cast<char*>(object) + c->offset : nullptr;
}
static void Invalidate(void* animating)
{
    auto* e = static_cast<Entity*>(animating);
    if (e->handle == 0xFFFF) return;
    e->handle = 0xFFFF; e->studio = nullptr; e->dropped = true;
}
}
static bool TestModelRefresh()
{
    using namespace fakerefresh;
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: model refresh: %s\n", what); bad++; } };
    const wchar_t* game = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    SetDllDirectoryW((std::wstring(game) + L"\\bin\\win64").c_str());
    auto en = reinterpret_cast<unsigned char*>(LoadLibraryW((std::wstring(game) + L"\\bin\\win64\\engine.dll").c_str()));
    auto cl = reinterpret_cast<unsigned char*>(LoadLibraryW((std::wstring(game) + L"\\garrysmod\\bin\\win64\\client.dll").c_str()));
    auto sv = reinterpret_cast<unsigned char*>(LoadLibraryW((std::wstring(game) + L"\\garrysmod\\bin\\win64\\server.dll").c_str()));
    SetDllDirectoryW(nullptr);
    expect(en && cl && sv, "installed engine.dll, client.dll and server.dll load");
    if (!en || !cl || !sv) { printf("model refresh: FAILED\n"); return false; }
    const char* why = modelrefresh::CheckSite(en);
    expect(!why, why ? why : "");
    expect(modelrefresh::KnownWalk(cl, modelrefresh::ClientWalk), "the client's entity walk is the known build");
    expect(modelrefresh::KnownWalk(sv, modelrefresh::ServerWalk), "the server's entity walk is the known build");
    if (bad) { printf("model refresh: FAILED\n"); return false; }

    // The DLLs' own casts: an object with the animating class's vtable passes, one of the base entity's does not.
    struct { void* vt; char body[0x40]; } animating = {}, plain = {};
    const modelrefresh::Walker cw = modelrefresh::Resolve(cl, modelrefresh::ClientWalk), sw = modelrefresh::Resolve(sv, modelrefresh::ServerWalk);
    animating.vt = cl + 0x692F78; plain.vt = cl + 0x698620;   // C_BaseAnimating, C_BaseEntity (RTTI)
    expect(cw.cast(&animating, 0, cw.sourceType, cw.animatingType, 0) == &animating && !cw.cast(&plain, 0, cw.sourceType, cw.animatingType, 0),
        "the client's cast takes a C_BaseAnimating and refuses a C_BaseEntity");
    animating.vt = sv + 0x91C4E8; plain.vt = sv + 0x921898;   // CBaseAnimating, CBaseEntity
    expect(sw.cast(&animating, 0, sw.sourceType, sw.animatingType, 0) == &animating && !sw.cast(&plain, 0, sw.sourceType, sw.animatingType, 0),
        "the server's cast takes a CBaseAnimating and refuses a CBaseEntity");

    // The engine's function and the rewrite on the same fakes.
    g_cacheVt[modelrefresh::SlotFindMdl / 8] = reinterpret_cast<void*>(&FindMdl);
    g_cacheVt[modelrefresh::SlotRelease / 8] = reinterpret_cast<void*>(&Release);
    g_cacheVt[modelrefresh::SlotGetStudioHdr / 8] = reinterpret_cast<void*>(&GetStudioHdr);
    g_cacheVt[modelrefresh::SlotGetVCollide / 8] = reinterpret_cast<void*>(&GetVCollide);
    g_cacheVt[modelrefresh::SlotIsErrorModel / 8] = reinterpret_cast<void*>(&IsErrorModel);
    g_cacheVt[modelrefresh::SlotFlushHandle / 8] = reinterpret_cast<void*>(&Flush);
    g_cacheVt[modelrefresh::SlotBeginLock / 8] = reinterpret_cast<void*>(&BeginLock);
    g_cacheVt[modelrefresh::SlotEndLock / 8] = reinterpret_cast<void*>(&EndLock);
    g_cacheVt[modelrefresh::SlotIsDataLoaded / 8] = reinterpret_cast<void*>(&IsDataLoaded);
    g_cacheVt[modelrefresh::SlotResetErrorModel / 8] = reinterpret_cast<void*>(&ResetError);
    g_clientVt[modelrefresh::ClientDropSlot / 8] = reinterpret_cast<void*>(&ClientDrop);
    g_serverVt[modelrefresh::ServerDropSlot / 8] = reinterpret_cast<void*>(&ServerDrop);
    const size_t globals[3] = { modelrefresh::RvaModelCache, modelrefresh::RvaClientDll, modelrefresh::RvaServerDll };
    void* fakes[3] = { &g_cache, &g_client, &g_server };
    void* saved[3];
    for (int k = 0; k < 3; k++)
    {
        DWORD old; VirtualProtect(en + globals[k], 8, PAGE_READWRITE, &old);
        memcpy(&saved[k], en + globals[k], 8); memcpy(en + globals[k], &fakes[k], 8);
    }
    using RefreshFn = void (*)(void*, const char*);
    const auto stock = reinterpret_cast<RefreshFn>(en + modelrefresh::RvaRefresh);
    modelrefresh::g_engine = en;
    // From the lock on, less the two lookups (the rewrite makes them before the lock: they change nothing).
    auto fromLock = [](const std::string& log)
    {
        std::string out;
        size_t at = log.find("lock ");
        while (at != std::string::npos && at < log.size())
        {
            const size_t end = log.find(' ', at);
            const std::string token = log.substr(at, end - at);
            if (token.rfind("find=", 0) != 0 && token.rfind("error(", 0) != 0) out += token + ' ';
            at = end == std::string::npos ? end : end + 1;
        }
        return out;
    };
    auto run = [](RefreshFn fn, const char* name) { g_log.clear(); fn(nullptr, name); return g_log; };
    for (const char* name : { "models/err.mdl", "models/ok.mdl", "models/none.mdl" })
    {
        const std::string want = run(stock, name), got = run(&modelrefresh::Refresh, name);
        expect(fromLock(want) == fromLock(got), (std::string("the cache calls from the lock on are the engine's for ") + name + ": " + want + "| " + got).c_str());
        const bool drops = got.find("client(") != std::string::npos && got.find("server(") != std::string::npos;
        const bool error = !strcmp(name, "models/err.mdl");
        expect(drops == error && (!error || (got.find("client(") < got.find("lock ") && got.find("server(") < got.find("lock "))),
            (std::string("entities are dropped before the flush and only for an error model: ") + got).c_str());
        expect(want.find("client(") == 0, "the engine's own function drops every time (the cost removed)");
    }

    // Through the hooked entry.
    unsigned char* mem = nullptr;
    for (uintptr_t at = (reinterpret_cast<uintptr_t>(en) - 0x10000000) & ~uintptr_t(0xFFFF); !mem && at < reinterpret_cast<uintptr_t>(en); at += 0x10000)
        mem = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    expect(mem && modelrefresh::HookSite(en, mem) && modelrefresh::CheckSite(en), "hook goes in once");
    const std::string hooked = run(stock, "models/ok.mdl");
    expect(hooked == run(&modelrefresh::Refresh, "models/ok.mdl"), "a call through the engine's entry runs the rewrite");
    expect(!modelrefresh::Unhook(en) && !modelrefresh::CheckSite(en), "removal restores the original bytes");
    for (int k = 0; k < 3; k++) memcpy(en + globals[k], &saved[k], 8);

    // The narrowed walk on synthetic entities. Virtual models: one including the error model (group 1), one not.
    const uint16_t target = 300;
    static char header[64], other[64];
    alignas(8) static char vmWith[0x110], vmWithout[0x110], groupsWith[2 * 0xE8], groupsWithout[2 * 0xE8];
    auto group = [](char* groups, int i, uint64_t h) { memcpy(groups + i * 0xE8, &h, 8); };
    group(groupsWith, 0, 5); group(groupsWith, 1, target);
    group(groupsWithout, 0, 6); group(groupsWithout, 1, 9);
    auto vm = [](char* model, char* groups) { memcpy(model + 0x90, &groups, 8); int two = 2; memcpy(model + 0xA0, &two, 4); };
    vm(vmWith, groupsWith); vm(vmWithout, groupsWithout);
    static const void* cachedTarget[2] = { other, header }, *cachedOther[2] = { other, nullptr };
    static Studio sOwn = { header, nullptr, nullptr, {}, 0 }, sInclude = { other, vmWith, cachedOther, {}, 2 }, sCached = { other, nullptr, cachedTarget, {}, 2 },
                  sNone = { other, vmWithout, cachedOther, {}, 2 };
    std::vector<Entity> entities = {
        { &g_animating, target, &sOwn, false },  { &g_animating, 5, &sInclude, false }, { &g_animating, 11, &sCached, false }, { &g_animating, 6, &sNone, false },
        { &g_plain, target, nullptr, false }, { &g_animating, 0xFFFF, nullptr, false }, { &g_animating, 12, nullptr, false },
    };
    g_entities = &entities;
    modelrefresh::Walker fake = { nullptr, nullptr, &Next, &Cast, nullptr, nullptr, &Invalidate, offsetof(Entity, handle), offsetof(Entity, studio) };
    modelrefresh::DropHolders(fake, target, header);
    const bool wantDropped[] = { true, true, true, false, false, false, false };
    int right = 0;
    for (size_t i = 0; i < entities.size(); i++) right += entities[i].dropped == wantDropped[i];
    expect(right == 7, "dropped: own model, include of the virtual model, cached include header; kept: others, non-animating");

    // One cast per class against one per entity: 2,000 lists of up to 400 entities, of few classes and of more than the table holds,
    // whose animating parts start at different places. The same parts are invalidated, in the same order.
    {
        struct Part { uint16_t handle; Studio* studio; };
        struct Wide { const Class* vftable; char pad[8]; Part parts[3]; };
        static std::vector<Wide>* wides;
        static std::vector<void*>* invalidated;
        struct WideList
        {
            static void* Next(void*, void* previous)
            {
                Wide* e = previous ? static_cast<Wide*>(previous) + 1 : wides->data();
                return e < wides->data() + wides->size() ? e : nullptr;
            }
            static void Drop(void* part) { invalidated->push_back(part); }
        };
        const modelrefresh::Walker wide = { nullptr, nullptr, &WideList::Next, &Cast, nullptr, nullptr, &WideList::Drop, offsetof(Part, handle), offsetof(Part, studio) };
        std::vector<Class> classes(700);
        for (size_t i = 0; i < classes.size(); i++) classes[i] = { i % 3 != 0, ptrdiff_t(offsetof(Wide, parts) + i % 2 * sizeof(Part)) };
        Studio* const studioOf[] = { &sOwn, &sInclude, &sCached, &sNone, nullptr };
        const uint16_t handles[] = { target, 5, 11, 6, 0xFFFF };
        uint32_t random = 1;
        auto below = [&random](uint32_t n) { random = random * 1664525 + 1013904223; return (random >> 8) % n; };
        size_t entitiesSeen = 0, castsMade = 0, drops = 0;
        int different = 0;
        for (int list = 0; list < 2000; list++)
        {
            std::vector<Wide> all(below(401));
            const uint32_t kinds = list % 2 ? 8 : uint32_t(classes.size());
            for (Wide& e : all)
            {
                e.vftable = &classes[below(kinds)];
                for (Part& part : e.parts) part = { handles[below(5)], studioOf[below(5)] };
            }
            wides = &all;
            std::vector<void*> want, got;
            modelrefresh::IncludeSearch includes(target);
            for (void* e = wide.next(nullptr, nullptr); e; e = wide.next(nullptr, e))
                if (void* part = Cast(e, 0, nullptr, nullptr, 0); part && modelrefresh::HoldsModel(part, wide.handleOffset, wide.studioOffset, target, header, includes)) want.push_back(part);
            invalidated = &got;
            g_casts = 0;
            modelrefresh::DropHolders(wide, target, header);
            different += want != got;
            entitiesSeen += all.size(); castsMade += g_casts; drops += got.size();
        }
        expect(!different && drops > 1000, "one cast per class drops the entities one cast per entity drops, in the same order");
        printf("  one cast per class: %zu casts for %zu entities, %zu dropped, %d of 2000 lists differ\n", castsMade, entitiesSeen, drops, different);
    }

    // Cost of a mount of 300 models, 10 of them error models, with 4,000 entities of which 2,500 animate, on the
    // client's real __RTDynamicCast (objects carry the real vtables): the shipped shape walks and casts for every
    // model and drops every animating entity; the rewrite walks for the 10 error models only.
    struct Real { void* vt; uint16_t handle; Studio* studio; };
    std::vector<Real> reals(4000);
    std::vector<Studio> studios(reals.size(), sNone);
    for (size_t i = 0; i < reals.size(); i++) reals[i] = { cl + (i % 8 < 5 ? 0x692F78 : 0x698620), uint16_t(20 + i % 900), &studios[i] };
    static std::vector<Real>* g_reals; g_reals = &reals;
    struct RealList
    {
        static void* Next(void*, void* previous)
        {
            Real* e = previous ? static_cast<Real*>(previous) + 1 : g_reals->data();
            return e < g_reals->data() + g_reals->size() ? e : nullptr;
        }
        static void Drop(void* animating) { auto* e = static_cast<Real*>(animating); if (e->handle != 0xFFFF) { e->handle = 0xFFFF; e->studio = nullptr; } }
    };
    modelrefresh::Walker real = { nullptr, nullptr, &RealList::Next, cw.cast, cw.sourceType, cw.animatingType, &RealList::Drop, offsetof(Real, handle), offsetof(Real, studio) };
    LARGE_INTEGER f, a, b, c; QueryPerformanceFrequency(&f);
    auto reset = [&] { for (size_t i = 0; i < reals.size(); i++) { reals[i].handle = uint16_t(20 + i % 900); reals[i].studio = &studios[i]; } };
    QueryPerformanceCounter(&a);
    for (int model = 0; model < 300; model++)
        for (void* e = real.next(nullptr, nullptr); e; e = real.next(nullptr, e))
            if (void* an = real.cast(e, 0, real.sourceType, real.animatingType, 0)) real.invalidate(an);
    QueryPerformanceCounter(&b);
    int kept = 0;
    for (const Real& r : reals) kept += r.handle != 0xFFFF;
    reset();
    for (int model = 0; model < 10; model++) modelrefresh::DropHolders(real, uint16_t(20 + model), nullptr);
    QueryPerformanceCounter(&c);
    int keptNarrow = 0, users = 0;
    for (size_t i = 0; i < reals.size(); i++)
    {
        keptNarrow += reals[i].handle != 0xFFFF && i % 8 < 5;
        users += i % 8 < 5 && i % 900 < 10;
    }
    const double shippedMs = (b.QuadPart - a.QuadPart) * 1e3 / f.QuadPart, rewrittenMs = (c.QuadPart - b.QuadPart) * 1e3 / f.QuadPart;
    expect(kept == 4000 - 2500 && keptNarrow == 2500 - users, "the shipped shape drops every animating entity, the rewrite only the users of the error models");

    printf("model refresh: %s (mount of 300 models, 10 of them error models, 4000 entities: walks %.1f ms -> %.2f ms; "
           "animating entities whose model data is thrown away 2500 -> %d)\n",
        bad ? "FAILED" : "same cache calls; entities dropped only for error models and only their users", shippedMs, rewrittenMs, users);
    return bad == 0;
}

#include "glyphlookup.h"
#include <algorithm>
#include <random>
// Glyph lookups: the installed vguimatsurface.dll is loaded and its own text functions run on
// fake fonts and caches, before and after the rewrite: CWin32Font::GetCharABCWidths (98B20) for
// every cached character, also through the trampoline, and GetTextureForChar (DEC0) for every
// cached glyph in all three draw types, with the font manager's amalgam table pointed at fake
// fonts (one of them additive). Outputs must match. Misses, which go on to GDI and the material
// system, are checked on the walks alone against the stock loop rebuilt from the module's own
// less functions and node accessors (also with a less function that is not the stock one), and
// the cases the fast path hands on (a glyph not rendered yet, a character not cached, a bitmap
// font) against a recording stand-in for GetTextureForChars. Characters are looked up in a
// shuffled order, as text asks for them. Then the time per character before and after.
namespace fakeglyph
{
constexpr size_t AbcTree = 0x40, CacheTree = 0xC00, CachePages = 0xC28;
constexpr int AbcChars = 200, Glyphs = 3000, Fonts = 3;

// A CUtlRBTree<T, unsigned short> laid out as the module reads it, balanced by construction (the searches do not
// read the colours). `fill(node, i)` writes the element of the i-th key in order.
template <class Fill>
static void BuildTree(char* tree, void* less, std::vector<char>& nodes, size_t nodeSize, int count, Fill fill)
{
    nodes.assign(size_t(count) * nodeSize, 0);
    auto link = [&](int i, size_t at) -> uint16_t& { return *reinterpret_cast<uint16_t*>(nodes.data() + size_t(i) * nodeSize + at); };
    auto build = [&](auto& self, int lo, int hi, int parent) -> uint16_t {
        if (lo > hi) return 0xFFFF;
        const int mid = (lo + hi) / 2;
        fill(nodes.data() + size_t(mid) * nodeSize, mid);
        link(mid, 4) = static_cast<uint16_t>(parent);
        link(mid, 0) = self(self, lo, mid - 1, mid);
        link(mid, 2) = self(self, mid + 1, hi, mid);
        return static_cast<uint16_t>(mid);
    };
    *reinterpret_cast<void**>(tree + glyphlookup::TreeLess) = less;
    *reinterpret_cast<char**>(tree + glyphlookup::TreeNodes) = nodes.data();
    *reinterpret_cast<int*>(tree + 0x10) = count;                                         // nodes allocated
    *reinterpret_cast<uint16_t*>(tree + glyphlookup::TreeRoot) = build(build, 0, count - 1, 0xFFFF);
    *reinterpret_cast<uint16_t*>(tree + 0x1A) = static_cast<uint16_t>(count);
    *reinterpret_cast<uint16_t*>(tree + 0x1C) = 0xFFFF;                                  // no free node
    *reinterpret_cast<uint16_t*>(tree + 0x1E) = static_cast<uint16_t>(count - 1);       // last allocated
}

struct FakeFont { void** vtable; int flags; };
static int Flags(const FakeFont* font) { return font->flags; }
static void* g_fontVt[16];
static int g_handedOn;
static bool HandOn(char*, int, int, const wchar_t*, int*, float**, int) { g_handedOn++; return false; }
}

static bool TestGlyphLookup()
{
    using namespace fakeglyph;
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: glyph lookups: %s\n", what); bad++; } };
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    auto mod = reinterpret_cast<unsigned char*>(LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\vguimatsurface.dll"));
    SetDllDirectoryW(nullptr);
    expect(mod != nullptr, "installed vguimatsurface.dll loads");
    if (!mod) { printf("glyph lookups: FAILED\n"); return false; }
    const char* why = glyphlookup::CheckSite(mod);
    expect(!why, why ? why : "");
    if (why) { printf("glyph lookups: FAILED\n"); return false; }
    glyphlookup::g_abcLess = reinterpret_cast<glyphlookup::LessFn>(mod + glyphlookup::RvaAbcLess);
    glyphlookup::g_glyphLess = reinterpret_cast<glyphlookup::LessFn>(mod + glyphlookup::RvaGlyphLess);
    std::mt19937 rng(18);

    // Width cache: characters spread over the BMP, each with its own a, b, c.
    std::vector<uint16_t> chars;
    while (chars.size() < AbcChars)
    {
        uint16_t ch = static_cast<uint16_t>(rng() % 0xFFFE);
        if (std::find(chars.begin(), chars.end(), ch) == chars.end()) chars.push_back(ch);
    }
    std::sort(chars.begin(), chars.end());
    alignas(16) static char font[0x100];
    std::vector<char> abcNodes;
    BuildTree(font + AbcTree, mod + glyphlookup::RvaAbcLess, abcNodes, glyphlookup::AbcNodeSize, AbcChars, [&](char* node, int i) {
        *reinterpret_cast<uint16_t*>(node + 8) = chars[i];
        *reinterpret_cast<int16_t*>(node + 0xA) = static_cast<int16_t>(i * 3 - 250);   // b
        node[0xC] = static_cast<char>(i - 100);                                       // a
        node[0xD] = static_cast<char>(50 - i);                                        // c
    });

    // Glyph cache: (font, character) pairs over three fonts, each with a page and texture coordinates.
    struct GlyphKey { uint32_t font; uint16_t ch; };
    std::vector<GlyphKey> glyphs;
    for (int f = 1; f <= Fonts; f++)
        for (int i = 0; i < Glyphs / Fonts; i++) glyphs.push_back({ uint32_t(f), static_cast<uint16_t>(32 + i * 7) });
    static char cache[0x1000];
    std::vector<char> glyphNodes;
    BuildTree(cache + CacheTree, mod + glyphlookup::RvaGlyphLess, glyphNodes, glyphlookup::GlyphNodeSize, Glyphs, [&](char* node, int i) {
        *reinterpret_cast<uint32_t*>(node + 8) = glyphs[i].font;
        *reinterpret_cast<uint16_t*>(node + 0xC) = glyphs[i].ch;
        *reinterpret_cast<int*>(node + 0x10) = i % 16;                                // page
        float* uv = reinterpret_cast<float*>(node + 0x14);
        uv[0] = i * 0.001f; uv[1] = 0.5f; uv[2] = uv[0] + 0.01f; uv[3] = 0.75f;
    });
    static int16_t pages[16 * 8];
    for (int i = 0; i < 16 * 8; i++) pages[i] = static_cast<int16_t>(1000 + i);
    *reinterpret_cast<int16_t**>(cache + CachePages) = pages;

    // The font manager's amalgams: font handles 1-3, each one range over the whole BMP to a fake font of its own; font 2
    // is additive (flag 100h), none is a bitmap font (flag 800h).
    g_fontVt[0x50 / 8] = reinterpret_cast<void*>(&Flags);
    struct Range { int min, max; FakeFont* font; };
    static FakeFont fakeFonts[Fonts + 1];
    static Range ranges[Fonts + 1];
    static char amalgams[(Fonts + 1) * 0x48];
    for (int f = 0; f <= Fonts; f++)
    {
        fakeFonts[f] = { g_fontVt, f == 2 ? 0x100 : 0 };
        ranges[f] = { 0, 0xFFFF, &fakeFonts[f] };
        *reinterpret_cast<Range**>(amalgams + f * 0x48) = &ranges[f];
        *reinterpret_cast<int*>(amalgams + f * 0x48 + 0x10) = 1;
    }
    char* manager = reinterpret_cast<char* (*)()>(mod + 0x974A0)();
    char savedManager[0x18];
    memcpy(savedManager, manager, sizeof savedManager);
    *reinterpret_cast<char**>(manager) = amalgams;
    *reinterpret_cast<int*>(manager + 0x10) = Fonts + 1;

    using AbcFn = void (*)(void*, int, int*, int*, int*);
    using GlyphFn = bool (*)(void*, int, int, wchar_t, int*, float**);
    const auto abc = reinterpret_cast<AbcFn>(mod + 0x98B20);
    const auto glyph = reinterpret_cast<GlyphFn>(mod + 0xDEC0);
    std::vector<uint16_t> charOrder = chars;
    std::vector<GlyphKey> glyphOrder = glyphs;
    std::shuffle(charOrder.begin(), charOrder.end(), rng);
    std::shuffle(glyphOrder.begin(), glyphOrder.end(), rng);
    auto runAbc = [&](std::vector<int>& out) {
        out.clear();
        for (uint16_t ch : charOrder) { int a = 7, b = 7, c = 7; abc(font, ch, &a, &b, &c); out.insert(out.end(), { a, b, c }); }
    };
    auto runGlyphs = [&](std::vector<intptr_t>& out) {
        out.clear();
        for (int type = 0; type <= 2; type++)
            for (const GlyphKey& k : glyphOrder)
            {
                int id = -1; float* uv = nullptr;
                const bool ok = glyph(cache, int(k.font), type, static_cast<wchar_t>(k.ch), &id, &uv);
                out.insert(out.end(), { intptr_t(ok), intptr_t(id), reinterpret_cast<intptr_t>(uv) });
            }
    };
    std::vector<int> abcStock, abcNew;
    std::vector<intptr_t> glyphStock, glyphNew;
    runAbc(abcStock);
    runGlyphs(glyphStock);

    // The walks alone, hits and misses, against the stock loop built from the module's less functions and node accessors.
    using Links = const uint16_t* (*)(const char* tree, uint16_t index);
    auto stockFind = [](const char* tree, const void* key, size_t nodeSize, Links links) {
        const auto less = *reinterpret_cast<const glyphlookup::LessFn*>(tree);
        uint16_t i = *reinterpret_cast<const uint16_t*>(tree + glyphlookup::TreeRoot);
        while (i != 0xFFFF)
        {
            const char* element = *reinterpret_cast<char* const*>(tree + 8) + size_t(i) * nodeSize + 8;
            if (less(key, element)) i = links(tree, i)[0];
            else if (less(element, key)) i = links(tree, i)[1];
            else break;
        }
        return i;
    };
    const auto abcLinks = reinterpret_cast<Links>(mod + 0x99770), glyphLinks = reinterpret_cast<Links>(mod + 0xF340);
    int walks = 0, walksSame = 0, misses = 0;
    for (int k = 0; k < 0x10000; k += 3)
    {
        const uint32_t key[2] = { uint32_t(k), 0 };
        const uint16_t want = stockFind(font + AbcTree, key, glyphlookup::AbcNodeSize, abcLinks);
        walks++; walksSame += glyphlookup::FindAbc(key, font + AbcTree) == want; misses += want == 0xFFFF;
    }
    for (uint32_t f = 0; f <= Fonts + 1; f++)
        for (int ch = 0; ch < 0x5400; ch += 5)
        {
            const uint32_t key[2] = { f, uint32_t(ch) };
            const uint16_t want = stockFind(cache + CacheTree, key, glyphlookup::GlyphNodeSize, glyphLinks);
            walks++; walksSame += glyphlookup::FindGlyph(key, cache + CacheTree) == want; misses += want == 0xFFFF;
        }
    // Another less function (characters in falling order) takes the generic walk.
    static char reversed[0x40];
    std::vector<char> reversedNodes;
    const glyphlookup::LessFn falling = [](const void* a, const void* b) {
        return *static_cast<const uint16_t*>(a) > *static_cast<const uint16_t*>(b);
    };
    BuildTree(reversed, reinterpret_cast<void*>(falling), reversedNodes, glyphlookup::AbcNodeSize, AbcChars,
              [&](char* node, int i) { *reinterpret_cast<uint16_t*>(node + 8) = chars[AbcChars - 1 - i]; });
    for (int k = 0; k < 0x10000; k += 7)
    {
        const uint32_t key[2] = { uint32_t(k), 0 };
        walks++; walksSame += glyphlookup::FindAbc(key, reversed) == stockFind(reversed, key, glyphlookup::AbcNodeSize, abcLinks);
    }
    expect(walksSame == walks && misses > 0, "the walks find the same node as the stock loop, and none where it finds none");

    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    auto perCall = [&](auto run, auto& out, size_t calls) {
        constexpr int Rounds = 200;
        QueryPerformanceCounter(&a);
        for (int r = 0; r < Rounds; r++) run(out);
        QueryPerformanceCounter(&b);
        return double(b.QuadPart - a.QuadPart) * 1e9 / f.QuadPart / (double(Rounds) * calls);
    };
    const double abcBefore = perCall(runAbc, abcNew, chars.size()), glyphBefore = perCall(runGlyphs, glyphNew, 3 * glyphs.size());

    unsigned char* mem = nullptr;
    for (uintptr_t at = (reinterpret_cast<uintptr_t>(mod) - 0x10000000) & ~uintptr_t(0xFFFF); !mem && at < reinterpret_cast<uintptr_t>(mod); at += 0x10000)
        mem = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    expect(mem && glyphlookup::HookSite(mod, mem), "the width loop and the glyph entry are rewritten");
    expect(glyphlookup::CheckSite(mod) != nullptr, "a rewritten module is not rewritten again");
    runAbc(abcNew);
    runGlyphs(glyphNew);
    expect(abcNew == abcStock, "every character's a, b and c are the stock function's");
    expect(glyphNew == glyphStock, "every glyph's result, texture id and coordinates pointer are the stock function's, in all draw types");
    bool trampolineSame = true;
    for (size_t i = 0; i < charOrder.size(); i++)
    {
        int a = 7, b = 7, c = 7;
        glyphlookup::g_abc(font, charOrder[i], &a, &b, &c);
        trampolineSame &= a == abcStock[3 * i] && b == abcStock[3 * i + 1] && c == abcStock[3 * i + 2];
    }
    expect(trampolineSame, "the stock GetCharABCWidths runs through the trampoline");
    const double abcAfter = perCall(runAbc, abcNew, chars.size()), glyphAfter = perCall(runGlyphs, glyphNew, 3 * glyphs.size());

    // What the fast path hands to GetTextureForChars, seen through a stand-in that counts.
    glyphlookup::g_glyphs = &HandOn;
    auto handedOn = [&](int fontHandle, wchar_t ch) {
        int id = -1; float* uv = nullptr;
        const int before = g_handedOn;
        glyph(cache, fontHandle, 1, ch, &id, &uv);
        return g_handedOn == before + 1;
    };
    float* firstUv = reinterpret_cast<float*>(glyphNodes.data() + 0x14);
    const float kept[2] = { firstUv[2], firstUv[3] };
    bool handOn = !handedOn(int(glyphs[1].font), wchar_t(glyphs[1].ch));            // a rendered glyph is answered
    handOn &= handedOn(1, wchar_t(31));                                             // not cached
    firstUv[2] = 0.0f; firstUv[3] = std::numeric_limits<float>::quiet_NaN();
    handOn &= handedOn(int(glyphs[0].font), wchar_t(glyphs[0].ch));                 // not rendered yet
    firstUv[2] = kept[0]; firstUv[3] = kept[1];
    fakeFonts[3].flags = 0x800;
    handOn &= handedOn(3, wchar_t(glyphs.back().ch));                               // a bitmap font
    fakeFonts[3].flags = 0;
    glyphlookup::g_glyphs = reinterpret_cast<glyphlookup::GlyphsFn>(mod + glyphlookup::RvaGlyphs);
    expect(handOn, "glyphs not cached, not rendered or of a bitmap font go to GetTextureForChars");

    expect(!glyphlookup::Unhook(mod) && !glyphlookup::CheckSite(mod), "removal restores the original bytes");
    runGlyphs(glyphNew);
    expect(glyphNew == glyphStock, "the restored function gives the same results");
    memcpy(manager, savedManager, sizeof savedManager);
    printf("glyph lookups: %s (%d chars, %d glyphs, %d/%d walks match; width %.0f -> %.0f ns, glyph %.0f -> %.0f ns per character)\n",
           bad ? "FAILED" : "same results as the stock code", AbcChars, Glyphs, walksSame, walks, abcBefore, abcAfter, glyphBefore, glyphAfter);
    return bad == 0;
}

#include "loadscreen.h"
#include "loadprof.h"
#include "readahead.h"
#include "packcache.h"
#include "imgresize.h"
// Loading screen: the engine's own repaint (153FB0) and Repaint() run in the installed
// engine.dll against the same recording objects and must make the same calls, less the two
// left out on purpose. Then the hooks go into the installed modules and are driven: rate
// limit, no repaint inside a frame or inside a repaint, the summary, and the way back. A
// real window shows that a game thread that only ticks is not "not responding".
namespace fakeload
{
static std::string g_calls;
static bool g_inFrame;
static int g_frames;
template <char Obj, int Off> static void* Call(void* self) { char b[16]; snprintf(b, sizeof b, "%c%X ", Obj, Off); g_calls += b; return self; }
static void* g_mat[0x400 / 8], *g_render[2], *g_tools[0x110 / 8], *g_ctx[0x60 / 8], *g_vgui[0x110 / 8];
static void** g_matObj = g_mat, **g_renderObj = g_render, **g_toolsObj = g_tools, **g_ctxObj = g_ctx;
static void BeginFrame(void*, float t) { char b[32]; snprintf(b, sizeof b, "begin(%g) ", t); g_calls += b; g_inFrame = true; }
static void EndFrame(void*) { g_calls += "end "; g_inFrame = false; }
static void SwapDone(void*) { g_calls += "swap "; g_frames++; }
static bool InFrame(void*) { return g_inFrame; }
static void* Context(void*) { g_calls += "context "; return &g_ctxObj; }
static void Clear(void*, bool a, bool b, bool c) { char t[32]; snprintf(t, sizeof t, "clear(%d%d%d) ", a, b, c); g_calls += t; }
static int g_paintMs;                                           // what one repaint costs
static void Paint(void*, int mode)
{
    char b[16]; snprintf(b, sizeof b, "paint(%d) ", mode); g_calls += b;
    if (g_paintMs) Sleep(static_cast<DWORD>(g_paintMs));
    loadscreen::Mark("from inside a repaint");                  // must do nothing
}
static bool Main() { return true; }
static std::string g_text;
static void Log(const char* f, ...) { char b[1024]; va_list a; va_start(a, f); vsnprintf(b, sizeof b, f, a); va_end(a); g_text += b; g_text += '\n'; }
static int g_stockLogs;
static void StockLog(const char*, ...) { g_stockLogs++; }
static int g_found;
static uintptr_t Find(void*, const char* f, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) { g_found++; return f[0] + a + b * 10 + c * 100 + d * 1000; }
// a material system with three materials for the installed CacheUsedMaterials
static int g_precached;
static uintptr_t Precache(void*) { g_precached++; return 1; }
static uint16_t FirstMaterial(void*) { return 0; }
static uint16_t NextMaterial(void*, uint16_t i) { return static_cast<uint16_t>(i + 1); }
static uint16_t NoMaterial(void*) { return 3; }
static int Used(void*) { return 1; }
static bool No(void*) { return false; }
static std::atomic<int> g_state;
static HWND g_wnd;
static DWORD WINAPI WindowThread(LPVOID tick)
{
    WNDCLASSW c{}; c.lpfnWndProc = DefWindowProcW; c.lpszClassName = L"gtLoadTest"; c.hInstance = GetModuleHandleW(nullptr);
    RegisterClassW(&c);
    g_wnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, c.lpszClassName, L"", WS_POPUP | WS_VISIBLE, 0, 0, 8, 8, nullptr, nullptr, c.hInstance, nullptr);
    MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    PostMessageW(g_wnd, WM_CLOSE, 0, 0);
    g_state = 1;
    for (int i = 0; i < 65; i++) { Sleep(100); if (tick) loadscreen::LookAtWindow(); }
    bool kept = PeekMessageW(&m, g_wnd, WM_CLOSE, WM_CLOSE, PM_REMOVE) != 0;   // the close request is still waiting
    DestroyWindow(g_wnd);
    UnregisterClassW(c.lpszClassName, c.hInstance);
    g_state = kept ? 2 : 3;
    return 0;
}
static bool Hung(bool tick, bool& kept)
{
    g_state = 0;
    HANDLE t = CreateThread(nullptr, 0, WindowThread, tick ? &g_state : nullptr, 0, nullptr);
    bool hung = false;
    while (g_state < 2) { Sleep(50); if (g_state == 1 && IsHungAppWindow(g_wnd)) hung = true; }
    WaitForSingleObject(t, INFINITE); CloseHandle(t);
    kept = g_state == 2;
    return hung;
}
}
// loadprof.h: a step that computes and a step that waits, each found under its own function.
static std::string g_profText;
static void ProfLog(const char* fmt, ...) { char t[1024]; va_list a; va_start(a, fmt); vsnprintf(t, sizeof t, fmt, a); va_end(a); g_profText += t; g_profText += "\n"; }
__declspec(noinline) static double ProfSpin(int ms)
{
    volatile double x = 1; ULONGLONG end = GetTickCount64() + ULONGLONG(ms);
    while (GetTickCount64() < end) for (int i = 0; i < 2000; i++) x = x * 1.0000001 + 0.1;
    return x;
}
__declspec(noinline) static int ProfWait(int ms) { Sleep(DWORD(ms)); return int(GetTickCount()) | 1; }
static bool TestLoadProf()
{
    g_profText.clear();
    loadprof::g_log = ProfLog;
    loadprof::g_step = 1;
    loadprof::Begin();
    volatile double keep = ProfSpin(700);
    loadprof::g_step = 2;
    volatile int keep2 = ProfWait(500);
    loadprof::g_step = 3;
    loadprof::Step s[loadprof::Steps]{};
    s[0] = { 700, 1, "computing" }; s[1] = { 500, 2, "waiting" };
    loadprof::End(s);
    for (int i = 0; i < 400 && loadprof::g_state != loadprof::Idle; i++) Sleep(10);
    (void)keep; (void)keep2;
    auto name = [](auto* f) { return loadprof::Names::Make(loadprof::Names::Start(reinterpret_cast<uint64_t>(f))); };
    size_t second = g_profText.find("step 2, 500 ms after \"waiting\"");
    std::string a = g_profText.substr(0, second), b = second == std::string::npos ? "" : g_profText.substr(second);
    bool ok = loadprof::g_state == loadprof::Idle && a.find("step 1, 700 ms after \"computing\"") != std::string::npos && a.find(name(&ProfSpin)) != std::string::npos
        && a.find(name(&ProfWait)) == std::string::npos && b.find(name(&ProfWait)) != std::string::npos && b.find("ntdll!") != std::string::npos;
    printf("load profile: %s\n", ok ? "PASS" : "FAILED");
    if (!ok) printf("%s", g_profText.c_str());
    return ok;
}

// loadbar.h: the installed engine's own progress functions drive a stand-in for GameUI through a
// made-up server join, first as they are, then with the hooks; then a second load of the map.
namespace bartest
{
static double g_clock;
static std::vector<std::pair<double, float>> g_values;          // time, what the dialog was given
static std::string g_texts;
static bool Update(void*, float f, const char* text) { g_values.push_back({ g_clock, f }); if (text) { g_texts += text; g_texts += '|'; } return false; }
static void Started(void*, bool) { g_values.push_back({ g_clock, 0.f }); }
static void Finished(void*, bool, const char*, const char*) {}
static double Now() { return g_clock; }
static bool Yes() { return true; }
struct Result { float back = 0, jump = 0, slack = 0; double still = 0; float end = 0; };
}
static bool TestLoadBar()
{
    using namespace bartest;
    namespace lb = loadbar;
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: loading bar: %s\n", what); bad++; } };
    const std::wstring bin = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\";
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    SetDllDirectoryW(bin.substr(0, bin.size() - 1).c_str());
    auto ui = reinterpret_cast<unsigned char*>(LoadLibraryW((bin + L"GameUI.dll").c_str()));
    SetDllDirectoryW(nullptr);
    if (!en || !ui) { printf("loading bar: FAILED (engine.dll or GameUI.dll not loaded)\n"); return false; }
    const char* why = lb::Install(en, ui);
    expect(!why, why ? why : "");
    expect(lb::Check(en, ui) != nullptr, "a hooked GameUI is not hooked again");
    lb::Remove();
    expect(!lb::Check(en, ui), "removal restores every pointer");

    wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
    swprintf_s(lb::g_dir, L"%sgtloadbar-%lu\\", tmp, GetCurrentProcessId());
    static void* vt[0x120 / 8], **obj = vt;
    auto at = [&](size_t rva) -> void*& { return *reinterpret_cast<void**>(en + rva); };
    void* keep[3] = { at(lb::RvaGameUiPtr), at(lb::RvaTablePtr), at(0x398C28) };
    at(lb::RvaGameUiPtr) = &obj; at(lb::RvaTablePtr) = en + lb::RvaRemoteTable;
    expect(loadscreen::Swap(&at(0x398C28), reinterpret_cast<void*>(&Yes)), "the engine's thread check can be answered");
    static unsigned char vgui[0x200];
    auto number = [&](int n) { reinterpret_cast<void (*)(void*, int)>(en + 0x24BAF0)(vgui, n); };
    auto custom = [&](float f, const wchar_t* t) { reinterpret_cast<void (*)(void*, float, const wchar_t*)>(en + 0x24BA90)(vgui, f, t); };
    auto started = [&] { *reinterpret_cast<int*>(vgui + 0x114) = 0; *reinterpret_cast<int*>(vgui + 0x118) = 0; reinterpret_cast<lb::StartedFn>(vt[10])(&obj, true); };

    // a join of about 60 s in the engine's order; `speed` stretches it, downloads only on the first visit
    auto join = [&](double speed, bool downloads, bool hooked, const char* map, bool complete)
    {
        g_values.clear(); g_texts.clear();
        auto wait = [&](double ms) { for (double end = g_clock + ms * speed; g_clock < end;) { g_clock += (std::min)(100.0, end - g_clock); if (hooked) lb::Push(g_clock); } };
        auto step = [&](const char* n) { if (hooked) lb::g_bar.Step(n, g_clock); };
        started(); number(12); wait(300); number(13); wait(300); number(15); started();
        if (hooked) lb::Begin(g_clock);
        number(16); wait(1000);
        for (int i = 0; i < 18; i++) { number(17); wait(10); }
        if (hooked) lb::Map(map, g_clock);
        if (downloads) for (int f = 0; f < 5; f++) for (int k = 0; k < 10; k++) { custom(static_cast<float>(f) / 5, L"1/5 - addon is downloading"); g_clock += 400; }
        step("CClientState::SetSignonState: start 3"); number(18); custom(0.79f, L"Loading the map...");
        for (int i = 0; i < 8; i++) { char n[32]; snprintf(n, sizeof n, "Mod_Load %d", i); step(n); number(3); wait(i == 5 ? 8000 : 1000); }
        custom(0.8f, L"Loading server cache content..."); step("materials: load all in use"); wait(9000); number(19); custom(0.89f, L"Client info sent!"); number(20);
        step("CClientState::SetSignonState: start 5"); number(21);
        for (int i = 0; i < 100; i++) { char n[32]; snprintf(n, sizeof n, "Lua file %d", i); step(n); wait(120); }
        step("materials: load all in use"); wait(14000);
        if (hooked) lb::End(complete, g_clock);
        if (complete) { number(22); number(23); }
        Result r;
        double moved = g_values[0].first; float top = 0, last = 0;
        for (auto& [t, f] : g_values)
        {
            r.back = (std::max)(r.back, last - f);
            if (f >= top + 0.005f) { r.still = (std::max)(r.still, t - moved); r.jump = (std::max)(r.jump, f - top); moved = t; top = f; }
            last = f;
        }
        r.end = last;
        reinterpret_cast<lb::FinishedFn>(vt[11])(&obj, false, "", "");
        g_clock += 60000;
        return r;
    };
    vt[10] = reinterpret_cast<void*>(&Started); vt[11] = reinterpret_cast<void*>(&Finished); vt[12] = reinterpret_cast<void*>(&Update);
    Result stock = join(1, false, false, "gm_test", true);
    expect(stock.back > 0.039f && stock.jump > 0.04f && stock.still > 12000, "the engine alone steps back and stands (the problem)");
    float tables = 0; for (auto& v : g_values) if (v.first < g_values[0].first + 2500) tables = (std::max)(tables, v.second);
    expect(tables > 0.74f, "the engine alone passes half of the bar with the string tables (the problem)");
    std::string texts = g_texts;

    lb::g_engine = en; lb::g_mainThread = Yes; lb::g_now = Now; lb::g_log = nullptr; lb::g_slots = vt; lb::g_bar = {};
    lb::g_origUpdate = Update; lb::g_origStarted = Started; lb::g_origFinished = Finished;
    vt[10] = reinterpret_cast<void*>(&lb::HookStarted); vt[11] = reinterpret_cast<void*>(&lb::HookFinished); vt[12] = reinterpret_cast<void*>(&lb::HookUpdate);
    // the dialog's own opening at 0 is in g_values too, followed at once by the bar's value: not shown, no repaint between
    auto shown = [&](Result r, const char* name)
    {
        float top = 0, back = 0;
        for (size_t i = 0; i < g_values.size(); i++)
        {
            if (g_values[i].second == 0 && i + 1 < g_values.size() && g_values[i + 1].first == g_values[i].first) continue;
            back = (std::max)(back, top - g_values[i].second); top = (std::max)(top, g_values[i].second);
        }
        r.back = back;
        printf("  bar, %s: furthest back %.1f%%, largest jump %.1f%%, longest still %.1f s, end %.0f%%\n", name, r.back * 100, r.jump * 100, r.still / 1000, r.end * 100);
        return r;
    };
    printf("  bar, engine alone: furthest back %.1f%%, largest jump %.1f%%, longest still %.1f s, at %.0f%% after the string tables\n", stock.back * 100, stock.jump * 100, stock.still / 1000, tables * 100);
    Result first = shown(join(1, true, true, "gm_test", true), "first load, with downloads");
    expect(first.back <= 0, "never back on a first load with downloads");
    expect(g_texts.find("is downloading") != std::string::npos && g_texts.find("Client info sent!") != std::string::npos, "the status texts are passed on");
    lb::Plan p;
    expect(lb::Load(lb::ListPath("gm_test", true).c_str(), p) && p.marks.size() > 50 && p.total > 50000 && p.total < 60000, "the list is kept, without the download time");
    Result second = shown(join(1, false, true, "gm_test", true), "second load");
    expect(second.back <= 0 && second.jump < 0.08f && second.still < 2500 && second.end > 0.98f, "second load: even, forward, to the end");
    expect(g_texts == texts, "second load: the same texts as the engine alone");
    Result quick = shown(join(0.5, false, true, "gm_test", true), "twice as fast");
    expect(quick.back <= 0 && quick.jump < 0.2f, "a faster load: forward");
    Result slow = shown(join(2, false, true, "gm_test", true), "four times slower than the load before");
    expect(slow.back <= 0 && slow.still < 9000 && slow.end > 0.98f, "a slower load: forward and still moving");
    join(1, false, true, "gm_test", false);
    expect(!lb::g_bar.active && lb::g_bar.shown == 0, "a cancelled load leaves nothing behind");
    Result other = shown(join(1, false, true, "gm_other", true), "after a cancelled load, other map");
    expect(other.back <= 0 && g_values[1].second < 0.06f, "the next load starts at the beginning");
    {
        std::wstring path = lb::ListPath("gm_test", true);
        FILE* f = _wfsopen(path.c_str(), L"r+b", _SH_DENYNO);
        if (f) { fseek(f, 12, SEEK_SET); for (int i = 0; i < 40; i++) fputc(0xFF, f); fclose(f); }
        expect(!lb::Load(path.c_str(), p) && p.marks.empty(), "a damaged list is refused");
    }
    LARGE_INTEGER q0, q1, fq; QueryPerformanceFrequency(&fq);
    lb::Begin(g_clock);
    QueryPerformanceCounter(&q0);
    for (int i = 0; i < 20000; i++) { char n[32]; snprintf(n, sizeof n, "Lua file %d", i % 5000); lb::g_bar.Step(n, g_clock += 1); }
    QueryPerformanceCounter(&q1);
    lb::End(false, g_clock);
    double us = static_cast<double>(q1.QuadPart - q0.QuadPart) * 1e6 / static_cast<double>(fq.QuadPart) / 20000;
    expect(us < 20, "a step costs almost nothing");

    for (auto& f : lb::Lists(L"*.glb")) DeleteFileW(f.c_str());
    RemoveDirectoryW(std::wstring(lb::g_dir, wcslen(lb::g_dir) - 1).c_str());
    lb::g_slots = nullptr; lb::g_bar = {};
    at(lb::RvaGameUiPtr) = keep[0]; at(lb::RvaTablePtr) = keep[1]; loadscreen::Swap(&at(0x398C28), keep[2]);
    printf("loading bar: %s (%.2f us per step)\n", bad ? "FAILED" : "PASS", us);
    return bad == 0;
}

static bool TestLoadScreen()
{
    using namespace fakeload;
    namespace ls = loadscreen;
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: loading screen: %s\n", what); bad++; } };
    const std::wstring bin = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\";
    SetDllDirectoryW(bin.substr(0, bin.size() - 1).c_str());
    auto load = [&](const wchar_t* n) { return reinterpret_cast<unsigned char*>(LoadLibraryW((bin + n).c_str())); };
    unsigned char* en = load(L"engine.dll"), *ms = load(L"materialsystem.dll"), *lua = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"lua_shared.dll"));
    SetDllDirectoryW(nullptr);
    void* stockLog = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"tier0.dll"), "COM_TimestampedLog"));
    const char* why = ls::Check(en, ms, lua, stockLog);
    expect(!why, why ? why : "");
    expect(GetProcAddress(GetModuleHandleW(L"tier0.dll"), "ThreadInMainThread") != nullptr, "tier0 exports ThreadInMainThread");
    if (why) { printf("loading screen: FAILED\n"); return false; }

    // the engine's own repaint and this one, on the same objects
    g_mat[0x128 / 8] = &BeginFrame; g_mat[0x130 / 8] = &EndFrame; g_mat[0x140 / 8] = &SwapDone; g_mat[0x398 / 8] = &InFrame; g_mat[0x310 / 8] = &Context;
    g_render[0] = &Call<'r', 0>; g_render[1] = &Call<'r', 8>;
    g_tools[0x100 / 8] = &Call<'t', 0x100>; g_tools[0x108 / 8] = &Call<'t', 0x108>;
    g_ctx[0] = &Call<'c', 0>; g_ctx[1] = &Call<'c', 8>; g_ctx[0x50 / 8] = &Clear;
    g_vgui[0x68 / 8] = &Paint; g_vgui[0x108 / 8] = &Call<'v', 0x108>;
    auto at = [&](size_t rva) -> void*& { return *reinterpret_cast<void**>(en + rva); };
    void* vguiObj = reinterpret_cast<void* (*)()>(en + ls::RvaEngineVGui)();
    void* saved[6] = { at(ls::RvaMaterials), at(ls::RvaRender), at(ls::RvaToolFramework), *static_cast<void**>(vguiObj), at(ls::RvaGameUi), at(ls::RvaVr) };
    at(ls::RvaMaterials) = &g_matObj; at(ls::RvaRender) = &g_renderObj; at(ls::RvaToolFramework) = &g_toolsObj; *static_cast<void**>(vguiObj) = g_vgui;
    at(ls::RvaGameUi) = &g_matObj; at(ls::RvaVr) = nullptr;
    *reinterpret_cast<float*>(en + ls::RvaFrameTime) = 0.5f;
    ls::g_engine = en; ls::g_mainThread = Main;
    constexpr size_t RvaConfig = 0x1147A0;
    DWORD old;
    VirtualProtect(en + RvaConfig, 1, PAGE_EXECUTE_READWRITE, &old);
    unsigned char first = en[RvaConfig]; en[RvaConfig] = 0xC3;        // the configuration check, left out of Repaint()
    reinterpret_cast<void (*)()>(en + ls::RvaRenderVGuiOnly)();
    en[RvaConfig] = first; VirtualProtect(en + RvaConfig, 1, old, &old);
    std::string stock = g_calls;
    size_t sim = stock.find("v108 ");
    expect(sim != std::string::npos, "the engine's repaint runs the panel Simulate");
    if (sim != std::string::npos) stock.erase(sim, 5);
    g_calls.clear();
    expect(ls::Repaint() && g_calls == stock, "Repaint makes the engine's calls in the engine's order");
    if (g_calls != stock) printf("    engine: %s\n    ours:   %s\n", stock.c_str(), g_calls.c_str());

    // hooks in, driven, out
    ls::g_log = Log;
    why = ls::Install(en, ms, lua, stockLog, Main);
    expect(!why, why ? why : "");
    expect(ls::Check(en, ms, lua, stockLog) != nullptr, "hooked modules are not hooked again");
    expect(at(ls::RvaLogSlot) == reinterpret_cast<void*>(&ls::HookLog), "the engine's log import points at the hook");
    ls::g_origLog = StockLog; ls::g_origFind = Find; ls::g_origSwap = SwapDone;
    g_mat[0x140 / 8] = reinterpret_cast<void*>(&ls::HookSwap);
    unsigned char& flag = en[ls::RvaLoading];
    auto log = reinterpret_cast<ls::LogFn>(at(ls::RvaLogSlot));
    g_frames = 0; g_text.clear();
    flag = 0;
    log("outside a load %d", 1);
    expect(g_stockLogs == 1 && !ls::g_load.active && g_frames == 0, "outside a load the hooks only pass on");
    flag = 1;
    log("SV_SpawnServer(%s)", "gm_test");
    expect(ls::g_load.active && !strcmp(ls::g_load.map, "gm_test"), "a load starts with the loading screen; its map is known");
    for (int i = 0; i < 100; i++) log("  step %d", i);
    expect(g_frames == 0, "no repaint before the interval is over");
    Sleep(230);
    log("  slow step");
    expect(g_frames == 1 && ls::g_load.repaints == 1, "one repaint once the interval is over");
    for (int i = 0; i < 100; i++) log("  step %d", i);
    expect(g_frames == 1, "and not another one right after it");
    Sleep(230);
    g_inFrame = true; log("  inside a frame"); g_inFrame = false;
    expect(g_frames == 1, "no repaint inside a frame");
    auto vt = reinterpret_cast<void**>(lua + ls::RvaLuaVt);
    auto find = reinterpret_cast<ls::FindFn>(vt[97]);
    expect(find(nullptr, "A.lua", 1, 2, 3, 4) == 'A' + 1 + 20 + 300 + 4000 && g_found == 1, "a Lua file gets its arguments and returns its result");
    expect(g_frames == 2, "repaint before a Lua file starts");
    {
        static void* sysVt[0x260 / 8], *matVt[0x200 / 8], *zero[0x80 / 8], *apiVt[0x5A8 / 8], *entries[9], *sys[0x3A8 / 8];
        static void** mat = matVt, **api = apiVt;
        sysVt[0x248 / 8] = &FirstMaterial; sysVt[0x250 / 8] = &NextMaterial; sysVt[0x258 / 8] = &NoMaterial;
        matVt[0x1D0 / 8] = &Used; matVt[0x1F8 / 8] = reinterpret_cast<void*>(&ls::HookPrecache);
        apiVt[0x5A0 / 8] = &Call<'a', 0x5A0>;
        for (int i = 0; i < 3; i++) entries[i * 3 + 1] = &mat;
        sys[0] = sysVt; sys[0x3A0 / 8] = entries;
        ls::g_origPrecache = Precache;
        void*& dev = *reinterpret_cast<void**>(ms + 0x20F5548), *&cvar = *reinterpret_cast<void**>(ms + 0xE5918);
        void* keepDev = dev, *keepCvar = cvar;
        dev = &api; cvar = zero;
        ls::g_pacer.Begin(0); ls::g_load.lastWindow -= 1000;
        int before = g_frames;
        reinterpret_cast<ls::PtrFn>(matVt[0x1F8 / 8])(&mat);
        expect(g_frames == before && g_precached == 1, "no repaint when a material is loaded from anywhere else");
        ls::g_origCacheUsed(sys);
        expect(g_precached == 4 && g_frames == before + 1, "the engine's loop over all materials repaints between two of them");
        g_frames = before; ls::g_load.repaints--;
        dev = keepDev; cvar = keepCvar;
    }
    {
        // the engine's surface loop (11E810) over three surfaces of a stand-in map
        static void* matVt[0x110 / 8], **mat = matVt;
        static unsigned char shared[0xF0], model[0x80], surf[3 * 40], info[0x58];
        for (size_t o : { 0x88, 0x90, 0xC0, 0xF0, 0x108 }) matVt[o / 8] = reinterpret_cast<void*>(&No);
        matVt[0xA8 / 8] = reinterpret_cast<void**>(ms + ls::RvaMaterialVt)[0xA8 / 8];
        expect(matVt[0xA8 / 8] == reinterpret_cast<void*>(&ls::HookTwoSided), "the surface loop is watched while a load runs");
        auto stockTwoSided = ls::g_origTwoSided;
        ls::g_origTwoSided = No;
        auto put = [](unsigned char* p, size_t o, auto v) { memcpy(p + o, &v, sizeof v); };
        put(info, 0x50, static_cast<void*>(&mat));
        put(shared, 0xD8, 3); put(shared, 0xA8, 1); put(shared, 0xE8, static_cast<void*>(surf)); put(shared, 0xB0, static_cast<void*>(info));
        put(model, 0x60, static_cast<void*>(shared)); put(model, 0x6C, 3);
        ls::g_pacer.Begin(0); ls::g_load.lastWindow -= 1000;
        int before = g_frames;
        reinterpret_cast<ls::PtrFn>(en + 0x11E810)(model);
        expect(g_frames == before + 1, "the engine's loop over the map's surfaces repaints between two of them");
        g_frames = before; ls::g_load.repaints--;
        ls::g_origTwoSided = stockTwoSided;
    }
    expect(ls::En<double>(ls::RvaTableWait) == 0.2, "the engine's repaints between string tables come every 200 ms");
    Sleep(230);
    reinterpret_cast<ls::SwapFn>(g_mat[0x140 / 8])(&g_matObj);
    log("  after an engine repaint");
    expect(g_frames == 3 && ls::g_load.stockUpdates == 1, "the engine's own repaints count and delay ours");
    flag = 0;
    log("*** Map Load Complete");
    expect(!ls::g_load.active && g_text.find("load finished") != std::string::npos && g_text.find("gm_test") != std::string::npos &&
           g_text.find("longest step 1: ") != std::string::npos, "summary written at the end of the load");
    printf("%s", g_text.c_str());
    flag = 1; log("again"); flag = 0; log("cancelled");
    expect(ls::g_load.active, "a short gap in the loading flag does not end the load");
    ls::g_load.offSince -= 3000; log("later");
    expect(!ls::g_load.active, "a cancelled load ends after two seconds");

    // repaints that cost 30 ms each, as with a full-screen loading page: the share of the load they may take
    expect(*ls::g_twoSidedSlot == reinterpret_cast<void*>(ls::g_origTwoSided), "outside a load the material function is the game's own");
    flag = 1; log("dear repaints"); g_paintMs = 30;
    double began = ls::NowMs();
    while (ls::NowMs() - began < 6000) { Sleep(5); log("  step"); }
    double share = ls::g_load.repaintMs / (ls::NowMs() - began);
    printf("  repaints of 30 ms: %d in 6 s, %.1f%% of the load\n", ls::g_load.repaints, share * 100);
    expect(ls::g_load.repaints >= 6 && share < 0.08, "dear repaints stay below 8% of the load");
    g_paintMs = 0; flag = 0; ls::Finish(ls::NowMs(), false);

    // many ticks: the cost outside and inside a load
    LARGE_INTEGER q0, q1, fq; QueryPerformanceFrequency(&fq);
    flag = 1; ls::g_responsive = false; log("cost");
    QueryPerformanceCounter(&q0);
    for (int i = 0; i < 100000; i++) ls::Mark("x");
    QueryPerformanceCounter(&q1);
    flag = 0; ls::g_responsive = true; ls::g_load.active = false;
    double ns = double(q1.QuadPart - q0.QuadPart) * 1e9 / double(fq.QuadPart) / 100000.0;

    ls::Remove();
    expect(!ls::Check(en, ms, lua, stockLog), "removal restores every pointer");
    at(ls::RvaMaterials) = saved[0]; at(ls::RvaRender) = saved[1]; at(ls::RvaToolFramework) = saved[2]; *static_cast<void**>(vguiObj) = saved[3];
    at(ls::RvaGameUi) = saved[4]; at(ls::RvaVr) = saved[5];

    bool kept = false;
    bool hungWithout = Hung(false, kept), hungWith = Hung(true, kept);
    expect(hungWithout, "a thread that never looks at its window is reported as hung (the problem)");
    expect(!hungWith, "a thread that ticks is not");
    expect(kept, "the close request stays in the queue");
    printf("loading screen: %s (%.0f ns per step mark)\n", bad ? "FAILED" : "same calls as the engine's repaint, rate limit and guards hold, window not hung", ns);
    return bad == 0;
}

// Pack cache: the game's own pack reader (ReadFromPack) runs on a stand-in pack object over the
// map file the last server sent, first as it is and then with the cache. Every file must match
// the checksum in the map, and every return value the one without the cache.
namespace packtest
{
static HANDLE file;
static std::atomic<int64_t> pos;                     // the reader holds the pack's lock over seek and read
static void Seek(void*, void*, int64_t p, int) { pos = p; }
static size_t Read(void*, void* out, size_t, size_t n, void*)
{
    OVERLAPPED at{}; at.Offset = static_cast<DWORD>(pos); at.OffsetHigh = static_cast<DWORD>(pos >> 32);
    DWORD got = 0; ReadFile(file, out, static_cast<DWORD>(n), &got, &at); pos += got; return got;
}
static void Name(void*, int i, char* out, int n) { snprintf(out, static_cast<size_t>(n), "file %d", i); }
static double Now() { LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f); return 1000.0 * static_cast<double>(q.QuadPart) / static_cast<double>(f.QuadPart); }
static uint32_t Crc(const unsigned char* p, size_t n)
{
    static const struct T { uint32_t t[256]; T() { for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; t[i] = c; } } } t;
    uint32_t c = ~0u;
    while (n--) c = t.t[(c ^ *p++) & 255] ^ (c >> 8);
    return ~c;
}
}
static bool TestPackCache()
{
    namespace pc = packcache;
    using namespace packtest;
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: pack cache: %s\n", what); bad++; } };
    const std::string path = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\cache\\map_pack.bsp";
    auto fs = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"filesystem_stdio.dll"));
    const char* why = pc::Check(fs);
    expect(!why, why ? why : "");
    file = CreateFileA(path.c_str(), GENERIC_READ, 7, nullptr, OPEN_EXISTING, 0, nullptr);
    if (why || file == INVALID_HANDLE_VALUE)
    {
        printf("pack cache: %s\n", why ? "FAILED" : "SKIPPED, no map_pack.bsp from a server");
        g_optionalSkips += !why;
        return !why;
    }

    // the BSP's pack lump (40) and its zip directory
    std::vector<unsigned char> bsp(GetFileSize(file, nullptr));
    DWORD got; ReadFile(file, bsp.data(), static_cast<DWORD>(bsp.size()), &got, nullptr);
    auto u32 = [&](size_t o) { uint32_t v; memcpy(&v, &bsp[o], 4); return v; };
    auto u16 = [&](size_t o) { uint16_t v; memcpy(&v, &bsp[o], 2); return v; };
    const size_t base = u32(8 + 40 * 16), len = u32(12 + 40 * 16);
    size_t e = base + len - 22;
    while (u32(e) != 0x06054B50) e--;
    std::vector<pc::PackEntry> entries;
    std::vector<uint32_t> crc;
    uint64_t total = 0;
    for (size_t i = 0, q = base + u32(e + 16); i < u16(e + 10); i++, q += 46u + u16(q + 28) + u16(q + 30) + u16(q + 32))
    {
        const uint32_t lh = u32(q + 42);
        pc::PackEntry en{};
        en.offset = lh + 30 + u16(base + lh + 26) + u16(base + lh + 28);
        en.size = u32(q + 24); en.packed = u32(q + 20); en.preload = 0xFFFF; en.method = u16(q + 10);
        if (!en.size) continue;
        entries.push_back(en); crc.push_back(u32(q + 16)); total += en.size;
    }
    static void* fsVt[0x420 / 8];
    fsVt[0x400 / 8] = reinterpret_cast<void*>(&Seek); fsVt[0x418 / 8] = reinterpret_cast<void*>(&Read);
    static void* packVt[16];
    packVt[8] = reinterpret_cast<void*>(&Name);
    void* fsObj = fsVt;
    alignas(16) unsigned char pack[0x120]{};
    auto put = [&](size_t o, auto v) { memcpy(pack + o, &v, sizeof v); };
    put(0, static_cast<void*>(packVt)); put(pc::OffBase, static_cast<int64_t>(base)); put(pc::OffName, path.c_str());
    put(0x48, static_cast<void*>(file)); put(0x98, static_cast<void*>(&fsObj));
    put(pc::OffEntries, entries.data()); put(pc::OffCount, static_cast<int>(entries.size()));
    auto read = reinterpret_cast<size_t (*)(void*, int, void*, int, int, int64_t)>(fs + pc::RvaRead);

    // every file: its first 512 bytes and then all of it
    std::vector<unsigned char> buf;
    struct Pass { double ms = 0, worst = 0; size_t wrong = 0; std::vector<uint32_t> heads; std::vector<size_t> rets; };
    auto run = [&]
    {
        Pass p;
        for (size_t i = 0; i < entries.size(); i++)
        {
            auto& en = entries[i];
            buf.assign(size_t(en.size) + 8, 0xCD);
            const int head = static_cast<int>((std::min)(en.size, 512u)), size = static_cast<int>(en.size), at = static_cast<int>(i);
            const int64_t off = static_cast<int64_t>(base) + en.offset;
            double t0 = Now();
            size_t a = read(pack, at, buf.data(), head, head, off);
            double t1 = Now();
            p.heads.push_back(Crc(buf.data(), static_cast<size_t>(head)));
            double t2 = Now();
            size_t b = read(pack, at, buf.data(), size, size, off);
            double t3 = Now();
            p.ms += t1 - t0 + t3 - t2;
            p.worst = (std::max)(p.worst, (std::max)(t1 - t0, t3 - t2));
            p.rets.push_back(a); p.rets.push_back(b);
            p.wrong += Crc(buf.data(), en.size) != crc[i] || buf[en.size] != 0xCD;
        }
        return p;
    };
    Pass plain = run();
    expect(!plain.wrong, "the game's reader returns every file as the map has it (the test itself)");
    fakeload::g_text.clear(); pc::g_log = fakeload::Log;
    expect(!pc::Install(fs), "installed");
    expect(pc::Check(fs) != nullptr, "and not installed twice");
    Pass first = run();                              // racing the threads that work ahead
    Pass again = run();                              // from memory
    for (auto* p : { &first, &again })
        expect(!p->wrong && p->heads == plain.heads && p->rets == plain.rets, "same bytes and same return values as without it");
    expect(pc::g_stats.hits > 0 && pc::g_stats.ahead > 0, "reads answered from files unpacked ahead");

    // another file at the same place in the same pack object
    {
        size_t i = 0;
        while (entries[i].method != 14 || entries[i].size < 5000) i++;
        size_t j = i + 1;
        while (entries[j].method != 14 || entries[j].size < 5000 || crc[j] == crc[i]) j++;
        std::swap(entries[i], entries[j]);
        buf.assign(entries[i].size, 0);
        const int n = static_cast<int>(buf.size());
        read(pack, static_cast<int>(i), buf.data(), n, n, static_cast<int64_t>(base) + entries[i].offset);
        expect(Crc(buf.data(), buf.size()) == crc[j], "a changed pack returns its own contents");
        std::swap(entries[i], entries[j]);
    }
    // damaged data
    {
        std::vector<unsigned char> in(200, 0xFF), o1(5000, 1), o2(5000, 1);
        const unsigned char props[5] = { 0x5D, 0, 0, 1, 0 };
        size_t n1 = 200, n2 = 200, n3 = 200, s1 = 5000, s2 = 5000, s3 = 5000;
        int r1 = pc::g_decode(o1.data(), &s1, in.data(), &n1, props, 5), r2 = pc::HookDecode(o2.data(), &s2, in.data(), &n2, props, 5);
        const uint64_t before = pc::g_stats.misses;
        bool same = o1 == o2;
        int r3 = pc::HookDecode(o2.data(), &s3, in.data(), &n3, props, 5);
        expect(r1 != 0 && r1 == r2 && r2 == r3 && s1 == s2 && n1 == n2 && same && pc::g_stats.misses == before + 1, "damaged data fails as before and is not kept");
    }
    // several threads at once, from an empty table
    {
        pc::Clear();
        std::atomic<int> wrong{ 0 };
        std::vector<std::thread> ts;
        for (size_t t = 0; t < 4; t++) ts.emplace_back([&, t]
        {
            std::vector<unsigned char> o, in;
            for (size_t n = 0; n < 300; n++)
            {
                size_t i = (n + t * 2) % entries.size();
                auto& en = entries[i];
                if (en.method != 14) continue;
                in.assign(size_t(en.packed) + 64, static_cast<unsigned char>(t));        // the 9 bytes past the end differ, as they do in the game
                memcpy(in.data(), &bsp[base + en.offset], en.packed);
                o.assign(en.size, 0);
                size_t os = en.size, is = en.packed;
                if (pc::HookDecode(o.data(), &os, in.data() + 9, &is, in.data() + 4, 5) || os != en.size || Crc(o.data(), os) != crc[i]) wrong++;
            }
        });
        for (auto& t : ts) t.join();
        expect(!wrong, "several threads at once get the right files");
    }
    expect(pc::Tab().bytes <= pc::Tab().cap, "the table stays within its limit");
    pc::Clear();
    pc::Tab().cap = 1 << 20;
    Pass tight = run();
    expect(!tight.wrong && tight.rets == plain.rets && pc::Tab().bytes <= pc::Tab().cap, "with little room the files are still right");
    // every quiet time frees the table, also the files that were kept after an earlier one
    {
        bool freed = true;
        for (int round = 0; round < 2 && freed; round++)
        {
            freed = !run().wrong && pc::Tab().bytes > 0;
            pc::g_idleMs = 200;                          // only once the reads are over: a long read is no quiet time
            for (int i = 0; i < 120 && pc::Tab().bytes; i++) Sleep(25);
            freed = freed && pc::Tab().bytes == 0;
            pc::g_idleMs = 120000;
        }
        expect(freed, "the table is freed after every quiet time, not only the first");
    }
    pc::Remove();
    for (int i = 0; i < 200 && pc::g_live; i++) Sleep(25);
    expect(!pc::g_live && pc::Tab().bytes == 0 && !pc::Check(fs), "removal restores the calls, ends the threads and frees the memory");
    CloseHandle(file);
    printf("pack cache: %zu files, %.0f MB, each read twice: %.0f ms without it (worst read %.1f ms); %.0f ms while others unpack ahead (worst %.1f); %.0f ms from memory (worst %.1f)\n",
           entries.size(), static_cast<double>(total) / 1048576.0, plain.ms, plain.worst, first.ms, first.worst, again.ms, again.worst);
    printf("%s\n", fakeload::g_text.c_str());
    printf("pack cache: %s\n", bad ? "FAILED" : "ok");
    return !bad;
}

// Image scaling: the game's own resources.dll scales pictures before and after the redirect;
// every byte of the result must be the same, for every filter and with other rounding modes.
static bool TestImageResize()
{
    namespace ir = imgresize;
    using packtest::Now;
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: image resize: %s\n", what); bad++; } };
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    auto r = reinterpret_cast<unsigned char*>(LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\resources.dll"));
    SetDllDirectoryW(nullptr);
    if (r && !ir::HasAvx2()) { printf("image resize: SKIPPED, no AVX2\n"); g_optionalSkips++; return true; }
    const char* why = ir::Check(r);
    expect(!why, why ? why : "");
    if (why) { if (r) printf("  code hash 0x%016llX\n", ir::HashCode(r)); printf("image resize: FAILED\n"); return false; }

    auto make = reinterpret_cast<void* (*)(int, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(r + 0x9770);
    auto drop = reinterpret_cast<void (*)(void*)>(r + 0xBDC0);
    auto scale = reinterpret_cast<void* (*)(void*, uint32_t, uint32_t, int)>(r + 0xDDF0);
    auto bits = reinterpret_cast<unsigned char* (*)(void*)>(r + ir::RvaBits);
    auto pitch = reinterpret_cast<uint32_t (*)(void*)>(r + ir::RvaPitch);
    uint32_t seed = 1;
    auto rnd = [&] { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
    auto picture = [&](uint32_t w, uint32_t h, uint32_t bpp, int kind)
    {
        void* p = make(1, w, h, bpp, 0xFF0000, 0xFF00, 0xFF);
        unsigned char* b = bits(p);
        const uint32_t n = pitch(p);
        for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < n; x++)
            b[size_t(y) * n + x] = static_cast<unsigned char>(kind == 0 ? rnd() : kind == 1 ? x / 4 + y * (x & 3) : (rnd() & 1) * 255);
        return p;
    };
    struct Case { uint32_t w, h, bpp, tw, th; int kind, filter; unsigned csr; };
    std::vector<Case> cases;
    static const uint32_t sizes[][2] = { { 1, 1 }, { 1, 300 }, { 300, 1 }, { 3, 5 }, { 127, 65 }, { 512, 512 }, { 637, 358 }, { 1000, 47 } };
    static const uint32_t targets[][2] = { { 1, 1 }, { 2, 1 }, { 4, 4 }, { 64, 64 }, { 128, 512 }, { 512, 128 }, { 1024, 1024 }, { 637, 64 }, { 64, 358 } };
    for (auto& s : sizes) for (auto& t : targets) for (int k = 0; k < 3; k++) cases.push_back({ s[0], s[1], 32, t[0], t[1], k, 2, 0x1F80 });
    for (int f = 0; f < 6; f++) for (unsigned rc : { 0x1F80u, 0x3F80u, 0x5F80u, 0x7F80u }) { cases.push_back({ 301, 203, 32, 64, 128, 0, f, rc }); cases.push_back({ 301, 203, 32, 512, 256, 2, f, rc }); }
    cases.push_back({ 301, 203, 24, 64, 128, 0, 2, 0x1F80 });
    cases.push_back({ 301, 203, 8, 64, 128, 0, 2, 0x1F80 });
    auto run = [&](const std::vector<Case>& list)
    {
        std::vector<std::vector<unsigned char>> out;
        seed = 2463534242u;
        for (auto& c : list)
        {
            void* p = picture(c.w, c.h, c.bpp, c.kind);
            const unsigned saved = _mm_getcsr();
            _mm_setcsr(c.csr);
            void* q = scale(p, c.tw, c.th, c.filter);
            _mm_setcsr(saved);
            out.emplace_back();
            if (q) { out.back().assign(bits(q), bits(q) + size_t(pitch(q)) * c.th); drop(q); }
            drop(p);
        }
        return out;
    };
    auto same = [&](const std::vector<std::vector<unsigned char>>& a, const std::vector<std::vector<unsigned char>>& b)
    {
        for (size_t i = 0; i < a.size(); i++) if (a[i] != b[i] || a[i].empty())
        {
            printf("  case %zu: %ux%u %u bit to %ux%u, filter %d\n", i, cases[i].w, cases[i].h, cases[i].bpp, cases[i].tw, cases[i].th, cases[i].filter);
            return false;
        }
        return true;
    };
    auto plain = run(cases);
    // what a material does: to a power of two, then every mip level from that picture
    struct Time { double pot = 1e9, mips = 1e9; };
    auto time = [&]
    {
        Time t;
        void* p = picture(1280, 720, 32, 0);
        for (int n = 0; n < 5; n++)
        {
            double t0 = Now();
            void* q = scale(p, 2048, 1024, 2);
            double t1 = Now();
            for (uint32_t w = 1024, h = 512; w; w /= 2, h = h > 1 ? h / 2 : 1) drop(scale(q, w, h, 2));
            double t2 = Now();
            drop(q);
            t.pot = (std::min)(t.pot, t1 - t0); t.mips = (std::min)(t.mips, t2 - t1);
        }
        drop(p);
        return t;
    };
    Time before = time();
    expect(!ir::Install(r), "installed");
    expect(ir::Check(r) != nullptr, "and not installed twice");
    const uint64_t p0 = ir::g_passes;
    expect(same(plain, run(cases)), "every byte as the game makes it");
    expect(ir::g_passes > p0 + cases.size(), "by the new passes");
    expect(ir::g_left >= 2, "other pictures go to the game's");
    Time after = time();
    {
        std::atomic<int> wrong{ 0 };
        std::vector<std::thread> ts;
        void* p = picture(700, 500, 32, 0);
        void* want = scale(p, 1024, 512, 2);
        for (int t = 0; t < 4; t++) ts.emplace_back([&] { for (int i = 0; i < 25; i++) { void* q = scale(p, 1024, 512, 2); if (memcmp(bits(q), bits(want), 1024 * 512 * 4)) wrong++; drop(q); } });
        for (auto& t : ts) t.join();
        expect(!wrong, "from several threads at once");
        drop(p); drop(want);
    }
    ir::Remove();
    const uint64_t p1 = ir::g_passes;
    expect(!ir::Check(r) && same(plain, run(cases)) && ir::g_passes == p1, "removal restores the calls");
    printf("image resize: %zu pictures%s; 1280x720 to 2048x1024: %.1f ms, now %.1f; its mip levels: %.1f ms, now %.1f (best of 5)\n",
           cases.size(), bad ? ", FAILED" : " with the same bytes", before.pot, after.pot, before.mips, after.mips);
    return !bad;
}

// Read-ahead: the imports of the installed filesystem_stdio.dll are swapped and called as it
// calls them; what they return must be what Windows returns. The recorded list survives the
// disk, and the readers cope with files that are gone or changed. Then a timing on real
// files of the game, put out of the Windows cache first by opening them unbuffered.
static bool TestReadAhead()
{
    namespace ra = readahead;
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: read-ahead: %s\n", what); bad++; } };
    const std::wstring game = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";
    auto fs = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"filesystem_stdio.dll"));
    if (!fs)
    {
        SetDllDirectoryW((game + L"bin\\win64").c_str());
        fs = reinterpret_cast<unsigned char*>(LoadLibraryW((game + L"bin\\win64\\filesystem_stdio.dll").c_str()));
        SetDllDirectoryW(nullptr);
    }
    const char* why = ra::Check(fs);
    expect(!why, why ? why : "");
    if (why) { printf("read-ahead: FAILED\n"); return false; }

    wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"gtra-" + std::to_wstring(GetCurrentProcessId()) + L"\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring a = dir + L"a.bin", b = dir + L"b.bin";
    std::string data(1000000, 0);
    for (size_t i = 0; i < data.size(); i++) data[i] = static_cast<char>(i * 2654435761u >> 24);
    for (auto& p : { a, b }) { FILE* f = _wfopen(p.c_str(), L"wb"); fwrite(data.data(), 1, data.size(), f); fclose(f); }

    expect(!ra::Install(fs), "imports swapped");
    expect(ra::Check(fs) != nullptr, "and not swapped twice");
    auto read = *reinterpret_cast<decltype(&ReadFile)*>(fs + ra::RvaReadFile);
    auto openA = *reinterpret_cast<decltype(&CreateFileA)*>(fs + ra::RvaCreateFileA);
    auto openW = *reinterpret_cast<decltype(&CreateFileW)*>(fs + ra::RvaCreateFileW);
    auto close = *reinterpret_cast<decltype(&CloseHandle)*>(fs + ra::RvaCloseHandle);
    std::vector<char> buf(data.size() + 16);
    DWORD got = 0;
    HANDLE early = CreateFileW(b.c_str(), GENERIC_READ, 7, nullptr, OPEN_EXISTING, 0, nullptr);       // like a mounted pack
    ra::StartRecording();
    HANDLE h = openA(std::string(a.begin(), a.end()).c_str(), GENERIC_READ, 7, nullptr, OPEN_EXISTING, 0, nullptr);
    OVERLAPPED ov{}; ov.Offset = 300000;
    expect(read(h, buf.data(), 1000, &got, &ov) && got == 1000 && !memcmp(buf.data(), data.data() + 300000, 1000), "read at an offset: same bytes");
    SetFilePointer(h, 0, nullptr, FILE_BEGIN);
    expect(read(h, buf.data(), 500, &got, nullptr) && got == 500 && !memcmp(buf.data(), data.data(), 500), "read at the file position: same bytes");
    expect(read(h, buf.data(), 500, &got, nullptr) && got == 500 && !memcmp(buf.data(), data.data() + 500, 500), "the position moves as before");
    ov.Offset = 2000000;
    expect(!read(h, buf.data(), 10, &got, &ov) && GetLastError() == ERROR_HANDLE_EOF, "a read past the end fails as before");
    close(h);
    expect(openW((dir + L"none").c_str(), GENERIC_READ, 7, nullptr, OPEN_EXISTING, 0, nullptr) == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND, "a missing file fails as before");
    expect(read(early, buf.data(), static_cast<DWORD>(data.size()), &got, nullptr) && got == data.size() && !memcmp(buf.data(), data.data(), data.size()), "a handle from before the load: same bytes");
    CloseHandle(early);
    ra::List l = ra::StopRecording();
    expect(l.files.size() == 2 && l.entries.size() == 2 + 4 && l.entries[0].block == 1 && l.entries[1].block == 0 && l.entries[2].file == 1, "blocks noted once, in order");
    ra::Remove();
    expect(!ra::Check(fs), "removal restores the imports");

    std::wstring list = dir + L"list.gra";
    ra::List back;
    expect(ra::Save(list.c_str(), l) && ra::Load(list.c_str(), back) && back.files == l.files && back.entries.size() == l.entries.size() &&
           !memcmp(back.entries.data(), l.entries.data(), l.entries.size() * sizeof(ra::Entry)), "the list comes back from disk");
    HANDLE t = CreateFileW(list.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    SetFilePointer(t, -3, nullptr, FILE_END); SetEndOfFile(t); CloseHandle(t);
    expect(!ra::Load(list.c_str(), back) && back.files.empty(), "a damaged list is refused");

    ra::Run run;
    run.list = l;
    run.list.files.push_back(dir + L"none"); run.list.entries.push_back({ 2, 0 }); run.list.entries.push_back({ 0, 9999 });
    t = CreateFileW(b.c_str(), GENERIC_WRITE, 7, nullptr, OPEN_EXISTING, 0, nullptr);                    // b shrank since
    SetFilePointer(t, 100, nullptr, FILE_BEGIN); SetEndOfFile(t); CloseHandle(t);
    ra::g_stop = false;
    ra::ReadBlocks(run);
    expect(run.missing == 1 && run.bytes > 0 && run.bytes < data.size() + 200, "missing and changed files are passed over");
    DeleteFileW(a.c_str()); DeleteFileW(b.c_str()); DeleteFileW(list.c_str());

    // the whole path: record a load, write the list, read it ahead in the next load
    swprintf_s(ra::g_dir, L"%slists\\", dir.c_str()); wcscpy_s(ra::g_maps, (game + L"garrysmod\\maps\\").c_str());
    fakeload::g_text.clear(); ra::g_log = fakeload::Log;
    auto wait = [](auto done) { for (int i = 0; i < 400 && !done(); i++) Sleep(25); };
    ra::Start("gm_construct");
    ra::NoteRead(INVALID_HANDLE_VALUE, 0, 0);
    { HANDLE c = CreateFileW((game + L"garrysmod\\maps\\gm_construct.bsp").c_str(), GENERIC_READ, 7, nullptr, OPEN_EXISTING, 0, nullptr); ra::NoteRead(c, 0, 5000000); CloseHandle(c); }
    wait([] { return !ra::g_run.load(); });
    ra::End(true);
    wait([] { return fakeload::g_text.find("saved") != std::string::npos; });
    ra::List made;
    expect(ra::Load(ra::ListPath("gm_construct").c_str(), made) && made.entries.size() == 20, "a completed load leaves its list");
    ra::Start("gm_construct");
    wait([] { return !ra::g_run.load(); });
    ra::End(false);
    expect(fakeload::g_text.find("20 of 20 blocks") != std::string::npos, "the next load reads it ahead");
    expect(ra::ListPath("../x:y").find(L"..") == std::wstring::npos || ra::ListPath("../x:y").find(L"___x_y") != std::wstring::npos, "a map name cannot leave the folder");
    Sleep(100);
    DeleteFileW(ra::ListPath("gm_construct").c_str()); ra::g_dir[wcslen(ra::g_dir) - 1] = 0; RemoveDirectoryW(ra::g_dir); RemoveDirectoryW(dir.c_str());

    // timing: the game's largest packs, 256 MB of 256 KB blocks, cold, then read ahead, then read
    ra::Run big;
    WIN32_FIND_DATAW d;
    HANDLE ff = FindFirstFileW((game + L"garrysmod\\*.vpk").c_str(), &d);
    if (ff != INVALID_HANDLE_VALUE)
    {
        do
        {
            uint32_t blocks = static_cast<uint32_t>(((uint64_t(d.nFileSizeHigh) << 32) + d.nFileSizeLow) / ra::Block);
            big.list.files.push_back(game + L"garrysmod\\" + d.cFileName);
            for (uint32_t k = 0; k < blocks && big.list.entries.size() < 1024; k++) big.list.entries.push_back({ static_cast<uint32_t>(big.list.files.size() - 1), k });
        } while (big.list.entries.size() < 1024 && FindNextFileW(ff, &d));
        FindClose(ff);
    }
    auto evict = [&] { for (auto& n : big.list.files) { HANDLE e = CreateFileW(n.c_str(), GENERIC_READ, 7, nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr); if (e != INVALID_HANDLE_VALUE) CloseHandle(e); } };
    auto gameReads = [&](uint64_t& sum)
    {
        static char part[ra::Block]; LARGE_INTEGER q0, q1, fq; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&q0);
        uint32_t open = ra::NoFile; HANDLE f = INVALID_HANDLE_VALUE; sum = 0;
        for (auto& e : big.list.entries)
        {
            if (e.file != open) { if (f != INVALID_HANDLE_VALUE) CloseHandle(f); f = CreateFileW(big.list.files[e.file].c_str(), GENERIC_READ, 7, nullptr, OPEN_EXISTING, 0, nullptr); open = e.file; }
            OVERLAPPED o{}; uint64_t off = uint64_t(e.block) * ra::Block; o.Offset = DWORD(off); o.OffsetHigh = DWORD(off >> 32);
            DWORD n = 0; ReadFile(f, part, ra::Block, &n, &o);
            for (DWORD k = 0; k + 8 <= n; k += 512) { uint64_t v; memcpy(&v, part + k, 8); sum = sum * 31 + v; }
        }
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        QueryPerformanceCounter(&q1);
        return double(q1.QuadPart - q0.QuadPart) * 1000.0 / double(fq.QuadPart);
    };
    uint64_t s1 = 0, s2 = 0;
    evict(); double cold = gameReads(s1);
    evict(); ra::g_stop = false;
    { std::thread t1([&] { ra::ReadBlocks(big); }), t2([&] { ra::ReadBlocks(big); }); t1.join(); t2.join(); }
    double warm = gameReads(s2);
    expect(s1 == s2 && s1, "same contents with and without read-ahead");
    printf("read-ahead: %s (%zu blocks of 256 KB: %.0f ms as first read, %.0f ms after read-ahead)\n", bad ? "FAILED" : "same results through the imports, list kept, missing and changed files passed over",
           big.list.entries.size(), cold, warm);
    return bad == 0;
}

#include "lightcache.h"
// Light cache static lighting: the engine's own loop (its two per-light calls sent to
// recorders) and the rewrite make the same calls in the same order and write the same bytes.
namespace fakelight
{
struct Call { char kind; int light; int flags; float mins[3], maxs[3]; const void* vis; bool b0, b1, b2; const void* zbuf; };
inline Call g_log[20000]; inline int g_n; inline const char* g_lights; inline bool g_record = true;
inline const uint8_t* Add(const char* wl, void* zbuf, void* state, void* info, const float*, const uint8_t* vis, bool b0, bool b1, bool b2)
{
    // The engine's function first drops lights the entry cannot see, changing nothing (checked
    // against the real function below); only the calls that get past that are recorded.
    int cl = *reinterpret_cast<const int*>(wl + lightcache::WlCluster);
    if (vis && *reinterpret_cast<const int*>(wl + lightcache::WlType) != lightcache::EmitSkylight && (cl < 0 || !(vis[cl >> 3] & (1 << (cl & 7)))))
        return vis;
    if (g_record && g_n < 20000) { Call& c = g_log[g_n++]; memset(&c, 0, sizeof c); c.kind = 'A'; c.light = int((wl - g_lights) / lightcache::WlSize); c.vis = vis; c.b0 = b0; c.b1 = b1; c.b2 = b2; c.zbuf = zbuf; }
    auto st = static_cast<char*>(state); auto inf = static_cast<char*>(info);
    if (st != inf + 0x18) return vis;
    if (*reinterpret_cast<const int*>(wl + lightcache::WlType) == lightcache::EmitSkylight) inf[0x10] = 1;   // has skylight: later skylights stop early
    int& nl = *reinterpret_cast<int*>(st + 0x48); if (nl < 4) nl++;
    return vis;
}
inline float InBox(const char* wl, void* zbuf, const float*, const float* mins, const float* maxs, int flags, float* dir)
{
    int i = int((wl - g_lights) / lightcache::WlSize);
    if (g_record && g_n < 20000) { Call& c = g_log[g_n++]; memset(&c, 0, sizeof c); c.kind = 'B'; c.light = i; c.flags = flags; c.zbuf = zbuf; memcpy(c.mins, mins, 12); memcpy(c.maxs, maxs, 12); c.b0 = dir[0] == 0 && dir[1] == 0 && dir[2] == 0; }
    return i % 3 == 0 ? 0.5f : 0.0f;
}
}

static bool TestLightCache()
{
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: light cache: %s\n", what); bad++; } };
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    auto en = reinterpret_cast<unsigned char*>(LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll"));
    SetDllDirectoryW(nullptr);
    if (!en) { printf("light cache: FAILED (engine.dll does not load)\n"); return false; }
    const char* why = lightcache::CheckSite(en);
    expect(!why, why ? why : "");
    if (why) { printf("light cache: FAILED\n"); return false; }

    // Near stubs: the engine's two per-light call sites are sent to the recorders.
    unsigned char* mem = nullptr;
    for (uintptr_t at = (reinterpret_cast<uintptr_t>(en) - 0x10000000) & ~uintptr_t(0xFFFF); !mem && at < reinterpret_cast<uintptr_t>(en); at += 0x10000)
        mem = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    expect(mem != nullptr, "memory near the engine");
    if (!mem) return false;
    auto stub = [](unsigned char* at, void* to) { at[0] = 0xFF; at[1] = 0x25; memset(at + 2, 0, 4); memcpy(at + 6, &to, 8); };
    stub(mem + 64, reinterpret_cast<void*>(&fakelight::Add));
    stub(mem + 96, reinterpret_cast<void*>(&fakelight::InBox));
    const size_t siteAdd = 0x1DEBF9, siteBox = 0x1DED16;
    unsigned char savedAdd[5], savedBox[5];
    memcpy(savedAdd, en + siteAdd, 5); memcpy(savedBox, en + siteBox, 5);
    auto call = [&](size_t site, unsigned char* to) { unsigned char c[5] = { 0xE8 }; int rel = int(to - (en + site + 5)); memcpy(c + 1, &rel, 4); lightcache::Write(en + site, c, 5); };
    call(siteAdd, mem + 64); call(siteBox, mem + 96);

    // A fake world: lights of every type, style, cluster and ambient-cube flag.
    constexpr int N = 3000;
    static char lights[N * lightcache::WlSize];
    memset(lights, 0, sizeof lights);
    for (int i = 0; i < N; i++)
    {
        char* wl = lights + size_t(i) * lightcache::WlSize;
        *reinterpret_cast<int*>(wl + lightcache::WlCluster) = (i % 17 == 0) ? -1 : (i * 7) % 300;
        *reinterpret_cast<int*>(wl + lightcache::WlType) = i % 23 == 5 ? 3 : i % 4;
        *reinterpret_cast<int*>(wl + lightcache::WlStyle) = i % 9 == 0 ? (i / 9) % 40 + 1 : 0;
        wl[lightcache::WlFlags] = char(i % 5 == 0 ? 1 : 0);
    }
    fakelight::g_lights = lights;
    static char wb[0x140]; memset(wb, 0, sizeof wb);
    *reinterpret_cast<char**>(wb + 0x130) = lights;
    static char cvar[0x80]; memset(cvar, 0, sizeof cvar);
    static uint8_t vis[64];
    for (int i = 0; i < 64; i++) vis[i] = uint8_t(i * 37 % 7 == 0 ? 0xFF : (i * 13) & 0x11);
    void* fakeWb = wb; void* fakeCvar = cvar;
    void* savedWb; void* savedCvar; int savedFrames[64];
    DWORD old;
    VirtualProtect(en + lightcache::RvaWorldBrush, 8, PAGE_READWRITE, &old); memcpy(&savedWb, en + lightcache::RvaWorldBrush, 8); memcpy(en + lightcache::RvaWorldBrush, &fakeWb, 8);
    VirtualProtect(en + lightcache::RvaZbufCvar, 8, PAGE_READWRITE, &old); memcpy(&savedCvar, en + lightcache::RvaZbufCvar, 8); memcpy(en + lightcache::RvaZbufCvar, &fakeCvar, 8);
    int* frames = reinterpret_cast<int*>(en + lightcache::RvaStyleFrames);
    VirtualProtect(frames, sizeof savedFrames, PAGE_READWRITE, &old); memcpy(savedFrames, frames, sizeof savedFrames);
    for (int i = 0; i < 64; i++) frames[i] = i % 3;
    lightcache::g_engine = en;
    lightcache::g_addLight = &fakelight::Add;
    lightcache::g_inBox = &fakelight::InBox;

    using Fn = void (*)(char*, const float*, const uint8_t*, bool, bool);
    auto orig = reinterpret_cast<Fn>(en + lightcache::RvaFn);
    alignas(16) static char cacheA[0x240], cacheB[0x240];
    static fakelight::Call logA[20000];
    const float origins[][3] = { { 100.5f, -37.25f, 64.0f }, { -0.0f, 0.0f, -17.9f }, { -4095.9f, 8191.0f, 3.0f }, { 1e9f, -1e9f, 15.99f } };
    static uint8_t visNone[64], visAll[64];
    memset(visAll, 0xFF, sizeof visAll);
    int cases = 0, same = 0;
    for (int nl : { 0, 1, 40, N })
      for (const uint8_t* vrow : { static_cast<const uint8_t*>(vis), static_cast<const uint8_t*>(visNone), static_cast<const uint8_t*>(visAll) })
        for (auto& o : origins)
            for (int flags = 0; flags < 4; flags++)
                for (int pre = 0; pre < 2; pre++)
                {
                    *reinterpret_cast<int*>(wb + 0x128) = nl;
                    bool st = flags & 1, amb = flags & 2;
                    auto prep = [&](char* c) { memset(c, pre ? 0x5A : 0, 0x240); c[0x1F0 + 1] = char(pre ? 0x04 : 0); };
                    cases++;
                    prep(cacheA); fakelight::g_n = 0; orig(cacheA, o, vrow, st, amb);
                    int nA = fakelight::g_n; memcpy(logA, fakelight::g_log, sizeof(fakelight::Call) * nA);
                    prep(cacheB); fakelight::g_n = 0; lightcache::Fast(cacheB, o, vrow, st, amb);
                    if (nA == fakelight::g_n && !memcmp(logA, fakelight::g_log, sizeof(fakelight::Call) * nA) && !memcmp(cacheA, cacheB, sizeof cacheA)) same++;
                    else if (getenv("GT64_LIGHT_DEBUG"))
                    {
                        int k = 0; while (k < nA && k < fakelight::g_n && !memcmp(&logA[k], &fakelight::g_log[k], sizeof(fakelight::Call))) k++;
                        int cb = 0; while (cb < 0x240 && cacheA[cb] == cacheB[cb]) cb++;
                        printf("    differs: lights %d origin %g %g %g static %d amb %d pre %d: calls %d/%d, first differing call %d (%c%d vs %c%d), first differing byte %#x\n",
                            nl, o[0], o[1], o[2], st, amb, pre, nA, fakelight::g_n, k, k < nA ? logA[k].kind : '-', k < nA ? logA[k].light : -1,
                            k < fakelight::g_n ? fakelight::g_log[k].kind : '-', k < fakelight::g_n ? fakelight::g_log[k].light : -1, cb);
                    }
                }
    expect(same == cases, "every call (light, order, arguments, box) and every cache byte match the engine's own loop");

    // A new map at the same address with the same count: the index is rebuilt, the calls still match.
    {
        *reinterpret_cast<int*>(wb + 0x128) = N;
        memset(cacheB, 0, sizeof cacheB); lightcache::Fast(cacheB, origins[0], vis, false, false);
        uint64_t builds = lightcache::g_indexBuilds.load();
        int* c0 = reinterpret_cast<int*>(lights + lightcache::WlCluster);
        int keep = *c0; *c0 = 1;   // light 0 moves to a visible cluster
        memset(cacheA, 0, sizeof cacheA); fakelight::g_n = 0; orig(cacheA, origins[0], vis, false, false);
        int nA = fakelight::g_n; memcpy(logA, fakelight::g_log, sizeof(fakelight::Call) * nA);
        memset(cacheB, 0, sizeof cacheB); fakelight::g_n = 0; lightcache::Fast(cacheB, origins[0], vis, false, false);
        expect(lightcache::g_indexBuilds.load() == builds + 1, "a changed light array gets a new index");
        expect(nA == fakelight::g_n && !memcmp(logA, fakelight::g_log, sizeof(fakelight::Call) * nA) && !memcmp(cacheA, cacheB, sizeof cacheA), "after the change the calls still match the engine's loop");
        *c0 = keep;
    }

    // Eight threads use the index at once (rebuilt when they start): each gets the single-thread result.
    {
        *reinterpret_cast<int*>(wb + 0x128) = N - 1;
        fakelight::g_record = false;
        alignas(16) static char want[0x240];
        memset(want, 0, sizeof want); orig(want, origins[1], vis, false, false);
        std::atomic<int> wrong{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < 8; t++)
            ts.emplace_back([&] { alignas(16) char c[0x240]; for (int r = 0; r < 200; r++) { memset(c, 0, sizeof c); lightcache::Fast(c, origins[1], vis, false, false); if (memcmp(c, want, sizeof c)) wrong++; } });
        for (auto& t : ts) t.join();
        fakelight::g_record = true;
        expect(wrong == 0, "threads building and reading the index get the engine's result");
    }

    // The real AddWorldLightToLightingState on every light the rewrite skips: it returns the
    // visibility row at once and writes nothing.
    {
        using AddFn = const uint8_t* (*)(const char*, void*, void*, void*, const float*, const uint8_t*, bool, bool, bool);
        auto realAdd = reinterpret_cast<AddFn>(en + lightcache::RvaAddLight);
        alignas(16) static char info[0x240], before[0x240];
        int skipped = 0, clean = 0;
        for (int i = 0; i < N; i++)
        {
            const char* wl = lights + size_t(i) * lightcache::WlSize;
            int cl = *reinterpret_cast<const int*>(wl + lightcache::WlCluster);
            if (*reinterpret_cast<const int*>(wl + lightcache::WlStyle) != 0 || *reinterpret_cast<const int*>(wl + lightcache::WlType) == lightcache::EmitSkylight) continue;
            if (cl >= 0 && (vis[cl >> 3] & (1 << (cl & 7)))) continue;
            skipped++;
            memset(info, 0x33, sizeof info); info[0x10] = 0; memcpy(before, info, sizeof info);
            if (realAdd(wl, nullptr, info + 0x18, info, origins[0], vis, false, false, false) == vis && !memcmp(before, info, sizeof info)) clean++;
        }
        expect(skipped > 100 && clean == skipped, "the engine's per-light function changes nothing for the lights the rewrite skips");
    }

    // Speed: 3000 lights, about a third of the clusters visible.
    *reinterpret_cast<int*>(wb + 0x128) = N;
    fakelight::g_record = false;
    LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f);
    auto time = [&](Fn fn, const uint8_t* row) { QueryPerformanceCounter(&a); for (int i = 0; i < 400; i++) { memset(cacheA, 0, sizeof cacheA); fn(cacheA, origins[0], row, false, false); } QueryPerformanceCounter(&b); return double(b.QuadPart - a.QuadPart) * 1e6 / f.QuadPart / 400; };
    static uint8_t visSparse[64]; visSparse[3] = 0x21; visSparse[20] = 0x80;
    double tOrig = time(orig, vis), tFast = time(&lightcache::Fast, vis);
    double tOrigS = time(orig, visSparse), tFastS = time(&lightcache::Fast, visSparse);
    fakelight::g_record = true;

    // Hooked in the loaded engine: the entry runs the rewrite, and the cases it hands back
    // (no visibility row, z-buffer convar on) run the engine's own code through the trampoline.
    unsigned char* hookMem = mem + 256;
    expect(lightcache::HookSite(en, hookMem), "hook goes in");
    lightcache::g_addLight = &fakelight::Add; lightcache::g_inBox = &fakelight::InBox;
    expect(lightcache::CheckSite(en) != nullptr, "a rewritten function is not rewritten again");
    *reinterpret_cast<int*>(wb + 0x128) = 200;
    memset(cacheA, 0, sizeof cacheA); fakelight::g_n = 0; lightcache::Fast(cacheA, origins[2], vis, false, false);
    int nA = fakelight::g_n; memcpy(logA, fakelight::g_log, sizeof(fakelight::Call) * nA);
    memset(cacheB, 0, sizeof cacheB); fakelight::g_n = 0; orig(cacheB, origins[2], vis, false, false);
    expect(nA == fakelight::g_n && !memcmp(logA, fakelight::g_log, sizeof(fakelight::Call) * nA) && !memcmp(cacheA, cacheB, sizeof cacheA), "a call through the engine's entry runs the rewrite");
    fakelight::g_n = 0; orig(cacheB, origins[2], nullptr, false, false);
    int nulls = 0; for (int i = 0; i < fakelight::g_n; i++) nulls += fakelight::g_log[i].kind == 'A' && !fakelight::g_log[i].vis;
    expect(nulls > 0, "without a visibility row the engine's own loop runs (trampoline)");
    lightcache::Write(en + siteAdd, savedAdd, 5); lightcache::Write(en + siteBox, savedBox, 5);
    expect(lightcache::Unhook(en) && !lightcache::CheckSite(en), "removal restores the original bytes");
    memcpy(en + lightcache::RvaWorldBrush, &savedWb, 8); memcpy(en + lightcache::RvaZbufCvar, &savedCvar, 8); memcpy(frames, savedFrames, sizeof savedFrames);
    expect(!lightcache::CheckSite(en), "the engine is left as it was");
    printf("light cache: %s (%d/%d cases identical; per entry with 3000 lights: %.1f us -> %.1f us with 40%% of clusters visible, %.1f us -> %.1f us with 3)\n",
        bad ? "FAILED" : "engine loop and rewrite make the same calls and write the same bytes", same, cases, tOrig, tFast, tOrigS, tFastS);
    return bad == 0;
}

#include "lightstyles.h"
// Lightstyle walk inside the light cache lookup: the whole engine function (1E3290) runs on
// the loaded engine.dll, its cache tables set up the way the engine's clear function leaves
// them, with the functions it calls that need a loaded map sent to recorders (entries jump to
// fakes). The same sequence of misses and hits runs with the engine's own walk and with the
// walk replaced; every recorded call (order and arguments), every output and every byte of the
// cache tables must match.
namespace fakestyle
{
struct Call { int kind, a, b, pad; long long c, d; uint8_t info[20]; bool b0, b1, b2, b3; };   // no padding: compared with memcmp
inline std::vector<Call> g_log;
inline bool g_record = true;
inline const char* g_lights; inline char* g_cacheBase;
inline int g_leaf; inline bool g_precalcNull; inline int g_rebuilds; inline long long g_adds;
inline uint8_t g_pvs[64][32];
inline void Rec(const Call& c) { if (g_record) g_log.push_back(c); }
inline int PointLeaf(const float*) { Rec({ 'P', g_leaf }); return g_leaf; }
inline void* Cubemap(const float* o) { Rec({ 'E', int(o[0]) }); return reinterpret_cast<void*>(0x1234); }
inline const uint8_t* Rebuild(char* entry, const float*, int leaf, int z)
{
    Rec({ 'R', int(entry - g_cacheBase), leaf, z });
    const int k = ++g_rebuilds;
    *reinterpret_cast<uint32_t*>(entry + 0x1E8) = (*reinterpret_cast<uint32_t*>(entry + 0x1E8) & ~3u) | uint32_t(k % 4 == 0 ? 0 : k % 3 + 1);
    for (int b = 0; b < 16; b++) entry[0x1F0 + b] = char((leaf * 37 + k * 11 + b * 13) & (k % 2 ? 0x5B : 0xA6));
    return g_pvs[(leaf + 1) % 64];
}
inline const uint8_t* Precalc(char* entry, const uint8_t* vis) { Rec({ 'C', int(entry - g_cacheBase), 0, 0, (long long)vis }); return g_precalcNull ? nullptr : vis; }
inline int LeafCluster(int leaf) { Rec({ 'L', leaf }); return leaf * 3 + 1; }
inline const uint8_t* ClusterPvs(int cluster) { Rec({ 'V', cluster }); return g_pvs[cluster % 64]; }
inline const uint8_t* AddLight(const char* wl, void* zbuf, void* state, void* info, const float* origin, const uint8_t* vis, bool b0, bool b1, bool b2)
{
    Call c{ 'A', int((wl - g_lights) / lightstyles::WlSize), int(static_cast<char*>(state) - g_cacheBase), 0, (long long)zbuf, (long long)vis };
    memcpy(c.info, info, 20); c.b0 = b0; c.b1 = b1; c.b2 = b2;
    c.a ^= int(reinterpret_cast<const char*>(origin) - g_cacheBase) << 16;
    g_adds++;
    Rec(c);
    int& nl = *reinterpret_cast<int*>(static_cast<char*>(state) + 0x48); if (nl < 4) nl++;
    static_cast<uint8_t*>(info)[c.a & 15]++;
    return reinterpret_cast<const uint8_t*>(0x5555);   // the engine drops this: a wrong use would show
}
inline const uint8_t* AddState(char* ls, char* state, char* info, const float*, const uint8_t* vis, bool b0, bool b1)
{
    Call c{ 'S', int(state - g_cacheBase), 0, 0, (long long)vis }; memcpy(c.info, info, 20); c.b0 = b0; c.b1 = b1; Rec(c);
    ls[0] ^= 0x11; return vis;
}
inline const uint8_t* Dynamic(char* entry, char*, const float*, int leaf, const uint8_t* vis) { Rec({ 'D', int(entry - g_cacheBase), leaf, 0, (long long)vis }); return vis; }
}

static bool TestLightStyles()
{
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: light styles: %s\n", what); bad++; } };
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    auto en = reinterpret_cast<unsigned char*>(LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll"));
    SetDllDirectoryW(nullptr);
    if (!en) { printf("light styles: FAILED (engine.dll does not load)\n"); return false; }
    const char* why = lightstyles::CheckSite(en);
    expect(!why, why ? why : "");
    if (why) { printf("light styles: FAILED\n"); return false; }

    unsigned char* mem = nullptr;
    for (uintptr_t at = (reinterpret_cast<uintptr_t>(en) - 0x10000000) & ~uintptr_t(0xFFFF); !mem && at < reinterpret_cast<uintptr_t>(en); at += 0x10000)
        mem = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    expect(mem != nullptr, "memory near the engine");
    if (!mem) return false;

    // The engine's callees that need a map: their entries jump to the recorders.
    struct Fake { size_t rva; void* to; unsigned char saved[5]; } fakes[] = {
        { 0x18A0D0, reinterpret_cast<void*>(&fakestyle::PointLeaf) }, { 0x1E1F70, reinterpret_cast<void*>(&fakestyle::Cubemap) },
        { 0x1E1490, reinterpret_cast<void*>(&fakestyle::Rebuild) },   { 0x1E49B0, reinterpret_cast<void*>(&fakestyle::Precalc) },
        { lightstyles::RvaLeafCluster, reinterpret_cast<void*>(&fakestyle::LeafCluster) }, { lightstyles::RvaClusterPvs, reinterpret_cast<void*>(&fakestyle::ClusterPvs) },
        { lightstyles::RvaAddLight, reinterpret_cast<void*>(&fakestyle::AddLight) }, { 0x1DE840, reinterpret_cast<void*>(&fakestyle::AddState) },
        { 0x1E0840, reinterpret_cast<void*>(&fakestyle::Dynamic) } };
    int k = 0;
    for (Fake& f : fakes)
    {
        unsigned char* s = mem + 128 + 16 * k++;
        s[0] = 0xFF; s[1] = 0x25; memset(s + 2, 0, 4); memcpy(s + 6, &f.to, 8);
        memcpy(f.saved, en + f.rva, 5);
        unsigned char j[5] = { 0xE9 }; int rel = int(s - (en + f.rva + 5)); memcpy(j + 1, &rel, 4);
        lightstyles::Write(en + f.rva, j, 5);
    }

    // Globals: the cache tables, the two convars it reads (both off), the frame counter, the
    // lightstyle frames, the world. All saved and put back at the end.
    const size_t RvaCache = 0x8B3B00, RvaTablesEnd = 0xD92570 + 0x205F * 2;
    const size_t cvars[2] = { 0x8B36F8, 0x8B37B8 };
    unsigned char* tables = en + RvaCache; const size_t tablesLen = RvaTablesEnd - RvaCache;
    fakestyle::g_cacheBase = reinterpret_cast<char*>(tables);
    std::vector<unsigned char> savedTables(tables, tables + tablesLen);
    static char cvar[0x80]; memset(cvar, 0, sizeof cvar);
    void* fakeCvar = cvar; void* savedCvar[2]; void* savedWb; int savedFrame; int savedStyleFrames[128];
    DWORD old;
    for (int i = 0; i < 2; i++) { VirtualProtect(en + cvars[i], 8, PAGE_READWRITE, &old); memcpy(&savedCvar[i], en + cvars[i], 8); memcpy(en + cvars[i], &fakeCvar, 8); }
    VirtualProtect(en + lightstyles::RvaWorldBrush, 8, PAGE_READWRITE, &old); memcpy(&savedWb, en + lightstyles::RvaWorldBrush, 8);
    int* frame = reinterpret_cast<int*>(en + 0x4D8194); savedFrame = *frame;
    int* styleFrames = reinterpret_cast<int*>(en + 0x7E0130); memcpy(savedStyleFrames, styleFrames, sizeof savedStyleFrames);
    *frame = 100;
    for (int i = 0; i < 128; i++) styleFrames[i] = i % 2 ? 1000 : 0;   // odd styles changed since any entry was lit
    for (int c = 0; c < 64; c++) for (int b = 0; b < 32; b++) fakestyle::g_pvs[c][b] = uint8_t(c * 7 + b);

    // The engine's clear function (1E4EE0), up to its convar and material system calls.
    auto clear = [&]()
    {
        memset(tables, 0, tablesLen);
        for (int i = 0; i < 0x2061; i++) *reinterpret_cast<uint16_t*>(tables + i * 0x268 + 0x252) = 0xFFFF;
        for (int i = 0; i < 0x205F; i++) *reinterpret_cast<uint16_t*>(en + 0xD92570 + i * 2) = 0xFFFF;
        uint16_t prev = 0x205F, d = 0;
        for (;;)
        {
            unsigned char* e = tables + size_t(d) * 0x268;
            *reinterpret_cast<uint16_t*>(e + 0x254) = prev;
            prev = d; d = uint16_t(d + 1);
            *reinterpret_cast<uint16_t*>(e + 0x256) = d;
            if (!(d < 0x205E)) break;
        }
        *reinterpret_cast<uint16_t*>(tables + size_t(d) * 0x268 + 0x256) = 0x2060;
        *reinterpret_cast<uint16_t*>(tables + size_t(d) * 0x268 + 0x254) = prev;
        *reinterpret_cast<uint16_t*>(en + 0xD921EE) = 0;
        *reinterpret_cast<uint16_t*>(en + 0xD92454) = d;
    };

    // Fake worlds: style 0 for most lights, a spread of styles (also negative and past the
    // 128 the engine tracks) for one in about 50.
    constexpr int N = 3000;
    static char lightsA[N * lightstyles::WlSize], lightsB[N * lightstyles::WlSize];
    for (int i = 0; i < N; i++)
    {
        *reinterpret_cast<int*>(lightsA + size_t(i) * lightstyles::WlSize + lightstyles::WlStyle) = i % 50 == 7 ? (i / 50) % 120 + 1 : i == 1234 ? -3 : i == 2345 ? 300 : 0;
        *reinterpret_cast<int*>(lightsB + size_t(i) * lightstyles::WlSize + lightstyles::WlStyle) = i % 31 == 3 ? (i * 7) % 127 + 1 : 0;
        lightsA[size_t(i) * lightstyles::WlSize] = char(i); lightsB[size_t(i) * lightstyles::WlSize] = char(i * 3);
    }
    static char wb[0x140]; memset(wb, 0, sizeof wb);
    void* fakeWb = wb; memcpy(en + lightstyles::RvaWorldBrush, &fakeWb, 8);

    using Fn = void* (*)(const float*, void*, void*, unsigned, bool);
    auto lookup = reinterpret_cast<Fn>(en + lightstyles::RvaFn);
    struct Q { float o[3]; int leaf; unsigned flags; bool precalcNull; };
    const Q seq[] = {
        { { 10.5f, 20.f, 30.f }, 5, 0xF, false }, { { 10.5f, 20.f, 30.f }, 5, 0xF, false }, { { -100.f, 7.f, 64.f }, 9, 0x4, true },
        { { -100.f, 7.f, 64.f }, 9, 0x4, true }, { { 10.5f, 20.f, 30.f }, 5, 0x4, false }, { { 400.f, -400.f, 1.f }, 5, 0xB, false },
        { { 400.f, -400.f, 1.f }, 5, 0xF, false }, { { 3.f, 3.f, 3.f }, 77, 0x5, true }, { { 3.f, 3.f, 3.f }, 77, 0x7, false },
        { { -9000.f, 512.f, -77.f }, 12, 0xF, true }, { { -9000.f, 512.f, -77.f }, 12, 0xF, true }, { { 10.5f, 20.f, 30.f }, 6, 0xF, false } };
    struct Out { std::vector<fakestyle::Call> log; std::vector<unsigned char> tables, outs; };
    auto run = [&](const char* lights, int n)
    {
        Out r;
        fakestyle::g_lights = lights; *reinterpret_cast<const char**>(wb + 0x130) = lights; *reinterpret_cast<int*>(wb + 0x128) = n;
        clear(); fakestyle::g_rebuilds = 0; fakestyle::g_log.clear();
        for (const Q& q : seq)
        {
            alignas(16) unsigned char ls[0x200]; unsigned char stats[8];
            memset(ls, 0x77, sizeof ls); memset(stats, 0xEE, sizeof stats);
            fakestyle::g_leaf = q.leaf; fakestyle::g_precalcNull = q.precalcNull;
            void* ret = lookup(q.o, ls, stats, q.flags, false);
            r.outs.insert(r.outs.end(), ls, ls + sizeof ls); r.outs.insert(r.outs.end(), stats, stats + sizeof stats);
            r.outs.insert(r.outs.end(), reinterpret_cast<unsigned char*>(&ret), reinterpret_cast<unsigned char*>(&ret) + 8);
        }
        r.log = fakestyle::g_log; r.tables.assign(tables, tables + tablesLen);
        return r;
    };
    auto same = [](const Out& a, const Out& b)
    {
        if (a.log.size() != b.log.size() || a.tables != b.tables || a.outs != b.outs) return false;
        for (size_t i = 0; i < a.log.size(); i++) if (memcmp(&a.log[i], &b.log[i], sizeof a.log[i])) return false;
        return true;
    };

    struct World { const char* lights; int n; } worlds[] = { { lightsA, N }, { lightsB, N }, { lightsA, 40 }, { lightsA, 0 }, { lightsB, 1 }, { lightsA, N } };
    std::vector<Out> want;
    for (const World& w : worlds) want.push_back(run(w.lights, w.n));
    size_t adds = 0; for (auto& c : want[0].log) adds += c.kind == 'A';
    size_t lazy = 0; for (auto& c : want[0].log) lazy += c.kind == 'V';
    expect(adds > 20 && lazy > 0, "the engine's walk adds lights, and fetches the visibility row itself when it has none");

    unsigned char* hookMem = mem + 512;
    expect(lightstyles::HookSite(en, hookMem), "hook goes in");
    expect(lightstyles::CheckSite(en) != nullptr, "a rewritten lookup is not rewritten again");
    int cases = 0, equal = 0;
    for (size_t i = 0; i < sizeof worlds / sizeof worlds[0]; i++)
    {
        cases++;
        Out got = run(worlds[i].lights, worlds[i].n);
        if (same(want[i], got)) equal++;
        else if (getenv("GT64_LIGHT_DEBUG"))
        {
            size_t j = 0; while (j < want[i].log.size() && j < got.log.size() && !memcmp(&want[i].log[j], &got.log[j], sizeof got.log[j])) j++;
            printf("    world %zu differs: calls %zu/%zu, first differing %zu, tables %s, outputs %s\n", i, want[i].log.size(), got.log.size(), j,
                want[i].tables == got.tables ? "same" : "differ", want[i].outs == got.outs ? "same" : "differ");
        }
    }
    expect(equal == cases, "every call (order, arguments), every output and every cache byte match the engine's own walk");
    expect(lightstyles::g_indexBuilds.load() >= 4, "a new light array gets a new list");

    // Speed: a cache hit whose styles changed (the walk runs every time), 3000 lights, 60 with a style.
    fakestyle::g_record = false;
    LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f);
    auto time = [&]()
    {
        *reinterpret_cast<const char**>(wb + 0x130) = lightsA; *reinterpret_cast<int*>(wb + 0x128) = N; fakestyle::g_lights = lightsA;
        clear(); fakestyle::g_leaf = 5; fakestyle::g_precalcNull = false; fakestyle::g_rebuilds = 0;
        alignas(16) unsigned char ls[0x200]; unsigned char stats[8];
        const float o[3] = { 10.5f, 20.f, 30.f };
        lookup(o, ls, stats, 0xF, false);
        fakestyle::g_adds = 0;
        QueryPerformanceCounter(&a);
        for (int i = 0; i < 20000; i++) lookup(o, ls, stats, 0x4, false);
        QueryPerformanceCounter(&b);
        return double(b.QuadPart - a.QuadPart) * 1e9 / f.QuadPart / 20000;
    };
    const double tFast = time();
    const long long addsFast = fakestyle::g_adds;
    expect(lightstyles::Unhook(en) && !lightstyles::CheckSite(en), "removal restores the original bytes");
    const double tOrig = time();
    fakestyle::g_record = true;
    expect(addsFast == fakestyle::g_adds && addsFast >= 20000 * 5, "the timed lookups walk the lights (same adds both ways)");

    for (Fake& fk : fakes) lightstyles::Write(en + fk.rva, fk.saved, 5);
    memcpy(tables, savedTables.data(), tablesLen);
    for (int i = 0; i < 2; i++) memcpy(en + cvars[i], &savedCvar[i], 8);
    memcpy(en + lightstyles::RvaWorldBrush, &savedWb, 8); *frame = savedFrame; memcpy(styleFrames, savedStyleFrames, sizeof savedStyleFrames);
    expect(!lightstyles::CheckSite(en), "the engine is left as it was");
    printf("light styles: %s (%d/%d worlds identical over %zu lookups; %.0f ns -> %.0f ns per lookup that walks 3000 lights, %lld adds each)\n",
        bad ? "FAILED" : "engine walk and rewrite make the same calls and leave the same bytes", equal, cases, sizeof seq / sizeof seq[0], tOrig, tFast, addsFast / 20000);
    return bad == 0;
}

#include "physsqrt.h"
#include <thread>
#include <atomic>
#include <vector>
// IVP inverse square root: the installed vphysics.dll is mapped (a private copy, its code
// made executable: both functions only read two constants next to them), and the shipped
// float entry (6EDB0) and the rewrite are run on every one of the 2^32 float bit patterns
// under the default MXCSR, and a sample under DAZ/FTZ and the other rounding modes; the
// shipped double function (6ECF0) and Newton() on random doubles of every kind. Every
// result must be the same bits. Then both entries are hooked in the copy, called through,
// and removed.
static bool TestPhysSqrt()
{
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: physics inverse sqrt: %s\n", what); bad++; } };
    HMODULE img;
    unsigned char* vp = CopyImage(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\vphysics.dll", img);
    expect(vp != nullptr, "installed vphysics.dll maps");
    if (!vp) { printf("physics inverse sqrt: FAILED\n"); return false; }
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(vp + reinterpret_cast<IMAGE_DOS_HEADER*>(vp)->e_lfanew);
    const size_t size = nt->OptionalHeader.SizeOfImage;
    DWORD old; VirtualProtect(vp, size, PAGE_EXECUTE_READWRITE, &old);
    const char* why = physsqrt::CheckSite(vp);
    expect(!why, why ? why : "");
    if (why) { printf("physics inverse sqrt: FAILED\n"); VirtualFree(vp, 0, MEM_RELEASE); FreeLibrary(img); return false; }
    using FF = float (*)(float);
    using DD = double (*)(double);
    const FF origF = reinterpret_cast<FF>(vp + physsqrt::RvaIsqrtF);
    const DD origD = reinterpret_cast<DD>(vp + physsqrt::RvaIsqrt);

    std::atomic<uint64_t> diff{0}, checked{0};
    const int nth = std::thread::hardware_concurrency() ? int(std::thread::hardware_concurrency()) : 1;
    for (unsigned csr : { 0u, 0x8040u, 0x2000u, 0x4000u, 0x6000u })
    {
        std::vector<std::thread> th;
        for (int t = 0; t < nth; t++)
            th.emplace_back([&, t, csr]
            {
                _mm_setcsr((_mm_getcsr() & ~0xE040u) | csr);
                uint64_t d = 0, n = 0;
                const uint64_t step = csr ? 61ull * nth : uint64_t(nth);   // every pattern under the default mode
                for (uint64_t u = t; u < 0x100000000ull; u += step, n++)
                {
                    float x, a, b; const uint32_t ui = uint32_t(u); memcpy(&x, &ui, 4);
                    a = origF(x); b = physsqrt::IsqrtFloat(x);
                    if (memcmp(&a, &b, 4)) d++;
                }
                uint64_t r = 0x9E3779B97F4A7C15ull * (t + 1) + csr;
                for (int i = 0; i < 1000000; i++, n++)
                {
                    r ^= r << 13; r ^= r >> 7; r ^= r << 17;
                    double x; uint64_t xb = r;
                    if (i & 1) xb = (xb & 0x800FFFFFFFFFFFFFull) | (uint64_t(0x3FF - 80 + (r >> 52) % 160) << 52);   // |x| in 2^-80..2^80
                    memcpy(&x, &xb, 8);
                    const double a = origD(x), b = physsqrt::Newton(x);
                    if (memcmp(&a, &b, 8)) d++;
                }
                diff += d; checked += n;
            });
        for (auto& x : th) x.join();
    }
    expect(diff == 0, "every float and double input gives the same bits as the shipped functions");

    // Speed: a dependent chain (each input waits on the last result, like the solvers) and
    // independent calls, over lengths a collision pass sees.
    static float in[4096];
    for (int i = 0; i < 4096; i++) in[i] = 1e-3f + float(i) * float(i) * 0.37f;
    LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f);
    auto chain = [&](FF fn) { float acc = 0; QueryPerformanceCounter(&a); for (int k = 0; k < 200; k++) for (int i = 0; i < 4096; i++) acc = fn(in[i] + acc * 1e-30f); QueryPerformanceCounter(&b); volatile float sink = acc; (void)sink; return double(b.QuadPart - a.QuadPart) * 1e9 / f.QuadPart / (200.0 * 4096); };
    auto spread = [&](FF fn) { float acc = 0; QueryPerformanceCounter(&a); for (int k = 0; k < 200; k++) for (int i = 0; i < 4096; i++) acc += fn(in[i]); QueryPerformanceCounter(&b); volatile float sink = acc; (void)sink; return double(b.QuadPart - a.QuadPart) * 1e9 / f.QuadPart / (200.0 * 4096); };
    const double c0 = chain(origF), c1 = chain(&physsqrt::IsqrtFloat), s0 = spread(origF), s1 = spread(&physsqrt::IsqrtFloat);

    // Hooked in the copy: calls through both entries run the rewrite; removal restores them.
    unsigned char* mem = vp + size - 64;   // our copy's last bytes stand in for the stub page
    expect(physsqrt::HookSite(vp, mem), "hook goes in");
    expect(physsqrt::CheckSite(vp) != nullptr, "a rewritten entry is not rewritten again");
    expect(vp[physsqrt::RvaIsqrtF] == 0xE9 && vp[physsqrt::RvaIsqrt] == 0xE9, "both entries jump to the stubs");
    const float hf = origF(2.0f), wf = physsqrt::IsqrtFloat(2.0f);
    const double hd = origD(3.0), wd = physsqrt::Newton(3.0);
    expect(!memcmp(&hf, &wf, 4) && !memcmp(&hd, &wd, 8), "calls through the entries run the rewrite");
    expect(physsqrt::Unhook(vp) && !physsqrt::CheckSite(vp), "removal restores the original bytes");
    VirtualFree(vp, 0, MEM_RELEASE); FreeLibrary(img);
    printf("physics inverse sqrt: %s (%llu inputs identical; float entry %.1f -> %.1f ns chained, %.1f -> %.1f ns independent)\n",
           bad ? "FAILED" : "shipped functions and rewrite give the same bits", static_cast<unsigned long long>(checked.load()), c0, c1, s0, s1);
    return bad == 0;
}

#include "matcache.h"
#include <algorithm>
#include <random>
#include <vector>
// Material lookup: the installed materialsystem.dll is loaded and its own FindMaterialEx and
// the rewrite run on the same fake material system, whose dictionary is a tree of the engine's
// layout keyed by symbols from the DLL's own symbol table. Names are asked in many spellings
// (case, backslashes, extensions, '!' prefix, length limit, non-ASCII); every answer and every
// virtual call must match. Names the engine would load from disk go to a recorder instead (the
// test has no file system) and must reach it with the caller's arguments. Then the dictionary
// changes under a warm cache (materials removed, replaced, duplicated) and everything is asked
// again. Last, the hook goes into the loaded DLL and is called through the engine's entry.
namespace fakemat
{
struct Mat { void** vt; Mat* queued; int id; };
static int g_virtualCalls;
static void* Queue(Mat* m) { g_virtualCalls++; return m->queued ? m->queued : m; }
static void* RealTime(Mat* m) { g_virtualCalls++; return reinterpret_cast<char*>(m) + 1; }
static void* g_vt[0x300 / 8 + 1];
struct Rec { void* self; const char* name; const char* group; int context; bool complain; const char* prefix; };
static Rec g_rec; static int g_recorded;
static char g_recResult;
static void* Recorder(void* self, const char* name, const char* group, int context, bool complain, const char* prefix)
{ g_rec = { self, name, group, context, complain, prefix }; g_recorded++; return &g_recResult; }
}
static bool TestMatCache()
{
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: material lookup: %s\n", what); bad++; } };
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    auto ms = reinterpret_cast<unsigned char*>(LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\materialsystem.dll"));
    SetDllDirectoryW(nullptr);
    if (!ms) { printf("material lookup: FAILED (materialsystem.dll does not load, error %lu)\n", GetLastError()); return false; }
    const char* why = matcache::CheckSite(ms);
    expect(!why, why ? why : "");
    if (why) { printf("material lookup: FAILED\n"); return false; }
    matcache::Bind(ms);
    auto orig = reinterpret_cast<matcache::FindFn>(ms + matcache::RvaFind);

    // Materials: the canonical (normalised) names, as the dictionary holds them.
    fakemat::g_vt[matcache::SlotQueueFriendly] = reinterpret_cast<void*>(&fakemat::Queue);
    fakemat::g_vt[0x2F0 / 8] = reinterpret_cast<void*>(&fakemat::RealTime);
    const char* dirs[] = { "models/props_c17/", "models/player/", "models/weapons/v_models/", "maxofs2d/", "", "models/a.b/", "effects/", "models/props/de_inferno/" };
    std::vector<std::string> names;
    for (int i = 0; i < 4000; i++) names.push_back(std::string(dirs[i % 8]) + "furniture_" + std::to_string(i * 7919 % 100003) + (i % 5 == 0 ? "_skin1" : ""));
    names.push_back("x"); names.push_back("a/b.c/d");
    const int N = static_cast<int>(names.size());
    static fakemat::Mat mats[8000], queued[8000];
    for (int i = 0; i < 8000; i++) { mats[i] = { fakemat::g_vt, i % 3 ? &queued[i] : nullptr, i }; queued[i] = { fakemat::g_vt, nullptr, 100000 + i }; }
    static fakemat::Mat errorMat = { fakemat::g_vt, nullptr, -1 };
    void* savedError; void* fakeError = &errorMat;
    const size_t RvaErrorMaterial = 0x20EA488;
    DWORD old;
    VirtualProtect(ms + RvaErrorMaterial, 8, PAGE_READWRITE, &old);
    memcpy(&savedError, ms + RvaErrorMaterial, 8); memcpy(ms + RvaErrorMaterial, &fakeError, 8);

    // The dictionary: CUtlRBTree<MaterialLookup_t, unsigned short> as the engine lays it out.
    struct Item { uint16_t sym; uint8_t manual; void* mat; };
    static char sys[0x400];
    static unsigned char nodes[9000 * matcache::NodeSize];
    char* dict = sys + matcache::OffDict;
    auto symOf = [&](const char* s) { uint16_t v; matcache::g_symbol(&v, s); return v; };
    auto less = [](const Item& a, const Item& b) { return a.manual != b.manual ? a.manual != 0 : a.sym < b.sym; };
    auto build = [&](std::vector<Item> items, unsigned seed) {
        std::shuffle(items.begin(), items.end(), std::mt19937(seed));   // tree shape of an insertion order; equal keys go right, as in Insert
        memset(nodes, 0xEE, sizeof nodes);
        uint16_t root = 0xFFFF;
        for (size_t i = 0; i < items.size(); i++)
        {
            unsigned char* nd = nodes + i * matcache::NodeSize;
            *reinterpret_cast<uint16_t*>(nd + matcache::NodeLeft) = 0xFFFF; *reinterpret_cast<uint16_t*>(nd + matcache::NodeRight) = 0xFFFF;
            *reinterpret_cast<void**>(nd + matcache::NodeMaterial) = items[i].mat;
            *reinterpret_cast<uint16_t*>(nd + matcache::NodeSymbol) = items[i].sym;
            nd[matcache::NodeManual] = items[i].manual;
            if (root == 0xFFFF) { root = uint16_t(i); continue; }
            uint16_t cur = root;
            for (;;)
            {
                unsigned char* c = nodes + size_t(cur) * matcache::NodeSize;
                Item ci{ *reinterpret_cast<uint16_t*>(c + matcache::NodeSymbol), c[matcache::NodeManual], nullptr };
                uint16_t* link = reinterpret_cast<uint16_t*>(c + (less(items[i], ci) ? matcache::NodeLeft : matcache::NodeRight));
                if (*link == 0xFFFF) { *link = uint16_t(i); break; }
                cur = *link;
            }
        }
        *reinterpret_cast<void**>(dict + matcache::DictLess) = ms + matcache::RvaLess;
        *reinterpret_cast<void**>(dict + matcache::DictMemory) = nodes;
        *reinterpret_cast<uint16_t*>(dict + matcache::DictRoot) = root;
    };
    std::vector<Item> items;
    std::vector<bool> present(N, true), manualToo(N, false);
    for (int i = 0; i < N; i++)
    {
        uint16_t s = symOf(names[i].c_str());
        items.push_back({ s, 0, i % 97 == 13 ? nullptr : &mats[i] });            // a few nodes without a material
        if (i % 11 == 0) { items.push_back({ s, 1, &mats[4000 + i] }); manualToo[i] = true; }   // procedural twins ('!' names)
    }
    build(items, 1);

    // Spellings of each name the engine normalises to the same dictionary key.
    auto spell = [&](const std::string& n, int v) {
        std::string s = n;
        if (v & 1) for (auto& c : s) if (c >= 'a' && c <= 'z' && ((&c - s.data()) % 3 == 0)) c = char(c - 32);
        if (v & 2) for (auto& c : s) if (c == '/') c = '\\';
        if (v & 4) s += (v & 1) ? ".VMT" : ".vmt";
        return s;
    };
    // Engine and rewrite on the same name; disk-bound names go to the recorder from both.
    int cases = 0, same = 0, recorded = 0;
    auto ask = [&](const char* q, bool diskBound) {
        cases++;
        fakemat::g_virtualCalls = 0; fakemat::g_recorded = 0;
        void* a = nullptr; int callsA = 0;
        if (!diskBound) { a = orig(sys, q, "Model textures", 0, false, nullptr); callsA = fakemat::g_virtualCalls; }
        fakemat::g_virtualCalls = 0;
        matcache::g_orig = diskBound ? &fakemat::Recorder : orig;
        void* b = matcache::Fast(sys, q, "Model textures", 7, true, "pre");
        bool ok;
        if (diskBound)
        {
            ok = b == &fakemat::g_recResult && fakemat::g_recorded == 1 && fakemat::g_rec.self == sys && fakemat::g_rec.name == q &&
                 !strcmp(fakemat::g_rec.group, "Model textures") && fakemat::g_rec.context == 7 && fakemat::g_rec.complain && !strcmp(fakemat::g_rec.prefix, "pre");
            recorded += ok;
        }
        else ok = a == b && callsA == fakemat::g_virtualCalls;
        same += ok;
        if (!ok && getenv("GT64_MAT_DEBUG")) printf("    differs: '%s' %p/%p calls %d/%d\n", q, a, b, callsA, fakemat::g_virtualCalls);
    };
    auto pass = [&]() {
        for (int i = 0; i < N; i++)
            for (int v = 0; v < 8; v++)
            {
                std::string q = spell(names[i], v);
                bool hasMat = present[i] && i % 97 != 13;
                ask(q.c_str(), !hasMat);                                     // not in the dictionary, or no material: the engine loads from disk
                ask(("!" + q).c_str(), false);                               // procedural: found, or the error material
            }
        ask("", true); ask("!", false); ask("models/never_made", true); ask("!never_made", false);
        ask("models/\xC9t\xE9/caf\xE9", true); ask("!models/\xC9t\xE9", false);   // non-ASCII: always the engine's own path
        std::string longName(258, 'a'); ask(longName.c_str(), true); ask(("!" + std::string(257, 'a')).c_str(), false);
        ask(std::string(259, 'c').c_str(), true);                                    // the longest name the engine looks up
        std::string tooLong(260, 'b'); ask(tooLong.c_str(), false); ask(("!" + tooLong).c_str(), false);   // over the limit: the engine returns NULL
    };
    pass();
    int learned = int(matcache::g_learned.load());
    pass();
    expect(matcache::g_learned.load() == uint64_t(learned), "names are learned once");

    // The dictionary changes under the warm cache.
    std::vector<Item> changed;
    for (int i = 0; i < N; i++)
    {
        uint16_t s = symOf(names[i].c_str());
        if (i % 7 == 3) { present[i] = false; continue; }                               // removed
        changed.push_back({ s, 0, i % 97 == 13 ? nullptr : &mats[(i % 13 == 0) ? 7999 - i % 3000 : i] });   // some replaced
        if (i % 29 == 0 && i % 97 != 13) changed.push_back({ s, 0, &queued[i] });     // duplicate keys
        if (manualToo[i] && i % 2) changed.push_back({ s, 1, &mats[4000 + i] });
    }
    build(changed, 2);
    pass();
    build(changed, 3);   // same contents, different tree shape (other duplicate found first)
    pass();
    expect(same == cases, "every answer and virtual call matches the engine's own lookup (dictionary changed three times)");
    expect(recorded > 0, "names the engine would load from disk reach the engine's function with the caller's arguments");

    // Speed on found names: the spellings a model build and Lua ask for.
    build(items, 1);
    std::fill(present.begin(), present.end(), true);
    std::vector<std::string> queries;
    for (int i = 0; i < N; i++) if (i % 97 != 13) queries.push_back(spell(names[i], i % 8));
    matcache::g_orig = orig;
    LARGE_INTEGER f, t0, t1; QueryPerformanceFrequency(&f);
    auto time = [&](matcache::FindFn fn) {
        QueryPerformanceCounter(&t0);
        for (int r = 0; r < 20; r++) for (auto& q : queries) fn(sys, q.c_str(), "Model textures", 0, false, nullptr);
        QueryPerformanceCounter(&t1);
        return double(t1.QuadPart - t0.QuadPart) * 1e9 / f.QuadPart / (20.0 * queries.size());
    };
    time(orig); time(&matcache::Fast);
    double tOrig = time(orig), tFast = time(&matcache::Fast);

    // Hooked in the loaded DLL: calls through the engine's entry (and through FindMaterial's
    // virtual call) run the rewrite; names it hands back run the engine's code (trampoline).
    unsigned char* mem = nullptr;
    for (uintptr_t at = (reinterpret_cast<uintptr_t>(ms) - 0x10000000) & ~uintptr_t(0xFFFF); !mem && at < reinterpret_cast<uintptr_t>(ms); at += 0x10000)
        mem = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    expect(mem != nullptr, "memory near the material system");
    {
        // the module's site timer rewrites the LoadVMTFile call inside the function
        unsigned char saved[4], other[4] = { 0x11, 0x22, 0x33, 0x44 };
        memcpy(saved, ms + matcache::RvaVmtCall + 1, 4);
        matcache::Write(ms + matcache::RvaVmtCall + 1, other, 4);
        expect(!matcache::CheckSite(ms), "a timed LoadVMTFile call still matches");
        matcache::Write(ms + matcache::RvaVmtCall + 1, saved, 4);
    }
    if (mem)
    {
        expect(matcache::HookSite(ms, mem), "hook goes in");
        expect(matcache::CheckSite(ms) != nullptr, "a rewritten function is not rewritten again");
        static void* sysVt[0x400 / 8];
        sysVt[0x3B8 / 8] = ms + matcache::RvaFind;
        *reinterpret_cast<void**>(sys) = sysVt;
        using FindMaterialFn = void* (*)(void*, const char*, const char*, bool, const char*);
        auto findMaterial = reinterpret_cast<FindMaterialFn>(ms + 0x1B850);
        uint64_t hits = matcache::g_hits, passed = matcache::g_passed;
        fakemat::g_virtualCalls = 0;
        void* r1 = findMaterial(sys, "Models\\Props_C17\\" "furniture_0_skin1.vmt", "Model textures", false, nullptr);
        void* r2 = findMaterial(sys, "!no_such_procedural", "Model textures", true, nullptr);
        expect(r1 == &mats[0] && matcache::g_hits == hits + 1, "a found name is answered by the rewrite through the engine's entry");
        expect(r2 == reinterpret_cast<char*>(&errorMat) + 1 && matcache::g_passed == passed + 1 && fakemat::g_virtualCalls == 2,
            "a missing name runs the engine's own code through the trampoline (error material)");
        expect(matcache::Unhook(ms) && !matcache::CheckSite(ms), "removal restores the original bytes");
        VirtualFree(mem, 0, MEM_RELEASE);
    }
    memcpy(ms + RvaErrorMaterial, &savedError, 8);
    printf("material lookup: %s (%d/%d lookups identical, %d to the engine's disk path; found names %.0f ns -> %.0f ns per call)\n",
        bad ? "FAILED" : "engine and rewrite return the same materials", same, cases, recorded, tOrig, tFast);
    return bad == 0;
}

#include "entsgetall.h"
#include "traceresult.h"
#include <algorithm>
#include <vector>
// ents.GetAll: the installed client.dll is loaded and run on a stock lua_shared state through
// GMod's real CLuaInterface vtable, with a fake entity list whose entities use the real
// C_BaseEntity vtable and real CLuaObjects (registry references to userdata). The shipped
// function and the rewrite must build the same table (same keys, same values, same order of
// traversal), also for entities they push the shipped way: skipped by flag, no Lua object, no
// reference, a vtable with another push, list nodes that hold nothing or no entity.
namespace fakeents
{
struct Iface { void** vt; lua_State* L; unsigned char rest[0x1000]; };
static Iface g_if;
static int g_count;
static int Count(void*, int) { return g_count; }
static void* g_counterVt[8] = { nullptr, nullptr, nullptr, nullptr, nullptr, reinterpret_cast<void*>(&Count) };
static void (*p_pushstring)(lua_State*, const char*);
static void PushOdd(void* ent) { char b[32]; snprintf(b, sizeof b, "odd %d", *reinterpret_cast<int*>(static_cast<char*>(ent) + 0x900)); p_pushstring(g_if.L, b); }
static void* NoEntity(void*) { return nullptr; }
}
static bool TestLuaBindings()
{
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: ents.GetAll: %s\n", what); bad++; } };
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    auto cl = reinterpret_cast<unsigned char*>(LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\client.dll"));
    SetDllDirectoryW(nullptr);
    HMODULE luaMod = GetModuleHandleW(L"lua_shared.dll");
    auto lua = reinterpret_cast<unsigned char*>(luaMod);
    if (!cl || !lua) { printf("ents.GetAll: FAILED (client.dll does not load)\n"); return false; }
    void (*rawgeti)(lua_State*, int, int), (*rawseti)(lua_State*, int, int), (*pushnil)(lua_State*);
    int (*ref)(lua_State*, int), (*gettop)(lua_State*), (*next)(lua_State*, int), (*type)(lua_State*, int);
    void* (*touserdata)(lua_State*, int); double (*tonumber)(lua_State*, int);
    if (!(Get(luaMod, "lua_rawgeti", rawgeti) & Get(luaMod, "lua_rawseti", rawseti) & Get(luaMod, "lua_pushnil", pushnil) & Get(luaMod, "luaL_ref", ref) &
          Get(luaMod, "lua_gettop", gettop) & Get(luaMod, "lua_next", next) & Get(luaMod, "lua_type", type) & Get(luaMod, "lua_touserdata", touserdata) &
          Get(luaMod, "lua_tonumber", tonumber) & Get(luaMod, "lua_pushstring", fakeents::p_pushstring)))
        return false;
    const char* why = entsgetall::CheckSite(cl, lua, reinterpret_cast<void*>(rawgeti));
    expect(!why, why ? why : "");
    if (why) { printf("ents.GetAll: FAILED\n"); return false; }
    entsgetall::Bind(cl, lua, rawgeti, rawseti);
    entsgetall::g_orig = reinterpret_cast<entsgetall::LuaFn>(cl + entsgetall::RvaFn);
    // the shipped push warns about entities without a Lua object: kept off the console
    using Spew = int (*)(int, const char*);
    HMODULE tier0 = GetModuleHandleW(L"tier0.dll");
    auto setSpew = tier0 ? reinterpret_cast<void (*)(Spew)>(GetProcAddress(tier0, "SpewOutputFunc")) : nullptr;
    auto getSpew = tier0 ? reinterpret_cast<Spew (*)()>(GetProcAddress(tier0, "GetSpewOutputFunc")) : nullptr;
    Spew savedSpew = getSpew ? getSpew() : nullptr;
    if (setSpew && savedSpew) setSpew([](int, const char*) { return 1; });   // SPEW_CONTINUE

    lua_State* L = p_newstate();
    p_openlibs(L);
    auto& iface = fakeents::g_if;
    iface.vt = reinterpret_cast<void**>(lua + entsgetall::RvaIfaceVt);
    iface.L = L;
    memset(iface.rest, 0, sizeof iface.rest);
    *reinterpret_cast<void**>(reinterpret_cast<char*>(&iface) + 0x1A0) = &iface;   // what interface slot 58 returns: set in the game
    *reinterpret_cast<void**>(reinterpret_cast<char*>(L) + 0x78) = &iface;

    // client globals: g_Lua, the Lua state generation, the entity list
    void* savedLua = entsgetall::At<void*>(cl, entsgetall::RvaGLua); int savedGen = entsgetall::At<int>(cl, entsgetall::RvaGen);
    void* savedList = entsgetall::At<void*>(cl, entsgetall::RvaEntList);
    constexpr int Gen = 5;
    entsgetall::At<void*>(cl, entsgetall::RvaGLua) = &iface; entsgetall::At<int>(cl, entsgetall::RvaGen) = Gen;
    std::vector<unsigned char> listMem(0x80100);
    unsigned char* list = listMem.data();
    *reinterpret_cast<void***>(list + 0x80028) = fakeents::g_counterVt;
    entsgetall::At<void*>(cl, entsgetall::RvaEntList) = list;

    // vtables: the real C_BaseEntity one, and copies with another push or no entity behind the node
    auto realVt = reinterpret_cast<void**>(cl + 0x698620);
    static void* oddVt[0x100], * noEntVt[0x100];
    memcpy(oddVt, realVt, sizeof oddVt); memcpy(noEntVt, realVt, sizeof noEntVt);
    oddVt[0x570 / 8] = reinterpret_cast<void*>(&fakeents::PushOdd);
    noEntVt[0x38 / 8] = reinterpret_cast<void*>(&fakeents::NoEntity);

    constexpr int N = 4000;
    std::vector<unsigned char> entMem(size_t(N) * 0xA00), objMem(size_t(N) * 0x18);
    std::vector<int> order(N);
    auto build = [&](bool variety)
    {
        memset(list, 0, 0x80028);
        memset(entMem.data(), 0, entMem.size());
        for (int k = 0; k < N; k++) order[k] = k;
        for (int k = N - 1; k > 0; k--) { int j = (k * 7919 + 13) % (k + 1); std::swap(order[k], order[j]); }   // list order is not slot order
        unsigned char* prev = nullptr;
        for (int n = 0; n < N; n++)
        {
            int k = order[n];
            int slot = k * 3 + 1;
            unsigned char* node = list + 8 + size_t(slot) * 32;
            unsigned char* ent = entMem.data() + size_t(k) * 0xA00;
            unsigned char* obj = objMem.data() + size_t(k) * 0x18;
            *reinterpret_cast<void***>(ent) = realVt;
            *reinterpret_cast<uint32_t*>(ent + 0x100) = uint32_t(slot) | (uint32_t(k & 0xFF) << 14);   // handle: slot and serial
            *reinterpret_cast<int*>(ent + 0x900) = k;
            *reinterpret_cast<void**>(obj) = cl + entsgetall::RvaObjVt;
            obj[8] = 0;
            *reinterpret_cast<int*>(obj + 0x0C) = 9;
            *reinterpret_cast<int*>(obj + 0x14) = Gen;
            p_newuserdata(L, 8);
            *reinterpret_cast<int*>(obj + 0x10) = ref(L, -10000);
            *reinterpret_cast<void**>(ent + 0x950) = obj;
            if (variety)
            {
                if (k % 11 == 3) ent[0x1F8] |= 1;
                if (k % 13 == 4) *reinterpret_cast<int*>(obj + 0x10) = -1;
                if (k % 17 == 5) *reinterpret_cast<void***>(ent) = oddVt;
                if (k % 19 == 6) *reinterpret_cast<void***>(ent) = noEntVt;
                if (k % 31 == 9) *reinterpret_cast<void**>(ent + 0x950) = nullptr;
            }
            *reinterpret_cast<void**>(node) = (variety && k % 23 == 8) ? nullptr : ent;
            if (prev) *reinterpret_cast<unsigned char**>(prev + 0x18) = node; else *reinterpret_cast<unsigned char**>(list + 0x80008) = node;
            prev = node;
        }
    };
    struct Pair { double key; int type; const void* value; std::string text; bool operator==(const Pair&) const = default; };
    auto snapshot = [&](int (*fn)(lua_State*), std::vector<Pair>& out) -> int
    {
        out.clear();
        int base = gettop(L);
        p_pushcclosure(L, fn, 0);
        int r = p_pcall(L, 0, 1, 0);
        if (r == 0)
        {
            pushnil(L);
            while (next(L, -2))
            {
                Pair p{ tonumber(L, -2), type(L, -1), touserdata(L, -1), "" };
                if (p.type == 4) p.text = p_tolstring(L, -1, nullptr);
                out.push_back(p);
                p_settop(L, -2);
            }
        }
        p_settop(L, base);
        return r;
    };
    std::vector<Pair> a, b;
    int cases = 0, same = 0;
    for (bool variety : { false, true })
        for (int countDiv : { 1, 3, 0 })
        {
            build(variety);
            fakeents::g_count = countDiv ? N / countDiv : 0;   // the table's array part: exact, short, none
            cases++;
            int ra = snapshot(entsgetall::g_orig, a), rb = snapshot(&entsgetall::Fast, b);
            if (ra == 0 && rb == 0 && a.size() > 100 && a == b) same++;
            else printf("    differs: variety %d count %d: results %d/%d, pairs %zu/%zu\n", variety, fakeents::g_count, ra, rb, a.size(), b.size());
        }
    expect(same == cases, "the same table from the shipped function and the rewrite");

    // The interface is not the client's g_Lua: the shipped function runs whole.
    {
        entsgetall::At<void*>(cl, entsgetall::RvaGLua) = nullptr;
        static int origRuns; origRuns = 0;
        auto saved = entsgetall::g_orig;
        entsgetall::g_orig = [](lua_State*) { origRuns++; return 0; };
        p_pushcclosure(L, &entsgetall::Fast, 0); p_pcall(L, 0, 0, 0);
        entsgetall::g_orig = saved;
        entsgetall::At<void*>(cl, entsgetall::RvaGLua) = &iface;
        expect(origRuns == 1, "another interface goes to the shipped function");
    }

    // Speed: 4000 entities, all with a Lua object.
    build(false); fakeents::g_count = N;
    LARGE_INTEGER f, t0, t1; QueryPerformanceFrequency(&f);
    auto time = [&](int (*fn)(lua_State*))
    {
        constexpr int Reps = 300;
        QueryPerformanceCounter(&t0);
        for (int r = 0; r < Reps; r++) { p_pushcclosure(L, fn, 0); p_pcall(L, 0, 1, 0); p_settop(L, 0); }
        QueryPerformanceCounter(&t1);
        return double(t1.QuadPart - t0.QuadPart) * 1e6 / f.QuadPart / Reps;
    };
    time(entsgetall::g_orig); time(&entsgetall::Fast);
    double tOrig = time(entsgetall::g_orig), tFast = time(&entsgetall::Fast);

    // Hooked in the loaded client: the entry runs the rewrite; removal restores the bytes.
    unsigned char* mem = nullptr;
    for (uintptr_t at = (reinterpret_cast<uintptr_t>(cl) - 0x10000000) & ~uintptr_t(0xFFFF); !mem && at < reinterpret_cast<uintptr_t>(cl); at += 0x10000)
        mem = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    expect(mem && entsgetall::HookSite(cl, mem), "hook goes in");
    expect(entsgetall::CheckSite(cl, lua, reinterpret_cast<void*>(rawgeti)) != nullptr, "a rewritten function is not rewritten again");
    build(true); fakeents::g_count = N;
    snapshot(&entsgetall::Fast, a);
    snapshot(reinterpret_cast<int (*)(lua_State*)>(cl + entsgetall::RvaFn), b);
    expect(a == b && a.size() > 100, "a call through the shipped entry runs the rewrite");
    snapshot(entsgetall::g_orig, b);   // the trampoline: the moved bytes, then the shipped code from its sixth byte
    expect(a == b, "the trampoline runs the shipped function");
    expect(entsgetall::Unhook(cl) && !entsgetall::CheckSite(cl, lua, reinterpret_cast<void*>(rawgeti)), "removal restores the original bytes");
    const int badEnts = bad;
    printf("ents.GetAll: %s (%d/%d cases identical; %.0f us -> %.0f us per call with %d entities)\n", bad ? "FAILED" : "shipped function and rewrite build the same table", same, cases, tOrig, tFast, N);

    // ---- trace result table (EAE20): the shipped builder and the rewrite on the same traces ----
    auto expectT = [&](bool c, const char* what) { if (!c) { printf("  FAIL: trace results: %s\n", what); bad++; } };
    int (*gettopT)(lua_State*); void (*setfield)(lua_State*, int, const char*), (*removeT)(lua_State*, int);
    int (*loadbuffer)(lua_State*, const char*, size_t, const char*);
    int (*toboolean)(lua_State*, int);
    Get(luaMod, "lua_toboolean", toboolean);
    Get(luaMod, "lua_gettop", gettopT); Get(luaMod, "lua_setfield", setfield); Get(luaMod, "lua_remove", removeT); Get(luaMod, "luaL_loadbuffer", loadbuffer);
    why = traceresult::CheckSite(cl, lua);
    expectT(!why, why ? why : "");
    traceresult::Bind(cl, lua, gettopT, rawgeti, setfield, removeT);
    traceresult::g_orig = reinterpret_cast<traceresult::BuildFn>(cl + traceresult::RvaFn);
    build(false);
    // the world entity: what the list holds at index 0
    unsigned char* world = entMem.data() + 7 * 0xA00;
    *reinterpret_cast<void**>(list + 8) = world;
    // surface data: physprops (A32848), slot 5 GetSurfaceData(index)
    static unsigned char surf[3][0x50];
    for (int k = 0; k < 3; k++) *reinterpret_cast<uint16_t*>(surf[k] + 0x48) = uint16_t(40 + k);
    struct Props { static void* Get(void*, int i) { return i == 5 ? nullptr : surf[i % 3]; } };
    static void* propsVt[8] = { nullptr, nullptr, nullptr, nullptr, nullptr, reinterpret_cast<void*>(&Props::Get) };
    static void** propsObj = propsVt;
    void* savedProps = entsgetall::At<void*>(cl, 0xA32848);
    entsgetall::At<void*>(cl, 0xA32848) = &propsObj;

    // output tables: a plain one and one whose __newindex logs the order of the stores
    const char* mk = "local log = {} local t = setmetatable({}, { __newindex = function(t, k, v) log[#log + 1] = k rawset(t, k, v) end }) return {}, t, log";
    loadbuffer(L, mk, strlen(mk), "=trace"); p_pcall(L, 0, 3, 0);
    int logRef = ref(L, -10000), metaRef = ref(L, -10000), plainRef = ref(L, -10000);
    auto makeObj = [&](unsigned char* o, int r, int t) { memset(o, 0, 0x18); *reinterpret_cast<void**>(o) = cl + entsgetall::RvaObjVt; *reinterpret_cast<int*>(o + 0x0C) = t; *reinterpret_cast<int*>(o + 0x10) = r; *reinterpret_cast<int*>(o + 0x14) = Gen; };
    // a table's contents, keys sorted; Vectors by their floats, entities by identity
    auto describe = [&](int r) -> std::string
    {
        rawgeti(L, -10000, r);
        std::vector<std::pair<std::string, std::string>> kv;
        pushnil(L);
        while (next(L, -2))
        {
            char b[160]; int t = type(L, -1);
            if (t == 3) snprintf(b, sizeof b, "%.17g", tonumber(L, -1));
            else if (t == 1) snprintf(b, sizeof b, "%s", toboolean(L, -1) ? "true" : "false");
            else if (t == 4) snprintf(b, sizeof b, "'%s'", p_tolstring(L, -1, nullptr));
            else if (t == 7)
            {
                auto u = static_cast<unsigned char*>(touserdata(L, -1));
                if (*reinterpret_cast<void**>(u) == u + 0x10) { float v3[3]; memcpy(v3, u + 0x10, 12); snprintf(b, sizeof b, "vector type %d %a %a %a", u[8], v3[0], v3[1], v3[2]); }
                else snprintf(b, sizeof b, "userdata %p", static_cast<void*>(u));
            }
            else snprintf(b, sizeof b, "type %d", t);
            char key[64];
            if (type(L, -2) == 3) snprintf(key, sizeof key, "%08d", int(tonumber(L, -2)));   // lua_tolstring would turn the key into a string under next
            else snprintf(key, sizeof key, "%s", p_tolstring(L, -2, nullptr));
            kv.push_back({ key, b });
            p_settop(L, -2);
        }
        p_settop(L, -2);
        std::sort(kv.begin(), kv.end());
        std::string out;
        for (auto& [k, v] : kv) out += k + "=" + v + "; ";
        return out;
    };
    auto clearTables = [&]()
    {
        const char* c = "local a, b, log = ... for k in pairs(a) do a[k] = nil end for k in pairs(b) do rawset(b, k, nil) end for i = #log, 1, -1 do log[i] = nil end";
        loadbuffer(L, c, strlen(c), "=clear"); rawgeti(L, -10000, plainRef); rawgeti(L, -10000, metaRef); rawgeti(L, -10000, logRef); p_pcall(L, 3, 0, 0);
    };
    alignas(16) unsigned char tr[0x70];
    auto makeTrace = [&](int v)
    {
        memset(tr, 0, sizeof tr);
        float* f = reinterpret_cast<float*>(tr);
        f[0] = 10.5f + v; f[1] = -3.25f; f[2] = 64.0f;                         // start
        f[3] = v % 5 == 0 ? f[0] : 200.0f; f[4] = v % 5 == 0 ? f[1] : 17.0f; f[5] = v % 5 == 0 ? f[2] : -1.5f;   // end (same as start: zero direction)
        f[6] = 0.0f; f[7] = v % 2 ? 1.0f : 0.0f; f[8] = v % 2 ? 0.0f : -1.0f;   // plane normal
        *reinterpret_cast<float*>(tr + 0x2C) = v % 3 == 0 ? 1.0f : v % 3 == 1 ? 0.375f : 0.0f;
        *reinterpret_cast<int*>(tr + 0x30) = 0x4001 * v;
        *reinterpret_cast<uint16_t*>(tr + 0x34) = uint16_t(v * 3);
        tr[0x36] = v % 4 == 1; tr[0x37] = v % 7 == 2;
        *reinterpret_cast<float*>(tr + 0x38) = 0.125f * v;
        *reinterpret_cast<const char**>(tr + 0x40) = v % 2 ? "metal_box" : nullptr;
        *reinterpret_cast<int16_t*>(tr + 0x48) = int16_t(v % 6);
        *reinterpret_cast<uint16_t*>(tr + 0x4A) = uint16_t(0x84 * v);
        *reinterpret_cast<int*>(tr + 0x50) = v % 8;
        *reinterpret_cast<int16_t*>(tr + 0x54) = int16_t(v - 2);
        *reinterpret_cast<void**>(tr + 0x58) = v % 3 == 2 ? world : entMem.data() + size_t(v % 50) * 0xA00;
        *reinterpret_cast<int*>(tr + 0x60) = v % 4 == 3 ? 2 : -1;
    };
    alignas(16) unsigned char objA[0x18];
    int tcases = 0, tsame = 0;
    for (int v = 0; v < 24; v++)
        for (int which : { 0, 1, 2 })   // plain table, logging table, an object that is not a table
        {
            makeTrace(v);
            int r = which == 0 ? plainRef : metaRef;
            std::string want, got;
            for (int pass = 0; pass < 2; pass++)
            {
                clearTables();
                makeObj(objA, r, which == 2 ? 3 : 5);
                int top = gettopT(L);
                static traceresult::BuildFn s_fn; static void* s_tr; static void* s_obj;
                s_fn = pass ? traceresult::Fast : traceresult::g_orig; s_tr = tr; s_obj = objA;
                p_pushcclosure(L, [](lua_State*) { s_fn(s_tr, s_obj); return 0; }, 0);   // as the bindings run: inside a Lua call
                if (p_pcall(L, 0, 0, 0)) { printf("    trace %d table %d pass %d: error %s\n", v, which, pass, p_tolstring(L, -1, nullptr)); p_settop(L, -2); }
                std::string d = describe(r) + "| log " + describe(logRef) + "| top " + std::to_string(gettopT(L) - top);
                (pass ? got : want) = d;
            }
            tcases++;
            if (getenv("GT64_BINDINGS_DEBUG") && v == 3 && which == 1) printf("    trace 3 into the logging table: %s\n", want.c_str());
            if (want == got && (which == 2 || want.size() > 40)) tsame++;
            else if (getenv("GT64_BINDINGS_DEBUG")) printf("    trace %d table %d differs:\n      %s\n      %s\n", v, which, want.c_str(), got.c_str());
        }
    expectT(tsame == tcases, "the same fields, values and store order from the shipped builder and the rewrite");

    makeTrace(4);
    auto timeT = [&](traceresult::BuildFn fn)
    {
        constexpr int Reps = 20000;
        makeObj(objA, plainRef, 5);
        QueryPerformanceCounter(&t0);
        for (int r = 0; r < Reps; r++) fn(tr, objA);
        QueryPerformanceCounter(&t1);
        return double(t1.QuadPart - t0.QuadPart) * 1e9 / f.QuadPart / Reps;
    };
    timeT(traceresult::g_orig); timeT(traceresult::Fast);
    double tTrOrig = timeT(traceresult::g_orig), tTrFast = timeT(traceresult::Fast);

    expectT(mem && traceresult::HookSite(cl, mem + 64), "hook goes in");
    expectT(traceresult::CheckSite(cl, lua) != nullptr, "a rewritten builder is not rewritten again");
    makeTrace(7); clearTables(); makeObj(objA, metaRef, 5);
    traceresult::g_orig(tr, objA); std::string viaTramp = describe(metaRef) + describe(logRef);
    clearTables(); makeObj(objA, metaRef, 5);
    reinterpret_cast<traceresult::BuildFn>(cl + traceresult::RvaFn)(tr, objA); std::string viaEntry = describe(metaRef) + describe(logRef);
    expectT(viaTramp == viaEntry && viaTramp.size() > 40, "the shipped entry runs the rewrite, the trampoline the shipped builder");
    expectT(traceresult::Unhook(cl) && !traceresult::CheckSite(cl, lua), "removal restores the original bytes");
    entsgetall::At<void*>(cl, 0xA32848) = savedProps;
    printf("trace results: %s (%d/%d cases identical; %.0f ns -> %.0f ns per result table)\n", bad > badEnts ? "FAILED" : "shipped builder and rewrite store the same fields in the same order", tsame, tcases, tTrOrig, tTrFast);

    entsgetall::At<void*>(cl, entsgetall::RvaGLua) = savedLua; entsgetall::At<int>(cl, entsgetall::RvaGen) = savedGen;
    entsgetall::At<void*>(cl, entsgetall::RvaEntList) = savedList;
    p_close(L);
    if (setSpew && savedSpew) setSpew(savedSpew);
    return bad == 0;
}

#include "jitstat.h"
// The JIT monitor on a real LuaJIT state from the installed lua_shared: a numeric loop
// compiles (live traces), a loop LuaJIT 2.1.0-beta3 cannot compile is penalised, and the
// penalised position resolves to its chunk and line.
static bool TestJitStat()
{
    int bad = 0;
    auto expect = [&](bool c, const char* what) { if (!c) { printf("  FAIL: jit monitor: %s\n", what); bad++; } };
    lua_State* L = p_newstate();
    p_openlibs(L);
    static const char chunk[] =
        "local s = 0\n"
        "for i = 1, 100000 do s = s + i end\n"                                  // line 2: compiles
        "local t = {a = 1, b = 2, c = 3}\n"
        "for n = 1, 2000 do\n"                                                  // line 4
        "  for k, v in pairs(t) do s = s + v end\n"                             // line 5: pairs is not compiled in beta3
        "end\n"
        "return s\n";
    bool ran = p_loadbuffer(L, chunk, strlen(chunk), "=jittest") == 0 && p_pcall(L, 0, 1, 0) == 0;
    expect(ran, "test chunk runs");
    auto g = *reinterpret_cast<const unsigned char**>(reinterpret_cast<char*>(L) + 0x10);
    jitstat::State st = jitstat::Read(g);
    expect(st.ok && st.on, "reads the JIT state, JIT on");
    expect(st.alive > 0, "finds compiled traces");
    expect(st.hotloop > 0 && st.hotloop < 1000, "reads the hotloop parameter");
    expect(st.maxtrace == 1000 && st.maxmcode == 512, "reads maxtrace/maxmcode (LuaJIT defaults 1000 / 512 KB)");
    int found = 0, lineOk = 0;
    char first[160] = "";
    for (const auto& pnl : st.pen)
        if (pnl.pc)
        {
            found++;
            jitstat::Where w = jitstat::Locate(pnl.pc);
            if (w.ok && !strcmp(w.chunk, "jittest") && w.line >= 4 && w.line <= 5) lineOk++;
            if (!first[0]) snprintf(first, sizeof first, "reason %u val %u op %d at %s:%d", pnl.reason, pnl.val, w.op, w.ok ? w.chunk : "?", w.line);
        }
    expect(found > 0, "the uncompilable loop is penalised");
    expect(lineOk > 0, "the penalty resolves to jittest line 4-5");
    p_close(L);
    printf("jit monitor: %s (%u traces, %d penalties; %s)\n", bad ? "FAILED" : "state read, penalties located", st.alive, found, first);
    return bad == 0;
}

static bool GetAll(HMODULE lua)
{
    return Get(lua, "luaL_newstate", p_newstate) & Get(lua, "luaL_openlibs", p_openlibs) &
           Get(lua, "luaL_loadbuffer", p_loadbuffer) & Get(lua, "lua_pcall", p_pcall) &
           Get(lua, "lua_tolstring", p_tolstring) & Get(lua, "lua_settop", p_settop) & Get(lua, "lua_close", p_close) &
           Get(lua, "lua_newuserdata", p_newuserdata) & Get(lua, "lua_pushvalue", p_pushvalue) &
           Get(lua, "lua_setmetatable", p_setmetatable) & Get(lua, "lua_pushcclosure", p_pushcclosure) &
           Get(lua, "lua_setfield", p_setfield) & Get(lua, "luaL_newmetatable_type", p_newmetatable_type);
}

static std::string Cut(const std::string& x) { return x.substr(0, x.find(" kb=")); }

static std::vector<std::wstring> SessionFiles(const std::wstring& moduleDir)
{
    std::vector<std::wstring> files;
    WIN32_FIND_DATAW f;
    const HANDLE find = FindFirstFileW((moduleDir + L"/sessions/*.g64s").c_str(), &f);
    if (find == INVALID_HANDLE_VALUE) return files;
    do files.push_back(moduleDir + L"/sessions/" + f.cFileName); while (FindNextFileW(find, &f));
    FindClose(find);
    return files;
}

// A private copy of the module in its own folder, with the given options file.
static std::wstring PrivateCopy(const wchar_t* moduleDir, const wchar_t* folder, const char* options)
{
    wchar_t src[MAX_PATH], tmp[MAX_PATH];
    if (!GetFullPathNameW(moduleDir, MAX_PATH, src, nullptr) || !GetTempPathW(MAX_PATH, tmp)) return L"";
    std::wstring from = src, to = std::wstring(tmp) + folder;
    CreateDirectoryW(to.c_str(), nullptr);
    DeleteFileW((to + L"/gthruster-options.txt").c_str());
    DeleteFileW((to + L"/gthruster64-dll.log").c_str());
    for (const wchar_t* f : { L"/gthruster64-ingame.dll", L"/gthruster64_core.dll", L"/gthruster64-gc-sites.txt" })
        if (!CopyFileW((from + f).c_str(), (to + f).c_str(), FALSE)) { printf("could not copy %ls (%lu)\n", f, GetLastError()); return L""; }
    if (options)
    {
        FILE* o = nullptr;
        if (_wfopen_s(&o, (to + L"/gthruster-options.txt").c_str(), L"w") || !o) return L"";
        fputs(options, o);
        fclose(o);
    }
    return to;
}

// The session recorder inside the module: frames marked through tier0's own profiler exports end up in a file. No engine is loaded,
// so there is no map, and what is read from the engine is left out.
static bool TestSessionInModule(const std::wstring& moduleDir)
{
    const HMODULE t0 = GetModuleHandleW(L"tier0.dll");
    if (!t0 || !fakevprof::Load(t0)) return false;
    constexpr int Frames = 400;
    constexpr DWORD WriteWaitMs = 2500;         // the recorder's worker writes once a second
    for (int i = 0; i < Frames; i++)
    {
        fakevprof::Scope(1);
        Sleep(1);
        fakevprof::g.exit(fakevprof::g.prof);
        fakevprof::g.mark(fakevprof::g.prof);
    }
    Sleep(WriteWaitMs);
    const std::vector<std::wstring> files = SessionFiles(moduleDir);
    WIN32_FILE_ATTRIBUTE_DATA a{};
    constexpr DWORD WithFrames = 4000;          // more than the column names and the module list
    return files.size() == 1 && GetFileAttributesExW(files[0].c_str(), GetFileExInfoStandard, &a) && a.nFileSizeLow > WithFrames;
}

// selftest <dir> --newvm <stock result> <stock relink result>, in a process of its own:
// the module loads first with lua_vm=1, as "gthruster64 launch" starts the game, then
// lua_shared.dll. GMod's exports must run the new VM, give the stock results, and the
// module's game-thread work must run through the new VM's lua_pcall.
static int NewVmChild(const wchar_t* moduleDir, const wchar_t* wantRun, const wchar_t* wantRelink)
{
    int bad = 0;
    auto expect = [&](bool ok, const std::string& what) { printf("  new VM: %s: %s\n", ok ? "ok" : "FAIL", what.c_str()); bad += !ok; };
    std::wstring dir = PrivateCopy(moduleDir, L"gthruster-selftest-newvm", "lua_vm=1\njit_coverage=1\njit_type_checks=1\njit_many_targets=1\njit_entity_calls=1\ngc_udata_move=1\njit_limits=1\ngc_pacing=1\nsession_recording=1\n");
    if (dir.empty()) return 2;
    for (const std::wstring& old : SessionFiles(dir)) DeleteFileW(old.c_str());
    HMODULE mod = LoadLibraryW((dir + L"/gthruster64-ingame.dll").c_str());
    if (!mod) { printf("module load failed %lu\n", GetLastError()); return 2; }
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    HMODULE lua = LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\lua_shared.dll");
    if (!lua || !GetAll(lua)) return 2;
    std::string log;
    {
        FILE* f = nullptr;
        char buf[512];
        if (auto flush = reinterpret_cast<void (*)()>(GetProcAddress(mod, "GThruster64FlushLog"))) flush();
        if ((f = _wfsopen((dir + L"/gthruster64-dll.log").c_str(), L"r", _SH_DENYNO)) != nullptr) { while (fgets(buf, sizeof buf, f)) log += buf; fclose(f); }
    }
    expect(log.find("lua_vm: 145 exports on LuaJIT 2.1") != std::string::npos, "the module swapped the VM while lua_shared loaded (log)");
    expect(Run("return jit.version") == "LuaJIT 2.1.ROLLING", "lua_shared's exports run " + Run("return jit.version"));
    char want[512], wantRel[512];
    WideCharToMultiByte(CP_UTF8, 0, wantRun, -1, want, sizeof want, nullptr, nullptr);
    WideCharToMultiByte(CP_UTF8, 0, wantRelink, -1, wantRel, sizeof wantRel, nullptr, nullptr);
    std::string plain = Run();
    expect(Cut(plain) == want, "same result as the stock VM: " + plain);
    p_testPcall = reinterpret_cast<int (*)(lua_State*, int)>(GetProcAddress(mod, "GThruster64SelfTestPcall"));
    auto stats = reinterpret_cast<long long (*)(long long*)>(GetProcAddress(mod, "GThruster64PcallStats"));
    long long runs0 = 0, calls0 = stats(&runs0);
    std::string hooked = Run(Script, false, true);
    long long runs = 0, calls = stats(&runs);
    char line[160];
    snprintf(line, sizeof line, "game-thread work through the new VM's lua_pcall (%lld calls, %lld task runs)", calls - calls0, runs - runs0);
    expect(Cut(hooked) == want && calls > calls0 && runs > runs0, line);
    expect(TestLuaBindings(), "Lua binding rewrites give the shipped results on the new VM");
    p_register = reinterpret_cast<int (*)(lua_State*)>(GetProcAddress(mod, "GThruster64Register"));
    std::string rel = Run(RelinkScript, true);
    expect(Cut(rel) == wantRel, "native setup on the new VM (relink inside the VM): " + rel);

    expect(TestSessionInModule(dir), "a session is recorded from the engine profiler's frames");

    // Step 5: the module's GC report from inside the VM. 300000 Vector-like userdata, half
    // kept; the VM moves them off the finalizer walk and times its own GC phases.
    auto gcTest = reinterpret_cast<int (*)(lua_State*, int)>(GetProcAddress(mod, "GThruster64SelfTest"));
    auto gcReport = reinterpret_cast<void (*)()>(GetProcAddress(mod, "GThruster64SelfTestReport"));
    lua_State* L = p_newstate();
    p_openlibs(L);
    p_pushcclosure(L, MkUd, 0); p_setfield(L, -10002, "mkud");
    p_pushcclosure(L, MkMeta, 0); p_setfield(L, -10002, "mkmeta");
    int sites = gcTest(L, 0);
    const char* gcScript = "local mt = mkmeta('Vector') local keep = {}"
                           " for i = 1, 300000 do local u = mkud(mt) if i % 2 == 0 then keep[#keep + 1] = u end end"
                           " collectgarbage() collectgarbage() return tostring(#keep)";
    std::string kept = p_loadbuffer(L, gcScript, strlen(gcScript), "=gcreport") || p_pcall(L, 0, 1, 0) ? "error" : p_tolstring(L, -1, nullptr);
    gcReport();
    gcTest(L, 1);
    p_close(L);
    log.clear();
    {
        FILE* f = nullptr;
        char buf[512];
        if (auto flush = reinterpret_cast<void (*)()>(GetProcAddress(mod, "GThruster64FlushLog"))) flush();
        if ((f = _wfsopen((dir + L"/gthruster64-dll.log").c_str(), L"r", _SH_DENYNO)) != nullptr) { while (fgets(buf, sizeof buf, f)) log += buf; fclose(f); }
    }
    auto lineOf = [&](const char* what) { size_t at = log.find(what); return at == std::string::npos ? std::string() : log.substr(at, log.find('\n', at) - at); };
    // the VM's phase timers: the atomic phase and its parts, string table resize, whole steps and
    // full collections, and the parts of a step (newvm.h NvPhases)
    expect(sites == 14 && log.find("GC timing: inside the new VM (14 phases)") != std::string::npos,
           "GC phases timed inside the VM (" + std::to_string(sites) + " sites, none patched in lua_shared)");
    std::string sep = lineOf("atomic.separate udata"), relink = lineOf("relink (in the VM): ");
    expect(!sep.empty(), "finalizer walk timed: " + (sep.empty() ? std::string("no line") : sep));
    unsigned long long moved = relink.empty() ? 0 : strtoull(relink.c_str() + strlen("relink (in the VM): "), nullptr, 10);
    expect(kept == "150000" && moved >= 299990, "userdata kept off the walk (all but a metatable's first few), reported by the module: " + (relink.empty() ? std::string("no line") : relink));
    return bad ? 1 : 0;
}

static bool TestNewVm(const wchar_t* moduleDir, const std::string& run, const std::string& relink)
{
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(self) + L"\" \"" + moduleDir + L"\" --newvm \"" +
                       std::wstring(run.begin(), run.end()) + L"\" \"" + std::wstring(relink.begin(), relink.end()) + L"\"";
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(self, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) { printf("new VM: cannot start the child\n"); return false; }
    WaitForSingleObject(pi.hProcess, 300000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    printf("new VM (lua_vm=1, module loaded first): %s\n", code == 0 ? "PASS" : "FAILED");
    return code == 0;
}

// selftest <dir> --probe: started suspended with the module loaded into it from outside, as
// "gthruster64 launch" starts the game. lua_shared.dll loads afterwards and must run the new VM.
static int LaunchProbe()
{
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    HMODULE lua = LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\lua_shared.dll");
    if (!lua || !GetAll(lua)) return 2;
    auto at = reinterpret_cast<const unsigned char*>(p_pcall);
    std::string v = Run("return jit.version");
    printf("  launch: lua_pcall starts %02x %02x, exports run %s\n", at[0], at[1], v.c_str());
    return at[0] == 0xFF && at[1] == 0x25 && v == "LuaJIT 2.1.ROLLING" ? 0 : 1;
}

// What Injector.Launch does: create the process suspended, LoadLibraryW the module on a remote
// thread (which also runs the loader's process initialisation), then resume the main thread.
static bool TestLaunch(const wchar_t* moduleDir)
{
    std::wstring dir = PrivateCopy(moduleDir, L"gthruster-selftest-launch", "lua_vm=1\njit_coverage=1\njit_type_checks=1\njit_many_targets=1\njit_entity_calls=1\ngc_udata_move=1\njit_limits=1\ngc_pacing=1\n");
    if (dir.empty()) return false;
    std::wstring dll = dir + L"\\gthruster64-ingame.dll";
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(self) + L"\" \"" + moduleDir + L"\" --probe";
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(self, cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) return false;
    size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(pi.hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    DWORD loaded = 0;
    if (mem && WriteProcessMemory(pi.hProcess, mem, dll.c_str(), bytes, nullptr))
        if (HANDLE t = CreateRemoteThread(pi.hProcess, nullptr, 0,
                reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW")), mem, 0, nullptr))
        {
            WaitForSingleObject(t, 30000);
            GetExitCodeThread(t, &loaded);
            CloseHandle(t);
        }
    ResumeThread(pi.hThread);
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    bool ok = loaded != 0 && code == 0;
    // the shared core took over the log, and its last lines reached the file when the process ended
    std::string log;
    if (FILE* lf = _wfsopen((dir + L"\\gthruster64-dll.log").c_str(), L"rb", _SH_DENYNO))
    {
        char buf[4096]; size_t n;
        while ((n = fread(buf, 1, sizeof buf, lf)) > 0) log.append(buf, n);
        fclose(lf);
    }
    bool core = log.find("core: log on its own thread") != std::string::npos;
    printf("  launch: the shared core writes the log: %s\n", core ? "yes" : "NO");
    ok = ok && core;
    printf("launch (module loaded into a suspended process, then lua_shared): %s\n", ok ? "PASS" : "FAILED");
    return ok;
}

int wmain(int argc, wchar_t** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) { printf("usage: selftest <module dir>\n"); return 2; }
    if (argc == 5 && !wcscmp(argv[2], L"--newvm")) return NewVmChild(argv[1], argv[3], argv[4]);
    if (argc == 3 && !wcscmp(argv[2], L"--probe")) return LaunchProbe();
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    HMODULE lua = LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\lua_shared.dll");
    if (!lua) { printf("lua_shared load failed %lu\n", GetLastError()); return 2; }
    if (!GetAll(lua)) return 2;
    if (argc == 3 && !wcscmp(argv[2], L"--vprof")) return TestVprofRec() ? 0 : 1;
    if (argc == 3 && !wcscmp(argv[2], L"--bindings")) return TestLuaBindings() ? 0 : 1;   // the Lua binding rewrites alone
    if (argc == 3 && !wcscmp(argv[2], L"--dispshadow")) return TestDispShadow() ? 0 : 1;  // the displacement shadow step and its cache alone
    if (argc == 3 && !wcscmp(argv[2], L"--modelrefresh")) return TestModelRefresh() ? 0 : 1;
    if (argc == 3 && !wcscmp(argv[2], L"--glyphs")) return TestGlyphLookup() ? 0 : 1;    // the glyph search rewrite alone

    bool vprofOk = TestVprofRec();   // before the module is loaded: it switches the profiler on

    std::string before = Run();
    printf("unpatched: %s\n", before.c_str());
    std::string relBefore = Run(RelinkScript);
    printf("relink off: %s\n", relBefore.c_str());

    // Load a private copy: the options file next to the real module must not decide what
    // this test installs, and a relative folder would not load. Its own file switches on the two things the native setup
    // does to the game's VM, which the relink test below asks for.
    const std::wstring to = PrivateCopy(argv[1], L"gthruster-selftest", "gc_udata_move=1\njit_limits=1\n");
    if (to.empty()) return 2;
    std::wstring dll = to + L"/gthruster64-ingame.dll";
    HMODULE mod = LoadLibraryW(dll.c_str());
    if (!mod) { printf("module load failed %lu\n", GetLastError()); return 2; }
    auto selftest = reinterpret_cast<int (*)(lua_State*, int)>(GetProcAddress(mod, "GThruster64SelfTest"));
    auto report = reinterpret_cast<void (*)()>(GetProcAddress(mod, "GThruster64SelfTestReport"));
    lua_State* probe = p_newstate();
    int n = selftest(probe, 0);
    printf("patched %d sites\n", n);

    std::string after = Run();
    printf("patched:   %s\n", after.c_str());
    p_register = reinterpret_cast<int (*)(lua_State*)>(GetProcAddress(mod, "GThruster64Register"));
    auto relinked = reinterpret_cast<unsigned long long (*)()>(GetProcAddress(mod, "GThruster64Relinked"));
    std::string relAfter = Run(RelinkScript, true);
    unsigned long long moved = relinked();
    printf("relink on:  %s  (%llu userdata moved)\n", relAfter.c_str(), moved);
    report();
    selftest(nullptr, 1);
    // lua_pcall entry hook: queued work must run on the calling thread, results unchanged
    p_testPcall = reinterpret_cast<int (*)(lua_State*, int)>(GetProcAddress(mod, "GThruster64SelfTestPcall"));
    auto stats = reinterpret_cast<long long (*)(long long*)>(GetProcAddress(mod, "GThruster64PcallStats"));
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
    auto bigInstall = reinterpret_cast<const char* (*)()>(GetProcAddress(mod, "GThruster64SelfTestBigAlloc"));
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
    bool lookupOk = TestLookupCache();
    bool texOk = TestTexStream();
    bool meshOk = TestMeshStage();
    bool qmsOk = TestQms();
    bool poolOk = TestJobPool();
    bool bonesOk = TestBones() & TestIkGuard() & TestModelRefresh();
    bool shadowOk = TestShadowStat() & TestGcWorkerHook() & TestDispShadow() & TestGlyphLookup() & TestLightCache() & TestLightStyles() & TestPhysSqrt();
    bool loadOk = TestLoadScreen() & TestLoadBar() & TestReadAhead() & TestPackCache() & TestImageResize() & TestLoadProf();
    bool matOk = TestMatCache();
    bool bindOk = TestLuaBindings();
    bool jitOk = TestJitStat();
    bool newVmOk = TestNewVm(argv[1], Cut(before), Cut(relBefore)) & TestLaunch(argv[1]);
    bool all = same && bigOk && lookupOk && texOk && meshOk && qmsOk && poolOk && bonesOk && shadowOk && loadOk && matOk && bindOk && jitOk && newVmOk && vprofOk;
    if (g_optionalSkips) printf("%d optional part(s) left out, named above: what they need is not on this PC\n", g_optionalSkips);
    printf(all ? "PASS\n" : "FAIL\n");
    return all && n > 0 ? 0 : 1;
}
