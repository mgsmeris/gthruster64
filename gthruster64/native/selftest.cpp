#include <limits>
// Outside-the-game test for the GC timing thunks: loads GMod's lua_shared.dll, runs a
// GC-heavy script unpatched, patches the GC call sites through gthruster64-ingame.dll,
// runs it again, and checks both runs produce the same results.
//
//   selftest.exe <dir with gthruster64-ingame.dll and gthruster64-gc-sites.txt>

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
// Threaded bones: both sites match the installed client.dll (on a private copy of its
// image), and the worker hook sends entities with Lua callbacks or a manipulator back.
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
        expect(bones::Write(cl + bones::RvaFlagTest, bones::FlagNew, 2) && bones::CheckSites(cl), "a rewritten switch is not rewritten again");
        VirtualFree(cl, 0, MEM_RELEASE); FreeLibrary(img);
    }
    static void* vt[0x800 / 8 + 1];
    vt[bones::SlotManipulator / 8] = reinterpret_cast<void*>(&fakebones::Manip);
    alignas(16) static char ent[0x2000];
    *reinterpret_cast<void***>(ent) = vt;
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
    printf("threaded bones: %s\n", bad ? "FAILED" : "sites match the installed build, Lua guard re-checked on the worker");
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
    auto reset = [&]()
    {
        memset(arena, 0xCD, sizeof arena); memset(mb, 0, sizeof mb);
        const int strides[11] = { 36, 12, 4, 8, 8, 8, 8, 8, 8, 8, 0 };   // last texcoord pointer: a stride-0 dummy
        for (int k = 0; k < 11; k++)
        {
            *reinterpret_cast<unsigned char**>(mb + dispshadow::PtrOff[k]) = arena + 1024 * k + (k == 2 ? 2 : 0);
            *reinterpret_cast<int*>(mb + dispshadow::StrideOff[k]) = strides[k];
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
    expect(dispshadow::Unhook(en) && !dispshadow::CheckSite(en), "removal restores the original bytes");
    for (int k = 0; k < 3; k++) memcpy(en + g[k], &saved[k], 8);
    printf("displacement shadows: %s (%d/%d cases identical; %.0f ns -> %.0f ns per decal)\n", bad ? "FAILED" : "engine step and rewrite write the same bytes", same, cases, tOrig, tFast);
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
    int cases = 0, same = 0;
    for (int nl : { 0, 1, 40, N })
        for (auto& o : origins)
            for (int flags = 0; flags < 4; flags++)
                for (int pre = 0; pre < 2; pre++)
                {
                    *reinterpret_cast<int*>(wb + 0x128) = nl;
                    bool st = flags & 1, amb = flags & 2;
                    auto prep = [&](char* c) { memset(c, pre ? 0x5A : 0, 0x240); c[0x1F0 + 1] = char(pre ? 0x04 : 0); };
                    cases++;
                    prep(cacheA); fakelight::g_n = 0; orig(cacheA, o, vis, st, amb);
                    int nA = fakelight::g_n; memcpy(logA, fakelight::g_log, sizeof(fakelight::Call) * nA);
                    prep(cacheB); fakelight::g_n = 0; lightcache::Fast(cacheB, o, vis, st, amb);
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
    auto time = [&](Fn fn) { QueryPerformanceCounter(&a); for (int i = 0; i < 400; i++) { memset(cacheA, 0, sizeof cacheA); fn(cacheA, origins[0], vis, false, false); } QueryPerformanceCounter(&b); return double(b.QuadPart - a.QuadPart) * 1e6 / f.QuadPart / 400; };
    double tOrig = time(orig), tFast = time(&lightcache::Fast);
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
    printf("light cache: %s (%d/%d cases identical; %.1f us -> %.1f us per entry with 3000 lights)\n", bad ? "FAILED" : "engine loop and rewrite make the same calls and write the same bytes", same, cases, tOrig, tFast);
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

// A private copy of the module in its own folder, with the given options file.
static std::wstring PrivateCopy(const wchar_t* moduleDir, const wchar_t* folder, const char* options)
{
    wchar_t src[MAX_PATH], tmp[MAX_PATH];
    if (!GetFullPathNameW(moduleDir, MAX_PATH, src, nullptr) || !GetTempPathW(MAX_PATH, tmp)) return L"";
    std::wstring from = src, to = std::wstring(tmp) + folder;
    CreateDirectoryW(to.c_str(), nullptr);
    DeleteFileW((to + L"/gthruster-options.txt").c_str());
    DeleteFileW((to + L"/gthruster64-dll.log").c_str());
    for (const wchar_t* f : { L"/gthruster64-ingame.dll", L"/gthruster64-gc-sites.txt" })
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

// selftest <dir> --newvm <stock result> <stock relink result>, in a process of its own:
// the module loads first with lua_vm=1, as "gthruster64 launch" starts the game, then
// lua_shared.dll. GMod's exports must run the new VM, give the stock results, and the
// module's game-thread work must run through the new VM's lua_pcall.
static int NewVmChild(const wchar_t* moduleDir, const wchar_t* wantRun, const wchar_t* wantRelink)
{
    int bad = 0;
    auto expect = [&](bool ok, const std::string& what) { printf("  new VM: %s: %s\n", ok ? "ok" : "FAIL", what.c_str()); bad += !ok; };
    std::wstring dir = PrivateCopy(moduleDir, L"gthruster-selftest-newvm", "lua_vm=1\n");
    if (dir.empty()) return 2;
    HMODULE mod = LoadLibraryW((dir + L"/gthruster64-ingame.dll").c_str());
    if (!mod) { printf("module load failed %lu\n", GetLastError()); return 2; }
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    HMODULE lua = LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\lua_shared.dll");
    if (!lua || !GetAll(lua)) return 2;
    std::string log;
    {
        FILE* f = nullptr;
        char buf[512];
        if (!_wfopen_s(&f, (dir + L"/gthruster64-dll.log").c_str(), L"r") && f) { while (fgets(buf, sizeof buf, f)) log += buf; fclose(f); }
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
        if (!_wfopen_s(&f, (dir + L"/gthruster64-dll.log").c_str(), L"r") && f) { while (fgets(buf, sizeof buf, f)) log += buf; fclose(f); }
    }
    auto lineOf = [&](const char* what) { size_t at = log.find(what); return at == std::string::npos ? std::string() : log.substr(at, log.find('\n', at) - at); };
    expect(sites == 8 && log.find("GC timing: inside the new VM (8 phases)") != std::string::npos,
           "GC phases timed inside the VM (" + std::to_string(sites) + " sites, none patched in lua_shared)");
    std::string sep = lineOf("atomic.separate udata"), relink = lineOf("relink (in the VM): ");
    expect(!sep.empty(), "finalizer walk timed: " + (sep.empty() ? std::string("no line") : sep));
    unsigned long long moved = relink.empty() ? 0 : strtoull(relink.c_str() + strlen("relink (in the VM): "), nullptr, 10);
    expect(kept == "150000" && moved >= 300000, "userdata moved off the walk, reported by the module: " + (relink.empty() ? std::string("no line") : relink));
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
    std::wstring dir = PrivateCopy(moduleDir, L"gthruster-selftest-launch", "lua_vm=1\n");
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
    if (argc == 3 && !wcscmp(argv[2], L"--bindings")) return TestLuaBindings() ? 0 : 1;   // the Lua binding rewrites alone

    std::string before = Run();
    printf("unpatched: %s\n", before.c_str());
    std::string relBefore = Run(RelinkScript);
    printf("relink off: %s\n", relBefore.c_str());

    // Load a private copy: the options file next to the real module must not decide what
    // this test installs, and a relative folder would not load.
    wchar_t src[MAX_PATH], tmp[MAX_PATH];
    if (!GetFullPathNameW(argv[1], MAX_PATH, src, nullptr) || !GetTempPathW(MAX_PATH, tmp)) return 2;
    std::wstring from = src, to = std::wstring(tmp) + L"gthruster-selftest";
    CreateDirectoryW(to.c_str(), nullptr);
    DeleteFileW((to + L"/gthruster-options.txt").c_str());
    for (const wchar_t* f : { L"/gthruster64-ingame.dll", L"/gthruster64-gc-sites.txt" })
        if (!CopyFileW((from + f).c_str(), (to + f).c_str(), FALSE)) { printf("could not copy %ls (%lu)\n", f, GetLastError()); return 2; }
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
    bool bonesOk = TestBones();
    bool shadowOk = TestShadowStat() & TestDispShadow() & TestLightCache();
    bool bindOk = TestLuaBindings();
    bool jitOk = TestJitStat();
    bool newVmOk = TestNewVm(argv[1], Cut(before), Cut(relBefore)) & TestLaunch(argv[1]);
    bool all = same && bigOk && lookupOk && texOk && meshOk && qmsOk && poolOk && bonesOk && shadowOk && bindOk && jitOk && newVmOk;
    printf(all ? "PASS\n" : "FAIL\n");
    return all && n > 0 ? 0 : 1;
}
