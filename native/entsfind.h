// ents.FindByClass and the class name of an entity (client.dll CE970 and 1B4010).
//
// The search visits every entity of the client, calls the entity push and SetTable for each hit and asks NextBaseEntity for
// the next one, which finds the list node again from the entity. Most of its time is waiting for entities to come from memory.
// It now runs in steps, as ents.GetAll does (entsgetall.h): make the table, gather the list, pick the hits with the entities
// fetched ahead, look up their registry references, fill the table. After the table is made nothing runs Lua: a name is read
// from the entity, the string table, the class map or the C++ type. When an entity needs another way, the shipped function
// runs from the start.
//
// ents.FindInSphere is not done this way. It asks for the position of every entity, and one whose position is out of date
// (+1F8h, 800h) and that hangs on another's attachment gets it from that entity's bones (1B11F0, 1B4D50). Setting up bones
// can run scripts, which may search or remove entities in the middle of the walk.
//
// C_BaseEntity::GetClassname, which FindByClass asks for each entity and Entity:GetClass calls, takes the first of:
//   1. the name in the network string table under the entity's index at +790h
//   2. the entity's script class name (vtable +5C0h), empty for all but the classes made for Lua
//   3. what the client's class map (a tree of strings) has for the network name of its ClientClass, else its C++ type name,
//      copied to a static buffer that is returned.
// The third is the same for every entity with the same vtable: the vtable gives the ClientClass and the type, and the class map
// is only filled by the constructors that run when client.dll is loaded. So the name is kept per vtable. The result is still
// returned in the shipped buffer.
//
// FindByClass compares each name with the pattern once per call.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstring>
#include <initializer_list>
#include "engine/detour.h"
#include "entsgetall.h"

namespace entsfind
{
using enginepatch::FunctionSite;
using entsgetall::At;
using entsgetall::Fetch;
using entsgetall::g_cl;
using entsgetall::g_entities;
using entsgetall::Slot;

constexpr FunctionSite FindByClassSite = { 0xCE970, 0x1A1, 0x0e909db1d162599bull };
constexpr FunctionSite ClassNameSite = { 0x1B4010, 0xEF, 0xc1f9b17cb252b01full };
constexpr size_t FindByClassMoved = 5, ClassNameMoved = 9;   // whole instructions at the entries

// What the rewrites do themselves, leave out or call.
constexpr size_t RvaNoScriptName = 0x65350;      // vtable +5C0h of the classes that are not made for Lua: returns ""
inline const FunctionSite Used[] = {
    { RvaNoScriptName, 0x08, 0xedd84b3f5ab09854ull }, { 0xA02F0, 0x3B, 0x1dbb45900c2cc881ull },   // the name under a string table index
    { 0x20AD90, 0x6C, 0x78dc03fcc3b95905ull },                                                    // the class map
    { 0x20B270, 0x6E, 0x6c9b10fb5c8c81feull }, { 0x20ACB0, 0xDD, 0xf638f87880003588ull },         // its lookup and the search in the tree
    { 0x5DEBBC, 0x118, 0xb3292fa6f43d3adcull }, { 0x527420, 0x26, 0x2e3b4a37bec456bdull },        // the C++ type name; the copy to the buffer
    { 0x20DA50, 0x36, 0xd723aac9b2986b19ull },                                                    // FirstBaseEntity
};
constexpr size_t RvaClassMapLookup = 0x6C67C8;   // the class map's vtable slot with 20B270
constexpr size_t RvaNameBuffer = 0x9412F0, RvaClassStringTable = 0x8FC6C8, RvaEmptyString = 0x913D60;

// C_BaseEntity
constexpr size_t EntClassIndex = 0x790, SlotClientClass = 0x78, SlotScriptName = 0x5C0;
// CLuaInterface
constexpr size_t SlotCheckString = 0x158;

using ClassNameFn = const char*(void* entity);
using FindFn = int(void* iface);
inline ClassNameFn* g_shippedClassName;
inline FindFn* g_shippedFindByClass;
inline enginepatch::Detour g_classNamePatch, g_byClassPatch;
inline DWORD g_gameThread;

// ---- class names by vtable -------------------------------------------------------------------

struct ClassEntry
{
    std::atomic<const void*> vtable;   // written last, by the game thread; an entry never changes after that
    uint32_t search;                   // the FindByClass call `matches` is of
    bool matches;
    unsigned char length;
    char name[110];
};
static_assert(sizeof(ClassEntry) == 128);
constexpr size_t ClassEntries = 512, ClassProbes = 8;   // client.dll has 222 entity classes
alignas(64) inline ClassEntry g_classes[ClassEntries];

// The entry of this vtable, or a free one for it, or nullptr if neither is near its place.
inline ClassEntry* ClassEntryOf(const void* vtable)
{
    const uintptr_t at = reinterpret_cast<uintptr_t>(vtable);
    for (size_t i = 0; i < ClassProbes; i++)
    {
        ClassEntry& entry = g_classes[((at >> 3) ^ (at >> 11)) + i & (ClassEntries - 1)];
        const void* const used = entry.vtable.load(std::memory_order_acquire);
        if (used == vtable || !used) return &entry;
    }
    return nullptr;
}
// The name of a vtable seen before, for an entity without an index at +790h.
inline ClassEntry* KnownClass(const void* entity)
{
    ClassEntry* entry = ClassEntryOf(At<void*>(entity, 0));
    return entry && entry->vtable.load(std::memory_order_relaxed) ? entry : nullptr;
}
inline const char* ReturnName(const ClassEntry& entry)
{
    char* const buffer = reinterpret_cast<char*>(g_cl + RvaNameBuffer);
    memcpy(buffer, entry.name, size_t(entry.length) + 1);
    return buffer;
}
// GetClientClass is "lea rax, [the class]; ret" in all of client.dll's entity classes.
inline bool HasFixedClientClass(const void* entity)
{
    const auto code = static_cast<const unsigned char*>(Slot(entity, SlotClientClass));
    return code[0] == 0x48 && code[1] == 0x8D && code[2] == 0x05 && code[7] == 0xC3;
}
inline const char* LearnName(void* entity)
{
    const char* name = g_shippedClassName(entity);
    if (name != reinterpret_cast<char*>(g_cl + RvaNameBuffer) || GetCurrentThreadId() != g_gameThread) return name;
    const size_t length = strlen(name);
    ClassEntry* entry = ClassEntryOf(At<void*>(entity, 0));
    if (entry && !entry->vtable.load(std::memory_order_relaxed) && length < sizeof entry->name && HasFixedClientClass(entity))
    {
        memcpy(entry->name, name, length + 1);
        entry->length = static_cast<unsigned char>(length);
        entry->vtable.store(At<void*>(entity, 0), std::memory_order_release);
    }
    return name;
}

// The name under an index of the network string table, nullptr if there is none (the shipped function then goes on).
inline const char* NetworkName(int index)
{
    void* const table = At<void*>(g_cl, RvaClassStringTable);
    if (!table || static_cast<unsigned>(index) - 1 > 0xFFFD) return nullptr;
    return reinterpret_cast<const char* (*)(void*, int)>(Slot(table, 0x48))(table, index);
}
inline bool HasScriptName(const void* entity) { return Slot(entity, SlotScriptName) != g_cl + RvaNoScriptName; }

inline const char* ClassName(void* entity)
{
    if (const int index = At<int>(entity, EntClassIndex))
    {
        const char* name = NetworkName(index);
        return name ? name : g_shippedClassName(entity);
    }
    if (HasScriptName(entity)) return g_shippedClassName(entity);
    const ClassEntry* known = KnownClass(entity);
    return known ? ReturnName(*known) : LearnName(entity);
}

// ---- the search --------------------------------------------------------------------------------

inline unsigned char Lower(unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }

// The comparison inside FindByClass: any case, '?' for one character, '*' for any number. After a mismatch it goes on behind the
// last '*' without going back in the name, so some patterns that could match do not. Same answers as shipped.
inline bool MatchesPattern(const char* name, const char* pattern)
{
    const char* afterStar = nullptr;
    for (;;)
    {
        while (!*name && *pattern == '*') pattern++;
        if (!*name) return !*pattern;
        const unsigned char n = Lower(*name), p = Lower(*pattern);
        if (p == n || p == '?') { name++; pattern++; continue; }
        if (p == '*') { afterStar = ++pattern; continue; }
        if (!afterStar) return false;
        const unsigned char next = Lower(*afterStar);
        if (!next) return true;
        pattern = next == n || next == '?' ? afterStar + 1 : afterStar;
        name++;
    }
}

// Whether the entities of one FindByClass match, each name compared once.
class ClassSearch
{
public:
    explicit ClassSearch(const char* pattern) : pattern_(pattern ? pattern : EmptyString()) { if (!++s_search) ++s_search; }
    // The shipped search leaves the last name of the third kind in the static buffer.
    ~ClassSearch() { Return(); }

    bool Matches(void* entity)
    {
        if (const int index = At<int>(entity, EntClassIndex))
        {
            IndexAnswer& answer = s_answers[index & (Answers - 1)];
            if (answer.search == s_search && answer.index == index) return answer.matches;
            if (const char* name = NetworkName(index))
            {
                answer = { s_search, index, Compare(name) };
                return answer.matches;
            }
        }
        else if (!HasScriptName(entity))
            if (ClassEntry* known = KnownClass(entity))
            {
                last_ = known;
                if (known->search != s_search)
                {
                    known->matches = Compare(known->name);
                    known->search = s_search;
                }
                return known->matches;
            }
        Return();
        return Compare(ClassName(entity));
    }

private:
    struct IndexAnswer
    {
        uint32_t search;
        int index;
        bool matches;
    };
    static constexpr int Answers = 1024;
    static inline IndexAnswer s_answers[Answers];
    static inline uint32_t s_search;

    static const char* EmptyString() { return reinterpret_cast<const char*>(g_cl + RvaEmptyString); }
    bool Compare(const char* name) const { return MatchesPattern(name ? name : EmptyString(), pattern_); }
    void Return()
    {
        if (last_) ReturnName(*last_);
        last_ = nullptr;
    }

    const char* const pattern_;
    const ClassEntry* last_ = nullptr;
};

inline int FindByClass(void* iface)
{
    if (!entsgetall::IsClientLua(iface)) return g_shippedFindByClass(iface);
    lua_State* const L = At<lua_State*>(iface, 8);
    const char* pattern = reinterpret_cast<const char* (*)(void*, int)>(Slot(iface, SlotCheckString))(iface, 1);   // may raise an error
    entsgetall::CreateTable(iface, 0);   // may run __gc functions
    int n = -1;
    if (entsgetall::IsClientLua(iface) && At<lua_State*>(iface, 8) == L)
    {
        ClassSearch search(pattern);
        n = entsgetall::Gather([](const char* ahead) { Fetch(ahead + EntClassIndex); }, [&](char* entity) { return search.Matches(entity); });
    }
    if (n < 0) return g_shippedFindByClass(iface);   // it pushes a table of its own above the empty one
    entsgetall::Fill(L, n);
    return 1;
}

// ---- installing --------------------------------------------------------------------------------

// nullptr when everything the rewrites rely on is the known build, else why not. entsgetall::CheckShared is asked as well.
inline const char* Check(const unsigned char* cl)
{
    for (const FunctionSite& f : Used)
        if (!enginepatch::MatchesBuild(cl, f)) return "a function the entity search uses differs from the known build";
    if (At<const unsigned char*>(cl, RvaClassMapLookup) != cl + 0x20B270) return "the class map differs from the known build";
    return nullptr;
}

inline const char* Remove()
{
    const char* why = nullptr;
    for (enginepatch::Detour* patch : { &g_byClassPatch, &g_classNamePatch })
        if (const char* failed = patch->Remove()) why = failed;
    return why;
}
// On the game thread, after entsgetall::Bind and BindStack. Both or none.
inline const char* Install(unsigned char* cl)
{
    if (const char* why = Check(cl)) return why;
    g_gameThread = GetCurrentThreadId();
    const char* why = g_classNamePatch.Install(cl, ClassNameSite, ClassNameMoved, &ClassName, g_shippedClassName);
    if (!why) why = g_byClassPatch.Install(cl, FindByClassSite, FindByClassMoved, &FindByClass, g_shippedFindByClass);
    if (why) Remove();
    return why;
}
inline bool Installed() { return g_byClassPatch.Installed(); }
}
