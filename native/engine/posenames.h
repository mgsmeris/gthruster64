// The number of a pose parameter by its name (client.dll 1A21A0, C_BaseAnimating::LookupPoseParameter). The animation of every player
// asks for "move_x", "move_y" and others each frame, and the shipped search compares the names of a model one after the other.
//
// The rewrite remembers where a name was found, per thread because models are animated on workers too. An answer is used only when
// the parameter at that place still has exactly this name, so a pointer that has come to hold another text, or a place that is gone,
// leads to the shipped search. That it is still the first of that name follows from the key: the header and its checksum stand for
// one file, whose list does not change, and the merged list of a model that includes others holds each name once. A name that is not
// found is searched each time.
#pragma once
#include <cstring>
#include "detour.h"

namespace posenames
{
using enginepatch::At;
using enginepatch::FunctionSite;

constexpr FunctionSite SearchSite = { 0x1A21A0, 0x86, 0x76072ffdffc71b14ull };
constexpr size_t SearchMoved = 5;   // mov [rsp+10h],rsi
constexpr FunctionSite CountSite = { 0x2DFBF0, 0x20, 0xe9df01743beae39full };       // the number of parameters
constexpr FunctionSite ParameterSite = { 0x2E1F60, 0xF0, 0x9f5eaa4d1f9579f6ull };   // one of them; it starts with the distance to its name

struct Model;   // CStudioHdr
constexpr size_t ModelHeader = 0x00, ModelShared = 0x08, HeaderChecksum = 0x08;
constexpr int NotFound = -1;

using SearchFn = int(void* entity, const Model*, const char* name);
using CountFn = int(const Model*);
using ParameterFn = const char*(const Model*, int index);

struct Found
{
    const void* header;
    const void* shared;
    const char* name;
    int checksum;
    int index;
};
constexpr size_t FoundPlaces = 128;   // a power of two; a player's animation asks for about ten names

inline unsigned char* g_client;
inline SearchFn* g_shippedSearch;
inline enginepatch::Detour g_patch;
inline constinit thread_local Found t_found[FoundPlaces] = {};

inline Found& PlaceFor(const void* header, const void* shared, const char* name)
{
    constexpr uint64_t Multiplier = 0x9E3779B97F4A7C15ull;
    constexpr int UpperBits = 57;   // leaves the 7 bits of an index into t_found
    static_assert(FoundPlaces == size_t(1) << (64 - UpperBits));
    const uint64_t key = reinterpret_cast<uintptr_t>(header) ^ (reinterpret_cast<uintptr_t>(shared) >> 4) ^ (reinterpret_cast<uintptr_t>(name) << 20);
    return t_found[key * Multiplier >> UpperBits];
}

inline bool HasName(const Model* model, int index, const char* name)
{
    if (index >= reinterpret_cast<CountFn*>(g_client + CountSite.rva)(model)) return false;
    const char* const parameter = reinterpret_cast<ParameterFn*>(g_client + ParameterSite.rva)(model, index);
    return !strcmp(parameter + At<int>(parameter, 0), name);
}

inline int Search(void* entity, const Model* model, const char* name)
{
    const char* const header = model ? At<const char*>(model, ModelHeader) : nullptr;
    if (!header) return g_shippedSearch(entity, model, name);
    const void* const shared = At<const void*>(model, ModelShared);
    const int checksum = At<int>(header, HeaderChecksum);
    Found& found = PlaceFor(header, shared, name);
    if (found.header == header && found.shared == shared && found.name == name && found.checksum == checksum && HasName(model, found.index, name))
        return found.index;
    const int index = g_shippedSearch(entity, model, name);
    if (index != NotFound) found = { header, shared, name, checksum, index };
    return index;
}

// Game thread, between frames: no thread sets up bones. nullptr when installed, else why not.
inline const char* Install(unsigned char* client)
{
    if (g_patch.Installed()) return "already installed";
    if (!enginepatch::MatchesBuild(client, CountSite) || !enginepatch::MatchesBuild(client, ParameterSite)) return "a function it calls differs from the known build";
    g_client = client;
    return g_patch.Install(client, SearchSite, SearchMoved, &Search, g_shippedSearch);
}
}
