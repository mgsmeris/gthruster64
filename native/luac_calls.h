// The rewritten C functions Lua calls most, as one table: checked, hooked and removed together or
// one by one. See docs/lua-c-functions.md.
#pragma once
#include <windows.h>
#include <type_traits>
#include "luac_args.h"
#include "luac_push.h"
#include "luac_fields.h"
#include "luac_index.h"
#include "luac_poly.h"

namespace luac
{
struct Site
{
    const char* name;
    size_t rva, len;
    uint64_t hash;
    unsigned char moved;      // whole instructions at the entry that go to the trampoline, 5 to 8 bytes
    void* fast;
    void** orig;
    unsigned char entry[8];   // the shipped first bytes while hooked
    unsigned char hooked[8];  // and ours
    unsigned char* at;        // the hooked entry
};
template <class F> void* Code(F* f) { return reinterpret_cast<void*>(f); }

inline Site Sites[] = {
    { "typed argument", args::RvaTyped, args::RvaTypedLen, 0x46dca4f43f87d697ull, 5, Code(&args::Typed), reinterpret_cast<void**>(&args::g_origTyped) },
    { "entity argument", args::RvaEntity, args::RvaEntityLen, 0x4b9bbc6a9539f121ull, 5, Code(&args::Entity), reinterpret_cast<void**>(&args::g_origEntity) },
    { "entity push", push::RvaEntity, push::RvaEntityLen, 0xa5516cbae085ced5ull, 6, Code(&push::Entity), reinterpret_cast<void**>(&push::g_origEntity) },
    { "typed field", fields::RvaTyped, fields::RvaTypedLen, 0xd9e34d908571f379ull, 5, Code(&fields::Typed), reinterpret_cast<void**>(&fields::g_origTyped) },
    { "number field", fields::RvaInt, fields::RvaIntLen, 0x668307e87d851ba3ull, 5, Code(&fields::Int), reinterpret_cast<void**>(&fields::g_origInt) },
    { "float field", fields::RvaFloat, fields::RvaFloatLen, 0x06c11c6d156de3c9ull, 5, Code(&fields::Float), reinterpret_cast<void**>(&fields::g_origFloat) },
    { "boolean field", fields::RvaBool, fields::RvaBoolLen, 0x9daf718e5dea4ab5ull, 5, Code(&fields::Bool), reinterpret_cast<void**>(&fields::g_origBool) },
    { "object field", fields::RvaObject, fields::RvaObjectLen, 0x1aaa059feb3b8e8full, 5, Code(&fields::Object), reinterpret_cast<void**>(&fields::g_origObject) },
    { "list entry", fields::RvaEntry, fields::RvaEntryLen, 0x016ca84d99ca75cfull, 5, Code(&fields::Entry), reinterpret_cast<void**>(&fields::g_origEntry) },
    { "field by stack key", fields::RvaByStack, fields::RvaByStackLen, 0xe62b02c62f8c2957ull, 5, Code(&fields::ByStack), reinterpret_cast<void**>(&fields::g_origByStack) },
    { "Vector.__index", index::RvaVector, index::RvaVectorLen, 0x5515f5fa27b944eaull, 7, Code(&index::Vector), reinterpret_cast<void**>(&index::g_origVector) },
    { "surface.DrawPoly", poly::RvaDraw, poly::RvaDrawLen, 0x4913b8a2905fe74eull, 5, Code(&poly::Draw), reinterpret_cast<void**>(&poly::g_origDraw) },
};
constexpr size_t RvaArgVt = 0x674940;   // vtable of the CLuaObjects made by AE9C0
constexpr size_t SiteCount = sizeof Sites / sizeof Sites[0];
constexpr size_t StubSize = 48;   // jump to the rewrite, then the trampoline

// The shipped functions whose work the rewrites do inline.
inline const entsgetall::Range Inlined[] = {
    { index::RvaVectorKey, index::RvaVectorKeyLen, 0x20b2602b351c0125ull, false },
    { entsgetall::RvaObjPush, 0x63, 0x0524126f45b387baull, false }, { entsgetall::RvaObjType, 0x4F, 0x974d2133cb4b232bull, false },
    { 0xB1060, 0x15, 0x9923f968cd6d0f84ull, false },                 // CLuaObject::IsTable
    { 0xB0030, 0x09, 0xae281a092a69ce8full, false },                 // CLuaObject::SetFromStack, and the slot it calls
    { 0xB0DE0, 0x81, 0x413e3d3dee6104bbull, false },
    { 0xB0F20, 0x4A, 0xc75a3657448ba23bull, false },                 // CLuaObject::UnReference: skipped for an object without a reference
    // What surface.DrawPoly reads its vertices through: CLuaObject's two constructors and its destructor, AF250 and AED30.
    { 0xAE990, 0x23, 0x8a8077ba6fdde1f5ull, false }, { 0xAE9C0, 0xDC, 0x271594821856f1d3ull, false }, { 0xAEAA0, 0x54, 0x4766860b25a9e946ull, false },
    { fields::RvaFloat, fields::RvaFloatLen, 0x06c11c6d156de3c9ull, false }, { fields::RvaEntry, fields::RvaEntryLen, 0x016ca84d99ca75cfull, false },
    { entsgetall::RvaEntPush, 0x60, 0x1a9ef378018ac5e5ull, false }, { entsgetall::RvaLuaEntity, 0x180, 0xbf3dcffdb6a9b9d9ull, false },
};
// CLuaInterface: the slot, the function in it, and its bytes.
struct IfaceSlot { size_t slot, rva, len; uint64_t hash; };
inline const IfaceSlot IfaceSlots[] = {
    { 0x008, 0xE9E0, 0x9, 0x198fe053ed9b80f6ull },    // Push
    { 0x010, 0xE950, 0x41, 0x6f6c5a2c4c5c6108ull },   // Pop
    { 0x018, 0xA900, 0x9, 0xb28ec3529143df89ull },    // GetTable
    { 0x0C0, 0xA6D0, 0x9, 0xe8af1b5a11045570ull },    // GetNumber
    { 0x0C8, 0x9FF0, 0x18, 0x62159f78dde6ed3aull },   // GetBool
    { 0x0D8, 0xAA60, 0x9, 0xfe666a9122c9dd7aull },    // GetUserdata
    { 0x0E0, 0xEC00, 0x9, 0x3c6226588d6cbeabull },    // PushNil
    { 0x0E8, 0xEDE0, 0x26, 0xa35ef851cba53c9dull },   // PushString
    { 0x0F0, 0xEC10, 0x9, 0xe63265d8120fa09bull },    // PushNumber
    { 0x118, 0xF200, 0xE, 0x6b705b07043e5c5eull },   // ReferenceCreate
    { 0x120, 0xF210, 0x11, 0x89b96c3cf2cb5e4eull },   // ReferenceFree
    { 0x128, 0xF230, 0x11, 0x9c9870c01d07c1e2ull },   // ReferencePush
    { 0x138, 0xE5E0, 0x95, 0x80ff5978e8e17957ull },   // IsType
    { 0x140, 0xA910, 0x104, 0xe281d4bb14a3841dull },  // GetType, with its jump table
    { 0x158, 0x8EF0, 0xC, 0x6813a599a462ed3full },   // CheckString
    { 0x160, 0x8ED0, 0x9, 0x31e213eeed1e6a47ull },   // CheckNumber
    { 0x190, 0x10950, 0x5, 0x26ea643056567cc8ull },   // SetState
    { 0x1D0, 0xAAC0, 0x8, 0x5845b0c9a0b4db35ull },    // the globals table
    { 0x2C8, 0x9F00, 0x70, 0xb7d1df25727def29ull },   // FindOnObjectsMetaTable
    { 0x238, 0x10C60, 0x18, 0xb1c2aced0108dcd5ull },  // is a userdata
};
// CLuaObject slots the rewrites stand in for.
struct ObjSlot { size_t slot, rva; };
inline const ObjSlot ObjSlots[] = { { 0x08, 0xB0030 }, { SlotObjUnref, 0xB0F20 }, { 0x18, entsgetall::RvaObjType }, { 0x108, entsgetall::RvaObjPush }, { 0x118, 0xB1060 }, { 0x1F8, 0xB0DE0 } };

inline const char* BindApi(HMODULE luaShared)
{
    bool all = true;
    auto get = [&](const char* name, auto& fn) { fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(luaShared, name)); all &= fn != nullptr; };
    get("lua_type", api.type); get("lua_touserdata", api.touserdata);
    get("lua_getmetatable", api.getmetatable); get("lua_pushvalue", api.pushvalue);
    get("lua_pushstring", api.pushstring); get("lua_pushnumber", api.pushnumber); get("lua_gettable", api.gettable);
    get("lua_getfield", api.getfield); get("lua_rawget", api.rawget); get("lua_rawgeti", api.rawgeti);
    get("lua_settop", api.settop); get("lua_remove", api.remove); get("luaL_ref", api.ref);
    get("lua_tonumber", api.tonumber); get("lua_toboolean", api.toboolean); get("luaL_checklstring", api.checklstring);
    return all ? nullptr : "lua_shared.dll exports not found";
}

// nullptr when everything the rewrites replace on the way is the known build, else why not.
inline const char* CheckCommon(const unsigned char* cl, const unsigned char* lua)
{
    for (const entsgetall::Range& r : Inlined)
        if (Fnv(cl + r.rva, r.len) != r.hash) return "a client.dll function the calls go through differs from the known build";
    auto iface = reinterpret_cast<const unsigned char* const*>(lua + entsgetall::RvaIfaceVt);
    for (const IfaceSlot& s : IfaceSlots)
        if (iface[s.slot / 8] != lua + s.rva || Fnv(lua + s.rva, s.len) != s.hash) return "CLuaInterface differs from the known build";
    auto obj = reinterpret_cast<const unsigned char* const*>(cl + entsgetall::RvaObjVt);
    auto argument = reinterpret_cast<const unsigned char* const*>(cl + RvaArgVt);
    for (const ObjSlot& s : ObjSlots)
        if (obj[s.slot / 8] != cl + s.rva || argument[s.slot / 8] != cl + s.rva) return "CLuaObject differs from the known build";
    return nullptr;
}
inline bool Known(const Site& s, const unsigned char* cl) { return Fnv(cl + s.rva, s.len) == s.hash; }

inline void Bind(unsigned char* cl, unsigned char* lua)
{
    g_cl = cl;
    g_ifaceVt = lua + entsgetall::RvaIfaceVt;
    g_objVt = cl + entsgetall::RvaObjVt;
    g_argVt = cl + RvaArgVt;
}

// The entries are 16-byte aligned: eight bytes at once, so code sees the old entry or the new one.
inline bool WriteEntry(unsigned char* at, const unsigned char (&bytes)[8])
{
    DWORD old;
    if (!VirtualProtect(at, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
    LONG64 v;
    memcpy(&v, bytes, 8);
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(at), v);
    VirtualProtect(at, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 8);
    return true;
}

// stub: StubSize executable bytes within 2 GiB of client.dll.
inline bool Hook(Site& s, unsigned char* cl, unsigned char* stub)
{
    unsigned char* at = cl + s.rva;
    auto jumpTo = [](unsigned char* from, const void* to) { from[0] = 0xFF; from[1] = 0x25; memset(from + 2, 0, 4); memcpy(from + 6, &to, 8); };
    memcpy(s.entry, at, 8);
    jumpTo(stub, s.fast);
    unsigned char* trampoline = stub + 16;
    memcpy(trampoline, at, s.moved);
    jumpTo(trampoline + s.moved, at + s.moved);
    FlushInstructionCache(GetCurrentProcess(), stub, StubSize);
    void* const direct = *s.orig;
    *s.orig = trampoline;
    memcpy(s.hooked, s.entry, 8);
    const int rel = static_cast<int>(stub - (at + 5));
    s.hooked[0] = 0xE9;
    memcpy(s.hooked + 1, &rel, 4);
    if (!WriteEntry(at, s.hooked)) { *s.orig = direct; return false; }
    s.at = at;
    return true;
}
// nullptr when the shipped entry is back (or was never replaced), else why not. An entry that another module has hooked
// since is left alone. The stub stays: a call that is inside a rewrite can still go through its trampoline.
inline const char* Unhook(Site& s)
{
    if (!s.at) return nullptr;
    if (memcmp(s.at, s.hooked, sizeof s.hooked)) return "another module has hooked the function since";
    if (!WriteEntry(s.at, s.entry)) return "a code page could not be unprotected";
    s.at = nullptr;
    return nullptr;
}
}
