// What the client reads from a scripted weapon's Lua table (client.dll A5E10): models, name, crosshair, and clip sizes and
// ammunition from its Primary and Secondary tables. It does so every time the weapon enters or leaves the view, so a thousand
// weapons at once cost milliseconds. Each of the 14 fields went through a CLuaObject, about ten virtual calls, and each
// ammunition name through up to 256 calls of the CRT's _stricmp.
//
// The rewrite reads the fields raw, all of them before the weapon is changed, then does what the shipped function does with them,
// in the same order. A raw read is what the shipped lookup answers as long as the value is there or the table has no metatable.
// A missing value in a table with a metatable drops what was read, before anything Lua could notice has happened, and the
// shipped function runs from the start. The fields are read anew each time: nothing is kept.
//
// The shipped function takes and gives back a registry reference for Primary and for Secondary. They leave the registry as it
// was if its free list has an entry for each. If not, the shipped function runs and grows the registry.
//
// CAmmoDef's search for a name (166270) is rewritten for all its callers: the comparison is _stricmp's, through the lower case
// table of the CRT's current locale, without the call.
#pragma once
#include "../luac_calls.h"
#include "detour.h"
#include "packets.h"

namespace weaponfields
{
using enginepatch::FunctionSite;
using luac::At;
using luac::Slot;

constexpr FunctionSite ReadLuaFields = { 0xA5E10, 0x3F2, 0x4f15311633cb7d8dull };
constexpr size_t ReadLuaFieldsMoved = 6;
constexpr FunctionSite AmmoIndex = { 0x166270, 0x68, 0x78d3c8c421111205ull };
// What the rewrites do themselves.
constexpr FunctionSite Inlined[] = {
    { 0xAF4D0, 0xE5, 0xf3aece372858394eull }, { 0xAF310, 0xCF, 0xc4d7d2fd84ffed2aull },     // a field as text, as a number,
    { 0xAEF40, 0xDC, 0x9daf718e5dea4ab5ull }, { 0xAEE80, 0xA2, 0x1aaa059feb3b8e8full },     // as a boolean, as another CLuaObject
    { 0x5295B0, 0x96, 0x2b04c0f2d572fa10ull },                                              // CUtlString::Set
    { 0x9B5E0, 0x21, 0xdfce5b07a76540b5ull },                                               // GetAmmoDef
    { 0x611660, 0x6A, 0x28ec71fd14030241ull }, { 0x6116D0, 0x11F, 0xe00ae5b322c2b650ull },  // _stricmp
};
constexpr size_t SlotGetString = 0xB8, RvaGetString = 0xA880, GetStringSize = 0x28;         // CLuaInterface, in lua_shared.dll
constexpr uint64_t GetStringHash = 0x8a180b88d99edb1eull;

constexpr size_t RvaSetText = 0x5295B0, RvaModelIndex = 0x1B8A00, RvaCompareText = 0x611660;
constexpr size_t RvaGlobalVars = 0x8818F8, RvaAmmoDef = 0x8FB268;
constexpr size_t GlobalVarsFrame = 0x04;
constexpr size_t LocaleLowerCase = 0x110;

namespace weapon   // C_WeaponSWEP
{
constexpr size_t SlotSetClassname = 0x140, SlotLuaTable = 0x5E8, SlotViewModel = 0xAA8, SlotWorldModel = 0xAB0, SlotHoldTypeChanged = 0xDA0;
constexpr size_t PrimaryAmmo = 0x1C40, SecondaryAmmo = 0x1C44, ViewModelIndex = 0x1C10, WorldModelIndex = 0x1C14;
constexpr size_t IsScripted = 0x1CD0, ClassName = 0x1CE0;
constexpr size_t WorldModel = 0x1DA8, ViewModel = 0x1DB0, PrintName = 0x1DB8;
constexpr size_t HoldTypeInUse = 0x1DC0, HoldType = 0x1E10;
constexpr size_t Primary = 0x1E68, Secondary = 0x1E74;
constexpr size_t AccurateCrosshair = 0x1E8C, FrameRead = 0x1EA0, OncePerFrame = 0x1EBC;
}

struct Clip   // as the weapon holds it, once for each attack
{
    int size;
    int defaultSize;
    bool automatic;
};
static_assert(weapon::Primary + sizeof(Clip) == weapon::Secondary);

struct Attack
{
    Clip clip;
    const char* ammo;   // nullptr: no table, or no name in it
};
struct Fields
{
    const char* viewModel;
    const char* worldModel;
    const char* printName;
    bool accurateCrosshair;
    Attack primary, secondary;
};

using ReadFn = void(char* weapon, bool force);
inline ReadFn* g_shippedRead;
inline int (*g_gettop)(lua_State*);

// ---------------------------------------------------------------- the Lua side

// Reads fields of one table on the Lua stack, for good or until a metamethod could answer.
class RawReader
{
public:
    explicit RawReader(lua_State* L) : L_(L) {}

    // Replaces the key on top by its value and returns lua_type of it.
    int Take(int table)
    {
        luac::api.rawget(L_, table);
        const int type = luac::api.type(L_, -1);
        if (type == luac::LuaNil && luac::api.getmetatable(L_, table))
        {
            luac::api.settop(L_, -2);
            metamethods_ = true;
        }
        return type;
    }
    // The text stays valid without the stack: the weapon's tables hold it.
    const char* Text(int table, const char* fallback)
    {
        constexpr int LuaString = 4;
        const char* const text = Take(table) == LuaString ? luac::api.checklstring(L_, -1, nullptr) : fallback;
        luac::api.settop(L_, -2);
        return text;
    }
    int Number(int table)
    {
        const int value = Take(table) == luac::LuaNumber ? _mm_cvttsd_si32(_mm_set_sd(luac::api.tonumber(L_, -1))) : 0;
        luac::api.settop(L_, -2);
        return value;
    }
    bool Boolean(int table, bool fallback)
    {
        const bool value = Take(table) == luac::LuaBoolean ? luac::api.toboolean(L_, -1) != 0 : fallback;
        luac::api.settop(L_, -2);
        return value;
    }
    bool MetamethodsPossible() const { return metamethods_; }

private:
    lua_State* L_;
    bool metamethods_ = false;
};

// The keys both attacks are read with, as places on the Lua stack above the first of them.
enum AttackKey { ClipSize, DefaultClip, Automatic, Ammo, AttackKeys };
constexpr const char* AttackKeyNames[AttackKeys] = { "ClipSize", "DefaultClip", "Automatic", "Ammo" };

// The value of Primary or Secondary is on top. Shipped order of the reads, so the first missing field decides.
inline Attack ReadAttack(lua_State* L, RawReader& reader, int firstKey)
{
    const int table = g_gettop(L);
    if (luac::GModType(L, table, luac::api.type(L, table)) != luac::TypeTable) return { { -1, -1, true }, nullptr };
    const auto key = [&](AttackKey which) { luac::api.pushvalue(L, firstKey + which); };
    Attack attack;
    key(ClipSize);
    attack.clip.size = reader.Number(table);
    key(DefaultClip);
    attack.clip.defaultSize = reader.Number(table);
    key(Automatic);
    attack.clip.automatic = reader.Boolean(table, true);
    key(Ammo);
    attack.ammo = reader.Text(table, nullptr);
    if (!attack.ammo) attack.clip = { -1, -1, true };
    return attack;
}

// False when the shipped function has to read. The Lua stack is as before in either case.
inline bool ReadTable(const void* luaTable, Fields& fields)
{
    if (!luac::ClientLua() || !luac::ReferencedTable(luaTable)) return false;
    lua_State* const L = luac::State(luac::RawLua());
    const int top = g_gettop(L), table = top + 1, firstKey = top + 2;
    luac::api.rawgeti(L, luac::RegistryIndex, At<int>(luaTable, luac::ObjRef));
    for (const char* name : AttackKeyNames) luac::api.pushstring(L, name);

    RawReader reader(L);
    luac::api.pushstring(L, "ViewModel");
    fields.viewModel = reader.Text(table, "models/weapons/v_pistol.mdl");
    luac::api.pushstring(L, "WorldModel");
    fields.worldModel = reader.Text(table, "models/weapons/w_pistol.mdl");
    luac::api.pushstring(L, "PrintName");
    fields.printName = reader.Text(table, "<MISSING SWEP PRINT NAME>");
    luac::api.pushstring(L, "AccurateCrosshair");
    fields.accurateCrosshair = reader.Boolean(table, false);
    if (reader.MetamethodsPossible()) { luac::api.settop(L, top); return false; }

    int references = 0;
    luac::api.pushstring(L, "Primary");
    reader.Take(table);
    references += luac::GModType(L, -1, luac::api.type(L, -1)) != luac::TypeNil;
    fields.primary = ReadAttack(L, reader, firstKey);
    luac::api.pushstring(L, "Secondary");
    reader.Take(table);
    references += luac::GModType(L, -1, luac::api.type(L, -1)) != luac::TypeNil;
    fields.secondary = ReadAttack(L, reader, firstKey);

    luac::api.settop(L, top);
    return !reader.MetamethodsPossible() && luac::HasFreeReferences(L, references);
}

// ---------------------------------------------------------------- the weapon

// CAmmoDef::Index: the first ammunition of that name, or -1.
inline int IndexOfAmmo(const char* ammoDef, const char* name)
{
    constexpr size_t AmmoName = 0x10;
    if (!name) return -1;
    const auto lower = At<const unsigned char*>(At<const char*>(packets::g_client, packets::RvaLocale), LocaleLowerCase);
    const auto shippedCompare = reinterpret_cast<int (*)(const char*, const char*)>(packets::g_client + RvaCompareText);
    const int count = At<int>(ammoDef, packets::AmmoCount);
    for (int type = 1; type < count; type++)
    {
        const auto ammoName = At<const unsigned char*>(ammoDef, type * packets::AmmoSize + AmmoName);
        if (!ammoName)
        {
            shippedCompare(name, nullptr);   // reports the missing name; never equal
            continue;
        }
        auto wanted = reinterpret_cast<const unsigned char*>(name), found = ammoName;
        while (lower[*wanted] == lower[*found] && lower[*wanted]) ++wanted, ++found;
        if (lower[*wanted] == lower[*found]) return type;
    }
    return -1;
}

inline void SetText(char* string, const char* text)   // a CUtlString
{
    const char* const current = At<const char*>(string, 0);
    if (current && *text && !strcmp(current, text)) return;
    reinterpret_cast<void (*)(void*, const char*)>(packets::g_client + RvaSetText)(string, text);
}

inline void SetAttack(char* self, size_t clip, size_t ammoField, const Attack& attack)
{
    At<int>(self, ammoField) = attack.ammo ? IndexOfAmmo(At<const char*>(packets::g_client, RvaAmmoDef), attack.ammo) : -1;
    At<int>(self, clip + offsetof(Clip, size)) = attack.clip.size;
    At<int>(self, clip + offsetof(Clip, defaultSize)) = attack.clip.defaultSize;
    At<bool>(self, clip + offsetof(Clip, automatic)) = attack.clip.automatic;
}

inline void SetModelIndex(char* self, size_t field, const char* model)
{
    if (model && *model) At<int>(self, field) = reinterpret_cast<int (*)(const char*)>(packets::g_client + RvaModelIndex)(model);
}

inline void Read(char* self, bool force)
{
    if (!At<bool>(self, weapon::IsScripted)) return;
    const int frame = At<int>(At<const char*>(packets::g_client, RvaGlobalVars), GlobalVarsFrame);
    const int lastFrame = At<int>(self, weapon::FrameRead);
    if ((!force || At<bool>(self, weapon::OncePerFrame)) && lastFrame == frame) return;

    At<int>(self, weapon::FrameRead) = frame;
    reinterpret_cast<void (*)(void*, const char*)>(Slot(self, weapon::SlotSetClassname))(self, self + weapon::ClassName);
    const void* const luaTable = reinterpret_cast<const void* (*)(void*)>(Slot(self, weapon::SlotLuaTable))(self);
    if (!luaTable) return;
    Fields fields;
    // The first question for the ammunition list makes it, which can run Lua.
    if (!At<const char*>(packets::g_client, RvaAmmoDef) || !ReadTable(luaTable, fields))
    {
        At<int>(self, weapon::FrameRead) = lastFrame;
        return g_shippedRead(self, force);
    }

    SetText(self + weapon::ViewModel, fields.viewModel);
    SetText(self + weapon::WorldModel, fields.worldModel);
    SetText(self + weapon::PrintName, fields.printName);
    At<bool>(self, weapon::AccurateCrosshair) = fields.accurateCrosshair;
    SetAttack(self, weapon::Primary, weapon::PrimaryAmmo, fields.primary);
    SetAttack(self, weapon::Secondary, weapon::SecondaryAmmo, fields.secondary);
    At<int>(self, weapon::ViewModelIndex) = 0;
    At<int>(self, weapon::WorldModelIndex) = 0;
    SetModelIndex(self, weapon::ViewModelIndex, reinterpret_cast<const char* (*)(void*, int)>(Slot(self, weapon::SlotViewModel))(self, 0));
    SetModelIndex(self, weapon::WorldModelIndex, reinterpret_cast<const char* (*)(void*)>(Slot(self, weapon::SlotWorldModel))(self));
    if (strcmp(self + weapon::HoldTypeInUse, self + weapon::HoldType))
        reinterpret_cast<void (*)(void*)>(Slot(self, weapon::SlotHoldTypeChanged))(self);
}

// ---------------------------------------------------------------- installing

inline enginepatch::Detour g_readPatch;
inline enginepatch::Replacement g_ammoPatch;

inline const char* Remove()
{
    const char* const read = g_readPatch.Remove();
    const char* const ammo = g_ammoPatch.Remove();
    return read ? read : ammo;
}

// Before lua_c_calls, which replaces some of the functions checked here.
inline const char* Install(unsigned char* client, HMODULE luaShared)
{
    const auto lua = reinterpret_cast<unsigned char*>(luaShared);
    for (const FunctionSite& site : Inlined)
        if (!enginepatch::MatchesBuild(client, site)) return "a function it calls differs from the known build";
    if (const char* why = packets::BindNumbers(client)) return why;
    if (const char* why = luac::BindApi(luaShared)) return why;
    if (const char* why = luac::CheckCommon(client, lua)) return why;
    const auto getString = At<const unsigned char*>(lua, entsgetall::RvaIfaceVt + SlotGetString);
    if (getString != lua + RvaGetString || !enginepatch::MatchesBuild(lua, { RvaGetString, GetStringSize, GetStringHash }))
        return "CLuaInterface differs from the known build";
    g_gettop = reinterpret_cast<int (*)(lua_State*)>(GetProcAddress(luaShared, "lua_gettop"));
    if (!g_gettop) return "lua_shared.dll exports not found";
    luac::Bind(client, lua);

    const char* why = g_readPatch.Install(client, ReadLuaFields, ReadLuaFieldsMoved, &Read, g_shippedRead);
    if (!why) why = g_ammoPatch.Install(client, AmmoIndex, reinterpret_cast<const void*>(&IndexOfAmmo));
    if (why) Remove();
    return why;
}
}
