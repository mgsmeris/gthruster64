// Two small functions the client runs for every update packet, rewritten with the same results (docs/long-frames.md).
//
// PackedEntity::AllocAndCopyPadded (engine.dll 20A9D0) keeps the network state of an entity in a block of its own. When the
// server moves to its other set of baselines, the client copies the set it has (76860: up to 8,192 entities in one packet), and
// this function frees and allocates the block of every one of them, nearly always at the size it had. Here a block of the right
// size is written over. The entity ends with the same size and contents; only the address of its block may differ.
//
// CAmmoDef::MaxCarry (client.dll 1662E0) answers from gmod_maxammo. A convar that holds its value as text is parsed with atoi at
// each read, up to three times per call, and the local player asks for all 256 ammo types at every packet (1C9CE0). Here the
// value is read once per call, and plain decimal text without the CRT. interptime.h reads its variables the same way.
//
// Both keep no state between calls, so any thread may run them, as before.
#pragma once
#include <emmintrin.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "detour.h"

namespace packets
{
using enginepatch::FunctionSite;

// ---------------------------------------------------------------- engine.dll: the copy of an entity's network state

constexpr FunctionSite AllocAndCopy = { 0x20A9D0, 0x78, 0x72b0f34d25fb1199ull };
constexpr FunctionSite FreeThunk = { 0x1EA210, 20, 0x0e8d4a684338dd8dull };   // g_pMemAlloc's Free: proves which import slot the allocator is in
constexpr size_t RvaMemAllocSlot = 0x398BD0;                                // import of tier0's g_pMemAlloc

struct PackedEntity
{
    char head[0x40];
    void* data;
    int32_t bits;      // the padded size in bits; the top bit marks compressed data
};
static_assert(offsetof(PackedEntity, bits) == 0x48);

// The slots of tier0's IMemAlloc used here (public/tier0/memalloc.h as this compiler lays it out).
struct MemAlloc
{
    struct Slots
    {
        void* allocDebug;
        void* (*alloc)(MemAlloc*, size_t);
        void* reallocDebug;
        void* realloc;
        void* freeDebug;
        void (*free)(MemAlloc*, void*);
        void* expandDebug;
        void* expand;
        size_t (*getSize)(MemAlloc*, void*);
    };
    const Slots* slots;
};

inline MemAlloc** g_memAlloc;   // tier0's g_pMemAlloc

inline bool CopyPadded(PackedEntity* entity, const void* source, uint32_t bytes)
{
    MemAlloc* const memory = *g_memAlloc;
    const uint32_t padded = (bytes + 3) & ~3u;
    const int32_t bits = static_cast<int32_t>(padded * 8);
    const bool fits = entity->data && entity->bits == bits && memory->slots->getSize(memory, entity->data) >= padded;
    if (!fits)
    {
        if (entity->data) memory->slots->free(memory, entity->data);
        entity->data = memory->slots->alloc(memory, padded);
        if (!entity->data) return false;
    }
    memmove(entity->data, source, bytes);
    entity->bits = bits;
    return true;
}

// ---------------------------------------------------------------- client.dll: how much ammunition a player can carry

constexpr FunctionSite MaxCarry = { 0x1662E0, 0x13D, 0xea3c841786987f06ull };
constexpr size_t RvaMaxAmmoParent = 0x93A678;                     // gmod_maxammo's m_pParent
constexpr size_t RvaAtoi = 0x5F9DB4, RvaAtof = 0x5F804C;          // the module's own CRT
constexpr FunctionSite SetLocale = { 0x614220, 0x13A, 0xe6c6dc598e09b67full };   // proves the next two addresses
constexpr size_t RvaNumberFormat = 0x8CF338;                      // the CRT's lconv*, whose first member is the decimal point
constexpr size_t RvaLocale = 0xA95770;                            // the CRT's current locale
constexpr size_t ConVarParent = 0x38, ConVarFloat = 0x54, ConVarInt = 0x58, ConVarText = 0x78;
constexpr size_t AmmoCount = 0x08, AmmoSize = 72, AmmoCarry = 0x38, AmmoCarryConVar = 0x50;   // from the start of CAmmoDef
constexpr int MaxAmmoCap = 99999;

inline unsigned char* g_client;
inline int (*g_atoi)(const char*);
inline double (*g_atof)(const char*);

template <class T> T At(const void* base, size_t offset)
{
    T value;
    memcpy(&value, static_cast<const char*>(base) + offset, sizeof value);
    return value;
}

// Up to nine digits cannot overflow and mean the same in every locale; any other text is the CRT's.
inline int ParseInt(const char* text)
{
    constexpr int MaxDigits = 9;
    int value = 0, digits = 0;
    for (; digits < MaxDigits && text[digits] >= '0' && text[digits] <= '9'; ++digits) value = value * 10 + (text[digits] - '0');
    return digits && !text[digits] ? value : g_atoi(text);
}

inline bool DecimalPointIsDot()
{
    const char* const numberFormat = At<const char*>(g_client, RvaNumberFormat);
    return *At<const char*>(numberFormat, 0) == '.';
}

// Up to 15 digits and the power of ten below them are exact as double, so one division rounds as atof does. Any other text,
// and a decimal point the user's locale writes differently, is the CRT's.
inline float ParseFloat(const char* text)
{
    static constexpr double PowersOfTen[] = { 1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15 };
    constexpr int MaxDigits = 15;
    const bool negative = *text == '-';
    int64_t digits = 0;
    int count = 0, fraction = 0;
    bool point = false;
    const char* at = text + negative;
    for (;; ++at)
    {
        if (*at >= '0' && *at <= '9' && count < MaxDigits)
        {
            digits = digits * 10 + (*at - '0');
            ++count;
            fraction += point;
        }
        else if (*at == '.' && !point) point = true;
        else break;
    }
    if (*at || !count || (point && !DecimalPointIsDot())) return static_cast<float>(g_atof(text));
    const double value = static_cast<double>(digits) / PowersOfTen[fraction];
    return static_cast<float>(negative ? -value : value);
}

inline const char* TextValue(const char* convar)
{
    const char* text = At<const char*>(convar, ConVarText);
    return text && *text ? text : nullptr;
}

inline int MaxCarryOf(const char* ammoDef, int type)
{
    if (type < 1 || type >= At<int>(ammoDef, AmmoCount)) return 0;
    const char* const limitVar = At<const char*>(g_client, RvaMaxAmmoParent);
    const char* const limitText = TextValue(limitVar);
    const int limit = limitText ? ParseInt(limitText) : At<int>(limitVar, ConVarInt);
    if (limit > 0) return limit < MaxAmmoCap ? limit : MaxAmmoCap;

    const char* const ammo = ammoDef + size_t(type) * AmmoSize;
    const int carry = At<int>(ammo, AmmoCarry);
    if (carry != -1) return carry;
    const char* const carryVar = At<const char*>(ammo, AmmoCarryConVar);
    if (!carryVar) return 0;
    const char* const parent = At<const char*>(carryVar, ConVarParent);
    const char* const text = TextValue(parent);
    return _mm_cvttss_si32(_mm_set_ss(text ? ParseFloat(text) : At<float>(parent, ConVarFloat)));
}

// ---------------------------------------------------------------- installing

inline enginepatch::Replacement g_copyPatch, g_carryPatch;

inline const char* InstallCopy(unsigned char* engine)
{
    if (!enginepatch::MatchesBuild(engine, FreeThunk)) return "the engine's allocator calls differ from the known build";
    g_memAlloc = At<MemAlloc**>(engine, RvaMemAllocSlot);
    return g_copyPatch.Install(engine, AllocAndCopy, reinterpret_cast<const void*>(&CopyPadded));
}

// What ParseInt and ParseFloat need. nullptr, or why the module's CRT is not the known one.
inline const char* BindNumbers(unsigned char* client)
{
    if (!enginepatch::MatchesBuild(client, SetLocale)) return "client.dll's number parsing differs from the known build";
    g_client = client;
    g_atoi = reinterpret_cast<int (*)(const char*)>(client + RvaAtoi);
    g_atof = reinterpret_cast<double (*)(const char*)>(client + RvaAtof);
    return nullptr;
}

inline const char* InstallCarry(unsigned char* client)
{
    if (const char* why = BindNumbers(client)) return why;
    return g_carryPatch.Install(client, MaxCarry, reinterpret_cast<const void*>(&MaxCarryOf));
}
}
