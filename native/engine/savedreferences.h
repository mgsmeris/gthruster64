// The client's list of saved Lua references (client.dll 1BA360 and 1BC260), found by entity instead of walked.
//
// The client keeps the Lua objects of an entity by reference numbers in a list, so that an entity that lost them (its script
// state is asked for before it was set up again) gets the same ones back. Every entity that asks for its Lua object the first
// time reads the whole list, and every save reads it again to drop the entity's earlier entry. The list keeps an entry for every
// entity index that ever had a Lua object, so it only grows during a session, and an update packet brings hundreds of entities.
//
// The list stays the game's: same entries, same order, allocated and freed by the game's functions. Beside it stands a table from
// the entity list's slot to the entry. It answers only while every entry is of the current Lua state and named by its own slot;
// for any other list (the client's Lua was started anew) the shipped search runs, which empties the list, and the table with it.
// The calls into Lua are the shipped ones in the shipped order.
//
// Game thread only, as the shipped functions.
#pragma once
#include <algorithm>
#include <iterator>

#include "detour.h"

namespace savedreferences
{
using enginepatch::At;
using enginepatch::FunctionSite;
using enginepatch::Method;

constexpr FunctionSite RestoreSite = { 0x1BA360, 0x226, 0x88bda0cf608c1c3eull };
constexpr FunctionSite SaveSite = { 0x1BC260, 0x210, 0x089e63846fed9f53ull };
constexpr FunctionSite NewSite = { 0x285EF0, 0x12, 0x54a2b8125d309132ull };   // operator new
constexpr FunctionSite DeleteSite = { 0x3E0B60, 0x12, 0x0b0227fdc7dab4ffull };   // operator delete, with the size
constexpr size_t RestoreMoved = 5;   // mov [rsp+8], rbx

constexpr size_t RvaLua = 0x8F96B0, RvaLuaState = 0x8F96B8;            // the client's ILuaInterface, and how often it was started
constexpr size_t RvaEntityList = 0x881F78;                             // pointer to the slots of the entity list
constexpr size_t RvaListHead = 0x93FC88, RvaListCount = 0x93FC90;

constexpr uint32_t Slots = 0x4000, SlotMask = Slots - 1, SerialShift = 14, NoHandle = ~0u;
constexpr size_t SlotSize = 0x20, SlotEntity = 0x08, SlotSerial = 0x10;

// C_BaseEntity
constexpr size_t Networkable = 0x10, LuaTable = 0x948, LuaEntity = 0x950;
constexpr size_t PositionCallback = 0x920, RenderCallback = 0x990;     // where the entity keeps two functions of its Lua table
constexpr size_t VGetHandle = 0x10, VGetLuaTable = 0x5E8, VGetLuaEntity = 0x5F0;
constexpr size_t VEntityIndex = 0x48;                                  // of the networkable
// ILuaInterface
constexpr size_t VPop = 0x10, VReferenceCreate = 0x118, VReferenceFree = 0x120, VReferencePush = 0x128;
// ILuaObject
constexpr size_t VSetFromStack = 0x08, VGetMember = 0xF0, VPush = 0x108, VIsTable = 0x118, VIsValid = 0x250;

struct Entry
{
    Entry* next;
    Entry* previous;
    int32_t luaState;
    int32_t tableReference, entityReference;
    int32_t entityIndex;
    uint32_t handle;
};
static_assert(sizeof(Entry) == 0x28 && offsetof(Entry, luaState) == 0x10 && offsetof(Entry, handle) == 0x20);

inline unsigned char* g_client;
inline bool (*g_shippedRestore)(char* entity);

inline char* Lua() { return At<char*>(g_client, RvaLua); }
inline int32_t LuaState() { return At<int32_t>(g_client, RvaLuaState); }
inline Entry* ListHead() { return At<Entry*>(g_client, RvaListHead); }
inline uint64_t& ListCount() { return At<uint64_t>(g_client, RvaListCount); }

template <class Result, class... Arguments>
Result Call(char* object, size_t slot, Arguments... arguments)
{
    return Method<Result(char*, Arguments...)>(object, slot)(object, arguments...);
}

inline int32_t EntityIndex(char* entity) { return Call<int32_t>(entity + Networkable, VEntityIndex); }

class SlotTable
{
public:
    // Whether every entry can be found here, and all of them are of `luaState`.
    bool Covers(int32_t luaState) const { return complete_ && luaState_ == luaState; }
    bool Complete() const { return complete_; }

    Entry* Find(uint32_t slot) const { return entries_[slot]; }

    // For an empty list.
    void Restart(int32_t luaState)
    {
        std::fill(std::begin(entries_), std::end(entries_), nullptr);
        luaState_ = luaState;
        complete_ = true;
    }

    void Add(Entry* entry)
    {
        const uint32_t slot = entry->handle & SlotMask;
        const bool fits = entry->handle != NoHandle && static_cast<uint32_t>(entry->entityIndex) == slot && entry->luaState == luaState_ && !entries_[slot];
        if (fits) entries_[slot] = entry;
        else complete_ = false;
    }

    void Remove(uint32_t slot) { entries_[slot] = nullptr; }

private:
    Entry* entries_[Slots] = {};
    int32_t luaState_ = 0;
    bool complete_ = false;
};
inline SlotTable g_table;

inline void ReadList()
{
    Entry* const head = ListHead();
    g_table.Restart(head->next != head ? head->next->luaState : LuaState());
    for (Entry* entry = head->next; entry != head; entry = entry->next) g_table.Add(entry);
}

// The entity's saved Lua objects are its own again. False: none are saved.
inline bool Restore(char* entity)
{
    if (!entity || !ListCount() || EntityIndex(entity) == -1) return false;
    if (!g_table.Covers(LuaState()))
    {
        const bool restored = g_shippedRestore(entity);
        if (!ListCount()) g_table.Restart(LuaState());
        return restored;
    }

    // An entity stands in the slot its own handle names, so no other entry can lead to it.
    const uint32_t own = *Call<const uint32_t*>(entity, VGetHandle);
    if (own == NoHandle) return false;
    const Entry* const entry = g_table.Find(own & SlotMask);
    if (!entry) return false;
    const char* const slot = At<const char*>(g_client, RvaEntityList) + (entry->handle & SlotMask) * SlotSize;
    if (At<uint32_t>(slot, SlotSerial) != entry->handle >> SerialShift || At<char*>(slot, SlotEntity) != entity) return false;

    Call<void>(Lua(), VReferencePush, entry->entityReference);
    Call<void>(At<char*>(entity, LuaEntity), VSetFromStack, -1);
    Call<void>(Lua(), VPop, 1);
    Call<void>(Lua(), VReferencePush, entry->tableReference);
    Call<void>(At<char*>(entity, LuaTable), VSetFromStack, -1);
    Call<void>(Lua(), VPop, 1);
    if (Call<bool>(At<char*>(entity, LuaTable), VIsTable))
    {
        Call<void>(At<char*>(entity, LuaTable), VGetMember, "CalcAbsolutePosition", entity + PositionCallback);
        Call<void>(At<char*>(entity, LuaTable), VGetMember, "RenderOverride", entity + RenderCallback);
    }
    return true;
}

inline void Drop(Entry* entry)
{
    if (entry->luaState == LuaState())
    {
        Call<void>(Lua(), VReferenceFree, entry->entityReference);
        Call<void>(Lua(), VReferenceFree, entry->tableReference);
    }
    entry->previous->next = entry->next;
    entry->next->previous = entry->previous;
    ListCount()--;
    reinterpret_cast<void (*)(void*, size_t)>(g_client + DeleteSite.rva)(entry, sizeof(Entry));
}

inline void DropEntriesOf(int32_t entityIndex)
{
    if (g_table.Complete())
    {
        if (static_cast<uint32_t>(entityIndex) >= Slots) return;
        Entry* const entry = g_table.Find(entityIndex);
        g_table.Remove(entityIndex);
        if (entry) Drop(entry);
        return;
    }
    Entry* const head = ListHead();
    for (Entry* entry = head->next; entry != head;)
    {
        Entry* const next = entry->next;
        if (entry->entityIndex == entityIndex) Drop(entry);
        entry = next;
    }
}

inline int32_t ReferenceTo(char* luaObject)
{
    Call<void>(luaObject, VPush);
    return Call<int32_t>(Lua(), VReferenceCreate);
}

// The entity's Lua objects are saved, in place of those saved for its index before.
inline void Save(char* entity)
{
    if (!entity || !Lua() || EntityIndex(entity) == -1) return;
    char* const luaEntity = At<char*>(entity, LuaEntity);
    if (!luaEntity || !Call<bool>(luaEntity, VIsValid)) return;
    char* const luaTable = At<char*>(entity, LuaTable);
    if (!luaTable || !Call<bool>(luaTable, VIsTable)) return;

    DropEntriesOf(EntityIndex(entity));

    const int32_t luaState = LuaState();
    const uint32_t handle = *Call<const uint32_t*>(entity, VGetHandle);
    const int32_t entityIndex = EntityIndex(entity);
    const int32_t entityReference = ReferenceTo(Call<char*>(entity, VGetLuaEntity));
    const int32_t tableReference = ReferenceTo(Call<char*>(entity, VGetLuaTable));

    if (!ListCount()) g_table.Restart(luaState);
    Entry* const head = ListHead();
    Entry* const entry = reinterpret_cast<Entry* (*)(size_t)>(g_client + NewSite.rva)(sizeof(Entry));
    *entry = { head, head->previous, luaState, tableReference, entityReference, entityIndex, handle };
    head->previous->next = entry;
    head->previous = entry;
    ListCount()++;
    g_table.Add(entry);
}

inline enginepatch::Detour g_restorePatch;
inline enginepatch::Replacement g_savePatch;

inline const char* Remove()
{
    const char* const save = g_savePatch.Remove();
    const char* const restore = g_restorePatch.Remove();
    return save ? save : restore;
}

// Game thread, outside both functions. nullptr when installed, else why not.
inline const char* Install(unsigned char* client)
{
    for (const FunctionSite& site : { RestoreSite, SaveSite, NewSite, DeleteSite })
        if (!enginepatch::MatchesBuild(client, site)) return "a function differs from the known build (or is already rewritten)";
    g_client = client;
    ReadList();
    if (const char* why = g_restorePatch.Install(client, RestoreSite, RestoreMoved, &Restore, g_shippedRestore)) return why;
    const char* const why = g_savePatch.Install(client, SaveSite, reinterpret_cast<const void*>(&Save));
    if (why) g_restorePatch.Remove();
    return why;
}
}
