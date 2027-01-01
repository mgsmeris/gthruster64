// Offline test of the rewritten C functions Lua calls most (luac_*.h). GMod's own lua_shared.dll and
// client.dll are loaded and run on a real Lua state through GMod's CLuaInterface functions. Every
// shipped function and its rewrite get the same random and hostile arguments; the result, the whole
// Lua stack, the error text, the metamethods that ran and their order, the registry's free list, the
// CLuaObjects written and the memory taken must be the same (memory: not more). surface.DrawPoly also
// has to hand the same vertices to the surface. Then all of them are hooked: util.TraceLine and the
// __index functions of entities and panels must do the same as before, whole, and Lua code runs the
// game's own Vector functions and DrawPoly through the shipped entries. On our VM, the
// functions on entities and vectors are also compared as compiled code asks them (luac_compiled.h): programs give the
// same interpreted, stitched and compiled, while entities go, move and change, and with a collection at every check.
//   luaccalltest.exe          on GMod's own Lua VM
//   luaccalltest.exe newvm    on ours: lua_shared's exports lead to LuaJIT 2.1, as with lua_vm=1 in the game (luavm.h)
#include <windows.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <functional>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>
#include "luac_calls.h"
#include "luavm.h"
#include "luac_compiled.h"

namespace
{
using namespace luac;
using entsgetall::LuaFn;

constexpr int Gen = 5, TypeVector = 10, TypeOther = 21;
constexpr int GcStop = 0, GcRestart = 1, GcCollect = 2, GcCount = 3, GcCountB = 4;
constexpr size_t RvaEntityVtable = 0x698620, RvaVectorDistToSqr = 0x14FC00, RvaVectorSub = 0x151430;
constexpr size_t VectorValue = 0x10;        // where the game keeps xyz in a Vector userdata
constexpr size_t IfaceMetaTables = 0x1B8;   // CLuaInterface's metatable objects by type
constexpr int EntityCount = 16;
constexpr size_t EntitySize = 0x1C00;

// What the whole functions reach in the engine and the client, answered by the test.
constexpr size_t RvaTraceLine = 0xF5130, RvaEntityIndex = 0x1295C0, RvaDerivedIndex = 0xAB850, RvaPanelIndex = 0x1041D0;
constexpr size_t RvaEntityTable = 0x937B18;     // CLuaObject of the "Entity" metatable, asked first by Entity.__index
constexpr size_t RvaToldAboutEntity = 0x937BA8; // the warning about the key "Entity" was printed
constexpr size_t RvaPanelMeta = 0x9349B0, RvaPanelPositions = 0xA8DE88;
constexpr size_t RvaTraceReady = 0xA32828, RvaEngineTrace = 0x954680, RvaSurfaceData = 0xA32848, RvaTraceDebug = 0xA37328;
constexpr size_t TraceSize = 0x64;                // trace_t up to the hitbox
constexpr size_t EntOwner = 0x1BE8;             // a weapon's owner handle
constexpr size_t SlotLuaTable = 0x5E8, SlotIsWeapon = 0x548, SlotIsPlayer = 0x428;   // C_BaseEntity
constexpr size_t SlotPanelTable = 0x700;
constexpr int TypePanel = 22;

struct TestApi
{
    lua_State* (*newstate)();
    void (*openlibs)(lua_State*);
    int (*loadbuffer)(lua_State*, const char*, size_t, const char*);
    int (*pcall)(lua_State*, int, int, int);
    void (*pushcclosure)(lua_State*, LuaFn, int);
    void (*pushnil)(lua_State*);
    void* (*newuserdata)(lua_State*, size_t);
    int (*setmetatable)(lua_State*, int);
    void (*pushlightuserdata)(lua_State*, void*);
    void (*setfield)(lua_State*, int, const char*);
    void (*rawseti)(lua_State*, int, int);
    void (*unref)(lua_State*, int, int);
    int (*gettop)(lua_State*);
    int (*error)(lua_State*);
    size_t (*objlen)(lua_State*, int);
    lua_State* (*newthread)(lua_State*);
    const void* (*topointer)(lua_State*, int);
    const char* (*tolstring)(lua_State*, int, size_t*);
    int (*newmetatable_type)(lua_State*, const char*, int);
    int (*gc)(lua_State*, int, int);
} t;

struct Iface { void** vt; lua_State* L; unsigned char rest[0x1000]; };
struct LuaObject { void* vt; bool isUserdata; unsigned char pad[3]; int type, ref, gen; };
static_assert(sizeof(LuaObject) == 0x18);
struct MetaType { void* vt; const char* name; void* unused; int type; int pad; };
static_assert(offsetof(MetaType, type) == args::MetaType);

Iface g_iface;
unsigned char* g_client;
lua_State* g_L;
lua_State* g_other;       // the coroutine a metamethod leaves the interface on
std::string g_log;        // metamethods and shipped messages, in order
int g_failures;
std::vector<int> g_pool;  // registry references of the argument values
LuaObject g_globals, g_vectorMeta;
int g_xKey;               // registry reference of the string "x"

void Expect(bool ok, const char* what)
{
    if (ok) return;
    printf("  FAIL: %s\n", what);
    g_failures++;
}

// __index(table, key): logs the key, then answers, throws or moves the interface to a coroutine.
int LoggedIndex(lua_State* L)
{
    static const char* const Numbered[] = { "number", "text", "coroutine", "throws" };   // the keys 101 to 104
    const char* key = "?";
    if (const int type = api.type(L, 2); type == 4) key = t.tolstring(L, 2, nullptr);
    else if (const double number = type == LuaNumber ? api.tonumber(L, 2) : 0; number >= 101 && number <= 104) key = Numbered[int(number) - 101];
    g_log += std::string("[index ") + key + "]";
    if (!strcmp(key, "throws")) { api.pushstring(L, "thrown by __index"); return t.error(L); }
    if (!strcmp(key, "number")) { api.pushnumber(L, 77.5); return 1; }
    if (!strcmp(key, "text")) { api.pushstring(L, "text"); return 1; }
    if (!strcmp(key, "coroutine"))
    {
        api.settop(g_other, 0);
        for (int i = 1; i <= 6; i++) api.pushnumber(g_other, i);
        g_iface.L = g_other;
        api.pushnumber(L, 5);
        return 1;
    }
    return 0;
}

void LoggedErrorFormat(void*, const char* format, const char* a, const char* b)
{
    char text[256];
    snprintf(text, sizeof text, format, a, b);
    g_log += std::string("[error ") + text + "]";
}
void LoggedEntityPush(void* entity)
{
    g_log += "[own push]";
    api.pushnumber(g_iface.L, At<int>(entity, 0x900));
}

int Ref() { return api.ref(g_L, RegistryIndex); }
int PoolRef() { g_pool.push_back(Ref()); return g_pool.back(); }
LuaObject ObjectFor(int ref, int type) { return { g_client + entsgetall::RvaObjVt, type >= 7, {}, type, ref, Gen }; }

char* NewBlock(void* value, int type, const char* metaName)
{
    char* block = static_cast<char*>(t.newuserdata(g_L, 0x20));
    memset(block, 0, 0x20);
    At<void*>(block, 0) = value;
    block[BlockType] = static_cast<char>(type);
    if (metaName) { t.newmetatable_type(g_L, metaName, type); t.setmetatable(g_L, -2); }
    return block;
}

bool RunChunk(const char* text, int results)
{
    if (t.loadbuffer(g_L, text, strlen(text), "=test") == 0 && t.pcall(g_L, 0, results, 0) == 0) return true;
    printf("  FAIL: test chunk: %s\n", t.tolstring(g_L, -1, nullptr));
    g_failures++;
    return false;
}

std::string Describe(lua_State* L, int index)
{
    char text[160];
    switch (const int type = api.type(L, index))
    {
    case 1: return api.toboolean(L, index) ? "true" : "false";
    case 3:
    {
        const double value = api.tonumber(L, index);
        unsigned long long bits;
        memcpy(&bits, &value, 8);
        snprintf(text, sizeof text, "number %llx", bits);
        return text;
    }
    case 4: return std::string("string ") + t.tolstring(L, index, nullptr);
    case 7:
    {
        const void* block = api.touserdata(L, index);
        for (int ref : g_pool)
        {
            api.rawgeti(L, RegistryIndex, ref);
            const bool same = api.touserdata(L, -1) == block;
            api.settop(L, -2);
            if (same) { snprintf(text, sizeof text, "userdata %p", block); return text; }
        }
        const void* meta = nullptr;
        if (api.getmetatable(L, index)) { meta = t.topointer(L, -1); api.settop(L, -2); }
        const unsigned* v = &At<unsigned>(block, VectorValue);
        snprintf(text, sizeof text, "new userdata type %d inside %d {%x %x %x} meta %p", At<unsigned char>(block, BlockType), At<const void*>(block, 0) == v, v[0], v[1], v[2], meta);
        return text;
    }
    default:
        snprintf(text, sizeof text, "type %d %p", type, t.topointer(L, index));
        return text;
    }
}
std::string DescribeStack(lua_State* L)
{
    std::string all;
    for (int i = 1, top = t.gettop(L); i <= top; i++) all += Describe(L, i) + "; ";
    return all;
}

// The registry's free entries, first to last.
std::vector<int> FreeReferences()
{
    std::vector<int> free;
    for (int next = NextFreeReference(g_L, FreeListHead); next; next = NextFreeReference(g_L, next)) free.push_back(next);
    return free;
}
// Makes the list what it was: an error leaves the references of the C function it went through taken.
void SetFreeReferences(const std::vector<int>& free)
{
    int at = FreeListHead;
    for (int next : free) { api.pushnumber(g_L, next); t.rawseti(g_L, RegistryIndex, at); at = next; }
    api.pushnumber(g_L, 0);
    t.rawseti(g_L, RegistryIndex, at);
}
std::vector<int> MakeFreeReferences(int count)
{
    std::vector<int> refs(count);
    for (int& ref : refs) { api.pushnumber(g_L, 1); ref = Ref(); }
    for (int ref : refs) t.unref(g_L, RegistryIndex, ref);
    std::reverse(refs.begin(), refs.end());
    return refs;
}

using Operation = std::function<void(bool rewrite)>;
const Operation* g_operation;
bool g_rewrite;
std::string g_result;   // what the operation returned
bool g_watchVertices;   // surface.DrawPoly's vertex array is part of the outcome

int RunOperation(lua_State* L)
{
    g_iface.L = L;
    (*g_operation)(g_rewrite);
    g_result += " | stack " + DescribeStack(L);
    return 0;
}

constexpr size_t VertexBytes = poly::MostVertices * sizeof(poly::Vertex);
struct Outcome { std::string text; int bytes; };
Outcome Run(const Operation& operation, bool rewrite, const std::vector<int>& arguments)
{
    g_operation = &operation;
    g_rewrite = rewrite;
    g_result.clear();
    g_log.clear();
    api.settop(g_L, 0);
    t.pushcclosure(g_L, RunOperation, 0);
    for (int ref : arguments)
        if (ref < 0) t.pushnil(g_L); else api.rawgeti(g_L, RegistryIndex, ref);
    const int before = t.gc(g_L, GcCount, 0) * 1024 + t.gc(g_L, GcCountB, 0);
    const int failed = t.pcall(g_L, static_cast<int>(arguments.size()), 0, 0);
    const int bytes = t.gc(g_L, GcCount, 0) * 1024 + t.gc(g_L, GcCountB, 0) - before;
    std::string text = g_result + " | log " + g_log;
    if (g_watchVertices) text += " | vertices " + std::to_string(Fnv(g_client + poly::RvaVertices, VertexBytes));
    if (failed) text += " | error " + std::string(t.tolstring(g_L, -1, nullptr));
    text += g_iface.L == g_other ? " | on the coroutine " + DescribeStack(g_other) : "";
    api.settop(g_L, 0);
    api.rawgeti(g_L, RegistryIndex, FreeListHead);
    text += " | registry " + Describe(g_L, -1) + " " + std::to_string(t.objlen(g_L, RegistryIndex));
    api.settop(g_L, 0);
    g_iface.L = g_L;
    return { text, bytes };
}

// ---- argument values ----
struct EntityWorld
{
    std::vector<unsigned char> slots = std::vector<unsigned char>(0x4000 * args::SlotSize);
    std::vector<unsigned char> memory = std::vector<unsigned char>(EntityCount * EntitySize);
    std::vector<LuaObject> objects = std::vector<LuaObject>(EntityCount);
    unsigned handles[EntityCount + 2]{};
    LuaObject tables[EntityCount];          // the entities' own Lua tables
    LuaObject panelTable;
    void* vtable[0x100];
    void* ownPushVtable[0x100];
    std::vector<unsigned char> list = std::vector<unsigned char>(0x80100);   // the entity list: the world at index 0
    unsigned char* At(int i) { return memory.data() + i * EntitySize; }
    int IndexOf(const void* entity) const { return entity ? static_cast<int>((static_cast<const unsigned char*>(entity) - memory.data()) / EntitySize) : -1; }
} g_world;

void BuildEntities()
{
    memcpy(g_world.vtable, g_client + RvaEntityVtable, sizeof g_world.vtable);
    g_world.vtable[SlotLuaTable / 8] = Code(+[](void* entity) -> LuaObject* { const int i = g_world.IndexOf(entity); return i % 3 == 2 ? nullptr : &g_world.tables[i]; });
    g_world.vtable[SlotIsWeapon / 8] = Code(+[](void* entity) { return g_world.IndexOf(entity) % 2 == 0; });
    g_world.vtable[SlotIsPlayer / 8] = Code(+[](void* entity) { return g_world.IndexOf(entity) % 5 != 0; });
    memcpy(g_world.ownPushVtable, g_world.vtable, sizeof g_world.ownPushVtable);
    g_world.ownPushVtable[0x570 / 8] = Code(&LoggedEntityPush);
    for (int i = 0; i < EntityCount; i++)
    {
        unsigned char* entity = g_world.At(i);
        const unsigned slot = i * 37 + 1, serial = i * 5 + 3;
        g_world.handles[i] = slot | serial << args::SerialShift;
        At<void*>(entity, 0) = i % 5 == 4 ? g_world.ownPushVtable : g_world.vtable;
        At<int>(entity, 0x900) = i;
        At<unsigned>(entity, EntOwner) = i % 4 == 2 ? args::InvalidHandle : ((i + 3) % EntityCount * 37 + 1) | ((i + 3) % EntityCount * 5 + 3) << args::SerialShift;
        NewBlock(&g_world.handles[i], TypeEntity, "Entity");
        g_world.objects[i] = ObjectFor(PoolRef(), TypeEntity);
        if (i % 7 == 6) g_world.objects[i].ref = -1;
        At<void*>(entity, entsgetall::EntLuaObj) = i % 6 == 5 ? nullptr : &g_world.objects[i];
        unsigned char* listed = g_world.slots.data() + slot * args::SlotSize;
        At<void*>(listed, args::SlotEntity) = i % 4 == 3 ? nullptr : entity;
        At<unsigned>(listed, args::SlotSerial) = i % 8 == 1 ? serial + 1 : serial;   // some removed and reused
    }
    g_world.handles[EntityCount] = args::InvalidHandle;
    g_world.handles[EntityCount + 1] = 0x3FFF;
    for (int i : { EntityCount, EntityCount + 1 }) { NewBlock(&g_world.handles[i], TypeEntity, "Entity"); PoolRef(); }
    NewBlock(nullptr, TypeEntity, "Entity"); PoolRef();
}

void BuildValues()
{
    g_pool.push_back(-1);   // nil
    for (const char* text : { "return true", "return false", "return 0", "return 1", "return 2", "return 3", "return 2.9", "return 4", "return -1", "return 1e20", "return 0/0", "return 1/0",
                              "return 4294967297", "return 'x'", "return 'Y'", "return 'z'", "return 'Z'", "return 'xfoo'", "return ''", "return 'Length'", "return 'number'", "return 'coroutine'",
                              "return 'throws'", "return 'missing'", "return 'owner'", "return 'Entity'", "return 'yes'", "return '1'", "return {}", "return function() end", "return coroutine.create(function() end)", "return print" })
        if (RunChunk(text, 1)) PoolRef();
    t.pushlightuserdata(g_L, &g_failures); PoolRef();
    static float loose[3] = { 1.5f, -2.25f, 1e30f };
    for (int type : { 0, 7, 8, TypeVector, TypeOther, 200 }) { NewBlock(loose, type, nullptr); PoolRef(); }
    for (int type : { 0, TypeVector, TypeOther }) { NewBlock(nullptr, type, nullptr); PoolRef(); }
    for (float x : { 0.1f, -0.0f, 3e38f })   // as the game makes them: the value inside the userdata
    {
        char* block = NewBlock(nullptr, TypeVector, "Vector");
        float* v = &At<float>(block, VectorValue);
        v[0] = x; v[1] = 2.5f; v[2] = -7.f;
        At<void*>(block, 0) = v;
        PoolRef();
    }
}

LuaObject TableObject(bool logged)
{
    RunChunk("return { yes = true, no = false, zero = 0, half = 2.9, big = 1e20, below = -3.7, text = 'text', table = {}, call = print, wrap = 4294967301,\n"
             "[1] = 7.25, [2] = 'two', [3] = {}, [2.5] = true, [-1] = print }", 1);
    const std::pair<const char*, size_t> userdata[] = { { "vector", g_pool.size() - 1 }, { "nullvector", g_pool.size() - 5 } };
    for (auto [name, at] : userdata) { api.rawgeti(g_L, RegistryIndex, g_pool[at]); t.setfield(g_L, -2, name); }
    api.rawgeti(g_L, RegistryIndex, g_world.objects[0].ref); t.setfield(g_L, -2, "entity");
    NewBlock(nullptr, TypeEntity, "Entity"); t.setfield(g_L, -2, "nullentity");
    NewBlock(nullptr, 3, nullptr); t.setfield(g_L, -2, "small");
    if (logged)
    {
        RunChunk("return {}", 1);
        t.pushcclosure(g_L, LoggedIndex, 0);
        t.setfield(g_L, -2, "__index");
        t.setmetatable(g_L, -2);
    }
    return ObjectFor(Ref(), TypeTable);
}

std::string Hex(const void* p) { char b[32]; snprintf(b, sizeof b, "%p", p); return b; }

// ---- the comparisons ----
std::mt19937 g_random(20261225);
int Pick(int n) { return static_cast<int>(g_random() % n); }

struct Tally { const char* name; int cases = 0, same = 0; };
void Compare(Tally& tally, const Operation& operation, const std::vector<int>& arguments, const std::string& what)
{
    Run(operation, false, arguments);   // strings interned, tables grown
    const Outcome shipped = Run(operation, false, arguments), rewrite = Run(operation, true, arguments);
    tally.cases++;
    if (shipped.text == rewrite.text && rewrite.bytes <= shipped.bytes) { tally.same++; return; }
    if (tally.cases - tally.same <= 4)
        printf("    %s differs (%s):\n      shipped %s (%d bytes)\n      rewrite %s (%d bytes)\n", tally.name, what.c_str(), shipped.text.c_str(), shipped.bytes, rewrite.text.c_str(), rewrite.bytes);
}
void Report(const Tally& tally)
{
    printf("%-20s %d/%d cases identical\n", tally.name, tally.same, tally.cases);
    if (tally.same != tally.cases || !tally.cases) g_failures++;
}
std::vector<int> RandomArguments(int most)
{
    std::vector<int> refs(Pick(most + 1));
    for (int& ref : refs) ref = g_pool[Pick(static_cast<int>(g_pool.size()))];
    return refs;
}
template <class F> F Shipped(size_t rva) { return reinterpret_cast<F>(g_client + rva); }

MetaType g_types[] = { { nullptr, "Vector", nullptr, TypeVector, 0 }, { nullptr, "Other", nullptr, TypeOther, 0 }, { nullptr, "Entity", nullptr, TypeEntity, 0 }, { nullptr, "Seven", nullptr, 7, 0 }, { nullptr, "Text", nullptr, 4, 0 } };

void CompareArguments()
{
    Tally typed{ "typed argument" }, entity{ "entity argument" };
    for (int n = 0; n < 20000; n++)
    {
        const std::vector<int> arguments = RandomArguments(3);
        const int index = Pick(6) - 1;
        if (index == 0) continue;
        MetaType& meta = g_types[Pick(5)];
        Compare(typed, [&](bool rewrite) { g_result = Hex((rewrite ? &args::Typed : Shipped<args::TypedFn>(args::RvaTyped))(&meta, index)); }, arguments, std::string(meta.name) + " " + std::to_string(index));
        Compare(entity, [&](bool rewrite) { g_result = Hex((rewrite ? &args::Entity : Shipped<args::EntityFn>(args::RvaEntity))(&g_iface, index)); }, arguments, std::to_string(index));
    }
    Report(typed); Report(entity);
}

void SetGlobalNull(int state)   // 0: an entity, 1: missing, 2: a table
{
    api.rawgeti(g_L, RegistryIndex, g_globals.ref);
    if (state == 0) NewBlock(&g_world.handles[EntityCount], TypeEntity, "Entity");
    else if (state == 1) t.pushnil(g_L);
    else RunChunk("return {}", 1);
    t.setfield(g_L, -2, "NULL");
    api.settop(g_L, 0);
}

void ComparePushes()
{
    Tally entity{ "entity push" };
    for (int i = 0; i < EntityCount; i++)
        Compare(entity, [&](bool rewrite) { (rewrite ? &push::Entity : Shipped<push::EntityFn>(push::RvaEntity))(g_world.At(i)); }, RandomArguments(3), "entity " + std::to_string(i));
    for (int null : { 0, 1, 2 })
        for (bool freeEntry : { true, false })
        {
            SetGlobalNull(null);
            if (freeEntry) { api.pushnumber(g_L, 1); t.unref(g_L, RegistryIndex, Ref()); }
            const Operation pushNull = [&](bool rewrite)
            {
                if (!freeEntry) { api.pushnumber(g_iface.L, 0); t.rawseti(g_iface.L, RegistryIndex, FreeListHead); }
                (rewrite ? &push::Entity : Shipped<push::EntityFn>(push::RvaEntity))(nullptr);
            };
            if (freeEntry) Compare(entity, pushNull, RandomArguments(3), "NULL " + std::to_string(null));
            else
            {
                // The registry grows by one entry each time, so only the stack and the log can match.
                const std::vector<int> arguments = RandomArguments(3);
                auto cut = [](std::string text) { return text.substr(0, text.find(" | registry")); };
                Run(pushNull, false, arguments);
                entity.cases++;
                const std::string shipped = Run(pushNull, false, arguments).text, rewrite = Run(pushNull, true, arguments).text;
                entity.same += cut(shipped) == cut(rewrite);
            }
        }
    SetGlobalNull(0);
    api.pushnumber(g_L, 1); t.unref(g_L, RegistryIndex, Ref());
    Report(entity);
}

const char* const FieldNames[] = { "yes", "no", "zero", "half", "big", "below", "text", "table", "call", "wrap", "vector", "nullvector", "entity", "nullentity", "small", "missing", "number", "coroutine", "throws", "" };

const float EntryKeys[] = { 1, 2, 3, 4, 2.5f, -1, 0, 101, 102, 103, 104 };

// One write into a CLuaObject, new or already holding a reference, described with the value it refers to.
void DescribeWrite(bool holds, const std::function<void(LuaObject&)>& write)
{
    static LuaObject out = ObjectFor(-1, TypeNil);
    if (out.ref != -1) t.unref(g_L, RegistryIndex, out.ref);   // left behind by an error
    out = ObjectFor(-1, TypeNil);
    if (holds) { api.pushnumber(g_iface.L, 9); out.ref = api.ref(g_iface.L, RegistryIndex); out.type = LuaNumber; }
    write(out);
    char text[96];
    snprintf(text, sizeof text, "%d type %d ref %d gen %d ", out.isUserdata, out.type, out.ref, out.gen);
    g_result = text;
    if (out.ref == -1) return;
    api.rawgeti(g_L, RegistryIndex, out.ref); g_result += Describe(g_L, -1); api.settop(g_L, -2);
    t.unref(g_L, RegistryIndex, out.ref);
    out.ref = -1;
}

void CompareFields()
{
    Tally typed{ "typed field" }, number{ "number field" }, real{ "float field" }, boolean{ "boolean field" }, object{ "object field" }, entry{ "list entry" }, byStack{ "field by stack key" };
    LuaObject objects[] = { TableObject(false), TableObject(true), ObjectFor(g_pool[1], LuaBoolean), ObjectFor(-1, TypeNil) };
    static int fallback;
    for (int n = 0; n < 20000; n++)
    {
        LuaObject& from = objects[Pick(20) ? Pick(2) : 2 + Pick(2)];
        const char* key = FieldNames[Pick(static_cast<int>(std::size(FieldNames)))];
        from.vt = g_client + (Pick(2) ? entsgetall::RvaObjVt : RvaArgVt);
        const std::vector<int> arguments = RandomArguments(3);
        const std::string what = std::string(key) + (&from == &objects[1] ? " with __index" : "");
        const int type = std::array<int, 6>{ TypeVector, TypeEntity, TypeOther, 7, 0, 5 }[Pick(6)];
        Compare(typed, [&](bool rewrite) { g_result = Hex((rewrite ? &fields::Typed : Shipped<fields::TypedFn>(fields::RvaTyped))(&from, key, type, &fallback)); }, arguments, what);
        Compare(number, [&](bool rewrite) { g_result = std::to_string((rewrite ? &fields::Int : Shipped<fields::IntFn>(fields::RvaInt))(&from, key, 1234)); }, arguments, what);
        Compare(real, [&](bool rewrite)
        {
            const float value = (rewrite ? &fields::Float : Shipped<fields::FloatFn>(fields::RvaFloat))(&from, key, -0.5f);
            g_result = std::to_string(std::bit_cast<unsigned>(value));
        }, arguments, what);
        const bool otherwise = Pick(2) != 0;
        Compare(boolean, [&](bool rewrite) { g_result = std::to_string((rewrite ? &fields::Bool : Shipped<fields::BoolFn>(fields::RvaBool))(&from, key, otherwise)); }, arguments, what);
        const bool holds = Pick(2) != 0;   // the object written already has a reference
        Compare(object, [&](bool rewrite) { DescribeWrite(holds, [&](LuaObject& out) { (rewrite ? &fields::Object : Shipped<fields::ObjectFn>(fields::RvaObject))(&from, key, &out); }); }, arguments, what);
        const float listKey = EntryKeys[Pick(static_cast<int>(std::size(EntryKeys)))];
        if (from.type == TypeTable)   // the shipped function ends the game for anything else
            Compare(entry, [&](bool rewrite) { DescribeWrite(holds, [&](LuaObject& out) { (rewrite ? &fields::Entry : Shipped<fields::EntryFn>(fields::RvaEntry))(&from, listKey, &out); }); }, arguments, std::to_string(listKey));
        const int index = 1 + Pick(3);
        Compare(byStack, [&](bool rewrite) { g_result = std::to_string((rewrite ? &fields::ByStack : Shipped<fields::ByStackFn>(fields::RvaByStack))(&from, index)); }, arguments, what);
    }
    for (const Tally& tally : { typed, number, real, boolean, object, entry, byStack }) Report(tally);
}

void CompareIndex()
{
    Tally vector{ "Vector.__index" };
    for (int n = 0; n < 40000; n++)
    {
        const std::vector<int> arguments = RandomArguments(3);
        std::vector<int> onVector = arguments;
        // The shipped function reads through a Vector without a value, so that one is left out.
        const int noValue = g_pool[g_pool.size() - 5];
        if (!onVector.empty() && (Pick(3) || onVector[0] == noValue)) onVector[0] = g_pool[g_pool.size() - 1 - Pick(3)];
        Compare(vector, [&](bool rewrite)
        {
            lua_State* L = g_iface.L;
            const int calls = At<int>(g_client, index::RvaVectorCalls);
            const int results = (rewrite ? &index::Vector : Shipped<LuaFn>(index::RvaVector))(L);
            g_result = std::to_string(results) + " counted " + std::to_string(At<int>(g_client, index::RvaVectorCalls) - calls);
        }, onVector, "");
    }
    Report(vector);
}

// ---- surface.DrawPoly ----
// Random polygons. Every table is made once, so all runs of a case read the same ones.
const char PolygonMaker[] = R"(
local index = ...
jit.off(true, true)   -- a compiled trace would count as memory a case took
local random = math.random
math.randomseed(20261228)
local function pick(...) return (select(random(select('#', ...)), ...)) end
local function value()
    local kind = random(14)
    if kind <= 9 then return random() * 3000 - 500 end
    if kind == 10 then return pick('12', 'text', true, false) end
    if kind == 11 then return pick(0/0, 1/0, -1/0, 1e300, 1e-300, -0.0, 16777217) end
    if kind == 12 then return pick({}, print) end
end
local metas = {
    {}, { __index = index }, { __index = { x = 5, u = '7', v = 0.5 } }, { __metatable = false, __index = index },
    { __index = function(t, k) index(t, k) return k == 'u' and 0.25 or nil end },
    { __index = function(t, k) index(t, k) if k == 'v' then error('no v') end end },
}
local function vertex()
    local made = { x = value(), y = value(), u = value(), v = value(), other = 1 }
    return random(12) == 1 and setmetatable(made, metas[random(#metas)]) or made
end
local function polygon()
    if random(30) == 1 then return pick(5, 'text', print, false) end
    local list = {}
    for i = 1, random(0, 9) do list[i] = random(25) == 1 and pick(1, 's', false, print) or vertex() end
    if random(12) == 1 then list[random(9)] = nil end
    local kind = random(12)
    if kind == 1 then setmetatable(list, metas[random(#metas)])
    elseif kind == 2 then
        local more = { [#list + 1] = vertex(), [#list + 2] = vertex() }
        setmetatable(list, { __index = function(t, k) index(t, k) return more[k] end })
    elseif kind == 3 then setmetatable(list, { __index = function(t, k) index(t, k) error('no point ' .. k) end }) end
    return list
end
local function long(count) local list = {} for i = 1, count do list[i] = { x = i, y = -i, u = i / 7, v = 1 } end return list end
local all = { long(4094), long(4095), long(4096), long(5000) }
while #all < 3000 do all[#all + 1] = polygon() end
return all
)";

void PushChunkResult(const char* chunk, size_t length, const std::function<int()>& pushArguments)
{
    int failed = t.loadbuffer(g_L, chunk, length, "=maker");
    if (!failed) failed = t.pcall(g_L, pushArguments(), 1, 0);
    if (failed) { printf("  FAIL: test chunk: %s\n", t.tolstring(g_L, -1, nullptr)); g_failures++; }
}
// References to the entries of the list on top, which is popped.
std::vector<int> TakeEntries()
{
    std::vector<int> refs(t.objlen(g_L, -1));
    for (size_t i = 0; i < refs.size(); i++) { api.rawgeti(g_L, -1, static_cast<int>(i) + 1); refs[i] = Ref(); }
    api.settop(g_L, 0);
    return refs;
}

bool g_timing;   // the surface does nothing
void LoggedDrawPolygon(void*, int count, const poly::Vertex* vertices, bool clip)
{
    if (g_timing) return;
    g_log += "[polygon " + std::to_string(count) + (clip ? " clipped " : " ") + std::to_string(Fnv(reinterpret_cast<const unsigned char*>(vertices), count * sizeof *vertices)) + "]";
}

void ComparePolygons()
{
    PushChunkResult(PolygonMaker, sizeof PolygonMaker - 1, [] { t.pushcclosure(g_L, LoggedIndex, 0); return 1; });
    const std::vector<int> polygons = TakeEntries();
    Tally drawn{ "surface.DrawPoly" }, fewFree{ "DrawPoly, few free" };
    const std::vector<int> free = MakeFreeReferences(8);
    g_watchVertices = true;
    const auto draw = [](bool rewrite, const std::vector<int>& freeReferences)
    {
        SetFreeReferences(freeReferences);
        memset(g_client + poly::RvaVertices, 0xCD, VertexBytes);
        const size_t registry = t.objlen(g_L, RegistryIndex);
        const int results = (rewrite ? &poly::Draw : Shipped<LuaFn>(poly::RvaDraw))(g_iface.L);
        g_result = std::to_string(results) + " registry grew by " + std::to_string(t.objlen(g_L, RegistryIndex) - registry);
    };
    for (int polygon : polygons)
    {
        std::vector<int> arguments = RandomArguments(2);
        arguments.insert(arguments.begin(), polygon);
        Compare(drawn, [&](bool rewrite) { draw(rewrite, free); }, arguments, "polygon");
    }
    for (int n = 0; n < 200; n++) Compare(drawn, [&](bool rewrite) { draw(rewrite, free); }, RandomArguments(2), "any argument");
    // With the engine profiler on, both open and close a scope around the same work.
    int& profiling = At<int>(At<void*>(g_client, entsgetall::RvaVprof), 0x100C);
    profiling = 1;
    for (int n = 0; n < 300; n++) Compare(drawn, [&](bool rewrite) { draw(rewrite, free); }, { polygons[4 + n] }, "profiled polygon");
    profiling = 0;
    for (size_t n = 0; n < 300; n++)
    {
        // Without two free entries the registry grows on every run, so its head is left out.
        const std::vector<int> few(free.begin(), free.begin() + n % 2);
        const Operation operation = [&](bool rewrite) { draw(rewrite, few); };
        auto cut = [](const std::string& text) { return text.substr(0, text.find(" | registry ")); };
        const std::vector<int> arguments = { polygons[4 + n] };
        const std::string shipped = cut(Run(operation, false, arguments).text);
        fewFree.cases++;
        fewFree.same += shipped == cut(Run(operation, true, arguments).text);
    }
    g_watchVertices = false;
    SetFreeReferences(free);
    Report(drawn); Report(fewFree);
}

// ---- whole functions over the rewritten helpers ----
struct FakePanel { void** vt; };
void* g_panelVtable[SlotPanelTable / 8 + 1];
FakePanel g_panels[] = { { g_panelVtable }, { g_panelVtable } };
void* g_panelCells[] = { &g_panels[0], &g_panels[1], nullptr };   // what a Panel userdata points at
int g_traceTable;   // registry reference of an ordinary util.TraceLine argument
std::vector<int> g_traceArguments;

const char TraceMaker[] = R"(
local index, a, b, entities = ...
jit.off(true, true)
local random = math.random
math.randomseed(20261229)
local function pick(...) return (select(random(select('#', ...)), ...)) end
local function filter()
    local kind = random(6)
    if kind == 1 then return pick(entities[random(#entities)], entities[random(#entities)]) end
    if kind == 2 then return function() return true end end
    if kind == 3 then return pick(5, 'prop_physics', true) end
    if kind <= 5 then
        local list = {}
        for i = 1, random(0, 6) do list[i] = random(4) == 1 and 'prop_' .. i or entities[random(#entities)] end
        if random(5) == 1 then list[#list + 1] = 7 end
        return list
    end
end
local metas = { {}, { __index = index }, { __index = { mask = 33, ignoreworld = true } }, { __index = function(t, k) index(t, k) if k == 'mask' then error('no mask') end end } }
local all = { { start = a, endpos = b, mask = 4, filter = entities[1] } }   -- hits the first entity
while #all < 1500 do
    local trace = {
        start = random(12) > 1 and a or pick(nil, 5, entities[1], {}), endpos = random(12) > 1 and b or pick(nil, 'text', false),
        mask = pick(nil, 1, 33570827, 1e20, -1, 'text'), collisiongroup = pick(nil, nil, 3, '4', 2.9),
        ignoreworld = pick(nil, true, false, 1), whitelist = pick(nil, true, 'yes'), hitclientonly = pick(nil, nil, true),
        filter = filter(), output = pick(nil, nil, nil, {}, 5) }
    if random(6) == 1 then setmetatable(trace, metas[random(#metas)]) end
    all[#all + 1] = trace
end
for _, other in ipairs({ 5, 'text', print, false }) do all[#all + 1] = other end
return all
)";
// Every field of a table, in the order of the keys, values as Describe gives them.
const char TableText[] = R"(
local result, describe = ...
jit.off(true)   -- a compiled trace would count as memory the call took
local lines = {}
for key, value in pairs(result) do lines[#lines + 1] = tostring(key) .. '=' .. describe(value) end
table.sort(lines)
return table.concat(lines, '; ')
)";

void LoggedTraceRay(void*, const float* ray, unsigned mask, const unsigned char* filter, unsigned char* trace)
{
    char text[256] = "";
    if (!g_timing) snprintf(text, sizeof text, "[trace %a %a %a by %a %a %a flags %d mask %x group %d options %d %d %d object %d entities", ray[0], ray[1], ray[2], ray[4], ray[5], ray[6],
             At<short>(ray, 0x40), mask, At<int>(filter, 0x10), filter[0x78], filter[0x79], filter[0x7A], At<int>(filter, 0x40 + ObjType));
    g_log += text;
    for (int i = 0; i < At<int>(filter, 0x30) && !g_timing; i++) g_log += " " + std::to_string(g_world.IndexOf(At<void* const*>(filter, 0x20)[i]));
    g_log += "]";
    memset(trace, 0, TraceSize);
    memcpy(trace, ray, 12);                                   // startpos, and an end a bit further
    for (int i = 0; i < 3; i++) At<float>(trace, 0x0C + i * 4) = ray[i] + ray[4 + i] / 2;
    At<float>(trace, 0x20) = 1.f;                             // plane normal
    At<float>(trace, 0x2C) = 0.5f;                            // fraction
    trace[0x37] = 1;                                          // started in a solid: the function asks no further
    At<const char*>(trace, 0x40) = "**studio**";
    const int hit = static_cast<int>(mask % (EntityCount + 1));
    At<void*>(trace, 0x58) = hit == EntityCount ? nullptr : g_world.At(hit);
    At<int>(trace, 0x60) = -1;                                // hitbox
}

void BuildGame()
{
    static void* surfaceVtable[poly::SlotDrawPolygon / 8 + 1];
    surfaceVtable[poly::SlotDrawPolygon / 8] = Code(&LoggedDrawPolygon);
    static void** surface = surfaceVtable;
    At<void*>(g_client, poly::RvaSurface) = &surface;

    static void* traceVtable[5];
    traceVtable[4] = Code(&LoggedTraceRay);
    static void** engineTrace = traceVtable;
    At<void*>(g_client, RvaEngineTrace) = &engineTrace;
    At<void*>(g_client, RvaTraceReady) = &engineTrace;
    static void* surfaceDataVtable[6];
    surfaceDataVtable[5] = Code(+[](void*, int) -> void* { return nullptr; });
    static void** surfaceData = surfaceDataVtable;
    At<void*>(g_client, RvaSurfaceData) = &surfaceData;
    static unsigned char traceDebug[0x100];
    At<void*>(g_client, RvaTraceDebug) = traceDebug;
    At<void*>(g_client, entsgetall::RvaEntList) = g_world.list.data();
    At<void*>(g_world.list.data(), 8) = g_world.At(0);

    for (int i = 0; i < EntityCount; i++) g_world.tables[i] = TableObject(i % 2 == 1);
    RunChunk("return { Length = 'of the class', yes = false }", 1);
    At<LuaObject>(g_client, RvaEntityTable) = ObjectFor(Ref(), TypeTable);
    At<bool>(g_client, RvaToldAboutEntity) = true;

    g_panelVtable[0] = Code(+[](FakePanel* panel) { return static_cast<size_t>(panel - g_panels) + 40; });
    g_panelVtable[SlotPanelTable / 8] = Code(+[](FakePanel* panel) -> LuaObject* { return panel == g_panels ? &g_world.panelTable : nullptr; });
    g_world.panelTable = TableObject(true);
    static void* positionsVtable[4];
    positionsVtable[3] = Code(+[](void*, size_t panel, int* x, int* y) { *x = static_cast<int>(panel) * 3; *y = -7; });
    static void** positions = positionsVtable;
    At<void*>(g_client, RvaPanelPositions) = &positions;
    MetaType& panelType = At<MetaType>(g_client, RvaPanelMeta);
    panelType.name = "Panel";
    panelType.type = TypePanel;
    t.newmetatable_type(g_L, "Panel", TypePanel);
    api.pushstring(g_L, "of the class");
    t.setfield(g_L, -2, "Length");
    api.settop(g_L, 0);

    PushChunkResult(TraceMaker, sizeof TraceMaker - 1, []
    {
        t.pushcclosure(g_L, LoggedIndex, 0);
        for (int back : { 1, 2 }) api.rawgeti(g_L, RegistryIndex, g_pool[g_pool.size() - back]);
        RunChunk("return {}", 1);
        for (int i = 0; i < EntityCount; i++)
        {
            NewBlock(&g_world.handles[i], TypeEntity, "Entity");
            t.rawseti(g_L, -2, i + 1);
        }
        return 4;
    });
    g_traceArguments = TakeEntries();
    g_traceTable = g_traceArguments[0];
}

struct WholeCall { const char* name; size_t rva; std::vector<int> arguments; };
std::vector<WholeCall> MakeWholeCalls()
{
    std::vector<int> panels, entities;
    for (void*& cell : g_panelCells) { NewBlock(&cell, TypePanel, "Panel"); panels.push_back(Ref()); }
    for (unsigned& handle : g_world.handles) { NewBlock(&handle, TypeEntity, "Entity"); entities.push_back(Ref()); }
    std::vector<WholeCall> calls;
    const auto onOneOf = [&](const char* name, size_t rva, const std::vector<int>& objects)
    {
        for (int n = 0; n < 4000; n++)
        {
            std::vector<int> arguments = RandomArguments(3);
            if (!arguments.empty() && Pick(8)) arguments[0] = objects[Pick(static_cast<int>(objects.size()))];
            calls.push_back({ name, rva, arguments });
        }
    };
    onOneOf("Entity.__index", RvaEntityIndex, entities);
    onOneOf("Weapon.__index", RvaDerivedIndex, entities);
    onOneOf("Panel.__index", RvaPanelIndex, panels);
    for (int trace : g_traceArguments) calls.push_back({ "util.TraceLine", RvaTraceLine, { trace } });
    return calls;
}

int DescribeForLua(lua_State* L)
{
    const std::string text = Describe(L, 1);
    api.pushstring(L, text.c_str());
    return 1;
}
// Calls the shipped entry. A table it returned is described by its fields, everything else stays for the outcome.
void CallWhole(size_t rva)
{
    lua_State* L = g_iface.L;
    const int results = Shipped<LuaFn>(rva)(L);
    g_result = std::to_string(results);
    if (rva != RvaTraceLine || api.type(L, -1) != LuaTable) return;
    t.loadbuffer(L, TableText, sizeof TableText - 1, "=fields");
    api.pushvalue(L, -2);
    t.pushcclosure(L, DescribeForLua, 0);
    if (!t.pcall(L, 2, 1, 0)) api.remove(L, -2);   // the text takes the table's place
}
std::vector<Outcome> RunWholeCalls(const std::vector<WholeCall>& calls, const std::vector<int>& free)
{
    std::vector<Outcome> outcomes;
    for (const WholeCall& whole : calls)
    {
        const Operation operation = [&](bool) { SetFreeReferences(free); CallWhole(whole.rva); };
        Run(operation, false, whole.arguments);   // strings interned, tables grown
        outcomes.push_back(Run(operation, false, whole.arguments));
    }
    SetFreeReferences(free);
    return outcomes;
}
void CompareWholeCalls(const std::vector<WholeCall>& calls, const std::vector<Outcome>& shipped, const std::vector<Outcome>& hooked)
{
    std::vector<Tally> tallies;
    for (size_t i = 0; i < calls.size(); i++)
    {
        if (tallies.empty() || strcmp(tallies.back().name, calls[i].name)) tallies.push_back({ calls[i].name });
        Tally& tally = tallies.back();
        tally.cases++;
        if (shipped[i].text == hooked[i].text && hooked[i].bytes <= shipped[i].bytes) { tally.same++; continue; }
        if (tally.cases - tally.same <= 4)
            printf("    %s differs:\n      shipped %s (%d bytes)\n      hooked  %s (%d bytes)\n", tally.name, shipped[i].text.c_str(), shipped[i].bytes, hooked[i].text.c_str(), hooked[i].bytes);
    }
    for (const Tally& tally : tallies) Report(tally);
}

// ---- time ----
template <int Repeats = 100000>
double Nanoseconds(const std::vector<int>& arguments, const std::function<void(lua_State*)>& call)
{
    static const std::function<void(lua_State*)>* s_call;
    s_call = &call;
    LuaFn loop = [](lua_State* L)
    {
        g_iface.L = L;
        const int top = t.gettop(L);
        for (int i = 0; i < Repeats; i++) { (*s_call)(L); api.settop(L, top); }
        return 0;
    };
    double best = 1e9;
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    for (int run = 0; run < 5; run++)
    {
        api.settop(g_L, 0);
        t.pushcclosure(g_L, loop, 0);
        for (int ref : arguments) api.rawgeti(g_L, RegistryIndex, ref);
        t.gc(g_L, GcStop, 0);
        QueryPerformanceCounter(&start);
        t.pcall(g_L, static_cast<int>(arguments.size()), 0, 0);
        QueryPerformanceCounter(&end);
        t.gc(g_L, GcCollect, 0);   // what the calls left, outside the measured time
        best = min(best, double(end.QuadPart - start.QuadPart) * 1e9 / frequency.QuadPart / Repeats);
    }
    return best;
}

std::vector<double> TimeEntries(LuaObject& table)
{
    static LuaObject out;
    const int vector = g_pool.back(), entity = g_world.objects[0].ref;
    RunChunk("return 'x'", 1); const int x = Ref();
    RunChunk("return 'yes'", 1); const int yes = Ref();
    RunChunk("return { { x = 10, y = 20, u = 0, v = 0 }, { x = 110, y = 20, u = 1, v = 0 }, { x = 110, y = 60, u = 1, v = 1 }, { x = 10, y = 60, u = 0, v = 1 } }", 1); const int textured = Ref();
    RunChunk("local t = {} for i = 1, 32 do t[i] = { x = math.cos(i / 5) * 50, y = math.sin(i / 5) * 50 } end return t", 1); const int circle = Ref();
    return {
        Nanoseconds({ vector }, [](lua_State*) { Shipped<args::TypedFn>(args::RvaTyped)(&g_types[0], 1); }),
        Nanoseconds({ entity }, [](lua_State*) { Shipped<args::EntityFn>(args::RvaEntity)(&g_iface, 1); }),
        Nanoseconds({}, [](lua_State*) { Shipped<push::EntityFn>(push::RvaEntity)(g_world.At(0)); }),
        Nanoseconds({}, [](lua_State*) { Shipped<push::EntityFn>(push::RvaEntity)(nullptr); }),
        Nanoseconds({}, [&](lua_State*) { Shipped<fields::TypedFn>(fields::RvaTyped)(&table, "vector", TypeVector, nullptr); }),
        Nanoseconds({}, [&](lua_State*) { Shipped<fields::IntFn>(fields::RvaInt)(&table, "half", 0); }),
        Nanoseconds({}, [&](lua_State*) { Shipped<fields::BoolFn>(fields::RvaBool)(&table, "yes", false); }),
        Nanoseconds({}, [&](lua_State*) { out = ObjectFor(-1, TypeNil); Shipped<fields::ObjectFn>(fields::RvaObject)(&table, "entity", &out); t.unref(g_L, RegistryIndex, out.ref); }),
        Nanoseconds({ yes }, [&](lua_State*) { Shipped<fields::ByStackFn>(fields::RvaByStack)(&table, 1); }),
        Nanoseconds({ vector, x }, [](lua_State* L) { Shipped<LuaFn>(index::RvaVector)(L); }),
        Nanoseconds({ vector, vector }, [](lua_State* L) { Shipped<LuaFn>(RvaVectorDistToSqr)(L); }),
        Nanoseconds({ vector, vector }, [](lua_State* L) { Shipped<LuaFn>(RvaVectorSub)(L); }),
        Nanoseconds({}, [&](lua_State*) { Shipped<fields::FloatFn>(fields::RvaFloat)(&table, "half", 0.f); }),
        Nanoseconds({}, [&](lua_State*) { out = ObjectFor(-1, TypeNil); Shipped<fields::EntryFn>(fields::RvaEntry)(&table, 3.f, &out); t.unref(g_L, RegistryIndex, out.ref); }),
        Nanoseconds<10000>({ textured }, [](lua_State* L) { Shipped<LuaFn>(poly::RvaDraw)(L); }),
        Nanoseconds<2000>({ circle }, [](lua_State* L) { Shipped<LuaFn>(poly::RvaDraw)(L); }),
        Nanoseconds({ entity, x }, [](lua_State* L) { Shipped<LuaFn>(RvaEntityIndex)(L); }),
        Nanoseconds<5000>({ g_traceTable }, [](lua_State* L) { Shipped<LuaFn>(RvaTraceLine)(L); }),
    };
}
const char* const TimedNames[] = { "typed argument", "entity argument", "entity push", "NULL push", "typed field", "number field", "boolean field", "object field",
                                   "field by stack key", "Vector.__index x", "Vector:DistToSqr", "Vector - Vector",
                                   "float field", "list entry", "DrawPoly, 4 points", "DrawPoly, 32 points", "Entity.__index", "util.TraceLine" };

// Lua code on the game's own Vector functions: values, types, metatables, identity, errors.
const char LuaCheck[] = R"(
local a, b, out, poly = ...
local function add(...) for i = 1, select('#', ...) do out[#out + 1] = tostring((select(i, ...))) end end
for i = 1, 300 do
    local d = a - b
    add(d.x, d.y, d.z, d[1], d[2], d[3], d[4], d.nothing, d.X, d:DistToSqr(b), getmetatable(d) == getmetatable(a), d == a, type(d))
    add(pcall(function() return d[nil] end))
    add(pcall(function() return d[{}] end))
    add(pcall(a.DistToSqr, a)) add(pcall(a.DistToSqr, a, 5)) add(pcall(a.DistToSqr)) add(pcall(function() return a - {} end))
    add(pcall(getmetatable(a).__index)) add(pcall(getmetatable(a).__index, 1, 'x')) add(pcall(getmetatable(a).__index, a))
end
-- the same inside coroutines: errors caught there, errors that end the coroutine, a yield between two reads
for i = 1, 100 do
    local co = coroutine.create(function(v)
        add(v.x, pcall(a.DistToSqr, v, 5))
        coroutine.yield(v.y)
        add((v - b).z, v:DistToSqr(b))
        return v[{}]
    end)
    add(coroutine.resume(co, a)) add(a.x) add(coroutine.resume(co)) add(coroutine.status(co), b.y)
end
-- polygons: the vertices go to the surface, whose calls are compared too
for i = 1, 100 do
    local list = {}
    for k = 1, i % 7 do list[k] = { x = i * k, y = i / k, u = k % 2 == 0 and k or nil, v = k == 3 and '1' or 0.5 } end
    add(pcall(poly, list)) add(select('#', poly(list, i)))
    if list[2] then setmetatable(list[2], { __index = function(_, key) out[#out + 1] = key return 0.75 end }) end
    add(pcall(poly, list))
    if list[3] then setmetatable(list[3], { __index = function(_, key) error('no ' .. key) end }) end
    list[3] = list[3] and { x = 1, y = 2 }
    add(pcall(poly, setmetatable(list, { __index = function(_, k) out[#out + 1] = k if i % 3 == 0 then error('no point') end end })))
    add(pcall(poly)) add(pcall(poly, 5)) add(pcall(poly, 'text')) add(pcall(poly, a))
    add(coroutine.resume(coroutine.create(poly), list))
end
local info = debug.getinfo(getmetatable(a).__index)
add(info.what, info.short_src, info.nups, info.currentline)
return table.concat(out, '\n')
)";
std::string RunLuaCheck()
{
    static const std::vector<int> free = MakeFreeReferences(4096);   // more than its errors leave taken
    SetFreeReferences(free);
    t.loadbuffer(g_L, LuaCheck, sizeof LuaCheck - 1, "=check");
    api.rawgeti(g_L, RegistryIndex, g_pool[g_pool.size() - 1]);
    api.rawgeti(g_L, RegistryIndex, g_pool[g_pool.size() - 2]);
    RunChunk("return {}", 1);
    t.pushcclosure(g_L, Shipped<LuaFn>(poly::RvaDraw), 0);
    api.pushvalue(g_L, -1);
    t.setfield(g_L, -10002, "drawpoly");
    g_iface.L = g_L;
    g_log.clear();
    t.pcall(g_L, 4, 1, 0);
    const char* text = t.tolstring(g_L, -1, nullptr);
    std::string result = (text ? text : "no result") + g_log;
    api.settop(g_L, 0);
    SetFreeReferences(free);
    return result;
}

// One call of every function through its shipped entry, with valid and with wrong input.
std::vector<std::string> CallEntries(LuaObject& table)
{
    static LuaObject out;
    static const std::vector<int> free = MakeFreeReferences(16);
    const int vector = g_pool.back(), entity = g_world.objects[0].ref, number = g_pool[3];
    std::vector<std::string> answers;
    SetFreeReferences(free);
    auto call = [&](const std::vector<int>& arguments, const Operation& operation) { answers.push_back(Run(operation, false, arguments).text); };
    for (int argument : { vector, entity, number })
    {
        call({ argument }, [](bool) { g_result = Hex(Shipped<args::TypedFn>(args::RvaTyped)(&g_types[0], 1)); });
        call({ argument }, [](bool) { g_result = Hex(Shipped<args::EntityFn>(args::RvaEntity)(&g_iface, 1)); });
        call({ argument, g_xKey }, [](bool) { g_result = std::to_string(Shipped<LuaFn>(index::RvaVector)(g_iface.L)); });
    }
    for (void* pushed : { static_cast<void*>(g_world.At(0)), static_cast<void*>(nullptr) })
        call({}, [&](bool) { Shipped<push::EntityFn>(push::RvaEntity)(pushed); });
    for (const char* key : { "vector", "half", "yes", "missing" })
    {
        call({}, [&](bool) { g_result = Hex(Shipped<fields::TypedFn>(fields::RvaTyped)(&table, key, TypeVector, nullptr)); });
        call({}, [&](bool) { g_result = std::to_string(Shipped<fields::IntFn>(fields::RvaInt)(&table, key, 5)); });
        call({}, [&](bool) { g_result = std::to_string(Shipped<fields::BoolFn>(fields::RvaBool)(&table, key, false)); });
        call({}, [&](bool)
        {
            out = ObjectFor(-1, TypeNil);
            Shipped<fields::ObjectFn>(fields::RvaObject)(&table, key, &out);
            g_result = std::to_string(out.type) + " ref " + std::to_string(out.ref);
            t.unref(g_L, RegistryIndex, out.ref);
        });
    }
    for (const char* key : { "half", "text", "missing" })
        call({}, [&](bool) { g_result = std::to_string(Shipped<fields::FloatFn>(fields::RvaFloat)(&table, key, 5.f)); });
    for (float key : { 1.f, 3.f, 9.f })
        call({}, [&](bool) { DescribeWrite(false, [&](LuaObject& written) { Shipped<fields::EntryFn>(fields::RvaEntry)(&table, key, &written); }); });
    for (int argument : { g_traceTable, number })
        call({ argument }, [](bool) { g_result = std::to_string(Shipped<LuaFn>(poly::RvaDraw)(g_iface.L)); });
    call({ g_xKey }, [&](bool) { g_result = std::to_string(Shipped<fields::ByStackFn>(fields::RvaByStack)(&table, 1)); });
    return answers;
}

// ---- Entity:IsValid and Entity:GetTable in compiled Lua (luac_compiled.h) ----
int g_compiledCalls[GMOD_OC_INDEX + 1];   // recorded, by what they return
int g_stitches;                            // traces that ended to stitch around a C call

constexpr int WorldAt = 5, OwnTableAt = 4;     // entities: the world; one whose class has its own table function
constexpr size_t SerialOf(int entity) { return size_t(entity * 37 + 1) * args::SlotSize + args::SlotSerial; }

// change(kind, entity): what the game does to an entity between two calls.
int ChangeEntity(lua_State* L)
{
    const int kind = static_cast<int>(api.tonumber(L, 1)), entity = static_cast<int>(api.tonumber(L, 2));
    switch (kind)
    {
    case 0: ++At<unsigned>(g_world.slots.data(), SerialOf(entity)); break;   // removed, and back
    case 1: --At<unsigned>(g_world.slots.data(), SerialOf(entity)); break;
    case 2: std::swap(g_world.tables[entity], g_world.tables[(entity + 1) % EntityCount]); break;
    case 3: At<void*>(g_world.At(entity), 0) = At<void*>(g_world.At(entity), 0) == g_world.vtable ? g_world.ownPushVtable : g_world.vtable; break;
    case 4: g_iface.L = g_other; break;
    }
    return 0;
}
int InterfaceThread(lua_State* L)   // after its last call the interface is on the thread that made it
{
    t.pushlightuserdata(L, g_iface.L);
    return 1;
}

const char CompiledProgram[] = R"(
local entities, others, meta, change, thread = ...
local isValid, getTable = meta.IsValid, meta.GetTable
local out = {}
local function add(...)
    for i = 1, select('#', ...) do
        local value = (select(i, ...))
        out[#out + 1] = value == isValid and 'IsValid' or tostring(value)
    end
end
-- the shape of the __index in the game's entity.lua, and of the global IsValid
local function index(self, key)
    local val = meta[key]
    if val ~= nil then return val end
    local tab = getTable(self)
    if tab then
        local tabval = rawget(tab, key)
        if tabval ~= nil then return tabval end
    end
    return nil
end
local function valid(object)
    if not object then return false end
    return isValid(object)
end
local function tally(f, ...)
    local seen, n = {}, 0
    for i = 1, 150 do
        local a = f(...)
        if a ~= seen[#seen] then seen[#seen + 1] = a end
        n = n + select('#', f(...))
    end
    add(n, #seen, unpack(seen))
    add(thread() == nil)
end
for round = 1, 3 do
    for _, e in ipairs(entities) do
        tally(valid, e) tally(isValid, e, 1, nil) tally(getTable, e) tally(index, e, 'text') tally(index, e, 'missing') tally(index, e, 'IsValid')
    end
end
-- all of them through the same traces
for i = 1, 3000 do
    local e = entities[i * 7 % #entities + 1]
    if valid(e) then local tab = getTable(e) add(tab, tab and rawget(tab, 'zero')) else add(i) end
end
-- arguments the function raises an error for, or answers for in its own way
for i = 1, 300 do
    local v = others[i % #others + 1]
    add(pcall(isValid, i % 3 == 0 and v or entities[1])) add(pcall(getTable, i % 3 == 1 and v or entities[1]))
    if i % 50 == 0 then add(pcall(isValid)) add(pcall(getTable)) end
end
-- the entity goes, its slot is used again, its table and its class change while the same loop runs
for kind = 0, 3 do
    for i = 1, 400 do
        if i % 90 == 0 then change(kind, 0) end
        add(valid(entities[1]), getTable(entities[1]))
    end
    if kind == 0 then for i = 1, 4 do change(1, 0) end end
    if kind == 1 then for i = 1, 4 do change(0, 0) end end
end
-- on coroutines, and with the interface left on another thread
local co = coroutine.wrap(function(e) for i = 1, 400 do e = coroutine.yield(valid(e), getTable(e), thread() == nil) end end)
for i = 1, 400 do add(co(entities[i % 3 + 1])) add(valid(entities[1])) if i % 40 == 0 then change(4, 0) end end
-- a hook that counts the calls, set and taken away between runs of a compiled loop: it sees both C functions each time
local calls = 0
local function run(n)
    local k = 0
    for i = 1, n do if valid(entities[1]) and getTable(entities[1]) then k = k + 1 end end
    return k
end
add(run(300))
debug.sethook(function() calls = calls + 1 end, 'cr')
add(run(300))
debug.sethook()
add(run(300), calls >= 600)
return table.concat(out, '\n')
)";

const char CompiledLoops[] = R"(
local entity, meta, what, n = ...
local isValid, getTable, k = meta.IsValid, meta.GetTable, 0
local function index(self, key)
    local val = meta[key]
    if val ~= nil then return val end
    local tab = getTable(self)
    if tab then local tabval = tab[key] if tabval ~= nil then return tabval end end
end
if what == 0 then for i = 1, n do if isValid(entity) then k = k + 1 end end
elseif what == 1 then for i = 1, n do if getTable(entity) then k = k + 1 end end
else for i = 1, n do if index(entity, 'text') then k = k + 1 end end end
return k
)";

void PushEntityMeta()
{
    RunChunk("return {}", 1);
    for (auto [name, rva] : { std::pair{ "IsValid", compiled::RvaIsValid }, std::pair{ "GetTable", compiled::RvaGetTable } })
    {
        t.pushcclosure(g_L, Shipped<LuaFn>(rva), 0);
        t.setfield(g_L, -2, name);
    }
}
enum class Lua { Interpreted, Stitched, WithValidAndTable, WithEntityCalls };   // the third: what 0.2.88 compiled
int ValidAndTable(lua_State* L, lua_CFunction f, GmodObjectCall* call)
{
    return (f == Shipped<LuaFn>(compiled::RvaIsValid) || f == Shipped<LuaFn>(compiled::RvaGetTable)) && compiled::ObjectCall(L, f, call);
}
void SetMode(Lua mode)
{
    RunChunk(mode == Lua::Interpreted ? "jit.off() jit.flush()" : "jit.on() jit.flush()", 0);
    gmod_set_objectcall(mode == Lua::WithEntityCalls ? compiled::ObjectCall : mode == Lua::WithValidAndTable ? ValidAndTable : nullptr);
}
std::string RunCompiled(Lua mode)
{
    SetMode(mode);
    api.settop(g_L, 0);
    g_iface.L = g_L;
    g_log.clear();
    t.loadbuffer(g_L, CompiledProgram, sizeof CompiledProgram - 1, "=compiled");
    RunChunk("return {}", 1);
    for (int i = 0; i < EntityCount + 2; i++) { NewBlock(&g_world.handles[i], TypeEntity, "Entity"); t.rawseti(g_L, -2, i + 1); }
    RunChunk("return { 5, 'text', false, {}, print }", 1);
    int others = 5;
    api.rawgeti(g_L, RegistryIndex, g_pool.back()); t.rawseti(g_L, -2, ++others);   // a vector
    NewBlock(nullptr, TypeEntity, "Entity"); t.rawseti(g_L, -2, ++others);
    PushEntityMeta();
    t.pushcclosure(g_L, ChangeEntity, 0);
    t.pushcclosure(g_L, InterfaceThread, 0);
    t.pcall(g_L, 5, 1, 0);
    const char* text = t.tolstring(g_L, -1, nullptr);
    std::string result = (text ? text : "no result") + g_log;
    api.settop(g_L, 0);
    return result;
}
double CompiledNanoseconds(Lua mode, int what)
{
    constexpr int Repeats = 2000000;
    SetMode(mode);
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    double best = 1e9;
    for (int run = 0; run < 5; run++)
    {
        api.settop(g_L, 0);
        t.loadbuffer(g_L, CompiledLoops, sizeof CompiledLoops - 1, "=loops");
        NewBlock(&g_world.handles[0], TypeEntity, "Entity");
        PushEntityMeta();
        api.pushnumber(g_L, what);
        api.pushnumber(g_L, Repeats);
        QueryPerformanceCounter(&start);
        Expect(!t.pcall(g_L, 4, 1, 0) && api.tonumber(g_L, -1) == Repeats, "the timed loop runs to its end");
        QueryPerformanceCounter(&end);
        best = min(best, double(end.QuadPart - start.QuadPart) * 1e9 / frequency.QuadPart / Repeats);
    }
    return best;
}

// ---- Loops over entities in compiled Lua: positions, classes and vectors (luac_compiled.h) ----
constexpr size_t RvaStringTable = 0x8FC6C8, RvaAbsQueriesValid = 0x87D085;   // the networked strings; positions may be worked out
constexpr size_t EntClassName = 0x790, EntAbsOrigin = 0x31C, EntLocalOrigin = 0x34C, EntAttachment = 0x938;
constexpr size_t NetworkableIndex = 0x78;
constexpr int ManyEntities = 1000;
const char* const ClassNames[] = { "", "prop_physics", "gt64s_item", "ai_network", "prop_vehicle_jeep_old", "npc_citizen", "ai" };
const std::pair<const char*, size_t> EntityFunctions[] = {
    { "IsValid", compiled::RvaIsValid }, { "GetTable", compiled::RvaGetTable }, { "GetPos", compiled::RvaGetPos }, { "GetClass", compiled::RvaGetClass },
    { "EntIndex", compiled::RvaEntIndex }, { "IsPlayer", 0x11D010 }, { "IsNPC", 0x11CE90 }, { "IsVehicle", 0x11D680 } };
const std::pair<const char*, size_t> VectorFunctions[] = {
    { "__index", index::RvaVector }, { "DistToSqr", compiled::RvaDistToSqr }, { "Distance", compiled::RvaDistance }, { "Length", compiled::RvaLength },
    { "LengthSqr", compiled::RvaLengthSqr }, { "Dot", compiled::RvaDot }, { "__add", compiled::RvaAdd }, { "__sub", compiled::RvaSub },
    { "__mul", compiled::RvaMul }, { "__div", compiled::RvaDiv }, { "__unm", compiled::RvaNegate } };

struct ManyWorld
{
    std::vector<unsigned char> memory = std::vector<unsigned char>(size_t(ManyEntities) * EntitySize);
    std::vector<unsigned> handles = std::vector<unsigned>(ManyEntities);
} g_many;

void PlaceEntity(unsigned char* entity, int index, float x, float y, float z)
{
    static void* networkable[compiled::SlotIndex / 8 + 1];
    networkable[compiled::SlotIndex / 8] = g_client + compiled::RvaIndex;
    At<void*>(entity, 0) = g_client + RvaEntityVtable;
    At<void*>(entity, compiled::EntNetworkable) = networkable;
    At<int>(entity, compiled::EntNetworkable + NetworkableIndex) = index;
    At<unsigned>(entity, compiled::EntParent) = args::InvalidHandle;
    At<int>(entity, EntAttachment) = -1;
    At<LuaObject>(entity, compiled::EntPositionHook) = ObjectFor(-1, -1);
    const float origin[3] = { x, y, z };
    memcpy(entity + EntAbsOrigin, origin, sizeof origin);
    memcpy(entity + EntLocalOrigin, origin, sizeof origin);
}

// change(kind, entity): what the game does to an entity between two calls, as ChangeEntity.
int MoveEntity(lua_State* L)
{
    const int kind = static_cast<int>(api.tonumber(L, 1)), entity = static_cast<int>(api.tonumber(L, 2));
    unsigned char* memory = g_world.At(entity);
    switch (kind)
    {
    case 0: ++At<unsigned>(g_world.slots.data(), SerialOf(entity)); break;   // removed, and back
    case 1: --At<unsigned>(g_world.slots.data(), SerialOf(entity)); break;
    case 2:   // it has moved
        At<float>(memory, EntLocalOrigin) += 1.25f;
        At<unsigned>(memory, entsgetall::EntFlags) |= compiled::DirtyPosition;
        break;
    case 3: At<unsigned>(memory, compiled::EntParent) = At<unsigned>(memory, compiled::EntParent) == args::InvalidHandle ? g_world.handles[6] : args::InvalidHandle; break;
    case 4: At<int>(memory, EntClassName) = At<int>(memory, EntClassName) % static_cast<int>(std::size(ClassNames)) + 1; break;
    case 5: g_iface.L = g_other; break;
    case 6: At<unsigned>(memory, entsgetall::EntFlags) ^= compiled::DirtyPosition; break;
    }
    return 0;
}

// Both programs begin with a line that names their arguments.
const char LoopsPrelude[] = R"(
local isValid, getTable = meta.IsValid, meta.GetTable
-- entity.lua and util.lua of the game
meta.__index = function(self, key)
    local val = meta[key]
    if val ~= nil then return val end
    local tab = getTable(self)
    if tab then
        local tabval = tab[key]
        if tabval ~= nil then return tabval end
    end
    return nil
end
local function IsValid(object)
    if not object then return false end
    local isvalid = object.IsValid
    if not isvalid then return false end
    return isvalid(object)
end
)";

const char LoopsProgram[] = R"(
local lines = {}
local function add(...)
    for i = 1, select('#', ...) do
        local value = (select(i, ...))
        local kind = type(value)
        lines[#lines + 1] = (kind == 'userdata' or kind == 'number') and describe(value) or kind == 'function' and 'function' or kind == 'table' and 'table' or tostring(value)
    end
end
local eye = vectors[1]
local function scan(reach)
    local list = {}
    for _, e in ipairs(entities) do
        if IsValid(e) then
            local p = e:GetPos()
            local d = p:DistToSqr(eye)
            if d < reach then list[#list + 1] = { e = e, d = d, c = e:GetClass() } end
            if e:GetClass() == 'gt64s_item' then list[#list + 1] = { e = e, d = -d, c = 'item' } end
        end
    end
    return list
end
local function watch(aim)
    local best, most = nil, -1e30
    for i, e in ipairs(entities) do
        if IsValid(e) and not e:IsNPC() and not e:IsVehicle() then
            local way = e:GetPos() - eye
            local share = way:Dot(aim) / (way:Length() + 1)
            local ahead = eye + way * 0.5 - aim * 2 + 3 * aim + (-way) / 4
            if share > most then best, most = e, share + ahead.x - ahead.y * ahead.z end
        end
    end
    return best, most
end
local function shown(list) for i = 1, #list do add(list[i].e:EntIndex(), list[i].d, list[i].c) end end

-- the same loops while entities go, come back, move, get a parent and another class
for round = 1, 400 do
    local list = scan(round % 3 * 4e6 + 1)
    if round % 20 == 0 then shown(list) add(#list, (watch(vectors[2]) or {}) ~= nil, select(2, watch(vectors[2]))) end
    if round > 80 then change(round % 5 == 1 and 3 or 2, round % 16) end
    if round > 200 and round % 7 == 0 then change(round % 14 == 0 and 0 or 1, 2) end
    if round % 11 == 0 then change(4, round % 16) end
end
for i = 0, 15 do add(entities[i + 1]:EntIndex()) end

-- every function with every kind of argument, in a loop that is compiled for the right ones
local functions = {}
for _, from in ipairs { meta, vmeta } do
    local names = {}
    for name, f in pairs(from) do if type(f) == 'function' and debug.getinfo(f).what == 'C' then names[#names + 1] = name end end
    table.sort(names)
    for _, name in ipairs(names) do functions[#functions + 1] = { name, from[name], from == meta and entities or vectors } end
end
for _, entry in ipairs(functions) do
    local name, f, right = entry[1], entry[2], entry[3]
    add(name)
    local second = name == '__index' and 'x' or vectors[3]
    local function work(a, b) return describe(f(a, b)) end
    for i = 1, 260 do
        local a, b = right[i % #right + 1], second
        if i > 130 then
            if i % 5 == 0 then a = others[i % #others + 1] end
            if i % 7 == 0 then b = others[i % #others + 1] end
        end
        add(select(2, pcall(f, a, b)))
        if i % 90 == 0 then add(pcall(f)) add(pcall(f, a)) add(select(2, xpcall(function() return work(a, b) end, debug.traceback))) end
    end
end
-- numbers on either side
for i = 1, 300 do
    local v = vectors[i % #vectors + 1]
    add(v * i, i * v, v * 0.1, v / i, v / 0, v * (0 / 0), v.x, v.Y, v.z, v.r, v.g, v.b, v.R, v['xfoo'], v.DistToSqr)
    if i % 100 == 0 then add(pcall(function() return v * '2' end)) add(pcall(function() return v * {} end)) add(pcall(function() return v.foo end)) add(v[1], v[2], v[3]) end
end

-- methods and the metatables change while the same loop runs
local original, x = meta.GetPos
for i = 1, 600 do
    if i == 200 then meta.GetPos = function() return eye end end
    if i == 260 then meta.GetPos = original end
    if i == 300 then vmeta.x = 'of the metatable' end
    if i == 360 then vmeta.x = nil end
    if i == 400 then setmetatable(vmeta, { __index = function(_, key) x = key return key == 'x' and i or nil end }) end
    if i == 460 then setmetatable(vmeta, nil) end
    local p = entities[1]:GetPos()
    add(p.x, p:DistToSqr(eye), x)
end

-- an error in the middle of a compiled loop, with its traceback
local function broken(list)
    local sum = 0
    for i = 1, 200 do
        local e = list[i] or list[1]
        sum = sum + e:GetPos():DistToSqr(eye)
    end
    return sum
end
for _, bad in ipairs { others[1], 'text', entities[17], false } do
    add(select(2, xpcall(function() return broken { entities[1] } end, debug.traceback)))
    local list = {}
    for i = 1, 200 do list[i] = entities[1] end
    list[150] = bad
    add(select(2, xpcall(function() return broken(list) end, debug.traceback)))
end

-- coroutines, the interface left on another thread, and a hook that counts calls
local co = coroutine.wrap(function() while true do coroutine.yield(#scan(4e6), select(2, watch(vectors[2]))) end end)
for i = 1, 60 do add(co()) add(#scan(4e6)) if i % 7 == 0 then change(5, 0) end end
local calls, known = 0, {}
for _, entry in ipairs(functions) do known[entry[2]] = true end
debug.sethook(function() if known[debug.getinfo(2, 'f').func] then calls = calls + 1 end end, 'cr')
scan(4e6) watch(vectors[2])
debug.sethook()
add(calls)

-- what __gc of the vectors sees: as many of them, and none twice
local gone = 0
collectgarbage() collectgarbage()
vmeta.__gc = function() gone = gone + 1 end
collectgarbage('stop')
for i = 1, 100 do scan(4e6) watch(vectors[2]) end
collectgarbage('restart')
collectgarbage() collectgarbage()
vmeta.__gc = nil
add(gone)

-- every check of the collector runs a whole collection
if stress then collectgarbage('setpause', 0) collectgarbage('setstepmul', 1e8) end
for i = 1, 10 do shown(scan(4e6)) add(select(2, watch(vectors[2]))) end
if stress then collectgarbage('setpause', 200) collectgarbage('setstepmul', 200) end
return table.concat(lines, '\n')
)";

// The entity scan of stress/gt64_stress.lua, and the search for what the player looks at.
const char LoopsTimed[] = R"(
if what == 0 then
    for round = 1, rounds do
        local list = {}
        for _, e in ipairs(entities) do
            if IsValid(e) then
                local p = e:GetPos()
                local d = p:DistToSqr(eye)
                if d < 9000000 then list[#list + 1] = { e = e, d = d, c = e:GetClass() } end
                if e:GetClass() == 'gt64s_item' then getNumber(e, 'gt64s_v', 0) getNumber(e, 'gt64s_p') end
            end
        end
    end
else
    local best
    for round = 1, rounds do
        local most = 0.9
        for _, e in ipairs(entities) do
            if IsValid(e) and not e:IsNPC() then
                local way = e:GetPos() - eye
                local far = way:Length()
                if far < 3000 and way:Dot(aim) / far > most then best, most = e, way:Dot(aim) / far end
            end
        end
    end
end
)";

void PushFunctions(const char* metatable, int type, const std::pair<const char*, size_t>* functions, size_t count)
{
    t.newmetatable_type(g_L, metatable, type);
    for (size_t i = 0; i < count; i++)
    {
        t.pushcclosure(g_L, Shipped<LuaFn>(functions[i].second), 0);
        t.setfield(g_L, -2, functions[i].first);
    }
}
void PushVector(float x, float y, float z)
{
    char* block = NewBlock(nullptr, TypeVector, "Vector");
    const float value[3] = { x, y, z };
    memcpy(block + VectorValue, value, sizeof value);
    At<void*>(block, 0) = block + VectorValue;
}
void ResetLoopWorld()
{
    for (int i = 0; i < EntityCount; i++)
    {
        unsigned char* entity = g_world.At(i);
        PlaceEntity(entity, i == 3 ? -1 : i * 37 + 1, i * 300.5f - 900, i * -77.25f, i * 10.f);
        At<int>(entity, EntClassName) = i % static_cast<int>(std::size(ClassNames));
        At<unsigned>(entity, entsgetall::EntFlags) = i % 5 == 1 ? compiled::DirtyPosition : 0;
        At<unsigned>(g_world.slots.data(), SerialOf(i)) = (i * 5 + 3) + (i % 8 == 1);
        At<void*>(g_world.slots.data(), SerialOf(i) - args::SlotSerial + args::SlotEntity) = i % 8 == 3 ? nullptr : entity;
    }
}
std::string RunLoops(Lua mode, bool stress)
{
    SetMode(mode);
    ResetLoopWorld();
    api.settop(g_L, 0);
    g_iface.L = g_L;
    g_log.clear();
    t.gc(g_L, GcCollect, 0);
    const std::string program = "local entities, others, vectors, meta, vmeta, change, describe, stress = ... " + std::string(LoopsPrelude) + LoopsProgram;
    t.loadbuffer(g_L, program.c_str(), program.size(), "=loops");
    RunChunk("return {}", 1);
    for (int i = 0; i < EntityCount + 2; i++) { NewBlock(&g_world.handles[i], TypeEntity, "Entity"); t.rawseti(g_L, -2, i + 1); }
    RunChunk("return { 5, 'text', false, {}, print, '12' }", 1);
    int others = 6;
    api.rawgeti(g_L, RegistryIndex, g_pool.back()); t.rawseti(g_L, -2, ++others);   // a vector
    NewBlock(nullptr, TypeEntity, "Entity"); t.rawseti(g_L, -2, ++others);
    NewBlock(&g_world.handles[0], TypeEntity, "Entity"); t.rawseti(g_L, -2, ++others);
    NewBlock(nullptr, TypeOther, nullptr); t.rawseti(g_L, -2, ++others);
    t.pushlightuserdata(g_L, &g_failures); t.rawseti(g_L, -2, ++others);
    RunChunk("return {}", 1);
    int vectors = 0;
    PushVector(10.5f, -20.25f, 64.f); t.rawseti(g_L, -2, ++vectors);
    PushVector(0.6f, 0.8f, 0.f); t.rawseti(g_L, -2, ++vectors);
    PushVector(1e20f, -0.f, 3e-42f); t.rawseti(g_L, -2, ++vectors);
    std::mt19937 bits(20270101);
    for (int i = 0; i < 24; i++)   // any bits: infinities and NaNs of both signs among them
    {
        float value[3];
        for (float& v : value)
        {
            const unsigned some = bits();
            v = std::bit_cast<float>(i % 3 ? some : some | 0x7F800000u);
        }
        PushVector(value[0], value[1], value[2]);
        t.rawseti(g_L, -2, ++vectors);
    }
    PushFunctions("Entity", TypeEntity, EntityFunctions, std::size(EntityFunctions));
    PushFunctions("Vector", TypeVector, VectorFunctions, std::size(VectorFunctions));
    t.pushcclosure(g_L, MoveEntity, 0);
    t.pushcclosure(g_L, DescribeForLua, 0);
    RunChunk(stress ? "return true" : "return false", 1);
    t.pcall(g_L, 8, 1, 0);
    const char* text = t.tolstring(g_L, -1, nullptr);
    std::string result = (text ? text : "no result") + g_log;
    api.settop(g_L, 0);
    return result;
}

// How often a hot function that ends in "return e:GetPos()" failed to compile. Blacklisted in the end, it would end the traces of its callers.
int g_tailCallAborts;
int TailCallAborts(Lua mode)
{
    SetMode(mode);
    ResetLoopWorld();
    api.settop(g_L, 0);
    const char program[] = "local e, getPos = ...\n"
                           "local function position(of) return getPos(of) end\n"
                           "for i = 1, 2000 do\n"
                           "  local _ = function() end   -- keeps the loop itself from being compiled\n"
                           "  position(e)\n"
                           "end";
    t.loadbuffer(g_L, program, sizeof program - 1, "=tailcall");
    NewBlock(&g_world.handles[0], TypeEntity, "Entity");
    t.pushcclosure(g_L, Shipped<LuaFn>(compiled::RvaGetPos), 0);
    g_tailCallAborts = 0;
    gmod_set_jitabort([](const GmodJitAbort* abort) { g_tailCallAborts += abort->line == 2; });
    Expect(!t.pcall(g_L, 2, 0, 0), "the function that ends in an entity call runs");
    gmod_set_jitabort(nullptr);
    api.settop(g_L, 0);
    return g_tailCallAborts;
}

// Microseconds a round of a timed loop takes over ManyEntities entities, the best of several.
double LoopMicroseconds(Lua mode, int what)
{
    constexpr int Rounds = 40;
    SetMode(mode);
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    const std::string program = "local entities, meta, eye, aim, getNumber, what, rounds = ... " + std::string(LoopsPrelude) + LoopsTimed;
    double best = 1e9;
    for (int run = 0; run < 8; run++)
    {
        api.settop(g_L, 0);
        t.loadbuffer(g_L, program.c_str(), program.size(), "=timed");
        RunChunk("return {}", 1);
        for (int i = 0; i < ManyEntities; i++) { NewBlock(&g_many.handles[i], TypeEntity, "Entity"); t.rawseti(g_L, -2, i + 1); }
        PushFunctions("Entity", TypeEntity, EntityFunctions, std::size(EntityFunctions));
        PushVector(0, 0, 64);
        PushVector(0.6f, 0.8f, 0);
        t.pushcclosure(g_L, +[](lua_State* L) { api.pushnumber(L, 0); return 1; }, 0);
        api.pushnumber(g_L, what);
        api.pushnumber(g_L, Rounds);
        QueryPerformanceCounter(&start);
        const int failed = t.pcall(g_L, 7, 0, 0);
        QueryPerformanceCounter(&end);
        Expect(!failed, "the timed loop over entities runs to its end");
        best = min(best, double(end.QuadPart - start.QuadPart) * 1e6 / frequency.QuadPart / Rounds);
    }
    api.settop(g_L, 0);
    return best;
}

void CompareLoops(const std::function<bool()>& hookAll, const std::function<void()>& unhookAll)
{
    static void* stringsVtable[10];
    stringsVtable[9] = Code(+[](void*, int at) { return ClassNames[at - 1]; });
    static void** strings = stringsVtable;
    At<void*>(g_client, RvaStringTable) = &strings;
    At<bool>(g_client, RvaAbsQueriesValid) = true;
    std::mt19937 places(7);
    for (int i = 0; i < ManyEntities; i++)
    {
        unsigned char* entity = g_many.memory.data() + i * EntitySize;
        const auto place = [&] { return float(places() % 8000) - 4000.f; };
        PlaceEntity(entity, 1000 + i, place(), place(), place() / 8);
        At<int>(entity, EntClassName) = i % 12 == 0 ? 3 : 2;
        const unsigned slot = 1000 + i;
        g_many.handles[i] = slot | 9u << args::SerialShift;
        At<void*>(g_world.slots.data() + slot * args::SlotSize, args::SlotEntity) = entity;
        At<unsigned>(g_world.slots.data() + slot * args::SlotSize, args::SlotSerial) = 9;
    }

    // A position that is out of date: worked out here only if no script and no parent can take part in it.
    ResetLoopWorld();
    unsigned char* moved = g_world.At(1);
    At<unsigned>(g_world.slots.data(), SerialOf(1)) = g_world.handles[1] >> args::SerialShift;
    char block[16]{};
    At<void*>(block, 0) = &g_world.handles[1];
    block[BlockType] = TypeEntity;
    GmodStruct made{};
    Expect(compiled::Position(&made, block, nullptr) && made.value[0] == At<float>(moved, EntLocalOrigin) && !(At<unsigned>(moved, entsgetall::EntFlags) & compiled::DirtyPosition),
           "a position out of date is worked out");
    const auto left = [&](const char* what)
    {
        At<unsigned>(moved, entsgetall::EntFlags) |= compiled::DirtyPosition;
        Expect(!compiled::Position(&made, block, nullptr) && At<unsigned>(moved, entsgetall::EntFlags) & compiled::DirtyPosition, what);
    };
    At<unsigned>(moved, compiled::EntParent) = g_world.handles[0];
    left("the position of an entity with a parent is left to the shipped function");
    At<unsigned>(moved, compiled::EntParent) = args::InvalidHandle;
    At<LuaObject>(moved, compiled::EntPositionHook).type = LUA_TFUNCTION;
    left("the position a script takes part in is left to the shipped function");

    const auto recorded = [](const char* what) { for (int kind = 0; kind <= GMOD_OC_INDEX; kind++) if (!g_compiledCalls[kind]) { Expect(false, what); printf("    kind %d\n", kind); } };
    const std::string interpreted = RunLoops(Lua::Interpreted, false);
    Expect(interpreted.size() > 300000, "the program for loops over entities runs to its end");
    if (interpreted.size() <= 300000) printf("    %s\n", interpreted.substr(interpreted.size() > 2000 ? interpreted.size() - 2000 : 0).c_str());
    const auto same = [&](Lua mode, bool stress, const char* what)
    {
        const std::string other = RunLoops(mode, stress);
        Expect(other == interpreted, what);
        const size_t at = std::mismatch(interpreted.begin(), interpreted.end(), other.begin(), other.end()).first - interpreted.begin();
        if (other != interpreted)
            printf("    at %zu of %zu\n    %s\n  not\n    %s\n", at, interpreted.size(), other.substr(at > 200 ? at - 200 : 0, 400).c_str(), interpreted.substr(at > 200 ? at - 200 : 0, 400).c_str());
    };
    same(Lua::Stitched, false, "stitched loops over entities give the shipped answers");
    std::fill(std::begin(g_compiledCalls), std::end(g_compiledCalls), 0);
    same(Lua::WithEntityCalls, false, "compiled loops over entities give the shipped answers and errors");
    recorded("every kind of entity and vector call is recorded");
    Expect(!TailCallAborts(Lua::Stitched) && !TailCallAborts(Lua::WithEntityCalls), "a function that ends in an entity call is compiled");
    same(Lua::WithEntityCalls, true, "the same with a collection at every check");
    entsgetall::g_cl = g_client;
    Expect(!entsfind::g_classNamePatch.Install(g_client, entsfind::ClassNameSite, entsfind::ClassNameMoved, &entsfind::ClassName, entsfind::g_shippedClassName), "the class name is rewritten");
    std::fill(std::begin(g_compiledCalls), std::end(g_compiledCalls), 0);
    same(Lua::WithEntityCalls, false, "the same with the class name of entsfind.h");
    recorded("every kind of call is recorded with the class name of entsfind.h");
    unsigned char* const behind = g_client + compiled::RvaClassName + 0x40;
    unsigned char shipped[8], patched[8];
    memcpy(shipped, behind, 8);
    memcpy(patched, shipped, 8);
    patched[0] ^= 1;
    WriteEntry(behind, patched);
    GmodObjectCall call;
    NewBlock(&g_world.handles[0], TypeEntity, "Entity");
    Expect(!compiled::ObjectCall(g_L, Shipped<LuaFn>(compiled::RvaGetClass), &call), "a patch behind our own is noticed");
    WriteEntry(behind, shipped);
    Expect(!entsfind::g_classNamePatch.Remove(), "the class name is restored");
    double times[2][3];
    for (int what = 0; what < 2; what++) times[what][0] = LoopMicroseconds(Lua::Stitched, what), times[what][1] = LoopMicroseconds(Lua::WithValidAndTable, what);
    Expect(hookAll(), "all hooks go in");
    same(Lua::WithEntityCalls, false, "the same with the C functions hooked");
    g_stitches = 0;
    LoopMicroseconds(Lua::WithEntityCalls, 1);
    Expect(!g_stitches, "the search for the watched entity never leaves compiled code");
    for (int what = 0; what < 2; what++)
        printf("%-20s %6.1f us stitched, %6.1f us with IsValid and GetTable, %6.1f us hooked as well -> %6.1f us in the trace\n", what ? "watched entity" : "entity scan",
            times[what][0], times[what][1], LoopMicroseconds(Lua::WithValidAndTable, what), LoopMicroseconds(Lua::WithEntityCalls, what));
    unhookAll();
}

// The interface is the game's own class here, with the test's error function in its vtable: another class is not known.
void CompareCompiled(unsigned char* shared, const std::function<bool()>& hookAll, const std::function<void()>& unhookAll)
{
    void** const real = reinterpret_cast<void**>(shared + entsgetall::RvaIfaceVt);
    void** const testVtable = g_iface.vt;
    DWORD old;
    VirtualProtect(real + SlotErrorFormat / 8, sizeof(void*), PAGE_READWRITE, &old);
    void* const errorFormat = std::exchange(real[SlotErrorFormat / 8], Code(&LoggedErrorFormat));
    g_iface.vt = real;
    g_ifaceVt = real;
    g_world.vtable[SlotLuaTable / 8] = g_client + compiled::RvaLuaTable;
    for (int i = 0; i < EntityCount; i++)
    {
        g_world.tables[i] = TableObject(i % 2 == 1);
        At<void*>(g_world.At(i), compiled::EntLuaTable) = &g_world.tables[i];
        At<void*>(g_world.At(i), 0) = i == OwnTableAt ? g_world.ownPushVtable : g_world.vtable;
    }
    At<void*>(g_client, compiled::RvaWorld) = g_world.At(WorldAt);
    gmod_set_jitevent([](const GmodJitEvent* e) { if (e->kind == GMOD_JE_OBJECTCALL) g_compiledCalls[e->reason]++; else if (e->kind == GMOD_JE_STITCH) g_stitches++; });

    const std::string interpreted = RunCompiled(Lua::Interpreted), stitched = RunCompiled(Lua::Stitched);
    Expect(!g_compiledCalls[GMOD_OC_BOOLEAN] && !g_compiledCalls[GMOD_OC_TABLE], "no entity call is recorded with the switch off");
    const std::string calls = RunCompiled(Lua::WithEntityCalls);
    Expect(g_compiledCalls[GMOD_OC_BOOLEAN] > 0 && g_compiledCalls[GMOD_OC_TABLE] > 0, "both entity functions are recorded");
    Expect(interpreted.size() > 100000, "the program for compiled entity calls runs to its end");
    if (interpreted.size() <= 100000) printf("    %s\n", interpreted.c_str());
    Expect(stitched == interpreted && calls == interpreted, "compiled entity calls give the shipped answers and errors");
    struct Timed { const char* name; double stitched, hooked, asked; } timed[] = { { "Entity:IsValid" }, { "Entity:GetTable" }, { "field of an entity" } };
    for (int what = 0; what < static_cast<int>(std::size(timed)); what++) timed[what].stitched = CompiledNanoseconds(Lua::Stitched, what);
    Expect(hookAll(), "all hooks go in");
    for (int what = 0; what < static_cast<int>(std::size(timed)); what++)
    {
        timed[what].hooked = CompiledNanoseconds(Lua::Stitched, what);
        timed[what].asked = CompiledNanoseconds(Lua::WithEntityCalls, what);
    }
    g_compiledCalls[GMOD_OC_TABLE] = 0;
    Expect(RunCompiled(Lua::WithEntityCalls) == interpreted && g_compiledCalls[GMOD_OC_TABLE] > 0, "the same with the C functions hooked");
    unhookAll();
    const std::pair<size_t, size_t> goesThrough[] = {   // a function, and what it is no longer known with when somebody patched that
        { compiled::RvaIsValid, compiled::RvaIsValid }, { compiled::RvaIsValid, args::RvaEntity }, { compiled::RvaGetTable, compiled::RvaLuaTable },
        { compiled::RvaGetPos, compiled::RvaAbsOrigin }, { compiled::RvaGetPos, entsgetall::RvaObjPush }, { compiled::RvaGetClass, compiled::RvaClassName } };
    for (auto [function, rva] : goesThrough)
    {
        unsigned char shipped[8], patched[8];
        memcpy(shipped, g_client + rva, 8);
        memcpy(patched, shipped, 8);
        patched[7] ^= 1;
        GmodObjectCall call;
        api.settop(g_L, 0);
        NewBlock(&g_world.handles[0], TypeEntity, "Entity");
        Expect(compiled::ObjectCall(g_L, Shipped<LuaFn>(function), &call), "the shipped function is known");
        WriteEntry(g_client + rva, patched);
        Expect(!compiled::ObjectCall(g_L, Shipped<LuaFn>(function), &call), "a patched function is not known");
        WriteEntry(g_client + rva, shipped);
    }
    for (const Timed& call : timed)
        printf("%-20s %6.1f ns stitched, %6.1f ns with lua_c_calls -> %6.1f ns in the trace\n", call.name, call.stitched, call.hooked, call.asked);
    CompareLoops(hookAll, unhookAll);

    SetMode(Lua::Stitched);
    gmod_set_jitevent(nullptr);
    real[SlotErrorFormat / 8] = errorFormat;
    VirtualProtect(real + SlotErrorFormat / 8, sizeof(void*), old, &old);
    g_iface.vt = testVtable;
    g_ifaceVt = testVtable;
}

unsigned char* MemoryBelow(unsigned char* module)
{
    void* mem = nullptr;
    for (uintptr_t at = (reinterpret_cast<uintptr_t>(module) - 0x10000000) & ~uintptr_t(0xFFFF); !mem && at < reinterpret_cast<uintptr_t>(module); at += 0x10000)
        mem = VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    return static_cast<unsigned char*>(mem);
}

bool LoadTestApi(HMODULE lua)
{
    bool all = true;
    auto get = [&](const char* name, auto& fn) { fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(lua, name)); all &= fn != nullptr; };
    get("luaL_newstate", t.newstate); get("luaL_openlibs", t.openlibs); get("luaL_loadbuffer", t.loadbuffer); get("lua_pcall", t.pcall);
    get("lua_pushcclosure", t.pushcclosure); get("lua_pushnil", t.pushnil); get("lua_pushlightuserdata", t.pushlightuserdata);
    get("lua_setfield", t.setfield); get("lua_rawseti", t.rawseti); get("luaL_unref", t.unref); get("lua_gettop", t.gettop); get("lua_error", t.error);
    get("lua_objlen", t.objlen); get("lua_newthread", t.newthread); get("lua_topointer", t.topointer); get("lua_tolstring", t.tolstring);
    get("luaL_newmetatable_type", t.newmetatable_type); get("lua_gc", t.gc);
    get("lua_newuserdata", t.newuserdata); get("lua_setmetatable", t.setmetatable);
    return all;
}
}

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool newVm = argc > 1 && !strcmp(argv[1], "newvm");
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    HMODULE luaModule = LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\lua_shared.dll");
    g_client = reinterpret_cast<unsigned char*>(LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\client.dll"));
    SetDllDirectoryW(nullptr);
    auto shared = reinterpret_cast<unsigned char*>(luaModule);
    if (!shared || !g_client || !LoadTestApi(luaModule)) { printf("Lua C calls: FAILED (the game's modules do not load)\n"); return 1; }
    char swap[200] = "";
    if (newVm && !luavm::Install(luaModule, swap, sizeof swap)) { printf("Lua C calls: FAILED (VM swap: %s)\n", swap); return 1; }
    printf("on %s\n", newVm ? swap : "GMod's own Lua VM");
    const char* why = BindApi(luaModule);
    if (!why) why = CheckCommon(g_client, shared);
    for (const Site& s : Sites)
        if (!why && !Known(s, g_client)) why = s.name;
    if (why) { printf("Lua C calls: FAILED (%s)\n", why); return 1; }

    // Shipped warnings go to the log the outcomes are compared by.
    using Spew = int (*)(int, const char*);
    if (auto setSpew = reinterpret_cast<void (*)(Spew)>(GetProcAddress(GetModuleHandleW(L"tier0.dll"), "SpewOutputFunc")))
        setSpew([](int, const char* text) { g_log += std::string("[message ") + text + "]"; return 1; });

    Bind(g_client, shared);
    static void* ifaceVtable[0x500 / 8];
    memcpy(ifaceVtable, g_ifaceVt, sizeof ifaceVtable);
    ifaceVtable[SlotErrorFormat / 8] = Code(&LoggedErrorFormat);   // the shipped one needs the game around it
    g_ifaceVt = ifaceVtable;
    g_L = t.newstate();
    t.openlibs(g_L);
    g_iface.vt = ifaceVtable;
    g_iface.L = g_L;
    At<void*>(g_L, 0x78) = &g_iface;
    At<void*>(g_client, entsgetall::RvaGLua) = &g_iface;
    At<int>(g_client, entsgetall::RvaGen) = Gen;
    At<void*>(g_client, args::RvaEntitySlots) = g_world.slots.data();
    g_other = t.newthread(g_L); Ref();
    At<void*>(g_other, 0x78) = &g_iface;
    api.pushvalue(g_L, -10002); g_globals = ObjectFor(Ref(), TypeTable);
    At<void*>(&g_iface, IfaceGlobals) = &g_globals;

    // The Vector metatable as the game registers it: C functions of client.dll.
    t.newmetatable_type(g_L, "Vector", TypeVector);
    for (auto [name, rva] : { std::pair{ "__index", index::RvaVector }, std::pair{ "DistToSqr", RvaVectorDistToSqr }, std::pair{ "__sub", RvaVectorSub } })
    {
        t.pushcclosure(g_L, Shipped<LuaFn>(rva), 0);
        t.setfield(g_L, -2, name);
    }
    g_vectorMeta = ObjectFor(Ref(), TypeTable);
    At<void*>(&g_iface, IfaceMetaTables + TypeVector * 8) = &g_vectorMeta;
    MetaType& vectorType = At<MetaType>(g_client, index::RvaVectorMeta);
    vectorType.name = "Vector";
    vectorType.type = TypeVector;

    BuildEntities();
    BuildValues();
    BuildGame();
    // A userdata whose metatable answers through __index: metatable lookups that run Lua functions.
    NewBlock(nullptr, TypeOther, "Logged");
    api.getmetatable(g_L, -1);
    RunChunk("return {}", 1);
    t.pushcclosure(g_L, LoggedIndex, 0);
    t.setfield(g_L, -2, "__index");
    t.setmetatable(g_L, -2);
    api.settop(g_L, -2);
    g_pool.insert(g_pool.begin() + 1, Ref());
    SetGlobalNull(0);
    api.pushstring(g_L, "x");
    g_xKey = Ref();

    // Until they are hooked, a rewrite passes on to the shipped entry itself.
    for (Site& s : Sites) *s.orig = g_client + s.rva;
    unsigned char* stubs = MemoryBelow(g_client);
    auto hookAll = [&]
    {
        bool hooked = stubs != nullptr;
        for (size_t i = 0; hooked && i < SiteCount; i++) hooked = Hook(Sites[i], g_client, stubs + i * StubSize);
        return hooked;
    };
    auto unhookAll = [] { for (Site& s : Sites) Expect(!Unhook(s), "a hook comes out"); };
    t.gc(g_L, GcStop, 0);
    CompareArguments();
    ComparePushes();
    CompareFields();
    CompareIndex();
    ComparePolygons();
    const std::vector<WholeCall> wholeCalls = MakeWholeCalls();
    const std::vector<int> wholeFree = MakeFreeReferences(16);
    const std::vector<Outcome> wholeShipped = RunWholeCalls(wholeCalls, wholeFree);
    Expect(hookAll(), "all hooks go in");
    CompareWholeCalls(wholeCalls, wholeShipped, RunWholeCalls(wholeCalls, wholeFree));
    unhookAll();
    t.gc(g_L, GcRestart, 0);

    const std::string luaShipped = RunLuaCheck();
    LuaObject table = TableObject(false);
    // Shipped and rewritten in turns, the best of each: the PC and the collector are not quiet.
    std::vector<double> before(std::size(TimedNames), 1e9), after = before;
    auto keepBest = [&](std::vector<double>& best) { const std::vector<double> now = TimeEntries(table); for (size_t i = 0; i < best.size(); i++) best[i] = min(best[i], now[i]); };
    g_timing = true;
    for (int round = 0; round < 5; round++)
    {
        keepBest(before);
        Expect(hookAll(), "all hooks go in");
        keepBest(after);
        if (round < 4) unhookAll();
    }
    g_timing = false;
    t.gc(g_L, GcRestart, 0);
    for (const Site& s : Sites) Expect(!Known(s, g_client), "a hooked function is not hooked again");
    const std::string luaHooked = RunLuaCheck();
    Expect(luaShipped == luaHooked && luaShipped.size() > 10000, "Lua code gets the same answers and errors through the hooks");
    if (luaShipped.size() <= 10000) printf("    %s\n", luaShipped.c_str());

    const std::vector<std::string> entriesHooked = CallEntries(table);
    // Another interface than the client's goes to the shipped code, through every trampoline.
    g_ifaceVt = nullptr;
    Expect(RunLuaCheck() == luaShipped, "an unknown interface runs the shipped functions");
    const std::vector<std::string> entriesTrampoline = CallEntries(table);
    g_ifaceVt = ifaceVtable;

    // A hook another module put over ours stays.
    unsigned char ours[8], theirs[8] = { 0xE9, 1, 2, 3, 4, 0x90, 0x90, 0x90 };
    memcpy(ours, Sites[0].at, 8);
    WriteEntry(Sites[0].at, theirs);
    Expect(Unhook(Sites[0]) && !memcmp(Sites[0].at, theirs, 8), "a later hook of another module is left alone");
    WriteEntry(Sites[0].at, ours);
    unhookAll();
    for (const Site& s : Sites) Expect(Known(s, g_client), "removal restores the original bytes");
    const std::vector<std::string> entriesShipped = CallEntries(table);
    Expect(entriesHooked == entriesShipped, "every hooked entry answers as the shipped one");
    Expect(entriesTrampoline == entriesShipped, "every trampoline runs the shipped function");

    if (newVm) CompareCompiled(shared, hookAll, unhookAll);

    for (size_t i = 0; i < before.size(); i++) printf("%-20s %6.1f ns -> %6.1f ns\n", TimedNames[i], before[i], after[i]);
    printf("Lua C calls: %s\n", g_failures ? "FAILED" : "shipped functions and rewrites cannot be told apart");
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_failures ? 1 : 0);   // client.dll's exit code expects the engine
}
