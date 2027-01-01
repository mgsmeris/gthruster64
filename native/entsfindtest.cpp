// Offline test of ents.GetAll, ents.FindByClass and C_BaseEntity::GetClassname (entsgetall.h, entsfind.h).
// GMod's own lua_shared.dll and client.dll are loaded; they run whole, from the C function Lua calls, on a real Lua state,
// over a client entity list made here. Its entities have the real vtables of all of client.dll's entity classes and real
// CLuaObjects; the network string table is a stand-in. Every call is made by the shipped functions first
// and again with the rewrites hooked. Compared: errors, messages, every pair in the order of next, the size of the table's array
// and hash part, the same after scripts have changed the table, the static buffer for class names, and the registry.
//   entsfindtest.exe          on GMod's own Lua VM
//   entsfindtest.exe newvm    on ours
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <random>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include "entsfind.h"
#include "luavm.h"

namespace
{
using entsgetall::At;
using entsgetall::LuaFn;
using entsgetall::RegistryIndex;

constexpr int Gen = 5, MostEntities = 2500;
constexpr size_t RvaFindByClassBinding = 0xCF5D0;
constexpr size_t SlotErrorFormat = 0x388, SlotCreateTable = 0x3C8;
constexpr size_t EntitySize = 0x2C00, EntHandle = 0x100, EntNumber = 0x1E00;
constexpr size_t ListHead = 0x80008, ListCounter = 0x80028, NodeSize = 0x20, NodeNext = 0x18;
constexpr size_t TableHashMask = 0x34;

struct TestApi
{
    lua_State* (*newstate)();
    void (*openlibs)(lua_State*);
    int (*loadbuffer)(lua_State*, const char*, size_t, const char*);
    int (*pcall)(lua_State*, int, int, int);
    void (*pushcclosure)(lua_State*, LuaFn, int);
    void (*pushnil)(lua_State*);
    void (*pushnumber)(lua_State*, double);
    void (*pushlstring)(lua_State*, const char*, size_t);
    void (*pushvalue)(lua_State*, int);
    void (*createtable)(lua_State*, int, int);
    void* (*newuserdata)(lua_State*, size_t);
    void* (*touserdata)(lua_State*, int);
    void (*rawgeti)(lua_State*, int, int);
    void (*rawseti)(lua_State*, int, int);
    int (*ref)(lua_State*, int);
    void (*settop)(lua_State*, int);
    int (*gettop)(lua_State*);
    int (*next)(lua_State*, int);
    int (*type)(lua_State*, int);
    double (*tonumber)(lua_State*, int);
    size_t (*objlen)(lua_State*, int);
    const char* (*tolstring)(lua_State*, int, size_t*);
    int (*gc)(lua_State*, int, int);
} t;

struct Iface { void** vt; lua_State* L; unsigned char rest[0x1000]; } g_iface;
struct LuaObject { void* vt; bool isUserdata; unsigned char pad[3]; int type, ref, gen; };
static_assert(sizeof(LuaObject) == 0x18);

unsigned char* g_client;
unsigned char* g_shared;
lua_State* g_L;
std::string g_log;
int g_failures, g_cases;
std::mt19937 g_random(20270101);

int Pick(int n) { return static_cast<int>(g_random() % static_cast<unsigned>(n)); }
void Expect(bool ok, const std::string& what)
{
    if (ok) return;
    if (++g_failures <= 20) printf("  FAIL: %s\n", what.c_str());
}

// ---- the entities ----

struct World
{
    std::vector<unsigned char> memory = std::vector<unsigned char>(size_t(MostEntities) * EntitySize);
    std::vector<LuaObject> objects = std::vector<LuaObject>(MostEntities);
    std::vector<int> references;                       // registry references of the entities' userdata
    std::vector<unsigned char> list = std::vector<unsigned char>(0x80100);
    std::vector<void*> vtables, scriptVtables;         // client.dll's entity classes
    void* oddPush[0x100];
    void* noEntity[0x100];
    int count = 0, counted = 0;
    unsigned char* Entity(int i) { return memory.data() + size_t(i) * EntitySize; }
} g_world;

const char* const Names[] = { "prop_physics", "PROP_Physics", "prop_dynamic", "player", "gmod_hands", "viewmodel", "", "a*b", "what?", "class C_BaseFlex", "worldspawn",
                              "prop_door_rotating", "func_button", "abcabcabd", "aaa", "env_sprite" };
const char* StringOf(void*, int index) { return index % 29 == 0 ? nullptr : Names[index % std::size(Names)]; }
int CountEntities(void*, int) { return g_world.counted; }
void PushOdd(void* entity) { t.pushnumber(g_iface.L, -At<int>(entity, EntNumber)); }

void FindVtables()
{
    const auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_client);
    const auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(g_client + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, section++)
    {
        if (strncmp(reinterpret_cast<const char*>(section->Name), ".rdata", 6)) continue;
        for (size_t at = 0x5F0; at + 8 <= section->Misc.VirtualSize; at += 8)
        {
            unsigned char* vtable = g_client + section->VirtualAddress + at - 0x5F0;
            if (At<void*>(vtable, 0x5F0) != g_client + entsgetall::RvaLuaEntity || At<void*>(vtable, 0x570) != g_client + entsgetall::RvaEntPush) continue;
            (At<void*>(vtable, entsfind::SlotScriptName) == g_client + entsfind::RvaNoScriptName ? g_world.vtables : g_world.scriptVtables).push_back(vtable);
        }
    }
    memcpy(g_world.oddPush, static_cast<void**>(g_world.vtables[0]) - 1, sizeof g_world.oddPush);
    memcpy(g_world.noEntity, static_cast<void**>(g_world.vtables[0]) - 1, sizeof g_world.noEntity);
    g_world.oddPush[1 + 0x570 / 8] = reinterpret_cast<void*>(&PushOdd);
    g_world.noEntity[1 + 0x38 / 8] = reinterpret_cast<void*>(+[](void*) -> void* { return nullptr; });
}

// hostile: some entities without a Lua object, with another push or none at all behind the node. The list is in any order, or
// mostly in the order of the slots, as after a full update in the game.
enum class Order { Any, MostlySlots };
void BuildWorld(int count, bool hostile, Order listOrder)
{
    static void* counterVtable[8] = {};
    counterVtable[5] = reinterpret_cast<void*>(&CountEntities);

    World& w = g_world;
    std::fill(w.list.begin(), w.list.end(), static_cast<unsigned char>(0));
    std::fill(w.memory.begin(), w.memory.begin() + ptrdiff_t(count * EntitySize), static_cast<unsigned char>(0));
    w.count = count;
    const int kinds = 1 + Pick(60);
    std::vector<int> order(count);
    for (int i = 0; i < count; i++) order[i] = i;
    if (listOrder == Order::Any) std::shuffle(order.begin(), order.end(), g_random);
    else for (int i = 0; i < count / 20; i++) std::swap(order[Pick(count)], order[Pick(count)]);
    unsigned char* link = w.list.data() + ListHead;
    int listed = 0;
    for (int i : order)
    {
        unsigned char* entity = w.Entity(i);
        const int slot = i * 5 + 1, kind = Pick(kinds);
        const bool scripted = kind % 6 == 5;
        At<void*>(entity, 0) = scripted ? w.scriptVtables[kind % w.scriptVtables.size()] : w.vtables[kind * 13 % w.vtables.size()];
        if (scripted)   // the class keeps its name in the entity: the shipped function says where
            strcpy_s(const_cast<char*>(reinterpret_cast<const char* (*)(void*)>(entsgetall::Slot(entity, entsfind::SlotScriptName))(entity)), 32, kind % 12 == 5 ? "" : "sent_Ball");
        if (kind % 3 == 1) At<int>(entity, entsfind::EntClassIndex) = Pick(40) == 0 ? 0x10000 + kind : kind;
        At<uint32_t>(entity, EntHandle) = uint32_t(slot) | uint32_t(i & 0xFF) << 14;
        At<int>(entity, EntNumber) = i + 1;
        if (Pick(12) == 0) entity[entsgetall::EntFlags] = 1;
        LuaObject& object = w.objects[i];
        object = { g_client + entsgetall::RvaObjVt, false, {}, entsgetall::TypeEntity, w.references[i], Gen };
        At<void*>(entity, entsgetall::EntLuaObj) = &object;
        if (hostile && Pick(40) == 0)
            switch (Pick(6))
            {
            case 0: object.ref = -1; break;
            case 1: At<void*>(entity, entsgetall::EntLuaObj) = nullptr; break;
            case 2: At<void*>(entity, 0) = w.oddPush + 1; break;
            case 3: At<void*>(entity, 0) = w.noEntity + 1; break;
            case 4: object.gen = Gen; object.ref = w.references[(i + 1) % MostEntities]; break;
            default: object.ref = 0x7FFFFF; break;   // beyond the registry's array: nil
            }
        unsigned char* node = w.list.data() + 8 + size_t(slot) * NodeSize;
        At<void*>(node, 0) = hostile && Pick(50) == 0 ? nullptr : entity;
        if (At<void*>(node, 0)) listed++;
        At<void*>(link, 0) = node;
        link = node + NodeNext;
    }
    At<void*>(w.list.data(), ListCounter) = counterVtable;
    w.counted = Pick(4) ? listed : Pick(listed + 1);
}

// ---- calls ----

struct Argument { enum Kind { Missing, Nil, Number, Text, Table } kind; double number; std::string text; };
struct Call { const char* name; size_t rva; std::vector<Argument> arguments; int change; };

Argument Text(const char* text) { return { Argument::Text, 0, text }; }

void Push(const Argument& a)
{
    switch (a.kind)
    {
    case Argument::Number: t.pushnumber(g_L, a.number); break;
    case Argument::Text: t.pushlstring(g_L, a.text.data(), a.text.size()); break;
    case Argument::Table: t.createtable(g_L, 0, 0); break;
    default: t.pushnil(g_L);
    }
}

void DescribeTable(std::string& out)
{
    const uint64_t value = entsgetall::TopValue(g_L);
    const void* table = reinterpret_cast<const void*>(value & ((1ull << entsgetall::AddressBits) - 1));
    char text[80];
    snprintf(text, sizeof text, "{array %u hash %u length %zu:", entsgetall::ArrayOf(value).size, At<uint32_t>(table, TableHashMask), t.objlen(g_L, -1));
    out += text;
    t.pushnil(g_L);
    while (t.next(g_L, -2))
    {
        const int type = t.type(g_L, -1);
        snprintf(text, sizeof text, " %g=%d:%p:%g", t.tonumber(g_L, -2), type, t.touserdata(g_L, -1), type == 3 ? t.tonumber(g_L, -1) : 0);
        out += text;
        t.settop(g_L, -2);
    }
    out += "}";
}

// Making a table can start a collector step, and that the __gc functions of scripts. This one, run once in some of the calls,
// searches and removes an entity: its memory must not be read any more.
void (*g_createTable)(void*, int, int);
bool g_finalize;
int g_finalized;
unsigned char* g_removed;
void* g_removedVtable;
void CreateTableWithFinalizer(void* iface, int arraySize, int hashSize)
{
    if (std::exchange(g_finalize, false))
    {
        g_finalized++;
        for (size_t rva : { entsgetall::RvaFn, RvaFindByClassBinding })
        {
            t.pushcclosure(g_L, reinterpret_cast<LuaFn>(g_client + rva), 0);
            Push(Text("*o*"));
            Expect(!t.pcall(g_L, 1, 0, 0), "a search inside a __gc function runs");
        }
        unsigned char*& head = At<unsigned char*>(g_world.list.data(), ListHead);
        if (head && At<void*>(head, 0))
        {
            g_removed = head;
            unsigned char* entity = At<unsigned char*>(head, 0);
            g_removedVtable = std::exchange(At<void*>(entity, 0), nullptr);
            head = At<unsigned char*>(head, NodeNext);
        }
    }
    g_createTable(iface, arraySize, hashSize);
}
void PutBackRemoved()
{
    if (!g_removed) return;
    At<void*>(At<void*>(g_removed, 0), 0) = g_removedVtable;
    At<unsigned char*>(g_world.list.data(), ListHead) = std::exchange(g_removed, nullptr);
}

std::string Run(const Call& call)
{
    g_finalize = call.change % 3 == 0;
    g_log.clear();
    t.settop(g_L, 0);
    memset(g_client + entsfind::RvaNameBuffer, 0x55, 8);
    t.pushcclosure(g_L, reinterpret_cast<LuaFn>(g_client + call.rva), 0);
    int count = 0;
    for (const Argument& a : call.arguments)
        if (a.kind != Argument::Missing) { Push(a); count++; }
    std::string out;
    const int failed = t.pcall(g_L, count, 1, 0);
    PutBackRemoved();
    g_finalize = false;
    if (failed) out = std::string("error ") + t.tolstring(g_L, -1, nullptr);
    else if (t.type(g_L, -1) != 5) out = "type " + std::to_string(t.type(g_L, -1));
    else
    {
        DescribeTable(out);
        // What a script does to the table afterwards: holes, more entries, a length with holes.
        const int length = static_cast<int>(t.objlen(g_L, -1));
        std::mt19937 change(static_cast<unsigned>(call.change));
        for (int i = 0; i < 6; i++)
        {
            const int key = static_cast<int>(change() % static_cast<unsigned>(length + 8)) + (i % 2 ? 1 : (std::max)(1, length - 3));
            if (change() % 2) t.pushnil(g_L); else t.pushnumber(g_L, i);
            t.rawseti(g_L, -2, key);
        }
        DescribeTable(out);
    }
    out += " | log " + g_log + " | buffer " + std::string(reinterpret_cast<char*>(g_client + entsfind::RvaNameBuffer), 8);
    t.settop(g_L, 0);
    t.rawgeti(g_L, RegistryIndex, 0);
    out += " | registry " + std::to_string(t.tonumber(g_L, -1)) + " " + std::to_string(t.objlen(g_L, RegistryIndex));
    t.settop(g_L, 0);
    return out;
}

Argument Number(double number) { return { Argument::Number, number, "" }; }

Call RandomCall()
{
    static const char* const Patterns[] = { "*", "prop_*", "PROP_PHYSICS", "player", "", "**", "?", "*a*b*d", "abc*abd", "*physics", "sent_ball", "SENT_*", "class*", "*?", "a?a", "a\\*b",
                                            "*_*_*", "wh*?", "class C_Base*", "C_*", "env_sprite*", "nothing" };
    Call call = { "ents.GetAll", entsgetall::RvaFn, {}, Pick(1 << 30) };
    const int what = Pick(4);
    if (what < 3)
    {
        call.name = "ents.FindByClass"; call.rva = RvaFindByClassBinding;
        std::string random;
        for (int i = Pick(8); i > 0; i--) random += "*?abcprsP_ny"[Pick(12)];
        const int kind = Pick(24);
        call.arguments = { kind == 0 ? Argument{} : kind == 1 ? Argument{ Argument::Nil } : kind == 2 ? Argument{ Argument::Table } : kind == 3 ? Number(Pick(9)) :
                           kind < 12 ? Text(random.c_str()) : Text(Patterns[Pick(static_cast<int>(std::size(Patterns)))]) };
    }
    return call;
}

// The names of all entities as the shipped and the rewritten GetClassname give them; a name in the entity or the string table is
// returned where it lies, the others in the buffer.
std::string NamesOfWorld()
{
    std::string out;
    for (int i = 0; i < g_world.count; i++)
    {
        const char* name = reinterpret_cast<const char* (*)(void*)>(g_client + entsfind::ClassNameSite.rva)(g_world.Entity(i));
        char text[24];
        snprintf(text, sizeof text, "%p ", static_cast<const void*>(name));
        out += text + std::string(name) + ";";
    }
    return out;
}

// The shipped one needs the game around it. It is told a wrong argument type and returns.
void LoggedErrorFormat(void*, const char* format, const char* a, const char* b)
{
    char text[256];
    snprintf(text, sizeof text, format, a, b);
    g_log += std::string("[error ") + text + "]";
}

unsigned char* g_getAllStub;
const char* HookAll()
{
    if (const char* why = entsgetall::CheckSite(g_client, g_shared, reinterpret_cast<void*>(t.rawgeti))) return why;
    if (const char* why = entsfind::Install(g_client)) return why;
    return entsgetall::HookSite(g_client, g_getAllStub) ? nullptr : "ents.GetAll could not be hooked";
}
void UnhookAll()
{
    const char* why = entsfind::Remove();
    Expect(!why, why ? why : "");
    Expect(entsgetall::Unhook(g_client) && !entsgetall::CheckSite(g_client, g_shared, reinterpret_cast<void*>(t.rawgeti)), "ents.GetAll is as shipped after the removal");
}

void Compare()
{
    int plainFound = 0;
    for (int world = 0; world < 60; world++)
    {
        BuildWorld(world < 10 ? world : 1 + Pick(world % 10 == 0 ? MostEntities : 300), world % 3 == 2, Order::Any);
        std::vector<Call> calls;
        for (int i = 0; i < 120; i++) calls.push_back(RandomCall());
        std::vector<std::string> shipped;
        for (const Call& call : calls) shipped.push_back(Run(call));
        const std::string names = NamesOfWorld();
        if (world % 4 == 1) entsgetall::BindStack(nullptr, nullptr);   // every value through the Lua API
        else entsgetall::BindStack(t.pushvalue, t.settop);
        const char* why = HookAll();
        Expect(!why, why ? why : "");
        if (why) return;
        Expect(entsgetall::CheckSite(g_client, g_shared, reinterpret_cast<void*>(t.rawgeti)) && entsfind::Install(g_client), "nothing is rewritten twice");
        if (!entsfind::Installed()) { const char* again = entsfind::Install(g_client); Expect(!again, again ? again : ""); }
        for (size_t i = 0; i < calls.size(); i++)
        {
            const std::string ours = Run(calls[i]);
            g_cases++;
            if (world % 3 != 2 && ours.find("=7:") != std::string::npos) plainFound++;
            if (ours != shipped[i])
            {
                size_t at = 0;
                while (at < ours.size() && at < shipped[i].size() && ours[at] == shipped[i][at]) at++;
                at = at > 40 ? at - 40 : 0;
                Expect(false, std::string(calls[i].name) + " differs in world " + std::to_string(world) + "\n    shipped ..." + shipped[i].substr(at, 160) + "\n    ours    ..." + ours.substr(at, 160));
            }
        }
        Expect(NamesOfWorld() == names, "the class names are the shipped ones");
        g_cases += g_world.count;
        UnhookAll();
    }
    Expect(plainFound > 500, "most searches find entities");
    Expect(g_finalized > 1000, "__gc functions run inside the searches");
}

// ---- time ----

double Microseconds(const Call& call, bool emptyCaches)
{
    static std::vector<unsigned char> other(96 << 20);
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    std::vector<double> times;
    for (int i = 0; i < (emptyCaches ? 25 : 200); i++)
    {
        t.settop(g_L, 0);
        t.pushcclosure(g_L, reinterpret_cast<LuaFn>(g_client + call.rva), 0);
        for (const Argument& a : call.arguments) Push(a);
        if (emptyCaches) for (size_t at = 0; at < other.size(); at += 64) other[at]++;
        QueryPerformanceCounter(&start);
        t.pcall(g_L, static_cast<int>(call.arguments.size()), 1, 0);
        QueryPerformanceCounter(&end);
        times.push_back(double(end.QuadPart - start.QuadPart) * 1e6 / double(frequency.QuadPart));
    }
    std::sort(times.begin(), times.end());
    return times[times.size() / 2];
}
double NamesNanoseconds(bool emptyCaches, int kind)
{
    static std::vector<unsigned char> other(96 << 20);
    const auto name = reinterpret_cast<const char* (*)(void*)>(g_client + entsfind::ClassNameSite.rva);
    std::vector<unsigned char*> entities;
    for (int i = 0; i < g_world.count; i++)
    {
        unsigned char* e = g_world.Entity(i);
        const int its = At<int>(e, entsfind::EntClassIndex) ? 1 : entsfind::HasScriptName(e) ? 2 : 3;
        if (its == kind) entities.push_back(e);
    }
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    double best = 1e9;
    for (int i = 0; i < (emptyCaches ? 15 : 50); i++)
    {
        if (emptyCaches) for (size_t at = 0; at < other.size(); at += 64) other[at]++;
        QueryPerformanceCounter(&start);
        for (unsigned char* e : entities) name(e);
        QueryPerformanceCounter(&end);
        best = (std::min)(best, double(end.QuadPart - start.QuadPart) * 1e9 / double(frequency.QuadPart) / double(entities.size()));
    }
    return best;
}

void Time()
{
    BuildWorld(MostEntities, false, Order::MostlySlots);
    g_world.counted = MostEntities;
    const Call calls[] = {
        { "ents.GetAll", entsgetall::RvaFn, {}, 0 },
        { "ents.FindByClass(\"prop_physics\")", RvaFindByClassBinding, { Text("prop_physics") }, 0 },
        { "ents.FindByClass(\"prop_*\")", RvaFindByClassBinding, { Text("prop_*") }, 0 },
    };
    constexpr int Count = static_cast<int>(std::size(calls));
    double times[2][2][Count], names[2][2][4];
    for (int hooked = 0; hooked < 2; hooked++)
    {
        if (hooked) HookAll();
        for (int empty = 0; empty < 2; empty++)
        {
            for (int i = 0; i < Count; i++) times[hooked][empty][i] = Microseconds(calls[i], empty);
            for (int kind = 1; kind <= 3; kind++) names[hooked][empty][kind] = NamesNanoseconds(empty, kind);
        }
        if (hooked) UnhookAll();
    }
    printf("%d entities, shipped -> rewritten, median\n", MostEntities);
    for (int i = 0; i < Count; i++)
        printf("  %-34s caches warm %7.1f -> %6.1f us, caches emptied %7.1f -> %6.1f us\n", calls[i].name, times[0][0][i], times[1][0][i], times[0][1][i], times[1][1][i]);
    const char* const kinds[] = { "", "string table", "script class", "class map or type" };
    for (int kind = 1; kind <= 3; kind++)
        printf("  GetClassname, %-20s caches warm %7.1f -> %6.1f ns, caches emptied %7.1f -> %6.1f ns\n", kinds[kind], names[0][0][kind], names[1][0][kind], names[0][1][kind], names[1][1][kind]);
}

bool LoadTestApi(HMODULE lua)
{
    bool all = true;
    auto get = [&](const char* name, auto& fn) { fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(lua, name)); all &= fn != nullptr; };
    get("luaL_newstate", t.newstate); get("luaL_openlibs", t.openlibs); get("luaL_loadbuffer", t.loadbuffer); get("lua_pcall", t.pcall);
    get("lua_pushcclosure", t.pushcclosure); get("lua_pushnil", t.pushnil); get("lua_pushnumber", t.pushnumber); get("lua_pushlstring", t.pushlstring);
    get("lua_pushvalue", t.pushvalue); get("lua_createtable", t.createtable); get("lua_newuserdata", t.newuserdata); get("lua_touserdata", t.touserdata);
    get("lua_rawgeti", t.rawgeti); get("lua_rawseti", t.rawseti); get("luaL_ref", t.ref); get("lua_settop", t.settop); get("lua_gettop", t.gettop);
    get("lua_next", t.next); get("lua_type", t.type); get("lua_tonumber", t.tonumber); get("lua_objlen", t.objlen); get("lua_tolstring", t.tolstring); get("lua_gc", t.gc);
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
    g_shared = reinterpret_cast<unsigned char*>(luaModule);
    if (!g_shared || !g_client || !LoadTestApi(luaModule)) { printf("entity searches: FAILED (the game's modules do not load)\n"); return 1; }
    char swap[200] = "";
    if (newVm && !luavm::Install(luaModule, swap, sizeof swap)) { printf("entity searches: FAILED (VM swap: %s)\n", swap); return 1; }
    printf("on %s\n", newVm ? swap : "GMod's own Lua VM");

    using Spew = int (*)(int, const char*);
    if (auto setSpew = reinterpret_cast<void (*)(Spew)>(GetProcAddress(GetModuleHandleW(L"tier0.dll"), "SpewOutputFunc")))
        setSpew([](int, const char* text) { g_log += std::string("[") + text + "]"; return 1; });

    entsgetall::Bind(g_client, g_shared, t.rawgeti, t.rawseti);
    entsgetall::BindStack(t.pushvalue, t.settop);
    g_L = t.newstate();
    t.openlibs(g_L);
    static void* ifaceVtable[0x500 / 8];
    memcpy(ifaceVtable, g_shared + entsgetall::RvaIfaceVt, sizeof ifaceVtable);
    ifaceVtable[SlotErrorFormat / 8] = reinterpret_cast<void*>(&LoggedErrorFormat);
    g_createTable = reinterpret_cast<void (*)(void*, int, int)>(std::exchange(ifaceVtable[SlotCreateTable / 8], reinterpret_cast<void*>(&CreateTableWithFinalizer)));
    entsgetall::g_ifaceVt = ifaceVtable;
    g_iface.vt = ifaceVtable;
    g_iface.L = g_L;
    At<void*>(g_L, 0x78) = &g_iface;
    At<void*>(&g_iface, 0x1A0) = &g_iface;   // the globals table, in the game: only asked whether it is there
    At<void*>(g_client, entsgetall::RvaGLua) = &g_iface;
    At<int>(g_client, entsgetall::RvaGen) = Gen;
    At<void*>(g_client, entsgetall::RvaEntList) = g_world.list.data();
    static void* stringTableVtable[16] = {};
    stringTableVtable[0x48 / 8] = reinterpret_cast<void*>(&StringOf);
    static void** stringTable = stringTableVtable;
    At<void*>(g_client, entsfind::RvaClassStringTable) = &stringTable;
    FindVtables();
    printf("%zu entity classes, %zu of them made for Lua\n", g_world.vtables.size() + g_world.scriptVtables.size(), g_world.scriptVtables.size());
    for (int i = 0; i < MostEntities; i++) { memset(t.newuserdata(g_L, 16), 0, 16); g_world.references.push_back(t.ref(g_L, RegistryIndex)); }
    g_getAllStub = enginepatch::AllocateNear(g_client, 48);
    if (!g_getAllStub) { printf("entity searches: FAILED (no memory near the module)\n"); return 1; }

    Compare();
    Time();
    printf("entity searches: %s (%d cases)\n", g_failures ? "FAILED" : "the same results from the shipped functions and the rewrites", g_cases);
    return g_failures != 0;
}
