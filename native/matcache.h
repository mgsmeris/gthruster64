// Material lookup by name (materialsystem.dll CMaterialSystem::FindMaterialEx, 1B880).
//
// Every FindMaterial call copies the name, lower-cases it, strips the extension, turns
// backslashes into slashes, interns the result in the material system's global symbol table
// (a string-compared tree behind a critical section) and walks the material dictionary (a
// red-black tree keyed by "manually created" flag and symbol id, compared through a function
// pointer, one Links() call per level). Only a name that is not in the dictionary reads a .vmt.
//
// The symbol id a raw name turns into never changes: the steps are pure string functions for
// ASCII names, and the symbol table only grows (it is freed when the DLL unloads). So this
// remembers raw name -> (symbol id, manual flag) and nothing else. On every call it walks the
// live dictionary itself, with the engine's comparison, to the node the engine's walk reaches,
// and returns that material's GetQueueFriendlyVersion as the engine does. When the walk finds
// nothing (or a node without a material), or the name is not one the mapping covers (non-ASCII
// bytes, longer than the engine's 259-character limit), the engine's own function runs through
// a trampoline, unchanged: misses, .vmt loads, error materials and the missing-material list
// are all the engine's. Nothing about the dictionary is cached, so reloads, map changes,
// removed or replaced materials and material system restarts need no invalidation.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>

namespace matcache
{
// Dec 2026 materialsystem.dll
constexpr size_t RvaFind = 0x1B880, RvaFindLen = 0x48A;          // FindMaterialEx(this, name, group, context, complain, prefix)
constexpr size_t RvaDictFind = 0x1B770, RvaDictFindLen = 0xDA;   // CMaterialDict::FindMaterial (inlined Find)
constexpr size_t RvaLess = 0x135D0, RvaLessLen = 0x15;           // MaterialLessFunc
constexpr size_t RvaLinks = 0x13520, RvaLinksLen = 0x60;         // CUtlRBTree::Links (node = memory + index * 24)
constexpr size_t RvaSymbol = 0x6D5B0, RvaSymbolLen = 0x69;       // CUtlSymbol::CUtlSymbol(const char*)
constexpr size_t RvaLower = 0x6B8A0, RvaLowerLen = 0x4A;         // Q_strlower
constexpr size_t RvaStrip = 0x6B410, RvaStripLen = 0xC2;         // Q_StripExtension
constexpr size_t RvaSlashes = 0x6B0E0, RvaSlashesLen = 0x1D;     // Q_FixSlashes
constexpr size_t RvaCopy = 0x6B990, RvaCopyLen = 0x26;           // Q_strncpy
constexpr size_t RvaSymTable = 0x2107918;                        // the global symbol table (pointer)
constexpr size_t RvaVmtCall = 0x1BAD5;                           // call LoadVMTFile: the site timer may point it elsewhere
constexpr uint64_t HashFind = 0x055dd166be5beeaaull, HashDictFind = 0xa0d818803f04b100ull, HashLess = 0x281927bb18d93d2full,
    HashLinks = 0x9f6d511d539507d8ull, HashSymbol = 0xc3c541e08b014b37ull, HashLower = 0x7f9d219c99d942f3ull,
    HashStrip = 0x8e5bdcf3853d7ea5ull, HashSlashes = 0x26b2233e7c93c3a3ull, HashCopy = 0x2e3b4a37bec456bdull;
inline const unsigned char Entry[5] = { 0x44, 0x89, 0x4C, 0x24, 0x20 };   // mov [rsp+20h], r9d

// CMaterialSystem::m_MaterialDict (CUtlRBTree<MaterialLookup_t, unsigned short>) and its nodes.
constexpr size_t OffDict = 0x398, DictLess = 0x00, DictMemory = 0x08, DictRoot = 0x18;
constexpr size_t NodeSize = 24, NodeLeft = 0, NodeRight = 2, NodeMaterial = 8, NodeSymbol = 0x10, NodeManual = 0x12;
constexpr size_t SlotQueueFriendly = 0x2F8 / 8;                  // IMaterialInternal::GetQueueFriendlyVersion
constexpr int MaxName = 0x104;                                    // the engine returns NULL when strlen + 1 is above this
constexpr size_t MaxEntries = 1u << 16;

using FindFn = void* (*)(void* self, const char* name, const char* group, int context, bool complain, const char* prefix);
using SymbolFn = uint16_t* (*)(uint16_t* sym, const char* s);
using CopyFn = void (*)(char* dst, const char* src, long long n);
using LowerFn = char* (*)(char* s);
using StripFn = void (*)(const char* in, char* out, int n);
using SlashesFn = void (*)(char* s, char sep);
using QueueFn = void* (*)(void* material);

inline unsigned char* g_ms;
inline FindFn g_orig;          // trampoline: the engine's own function
inline SymbolFn g_symbol;
inline CopyFn g_copy;
inline LowerFn g_lower;
inline StripFn g_strip;
inline SlashesFn g_slashes;
inline void* g_less;

struct Key { uint16_t sym; uint8_t manual; void* table; };
struct Hash
{
    using is_transparent = void;
    size_t operator()(std::string_view s) const
    {
        uint64_t h = 0xcbf29ce484222325ull;
        for (unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
        return static_cast<size_t>(h);
    }
};
inline SRWLOCK g_lock = SRWLOCK_INIT;
inline std::unordered_map<std::string, Key, Hash, std::equal_to<>> g_keys;
inline std::atomic<uint64_t> g_hits, g_passed, g_learned, g_cleared;

inline uint64_t Fnv(const unsigned char* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// FindMaterialEx with the displacement of its LoadVMTFile call taken as zero (the module's
// site timer rewrites that call; its target is checked when the timer goes in).
inline uint64_t FindHash(const unsigned char* ms)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = RvaFind; i < RvaFind + RvaFindLen; i++)
        h = (h ^ (i > RvaVmtCall && i <= RvaVmtCall + 4 ? 0 : ms[i])) * 0x100000001b3ull;
    return h;
}

inline const char* CheckSite(const unsigned char* ms)
{
    if (FindHash(ms) != HashFind || ms[RvaVmtCall] != 0xE8) return "FindMaterialEx differs from the known build (or is already rewritten)";
    if (Fnv(ms + RvaDictFind, RvaDictFindLen) != HashDictFind || Fnv(ms + RvaLess, RvaLessLen) != HashLess ||
        Fnv(ms + RvaLinks, RvaLinksLen) != HashLinks) return "the material dictionary differs from the known build";
    if (Fnv(ms + RvaSymbol, RvaSymbolLen) != HashSymbol || Fnv(ms + RvaLower, RvaLowerLen) != HashLower ||
        Fnv(ms + RvaStrip, RvaStripLen) != HashStrip || Fnv(ms + RvaSlashes, RvaSlashesLen) != HashSlashes ||
        Fnv(ms + RvaCopy, RvaCopyLen) != HashCopy) return "the name functions differ from the known build";
    return nullptr;
}

inline void Bind(unsigned char* ms)
{
    g_ms = ms;
    g_symbol = reinterpret_cast<SymbolFn>(ms + RvaSymbol);
    g_copy = reinterpret_cast<CopyFn>(ms + RvaCopy);
    g_lower = reinterpret_cast<LowerFn>(ms + RvaLower);
    g_strip = reinterpret_cast<StripFn>(ms + RvaStrip);
    g_slashes = reinterpret_cast<SlashesFn>(ms + RvaSlashes);
    g_less = ms + RvaLess;
}

inline void* SymbolTable() { return *reinterpret_cast<void* volatile*>(g_ms + RvaSymTable); }

// The engine's steps, in its order, with its own functions, on our buffers (1B91B..1B959).
inline Key Learn(const char* name, int nLen)
{
    char fixed[MaxName], temp[MaxName];
    const bool manual = name[0] == '!';
    g_copy(fixed, manual ? name + 1 : name, nLen);
    g_lower(fixed);
    g_strip(fixed, temp, nLen);
    g_slashes(temp, '/');
    Key k{};
    g_symbol(&k.sym, temp);
    k.manual = manual ? 1 : 0;
    k.table = SymbolTable();
    return k;
}

// The engine's Find (1B770) with the key already made: same comparison, same path, same node.
inline const char* Walk(const char* dict, uint16_t sym, uint8_t manual)
{
    const char* mem = *reinterpret_cast<char* const*>(dict + DictMemory);
    uint16_t cur = *reinterpret_cast<const uint16_t*>(dict + DictRoot);
    while (cur != 0xFFFF)
    {
        const char* node = mem + size_t(cur) * NodeSize;
        const uint8_t nm = static_cast<uint8_t>(node[NodeManual]);
        const uint16_t ns = *reinterpret_cast<const uint16_t*>(node + NodeSymbol);
        if (manual != nm ? manual != 0 : sym < ns) { cur = *reinterpret_cast<const uint16_t*>(node + NodeLeft); continue; }
        if (nm != manual ? nm != 0 : ns < sym) { cur = *reinterpret_cast<const uint16_t*>(node + NodeRight); continue; }
        return node;
    }
    return nullptr;
}

// The key for a raw name, learned once. False: not a name the mapping covers.
inline bool KeyFor(const char* name, Key& k)
{
    size_t n = 0;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(name); *p; p++, n++)
        if (*p >= 0x80 || n + 2 > MaxName) return false;    // locale-dependent lower-casing, or past the limit
    std::string_view key(name, n);
    AcquireSRWLockShared(&g_lock);
    auto it = g_keys.find(key);
    bool found = it != g_keys.end();
    if (found) k = it->second;
    ReleaseSRWLockShared(&g_lock);
    if (found) return true;
    k = Learn(name, static_cast<int>(n + 1));
    AcquireSRWLockExclusive(&g_lock);
    if (g_keys.size() >= MaxEntries) { g_keys.clear(); g_cleared.fetch_add(1, std::memory_order_relaxed); }
    g_keys.emplace(std::string(key), k);
    ReleaseSRWLockExclusive(&g_lock);
    g_learned.fetch_add(1, std::memory_order_relaxed);
    return true;
}

inline void Forget()
{
    AcquireSRWLockExclusive(&g_lock);
    g_keys.clear();
    ReleaseSRWLockExclusive(&g_lock);
    g_cleared.fetch_add(1, std::memory_order_relaxed);
}

inline void* Fast(void* self, const char* name, const char* group, int context, bool complain, const char* prefix)
{
    Key k;
    if (name && KeyFor(name, k))
    {
        const char* dict = static_cast<const char*>(self) + OffDict;
        if (*reinterpret_cast<void* const*>(dict + DictLess) == g_less)
        {
            if (k.table != SymbolTable()) Forget();   // never in a running game: the table lives as long as the DLL
            else if (const char* node = Walk(dict, k.sym, k.manual))
            {
                void* material = *reinterpret_cast<void* const*>(node + NodeMaterial);
                if (material)
                {
                    g_hits.fetch_add(1, std::memory_order_relaxed);
                    return reinterpret_cast<QueueFn>((*reinterpret_cast<void***>(material))[SlotQueueFriendly])(material);
                }
            }
        }
    }
    g_passed.fetch_add(1, std::memory_order_relaxed);
    return g_orig(self, name, group, context, complain, prefix);
}

inline bool Write(unsigned char* at, const void* bytes, size_t n)
{
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

// mem: 48 executable bytes within 2 GiB of the material system (jump to Fast, then the trampoline).
inline bool HookSite(unsigned char* ms, unsigned char* mem)
{
    Bind(ms);
    unsigned char* tramp = mem + 16;   // the 5 original bytes, then jmp [rip] to the rest
    memcpy(tramp, Entry, 5);
    tramp[5] = 0xFF; tramp[6] = 0x25; memset(tramp + 7, 0, 4);
    void* rest = ms + RvaFind + 5; memcpy(tramp + 11, &rest, 8);
    g_orig = reinterpret_cast<FindFn>(tramp);
    mem[0] = 0xFF; mem[1] = 0x25; memset(mem + 2, 0, 4);
    void* fn = reinterpret_cast<void*>(&Fast); memcpy(mem + 6, &fn, 8);
    FlushInstructionCache(GetCurrentProcess(), mem, 48);
    unsigned char jmp[5] = { 0xE9 };
    int rel = static_cast<int>(mem - (ms + RvaFind + 5)); memcpy(jmp + 1, &rel, 4);
    return Write(ms + RvaFind, jmp, 5);
}

inline bool Unhook(unsigned char* ms) { return Write(ms + RvaFind, Entry, 5); }
}
