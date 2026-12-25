// Offline test of the rewritten C functions Lua calls most (luac_*.h). GMod's own lua_shared.dll and
// client.dll are loaded and run on a real Lua state through GMod's CLuaInterface functions. Every
// shipped function and its rewrite get the same random and hostile arguments; the result, the whole
// Lua stack, the error text, the metamethods that ran and their order, the registry's free list, the
// CLuaObjects written and the memory taken must be the same (memory: not more). Then all of them are
// hooked and Lua code runs the game's own Vector functions through the shipped entries.
//   luaccalltest.exe          on GMod's own Lua VM
//   luaccalltest.exe newvm    on ours: lua_shared's exports lead to LuaJIT 2.1, as with lua_vm=1 in the game (luavm.h)
#include <windows.h>
#include <array>
#include <cstdio>
#include <functional>
#include <limits>
#include <random>
#include <string>
#include <vector>
#include "luac_calls.h"
#include "luavm.h"

namespace
{
using namespace luac;
using entsgetall::LuaFn;

constexpr int Gen = 5, TypeVector = 10, TypeOther = 21;
constexpr int GcStop = 0, GcRestart = 1, GcCount = 3, GcCountB = 4;
constexpr size_t RvaEntityVtable = 0x698620, RvaVectorDistToSqr = 0x14FC00, RvaVectorSub = 0x151430;
constexpr size_t VectorValue = 0x10;        // where the game keeps xyz in a Vector userdata
constexpr size_t IfaceMetaTables = 0x1B8;   // CLuaInterface's metatable objects by type
constexpr int EntityCount = 16;
constexpr size_t EntitySize = 0xA00;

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
    const char* key = api.type(L, 2) == 4 ? t.tolstring(L, 2, nullptr) : "?";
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

using Operation = std::function<void(bool rewrite)>;
const Operation* g_operation;
bool g_rewrite;
std::string g_result;   // what the operation returned

int RunOperation(lua_State* L)
{
    g_iface.L = L;
    (*g_operation)(g_rewrite);
    g_result += " | stack " + DescribeStack(L);
    return 0;
}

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
    if (failed) text += " | error " + std::string(t.tolstring(g_L, -1, nullptr));
    text += g_iface.L == g_other ? " | on the coroutine " + DescribeStack(g_other) : "";
    api.settop(g_L, 0);
    api.rawgeti(g_L, RegistryIndex, push::FreeList);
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
    void* ownPushVtable[0x100];
    unsigned char* At(int i) { return memory.data() + i * EntitySize; }
} g_world;

void BuildEntities()
{
    auto vtable = reinterpret_cast<void**>(g_client + RvaEntityVtable);
    memcpy(g_world.ownPushVtable, vtable, sizeof g_world.ownPushVtable);
    g_world.ownPushVtable[0x570 / 8] = Code(&LoggedEntityPush);
    for (int i = 0; i < EntityCount; i++)
    {
        unsigned char* entity = g_world.At(i);
        const unsigned slot = i * 37 + 1, serial = i * 5 + 3;
        g_world.handles[i] = slot | serial << args::SerialShift;
        At<void*>(entity, 0) = i % 5 == 4 ? g_world.ownPushVtable : vtable;
        At<int>(entity, 0x900) = i;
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
                              "return 'throws'", "return 'missing'", "return '1'", "return {}", "return function() end", "return coroutine.create(function() end)", "return print" })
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
    RunChunk("return { yes = true, no = false, zero = 0, half = 2.9, big = 1e20, below = -3.7, text = 'text', table = {}, call = print, wrap = 4294967301 }", 1);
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
                if (!freeEntry) { api.pushnumber(g_iface.L, 0); t.rawseti(g_iface.L, RegistryIndex, push::FreeList); }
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

void CompareFields()
{
    Tally typed{ "typed field" }, number{ "number field" }, boolean{ "boolean field" }, object{ "object field" }, byStack{ "field by stack key" };
    LuaObject objects[] = { TableObject(false), TableObject(true), ObjectFor(g_pool[1], LuaBoolean), ObjectFor(-1, TypeNil) };
    static int fallback;
    for (int n = 0; n < 20000; n++)
    {
        LuaObject& from = objects[Pick(20) ? Pick(2) : 2 + Pick(2)];
        const char* key = FieldNames[Pick(static_cast<int>(std::size(FieldNames)))];
        const std::vector<int> arguments = RandomArguments(3);
        const std::string what = std::string(key) + (&from == &objects[1] ? " with __index" : "");
        const int type = std::array<int, 6>{ TypeVector, TypeEntity, TypeOther, 7, 0, 5 }[Pick(6)];
        Compare(typed, [&](bool rewrite) { g_result = Hex((rewrite ? &fields::Typed : Shipped<fields::TypedFn>(fields::RvaTyped))(&from, key, type, &fallback)); }, arguments, what);
        Compare(number, [&](bool rewrite) { g_result = std::to_string((rewrite ? &fields::Int : Shipped<fields::IntFn>(fields::RvaInt))(&from, key, 1234)); }, arguments, what);
        const bool otherwise = Pick(2) != 0;
        Compare(boolean, [&](bool rewrite) { g_result = std::to_string((rewrite ? &fields::Bool : Shipped<fields::BoolFn>(fields::RvaBool))(&from, key, otherwise)); }, arguments, what);
        const bool holds = Pick(2) != 0;   // the object written already has a reference
        static LuaObject out = ObjectFor(-1, TypeNil);
        Compare(object, [&](bool rewrite)
        {
            if (out.ref != -1) t.unref(g_L, RegistryIndex, out.ref);   // left behind by an error
            out = ObjectFor(-1, TypeNil);
            if (holds) { api.pushnumber(g_iface.L, 9); out.ref = api.ref(g_iface.L, RegistryIndex); out.type = LuaNumber; }
            (rewrite ? &fields::Object : Shipped<fields::ObjectFn>(fields::RvaObject))(&from, key, &out);
            char text[96];
            snprintf(text, sizeof text, "%d type %d ref %d gen %d ", out.isUserdata, out.type, out.ref, out.gen);
            g_result = text;
            if (out.ref != -1)
            {
                api.rawgeti(g_L, RegistryIndex, out.ref); g_result += Describe(g_L, -1); api.settop(g_L, -2);
                t.unref(g_L, RegistryIndex, out.ref);
                out.ref = -1;
            }
        }, arguments, what);
        const int index = 1 + Pick(3);
        Compare(byStack, [&](bool rewrite) { g_result = std::to_string((rewrite ? &fields::ByStack : Shipped<fields::ByStackFn>(fields::RvaByStack))(&from, index)); }, arguments, what);
    }
    for (const Tally& tally : { typed, number, boolean, object, byStack }) Report(tally);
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

// ---- time ----
double Nanoseconds(const std::vector<int>& arguments, const std::function<void(lua_State*)>& call)
{
    static const std::function<void(lua_State*)>* s_call;
    s_call = &call;
    constexpr int Repeats = 100000;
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
        QueryPerformanceCounter(&start);
        t.pcall(g_L, static_cast<int>(arguments.size()), 0, 0);
        QueryPerformanceCounter(&end);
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
    };
}
const char* const TimedNames[] = { "typed argument", "entity argument", "entity push", "NULL push", "typed field", "number field", "boolean field", "object field",
                                   "field by stack key", "Vector.__index x", "Vector:DistToSqr", "Vector - Vector" };

// Lua code on the game's own Vector functions: values, types, metatables, identity, errors.
const char LuaCheck[] = R"(
local a, b, out = ...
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
local info = debug.getinfo(getmetatable(a).__index)
add(info.what, info.short_src, info.nups, info.currentline)
return table.concat(out, '\n')
)";
std::string RunLuaCheck()
{
    t.loadbuffer(g_L, LuaCheck, sizeof LuaCheck - 1, "=check");
    api.rawgeti(g_L, RegistryIndex, g_pool[g_pool.size() - 1]);
    api.rawgeti(g_L, RegistryIndex, g_pool[g_pool.size() - 2]);
    RunChunk("return {}", 1);
    g_iface.L = g_L;
    t.pcall(g_L, 3, 1, 0);
    const char* text = t.tolstring(g_L, -1, nullptr);
    std::string result = text ? text : "no result";
    api.settop(g_L, 0);
    return result;
}

// One call of every function through its shipped entry, with valid and with wrong input.
std::vector<std::string> CallEntries(LuaObject& table)
{
    static LuaObject out;
    const int vector = g_pool.back(), entity = g_world.objects[0].ref, number = g_pool[3];
    std::vector<std::string> answers;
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
    call({ g_xKey }, [&](bool) { g_result = std::to_string(Shipped<fields::ByStackFn>(fields::RvaByStack)(&table, 1)); });
    return answers;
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
    t.gc(g_L, GcStop, 0);
    CompareArguments();
    ComparePushes();
    CompareFields();
    CompareIndex();
    t.gc(g_L, GcRestart, 0);

    const std::string luaShipped = RunLuaCheck();
    LuaObject table = TableObject(false);
    unsigned char* stubs = MemoryBelow(g_client);
    auto hookAll = [&]
    {
        bool hooked = stubs != nullptr;
        for (size_t i = 0; hooked && i < SiteCount; i++) hooked = Hook(Sites[i], g_client, stubs + i * StubSize);
        return hooked;
    };
    // Shipped and rewritten in turns, the best of each: the PC and the collector are not quiet.
    std::vector<double> before(std::size(TimedNames), 1e9), after = before;
    auto keepBest = [&](std::vector<double>& best) { const std::vector<double> now = TimeEntries(table); for (size_t i = 0; i < best.size(); i++) best[i] = min(best[i], now[i]); };
    for (int round = 0; round < 5; round++)
    {
        keepBest(before);
        Expect(hookAll(), "all hooks go in");
        keepBest(after);
        if (round < 4) for (Site& s : Sites) Expect(!Unhook(s), "a hook comes out");
    }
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
    for (Site& s : Sites) Expect(!Unhook(s), "a hook comes out");
    for (const Site& s : Sites) Expect(Known(s, g_client), "removal restores the original bytes");
    const std::vector<std::string> entriesShipped = CallEntries(table);
    Expect(entriesHooked == entriesShipped, "every hooked entry answers as the shipped one");
    Expect(entriesTrampoline == entriesShipped, "every trampoline runs the shipped function");

    for (size_t i = 0; i < before.size(); i++) printf("%-20s %6.1f ns -> %6.1f ns\n", TimedNames[i], before[i], after[i]);
    printf("Lua C calls: %s\n", g_failures ? "FAILED" : "shipped functions and rewrites cannot be told apart");
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_failures ? 1 : 0);   // client.dll's exit code expects the engine
}
