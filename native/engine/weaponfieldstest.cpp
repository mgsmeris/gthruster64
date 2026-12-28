// Offline test of engine/weaponfields.h: weaponfieldstest.exe. GMod's own client.dll and lua_shared.dll read a made weapon's Lua
// table, first as shipped, then rewritten. Tables with missing fields, wrong types, metatables that answer or throw, and a
// registry without free references must leave the same weapon, the same calls in the same order, the same error, Lua stack and
// registry.
//   weaponfieldstest.exe          on GMod's own Lua VM
//   weaponfieldstest.exe newvm    on ours: lua_shared's exports lead to LuaJIT 2.1, as with lua_vm=1 in the game (luavm.h)
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <random>
#include <string>
#include <vector>
#include "weaponfields.h"
#include "../luavm.h"

namespace
{
using namespace luac;
using entsgetall::LuaFn;
using weaponfields::ReadFn;

constexpr int Gen = 5, Frame = 1000, GlobalsIndex = -10002;
constexpr int GcStop = 0, GcRestart = 1, GcCollect = 2;
constexpr size_t RvaModelInfo = 0x954648, RvaSetLocale = 0x60D100;
constexpr size_t RvaSetClassname = 0x1BAD40, RvaLuaTable = 0x173480, RvaViewModel = 0xA54E0, RvaWorldModel = 0xA5520;
constexpr size_t SlotMakeLuaTable = 0x5F0, WeaponLuaTable = 0x948, WeaponSize = 0x2000;
constexpr size_t TextFields[] = { weaponfields::weapon::ViewModel, weaponfields::weapon::WorldModel, weaponfields::weapon::PrintName };

struct TestApi
{
    lua_State* (*newstate)();
    void (*openlibs)(lua_State*);
    int (*loadbuffer)(lua_State*, const char*, size_t, const char*);
    int (*pcall)(lua_State*, int, int, int);
    void (*pushcclosure)(lua_State*, LuaFn, int);
    void* (*newuserdata)(lua_State*, size_t);
    void (*setfield)(lua_State*, int, const char*);
    void (*unref)(lua_State*, int, int);
    int (*gettop)(lua_State*);
    size_t (*objlen)(lua_State*, int);
    const char* (*tolstring)(lua_State*, int, size_t*);
    int (*gc)(lua_State*, int, int);
} t;

struct Iface { void* vt; lua_State* L; unsigned char rest[0x1000]; } g_iface;
struct LuaObject { void* vt; bool isUserdata; unsigned char pad[3]; int type, ref, gen; };
static_assert(sizeof(LuaObject) == 0x18);

unsigned char* g_client;
lua_State* g_L;
std::string g_log;   // the calls the weapon and Lua get, in order
int g_failures;
alignas(16) char g_weapon[WeaponSize];
void* g_weaponSlots[0x1000 / 8];
char g_globalVars[0x100];

void Check(bool ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    g_failures += !ok;
}

// ---- the game around the weapon -------------------------------------------------------------

// The weapon's Lua table as it is before the reading, and as the first question for it makes it.
LuaObject g_table, g_madeTable;
int MakeLuaTable(void*)
{
    g_log += "[make table]";
    g_table = g_madeTable;
    return g_table.type == TypeTable;
}
void HoldTypeChanged(void*) { g_log += "[hold type]"; }
int ModelIndex(void*, const char* model)
{
    g_log += std::string("[model ") + model + "]";
    return int(strlen(model)) + 1;
}
int LogFromLua(lua_State* L)
{
    g_log += std::string("[") + t.tolstring(L, 1, nullptr) + "]";
    return 0;
}

struct AmmoList
{
    std::vector<char> bytes = std::vector<char>(packets::AmmoSize * 258);
    void Set(const std::vector<const char*>& names)
    {
        At<int>(bytes.data(), packets::AmmoCount) = int(names.size()) + 1;   // the first place stays empty
        for (size_t i = 0; i < names.size(); i++) At<const char*>(bytes.data(), (i + 1) * packets::AmmoSize + 0x10) = names[i];
    }
} g_ammo;

int RunChunk(const std::string& code, int results)
{
    const int failed = t.loadbuffer(g_L, code.data(), code.size(), "test") || t.pcall(g_L, 0, results, 0);
    if (failed) printf("  test code: %s\n", t.tolstring(g_L, -1, nullptr));
    return failed;
}
int Ref() { return api.ref(g_L, RegistryIndex); }
LuaObject ObjectFor(int reference, int type) { return { g_objVt, false, {}, type, reference, Gen }; }

void SetFreeReferences(int count)
{
    // take all that are free, then give back as many as asked for
    while (NextFreeReference(g_L, FreeListHead)) { api.pushnumber(g_L, 1); Ref(); }
    std::vector<int> made;
    for (int i = 0; i < count; i++) { api.pushnumber(g_L, 1); made.push_back(Ref()); }
    for (int reference : made) t.unref(g_L, RegistryIndex, reference);
}

// The highest reference in use. The end of the free list is a hole, so the registry's length can stop short of it.
int LastReference()
{
    api.pushvalue(g_L, RegistryIndex);
    const int length = int(t.objlen(g_L, -1));
    int last = length;
    for (int reference = length + 1; reference <= length + 8; reference++)
    {
        api.rawgeti(g_L, RegistryIndex, reference);
        if (api.type(g_L, -1) != LuaNil) last = reference;
        api.settop(g_L, -2);
    }
    api.settop(g_L, -2);
    return last;
}

// ---- one reading ----------------------------------------------------------------------------

struct Case
{
    LuaObject table, madeTable;
    bool scripted, force, oncePerFrame, sameFrame, otherHoldType;
    int freeReferences, textsBefore;
    std::string code;
};

struct Outcome
{
    std::string weapon, log, error;
    int stack = 0, registry = 0;   // values left on the stack, references the registry has grown by
    std::vector<int> freeList;
    bool operator==(const Outcome&) const = default;
};

ReadFn* g_read;
const Case* g_case;
int ReadProtected(lua_State* L)
{
    api.pushstring(L, "below");
    g_read(g_weapon, g_case->force);
    if (t.gettop(L) != 1) g_log += "[Lua stack changed]";
    return 0;
}

void PrepareWeapon(const Case& c)
{
    using namespace weaponfields;
    const auto setText = reinterpret_cast<void (*)(void*, const char*)>(g_client + RvaSetText);
    static constexpr const char* Before[] = { nullptr, "models/weapons/v_pistol.mdl", "another text, longer than the next one is" };
    for (size_t field : TextFields) setText(g_weapon + field, nullptr);
    memset(g_weapon, 0x5A, sizeof g_weapon);
    for (size_t field : TextFields)
    {
        At<void*>(g_weapon, field) = nullptr;
        if (Before[c.textsBefore]) setText(g_weapon + field, Before[c.textsBefore]);
    }
    At<void*>(g_weapon, 0) = g_weaponSlots;
    At<const void*>(g_weapon, WeaponLuaTable) = &g_table;
    g_table = c.table;
    g_madeTable = c.madeTable;
    At<bool>(g_weapon, weapon::IsScripted) = c.scripted;
    At<bool>(g_weapon, weapon::OncePerFrame) = c.oncePerFrame;
    At<int>(g_weapon, weapon::FrameRead) = c.sameFrame ? Frame : Frame - 1;
    strcpy_s(g_weapon + weapon::ClassName, 32, "weapon_test");
    strcpy_s(g_weapon + weapon::HoldTypeInUse, 32, "pistol");
    strcpy_s(g_weapon + weapon::HoldType, 32, c.otherHoldType ? "ar2" : "pistol");
}

Outcome Run(ReadFn* read, const Case& c)
{
    PrepareWeapon(c);
    SetFreeReferences(c.freeReferences);
    g_log.clear();
    g_read = read;
    g_case = &c;
    const int lastBefore = LastReference();

    Outcome result;
    t.pushcclosure(g_L, &ReadProtected, 0);
    if (t.pcall(g_L, 0, 0, 0)) result.error = t.tolstring(g_L, -1, nullptr), api.settop(g_L, -2);
    result.stack = t.gettop(g_L);
    result.registry = LastReference() - lastBefore;
    api.settop(g_L, 0);
    // The references themselves differ from run to run where the registry has grown; their number and order do not.
    std::vector<int> references;
    for (int r = FreeListHead; (r = NextFreeReference(g_L, r)) != 0;) references.push_back(r);
    for (int reference : references) result.freeList.push_back(int(std::count_if(references.begin(), references.end(), [&](int other) { return other < reference; })));
    result.log = g_log;
    for (size_t field : TextFields)
    {
        const char* const text = At<const char*>(g_weapon, field);
        result.weapon += text ? std::string("\"") + text + "\"" : "none";
    }
    std::string bytes(g_weapon, sizeof g_weapon);
    for (size_t field : TextFields) memset(&bytes[field], 0, sizeof(void*));
    result.weapon += bytes;
    return result;
}

// ---- the tables -----------------------------------------------------------------------------

std::string RandomValue(std::mt19937& random)
{
    static constexpr const char* Values[] = { "'models/a.mdl'", "''", "'Pistol'", "'pIsToL'", "'smg1'", "'none'", "'30'", "30", "3.7",
                                              "-3.7", "-1", "0", "1e20", "-1e20", "0/0", "1/0", "2147483648",
                                              "true", "false", "{}", "print", "Block5", "Block10", "'\\196mmo'", "'\\228mmo'", "'a\\0b'", "coroutine.create(print)" };
    return Values[random() % std::size(Values)];
}

std::string RandomMetatable(std::mt19937& random)
{
    static constexpr const char* Metatables[] = {
        "{}", "{ __index = { Ammo = 'smg1', ClipSize = 5, ViewModel = 'models/inherited.mdl', Primary = { Ammo = 'pistol' } } }",
        "{ __index = function(t, k) log('index ' .. k) return ({ Ammo = 'Pistol', ClipSize = 9, Secondary = { ClipSize = 2 }, WorldModel = 'models/w.mdl' })[k] end }",
        "{ __index = function(t, k) log('index ' .. k) if k == 'DefaultClip' or k == 'PrintName' then error('thrown for ' .. k) end end }",
        "{ __index = 5 }", "{ __metatable = 'hidden', __newindex = function() log('newindex') end }",
    };
    return Metatables[random() % std::size(Metatables)];
}

// `odd` in a hundred fields are missing, have a type of their own, and so have the tables.
std::string RandomAttack(std::mt19937& random, int odd)
{
    const auto isOdd = [&] { return int(random() % 100) < odd; };
    if (isOdd() && random() % 4 == 0) return random() % 3 ? RandomValue(random) : "nil";
    static constexpr std::pair<const char*, const char*> Usual[] = { { "ClipSize", "30" }, { "DefaultClip", "90" }, { "Automatic", "false" }, { "Ammo", "'SMG1'" } };
    std::string code = "{ Damage = 1";
    for (auto [name, value] : Usual) code += std::string(", ") + name + " = " + (!isOdd() ? value : random() % 3 ? RandomValue(random) : "nil");
    code += " }";
    return isOdd() ? "setmetatable(" + code + ", " + RandomMetatable(random) + ")" : code;
}

Case RandomCase(std::mt19937& random, int odd)
{
    const auto isOdd = [&] { return int(random() % 100) < odd; };
    Case c = {};
    static constexpr std::pair<const char*, const char*> Usual[] = { { "ViewModel", "'models/weapons/c_smg1.mdl'" }, { "WorldModel", "'models/weapons/w_smg1.mdl'" },
                                                                         { "PrintName", "'A weapon'" }, { "AccurateCrosshair", "true" } };
    std::string code = "{ Base = 'weapon_base'";
    for (auto [name, value] : Usual) code += std::string(", ") + name + " = " + (!isOdd() ? value : random() % 3 ? RandomValue(random) : "nil");
    code += ", Primary = " + RandomAttack(random, odd) + ", Secondary = " + RandomAttack(random, odd) + " }";
    if (isOdd()) code = "setmetatable(" + code + ", " + RandomMetatable(random) + ")";
    c.code = "return " + code;
    if (RunChunk(c.code, 1)) { g_failures++; api.pushnumber(g_L, 0); }
    c.table = ObjectFor(Ref(), TypeTable);
    c.madeTable = c.table;
    if (isOdd() && random() % 3 == 0) c.table = ObjectFor(-1, TypeNil);   // not made yet
    if (isOdd() && random() % 5 == 0) c.madeTable = ObjectFor(-1, TypeNil);
    c.scripted = !isOdd() || random() % 5;
    c.force = random() % 2;
    c.oncePerFrame = random() % 4 == 0;
    c.sameFrame = random() % 4 == 0;
    c.otherHoldType = random() % 2;
    c.freeReferences = isOdd() ? int(random() % 3) : 4;
    c.textsBefore = int(random() % 3);
    if (isOdd() && random() % 5 == 0) c.table.gen = Gen - 1;   // left from another Lua session
    return c;
}

// ---- the comparisons ------------------------------------------------------------------------

int g_handedBack;
ReadFn* g_trampoline;
void CountHandedBack(char* self, bool force)
{
    g_handedBack++;
    g_trampoline(self, force);
}

using AmmoIndexFn = int(const char* ammoDef, const char* name);
std::vector<int> FindAmmo(const std::vector<std::string>& names)
{
    const auto find = reinterpret_cast<AmmoIndexFn*>(g_client + weaponfields::AmmoIndex.rva);
    const auto setLocale = reinterpret_cast<const char* (*)(int, const char*)>(g_client + RvaSetLocale);
    std::vector<int> found = { find(g_ammo.bytes.data(), nullptr) };
    for (const char* locale : { "German_Germany.1252", "C" })   // the lower case of an umlaut differs
    {
        if (!setLocale(LC_ALL, locale)) Check(false, "locale set");
        for (const std::string& name : names) found.push_back(find(g_ammo.bytes.data(), name.c_str()));
    }
    return found;
}

double ReadAll(ReadFn* read, std::vector<char>& weapons, int count)
{
    double best = 1e9;
    for (int run = 0; run < 15; run++)
    {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < count; i++) read(weapons.data() + i * WeaponSize, true);
        best = (std::min)(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
    return best;
}

bool LoadTestApi(HMODULE lua)
{
    bool all = true;
    const auto get = [&](const char* name, auto& fn) { fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(lua, name)); all &= fn != nullptr; };
    get("luaL_newstate", t.newstate); get("luaL_openlibs", t.openlibs); get("luaL_loadbuffer", t.loadbuffer); get("lua_pcall", t.pcall);
    get("lua_pushcclosure", t.pushcclosure); get("lua_newuserdata", t.newuserdata); get("lua_setfield", t.setfield); get("luaL_unref", t.unref);
    get("lua_gettop", t.gettop); get("lua_objlen", t.objlen); get("lua_tolstring", t.tolstring); get("lua_gc", t.gc);
    return all;
}

void BuildGame(unsigned char* lua)
{
    Bind(g_client, lua);
    g_L = t.newstate();
    t.openlibs(g_L);
    g_iface.vt = g_ifaceVt;
    g_iface.L = g_L;
    At<void*>(g_L, 0x78) = &g_iface;
    At<void*>(g_client, entsgetall::RvaGLua) = &g_iface;
    At<int>(g_client, entsgetall::RvaGen) = Gen;
    t.pushcclosure(g_L, &LogFromLua, 0);
    t.setfield(g_L, GlobalsIndex, "log");
    for (const int type : { 5, 10 })   // blocks of GMod userdata; below 9 the type byte does not count
    {
        memset(t.newuserdata(g_L, 16), type, 16);
        t.setfield(g_L, GlobalsIndex, type == 5 ? "Block5" : "Block10");
    }

    using namespace weaponfields;
    g_weaponSlots[weapon::SlotSetClassname / 8] = g_client + RvaSetClassname;
    g_weaponSlots[weapon::SlotLuaTable / 8] = g_client + RvaLuaTable;
    g_weaponSlots[SlotMakeLuaTable / 8] = reinterpret_cast<void*>(&MakeLuaTable);
    g_weaponSlots[weapon::SlotViewModel / 8] = g_client + RvaViewModel;
    g_weaponSlots[weapon::SlotWorldModel / 8] = g_client + RvaWorldModel;
    g_weaponSlots[weapon::SlotHoldTypeChanged / 8] = reinterpret_cast<void*>(&HoldTypeChanged);
    static void* modelInfoSlots[3] = { nullptr, nullptr, reinterpret_cast<void*>(&ModelIndex) };
    static void* modelInfo = modelInfoSlots;
    At<void*>(g_client, RvaModelInfo) = &modelInfo;
    At<int>(g_globalVars, GlobalVarsFrame) = Frame;
    At<void*>(g_client, RvaGlobalVars) = g_globalVars;
    g_ammo.Set({ "AR2", "AlyxGun", "Pistol", "SMG1", "357", "XBowBolt", "\xC4mmo", "Buckshot", "pistol", "" });
    At<void*>(g_client, RvaAmmoDef) = g_ammo.bytes.data();
}
}

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool newVm = argc > 1 && !strcmp(argv[1], "newvm");
    const std::wstring game = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";
    SetDllDirectoryW((game + L"bin\\win64").c_str());
    const HMODULE luaModule = LoadLibraryW((game + L"garrysmod\\bin\\win64\\lua_shared.dll").c_str());
    g_client = reinterpret_cast<unsigned char*>(LoadLibraryW((game + L"garrysmod\\bin\\win64\\client.dll").c_str()));
    SetDllDirectoryW(nullptr);
    const auto lua = reinterpret_cast<unsigned char*>(luaModule);
    if (!lua || !g_client || !LoadTestApi(luaModule)) return puts("FAILED: the game's modules do not load"), 1;
    char swap[200] = "";
    if (newVm && !luavm::Install(luaModule, swap, sizeof swap)) return printf("FAILED: VM swap: %s\n", swap), 1;
    printf("fields of scripted weapons (client.dll A5E10, 166270) on %s\n", newVm ? swap : "GMod's own Lua VM");
    if (const char* why = BindApi(luaModule)) return printf("FAILED: %s\n", why), 1;
    using Spew = int (*)(int, const char*);
    if (const auto setSpew = reinterpret_cast<void (*)(Spew)>(GetProcAddress(GetModuleHandleW(L"tier0.dll"), "SpewOutputFunc")))
        setSpew([](int, const char* text) { g_log += std::string("[message ") + text + "]"; return 1; });
    BuildGame(lua);
    t.gc(g_L, GcStop, 0);

    using namespace weaponfields;
    std::mt19937 random(31);
    struct Kind { const char* name; int odd, count; };
    static constexpr Kind Kinds[] = { { "usual weapons", 0, 500 }, { "weapons with a few odd fields", 6, 8000 }, { "weapons with many odd fields", 40, 8000 } };
    const auto shipped = reinterpret_cast<ReadFn*>(g_client + ReadLuaFields.rva);
    std::vector<Case> cases;
    std::vector<Outcome> expected;
    for (const Kind& kind : Kinds)
        for (int i = 0; i < kind.count; i++) cases.push_back(RandomCase(random, kind.odd));
    for (const Case& c : cases) expected.push_back(Run(shipped, c));

    std::vector<std::string> ammoNames = { "", "pistol", "PISTOL", "smg1", "smg", "smg12", "\xE4mmo", "\xC4MMO", "none", "357" };
    for (int i = 0; i < 20000; i++)
    {
        std::string name = ammoNames[random() % 10];
        for (char& c : name) if (random() % 6 == 0) c = char(1 + random() % 255);
        ammoNames.push_back(name);
    }
    const std::vector<int> ammoExpected = FindAmmo(ammoNames);

    // A thousand weapons of one kind, with the ammunition types a server has.
    constexpr int WeaponCount = 1170;
    std::vector<std::string> manyNames;
    for (int i = 0; i < 40; i++) manyNames.push_back("ammo_type_" + std::to_string(i));
    AmmoList manyAmmo;
    std::vector<const char*> manyAmmoNames;
    for (const std::string& name : manyNames) manyAmmoNames.push_back(name.c_str());
    manyAmmo.Set(manyAmmoNames);
    if (RunChunk("return { ViewModel = 'models/weapons/c_smg1.mdl', WorldModel = 'models/weapons/w_smg1.mdl', PrintName = 'A weapon', AccurateCrosshair = true,"
                 " Primary = { ClipSize = 30, DefaultClip = 90, Automatic = true, Ammo = 'ammo_type_30' },"
                 " Secondary = { ClipSize = -1, DefaultClip = -1, Automatic = false, Ammo = 'none' } }", 1)) return 1;
    Case usual = {};
    usual.table = ObjectFor(Ref(), TypeTable);
    usual.scripted = true;
    std::vector<char> weapons(WeaponCount * WeaponSize);
    for (int i = 0; i < WeaponCount; i++)
    {
        PrepareWeapon(usual);
        memcpy(weapons.data() + i * WeaponSize, g_weapon, WeaponSize);
        for (size_t field : TextFields) At<void*>(g_weapon, field) = nullptr;   // the copy has them now
    }
    SetFreeReferences(8);
    const auto time = [&] {
        g_log.reserve(1 << 24);
        g_log.clear();
        At<void*>(g_client, RvaAmmoDef) = manyAmmo.bytes.data();
        const double best = ReadAll(shipped, weapons, WeaponCount);
        At<void*>(g_client, RvaAmmoDef) = g_ammo.bytes.data();
        return best;
    };
    const double shippedMs = time();

    const char* const why = Install(g_client, luaModule);
    Check(!why, why ? why : "installed over the known build");
    if (why) return 1;
    g_trampoline = g_shippedRead;
    g_shippedRead = &CountHandedBack;
    size_t at = 0;
    for (const Kind& kind : Kinds)
    {
        int different = 0, errors = 0;
        g_handedBack = 0;
        for (int i = 0; i < kind.count; i++, at++)
        {
            const Outcome ours = Run(shipped, cases[at]);
            errors += !ours.error.empty();
            if (ours == expected[at] || different++) continue;
            printf("    %s\n    shipped: %s | %s | stack %d registry %d\n"
                   "    ours:    %s | %s | stack %d registry %d\n", cases[at].code.c_str(), expected[at].log.c_str(), expected[at].error.c_str(), expected[at].stack,
                   expected[at].registry, ours.log.c_str(), ours.error.c_str(), ours.stack, ours.registry);
        }
        char what[160];
        snprintf(what, sizeof what, "%d %s are read the same (%d with a Lua error, %d handed back)", kind.count, kind.name, errors, g_handedBack);
        Check(!different, what);
        if (!kind.odd) Check(!g_handedBack, "usual weapons are never handed back");
    }
    Check(FindAmmo(ammoNames) == ammoExpected, "40,020 ammunition names are found in the same place, in two locales");

    // The first question for the ammunition list makes it: that is the shipped function's.
    At<void*>(g_client, RvaAmmoDef) = nullptr;
    g_handedBack = 0;
    g_shippedRead = [](char*, bool) { g_handedBack++; };
    PrepareWeapon(usual);
    shipped(g_weapon, true);
    Check(g_handedBack == 1 && At<int>(g_weapon, weapon::FrameRead) == Frame - 1, "without an ammunition list the shipped function runs");
    At<void*>(g_client, RvaAmmoDef) = g_ammo.bytes.data();

    g_shippedRead = g_trampoline;
    SetFreeReferences(8);
    const double oursMs = time();
    printf("  INFO  %d weapons read: %.3f ms shipped, %.3f ms rewritten\n", WeaponCount, shippedMs, oursMs);
    Check(Install(g_client, luaModule) != nullptr, "not installed twice");
    Check(!Remove() && enginepatch::MatchesBuild(g_client, ReadLuaFields) && enginepatch::MatchesBuild(g_client, AmmoIndex), "removal restores the functions");
    DWORD before;
    unsigned char* const changed = g_client + weaponfields::Inlined[0].rva + 8;
    VirtualProtect(changed, 1, PAGE_EXECUTE_READWRITE, &before);
    *changed ^= 1;
    Check(Install(g_client, luaModule) != nullptr && enginepatch::MatchesBuild(g_client, ReadLuaFields), "a changed byte in a function it stands for is refused");
    puts(g_failures ? "FAILED" : "all passed");
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_failures ? 1 : 0);   // client.dll's exit code expects the engine
}
