// Entity:IsValid and Entity:GetTable of client.dll in compiled Lua (jit_entity_calls). Lua's own __index of entities calls
// GetTable for every field that is not in the metatable, and the global IsValid ends in Entity:IsValid.
//
// A call to a C function ends a trace and is stitched. These two only read, so the VM records a call to one as a call to
// IsValid or TableReference below (lj_ffrecord.c, recff_gmod_objectcall). Both answer AskShipped for every object the
// shipped function does more for than read: an argument that is no entity (its error), for GetTable also no entity behind
// the handle, a class with its own table function, or a table object that is not an ordinary one of this Lua session (its
// warnings and errors). The interpreter then makes the call. The call counters of the two functions, which client.dll
// only ever sets to 0 and counts up, do not move.
//
// Known() reads all of it each time a trace is recorded, so another build and a function or method somebody patched leave
// the calls as they were. The one patch it accepts is the module's own of the entity argument (luac_calls.h).
#pragma once
#include "luavm.h"
#include "luac_calls.h"

namespace luac::compiled
{
constexpr int AskShipped = -1;
constexpr size_t RvaIsValid = 0x11D5B0, RvaGetTable = 0x11BE00;
constexpr size_t RvaWorld = 0x953CF0;             // the world entity, which is not valid to Lua
constexpr size_t RvaLuaTable = 0x173480;          // C_BaseEntity +5E8: the CLuaObject of the entity's table
constexpr size_t RvaInMainThread = 0x63E808;      // import: ThreadInMainThread
constexpr size_t SlotLuaTable = 0x5E8, EntLuaTable = 0x948;

inline const entsgetall::Range Functions[] = {
    { RvaIsValid, 0xC6, 0x3642ce3ca7778f27ull, false }, { RvaGetTable, 0x99, 0xf730a97c3389a2f3ull, false },
    { 0x204660, 0x08, 0x150817be03b8c5fdull, false },                // reads RvaWorld
    { RvaLuaTable, 0x85, 0xf702064a123ac147ull, false }, { entsgetall::RvaObjPush, 0x63, 0x0524126f45b387baull, false },
    { entsgetall::RvaObjType, 0x4F, 0x974d2133cb4b232bull, false }, { 0xB1060, 0x15, 0x9923f968cd6d0f84ull, false },   // CLuaObject::IsTable
};
inline const ObjSlot TableSlots[] = { { 0x18, entsgetall::RvaObjType }, { 0x108, entsgetall::RvaObjPush }, { 0x118, 0xB1060 } };
inline const IfaceSlot InterfaceSlots[] = {
    { 0x0D8, 0xAA60, 0x9, 0xfe666a9122c9dd7aull },    // GetUserdata
    { 0x0F8, 0xEA60, 0xC, 0x283b2a9471dd293cull },    // PushBool
    { 0x128, 0xF230, 0x11, 0x9c9870c01d07c1e2ull },   // ReferencePush
    { 0x138, 0xE5E0, 0x95, 0x80ff5978e8e17957ull },   // IsType
    { 0x140, 0xA910, 0x104, 0xe281d4bb14a3841dull },  // GetType, with its jump table
    { 0x190, 0x10950, 0x5, 0x26ea643056567cc8ull },   // SetState
};

inline const unsigned char* g_module;   // client.dll of the functions the VM was told about

inline bool EntityArgumentKnown(const unsigned char* cl)
{
    for (const Site& s : Sites)
        if (s.rva == args::RvaEntity) return s.at ? !memcmp(s.at, s.hooked, sizeof s.hooked) : Known(s, cl);
    return false;
}
inline bool Known(const unsigned char* cl, const unsigned char* lua)
{
    for (const entsgetall::Range& r : Functions)
        if (Fnv(cl + r.rva, r.len) != r.hash) return false;
    auto object = reinterpret_cast<const unsigned char* const*>(cl + entsgetall::RvaObjVt);
    for (const ObjSlot& s : TableSlots)
        if (object[s.slot / 8] != cl + s.rva) return false;
    auto iface = reinterpret_cast<const unsigned char* const*>(lua + entsgetall::RvaIfaceVt);
    for (const IfaceSlot& s : InterfaceSlots)
        if (iface[s.slot / 8] != lua + s.rva || Fnv(lua + s.rva, s.len) != s.hash) return false;
    return EntityArgumentKnown(cl);
}

// GmodObjectAsk (lj_gmodapi.h): `block` is the userdata of argument 1.
inline int IsValid(const void* block)
{
    if (At<unsigned char>(block, BlockType) != TypeEntity) return AskShipped;
    const void* entity = args::EntityOf(g_module, At<const unsigned*>(block, 0));
    return entity && entity != At<const void*>(g_module, RvaWorld);
}
inline int TableReference(const void* block)
{
    if (At<unsigned char>(block, BlockType) != TypeEntity) return AskShipped;
    void* entity = args::EntityOf(g_module, At<const unsigned*>(block, 0));
    if (!entity || Slot(entity, SlotLuaTable) != g_module + RvaLuaTable || !At<bool (*)()>(g_module, RvaInMainThread)()) return AskShipped;
    const void* table = At<const void*>(entity, EntLuaTable);
    if (!table || At<const void*>(table, 0) != g_module + entsgetall::RvaObjVt || At<int>(table, ObjGen) != At<int>(g_module, entsgetall::RvaGen) ||
        At<int>(table, ObjType) != TypeTable) return AskShipped;
    return At<int>(table, ObjRef);   // -1 without a reference: AskShipped too
}

// GmodObjectCallFn (lj_gmodapi.h): the thread that records a trace asks whether the C function f, called on thread L, is one of the two.
inline int ObjectCall(lua_State* L, lua_CFunction f, GmodObjectCall* call)
{
    const auto cl = reinterpret_cast<unsigned char*>(luavm::g_on ? GetModuleHandleW(L"client.dll") : nullptr);
    const auto function = reinterpret_cast<unsigned char*>(f);
    if (!cl || (function != cl + RvaIsValid && function != cl + RvaGetTable)) return 0;
    const auto lua = reinterpret_cast<unsigned char*>(luavm::g_mod);
    unsigned char* iface = At<unsigned char*>(L, luavm::StateIface);
    if (!iface || At<const void*>(iface, 0) != lua + entsgetall::RvaIfaceVt || !Known(cl, lua)) return 0;
    g_module = cl;
    const bool table = function == cl + RvaGetTable;
    call->result = table ? LUA_TTABLE : LUA_TBOOLEAN;
    call->ask = table ? TableReference : IsValid;
    call->iface = &At<void*>(cl, entsgetall::RvaGLua);
    call->base = iface;
    call->state = &State(iface);
    return 1;
}
}
