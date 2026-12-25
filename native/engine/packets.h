// Two small functions the client runs for every update packet, rewritten with the same results (docs/long-frames.md).
//
// PackedEntity::AllocAndCopyPadded (engine.dll 20A9D0) keeps the network state of an entity in a block of its own. When the
// server moves to its other set of baselines, the client copies the set it has (76860: up to 8,192 entities in one packet), and
// this function frees and allocates the block of every one of them, nearly always at the size it had. Here a block of the right
// size is written over. The entity ends with the same size and contents; only the address of its block may differ.
//
// CAmmoDef::MaxCarry (client.dll 1662E0) answers from gmod_maxammo. A convar that holds its value as text is parsed with atoi at
// each read, up to three times per call, and the local player asks for all 256 ammo types at every packet (1C9CE0). Here the
// value is read once per call, and plain decimal text without the CRT.
//
// Both keep no state between calls, so any thread may run them, as before.
#pragma once
#include <emmintrin.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "patch.h"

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
    return _mm_cvttss_si32(_mm_set_ss(text ? static_cast<float>(g_atof(text)) : At<float>(parent, ConVarFloat)));
}

// ---------------------------------------------------------------- installing

// One whole function replaced: its entry jumps to ours.
class Replacement
{
public:
    // nullptr when installed, else why not.
    const char* Install(unsigned char* module, const FunctionSite& site, const void* target)
    {
        if (!enginepatch::MatchesBuild(module, site)) return "the function differs from the known build (or is already rewritten)";
        unsigned char jump[enginepatch::AbsoluteJumpSize];
        enginepatch::WriteAbsoluteJump(jump, target);
        memcpy(original_, module + site.rva, sizeof original_);
        if (!enginepatch::WriteCode(module + site.rva, jump, sizeof jump)) return "a code page could not be unprotected";
        at_ = module + site.rva;
        memcpy(ours_, jump, sizeof ours_);
        return nullptr;
    }
    const char* Remove()
    {
        if (!at_) return nullptr;
        const enginepatch::Restore result = enginepatch::RestoreCode(at_, ours_, original_, sizeof ours_);
        at_ = nullptr;
        return enginepatch::RestoreWhy(result, "another module has hooked the function since");
    }
    bool Installed() const { return at_ != nullptr; }

private:
    unsigned char* at_ = nullptr;
    unsigned char ours_[enginepatch::AbsoluteJumpSize] = {}, original_[enginepatch::AbsoluteJumpSize] = {};
};

inline Replacement g_copyPatch, g_carryPatch;

inline const char* InstallCopy(unsigned char* engine)
{
    if (!enginepatch::MatchesBuild(engine, FreeThunk)) return "the engine's allocator calls differ from the known build";
    g_memAlloc = At<MemAlloc**>(engine, RvaMemAllocSlot);
    return g_copyPatch.Install(engine, AllocAndCopy, reinterpret_cast<const void*>(&CopyPadded));
}

inline const char* InstallCarry(unsigned char* client)
{
    g_client = client;
    g_atoi = reinterpret_cast<int (*)(const char*)>(client + RvaAtoi);
    g_atof = reinterpret_cast<double (*)(const char*)>(client + RvaAtof);
    return g_carryPatch.Install(client, MaxCarry, reinterpret_cast<const void*>(&MaxCarryOf));
}
}
