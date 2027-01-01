// The lightmap blocks of a frame, made on several threads (engine.dll, December 2026 build).
//
// EndUpdateLightmaps (ECB00) goes through the surfaces that came into view, and for those a dynamic light or a changed light
// style reaches, E4E80 makes the block again and hands it to the material system: R_BuildLightMap (E5020), on one thread, in
// one set of blocks (6DFC80). R_RedownloadAllLightmaps (E5AA0) does the same for every surface of a new map.
//
// Nothing between two surfaces looks at a block. So the call of R_BuildLightMap only notes what it was asked for, and when
// the engine is about to end the update (slot 328h of the material system, in both functions) the noted blocks are made on
// the frame helpers, each in memory of its own, and then handed on by the game thread in the engine's order. The sums are
// those of lightblocks.h. What stays in the engine's own blocks afterwards is what the engine would have left there.
//
// The engine makes a block itself, in its turn, where its code does something else: a displacement with a dynamic light on it
// (the displacement adds the light), a surface without a plain image, more texels than a block holds. All of them are made by
// the engine while one of its debugging variables for light styles is set, and in an update with few blocks.
#pragma once
#include "codepatch.h"
#include "detour.h"
#include "lightblocks.h"
#include "lightmarks.h"
#include "../core/g64core.h"

#include <algorithm>
#include <span>
#include <vector>

namespace lightmapteam
{
using enginepatch::At;
using enginepatch::FunctionSite;
using lightblocks::Blocks;

constexpr FunctionSite MakeBlock = { 0xE5020, 0x6E4, 0x729f8a56f7028c39ull };          // R_BuildLightMap
constexpr FunctionSite MakeSurface = { 0xE4E80, 0x196, 0x147c4e12d5cbf8a9ull };        // asks for a surface's block
constexpr FunctionSite EndUpdate = { 0xECB00, 0x673, 0x5b50bdf7bb1920abull };          // EndUpdateLightmaps
constexpr FunctionSite MakeAll = { 0xE5AA0, 0x33B, 0x7946a4e00d87ff3dull };            // R_RedownloadAllLightmaps
constexpr FunctionSite ToLocal = { 0x2A39E0, 0x95, 0xb878b451e551e452ull };            // a point into the space of a brush model
constexpr FunctionSite BumpDirections = { 0xE5750, 0x29C, 0x81eea260a1ef0af5ull };     // of a surface, and where its block starts
constexpr FunctionSite Mirrored[] =   // what is written again below, or called by the two above
{
    { 0xE4B30, 0x26B, 0x242a5c549e411a56ull },      // the styles of a surface
    { 0xE37B0, 0xA9, 0x7fa2e11df2e44833ull },       // one style, plain image only
    { 0xE9810, 0xA9, 0xe1b6182e877fdfe0ull },       // does the surface have samples for the bump images
    { 0xE98C0, 0xA1, 0x81f5cbbdeaf8966full },       // does it have samples
    { 0x2A44D0, 0x167, 0xf1e3799fa125714cull },     // GetBumpNormals
};

constexpr size_t MakeBlockCall = 0xE4F70;                       // in MakeSurface
constexpr size_t EndCalls[] = { 0xECD83, 0xE5CD2 };             // in EndUpdate and MakeAll
constexpr size_t EndUpdateSlot = 0x328, UpdateLightmapSlot = 0x2E0;
constexpr std::array<unsigned char, 9> ShippedEndCall = { 0x48, 0x8B, 0x01, 0xFF, 0x90, 0x28, 0x03, 0x00, 0x00 };   // mov rax, [rcx]; call [rax+328h]
constexpr std::array<unsigned char, 9> OwnEndCall = { 0xE8, 0, 0, 0, 0, 0x0F, 0x1F, 0x40, 0x00 };                   // call; nop

constexpr size_t RvaMaterialSystem = 0xDBD180, RvaSortInfos = 0x7E5528;
constexpr size_t RvaOnlyStyleOfBlock = 0x7E4788, RvaOnlyStyle = 0x7E4808, RvaAverageStyles = 0x7DFCB8;   // console variables
constexpr size_t RvaOtherStyles = 0x7E6BE4;                     // a byte: styles are added by another function
constexpr size_t WorldLightData = 0x120;
constexpr size_t LightingOffsetInPage = 0x08, LightingStyles = 0x18, LightingSamples = 0x20;
constexpr size_t SurfaceSortId = 0x16, SortInfoSize = 0x10, SortInfoPage = 0x08;
constexpr uint32_t SurfaceIsDisplacement = 0x800;
constexpr size_t TexinfoFlags = 0x48;
constexpr uint32_t NoLight = 0x400, BumpLight = 0x800;          // texinfo flags
constexpr int MostStyles = 4, MostTexels = 0x4000, MostLights = 32;
constexpr uint8_t NoStyle = 0xFF;
constexpr size_t LightSize = 0x48;
constexpr int FloatsPerTexel = 4, TeamThreads = 4;
constexpr size_t FewestForTeam = 64;                           // fewer blocks are made sooner than the helpers are awake
constexpr size_t BatchFloats = 2 * lightblocks::Images * lightblocks::BlockBytes / sizeof(float);   // memory for blocks: two of the largest surfaces

using MakeBlockFn = void(const char* lights, const char* surface, const float* transform, uint32_t lightMask, bool bumped, bool plain);
using EndUpdateFn = void(void* materials);
using UpdateLightmapFn = void(void* materials, int page, const int* size, const int* offset, float* plain, float* bump1, float* bump2, float* bump3);
using ToLocalFn = void(const float* point, const float* transform, float* local);
using BumpDirectionsFn = void(const char* surface, float* bumps, float* blockStart);

// One call of R_BuildLightMap.
struct Request
{
    const char* lights;
    const char* surface;
    const float* transform;
    uint32_t lightMask;
    bool bumped, plain;
    int texels = 0;             // 0: the engine makes this block
    float* block = nullptr;     // the images one behind the other, without gaps

    int ImageCount() const { return bumped ? lightblocks::Images : 1; }
    size_t ImageFloats() const { return static_cast<size_t>(texels) * FloatsPerTexel; }
    Blocks Images() const { return { block, ImageFloats() }; }
};

struct Report
{
    uint64_t updates, made, leftToEngine;
};

inline char* g_engine;
inline const G64Core* g_core;
inline std::vector<Request> g_requests;     // of the update under way; game thread
inline Report g_report;

template <class Function> Function* Shipped(const FunctionSite& site) { return reinterpret_cast<Function*>(g_engine + site.rva); }

inline const char* LightingOf(const char* surface)
{
    const char* const world = At<const char*>(g_engine, lightmarks::RvaWorld);
    const ptrdiff_t index = (surface - At<const char*>(world, lightmarks::world::Surfaces)) / static_cast<ptrdiff_t>(lightmarks::surface::Size);
    return At<const char*>(world, lightmarks::world::Lighting) + index * static_cast<ptrdiff_t>(lightmarks::lighting::Size);
}

// ---- one block: R_BuildLightMap up to the hand-over; any thread ---------------------------------------------------

inline void FillImage(float* image, int texels, float brightness)
{
    const __m128 texel = _mm_setr_ps(brightness, brightness, brightness, 1.0f);
    for (int i = 0; i < texels; i++) _mm_store_ps(image + static_cast<ptrdiff_t>(i) * FloatsPerTexel, texel);
}

inline void AddStyles(const Blocks& blocks, int images, const char* lighting, int texels, bool bumpSamples)
{
    const uint8_t* samples = At<const uint8_t*>(lighting, LightingSamples);
    const ptrdiff_t styleBytes = static_cast<ptrdiff_t>(texels) * 4 * (bumpSamples ? lightblocks::Images : 1);
    for (int i = 0; i < MostStyles; i++, samples += styleBytes)
    {
        const uint8_t style = At<uint8_t>(lighting, LightingStyles + i);
        if (style == NoStyle) return;
        const float brightness =
            style < lightblocks::StyleCount ? static_cast<float>((&At<int>(g_engine, lightblocks::RvaStyleValues))[style]) * lightblocks::StyleScale : 1.0f;
        if (brightness > 0.0f) lightblocks::AddStyleTo(blocks, images, samples, texels, brightness);
    }
}

inline void AddLights(const Request& request, const lightblocks::Lightmap& map)
{
    const float* const plane = At<const float*>(request.surface, lightmarks::surface::Plane);
    float bumps[3 * lightblocks::BumpImages] = {}, blockStart[3] = {};
    bool bumpsKnown = false;
    for (int i = 0; i < MostLights; i++)
    {
        if (!(request.lightMask >> i & 1)) continue;
        const char* const light = request.lights + i * LightSize;
        float origin[3];
        Shipped<ToLocalFn>(ToLocal)(&At<float>(light, lightmarks::light::Origin), request.transform, origin);
        const float distance = lightblocks::Dot(origin, plane) - plane[3];
        const float radius = At<float>(light, lightmarks::light::Radius);
        if (!(distance >= lightmarks::FarthestBehind) || !(radius * radius > distance * distance)) continue;
        if (!request.bumped)
        {
            lightblocks::AddLightTo(request.Images(), map, light, request.surface, origin, distance * distance, radius * radius);
            continue;
        }
        if (!bumpsKnown) Shipped<BumpDirectionsFn>(BumpDirections)(request.surface, bumps, blockStart);
        bumpsKnown = true;
        lightblocks::AddBumpedLightTo(request.Images(), map, light, request.surface, origin, distance * distance, radius * radius, bumps, blockStart);
    }
}

inline void Make(const Request& request)
{
    const lightblocks::Lightmap map(request.surface);
    const char* const lighting = LightingOf(request.surface);
    const uint32_t flags = At<uint16_t>(map.texinfo, TexinfoFlags);
    const bool samples = !(flags & NoLight) && At<const void*>(At<const char*>(g_engine, lightmarks::RvaWorld), WorldLightData) &&
                         At<const void*>(lighting, LightingSamples);
    const bool bumpSamples = samples && (flags & BumpLight);
    const Blocks blocks = request.Images();

    FillImage(blocks.Image(0), request.texels, samples ? 0.0f : 1.0f);
    for (int image = 1; image < request.ImageCount(); image++) FillImage(blocks.Image(image), request.texels, samples && !bumpSamples ? 1.0f : 0.0f);
    if (samples) AddStyles(blocks, bumpSamples ? request.ImageCount() : 1, lighting, request.texels, bumpSamples);
    if (request.lightMask) AddLights(request, map);
}

// ---- the blocks of an update; game thread -------------------------------------------------------------------------

// The engine's ways to add styles that are not written here.
inline bool StylesAreAddedPlainly()
{
    return !At<uint8_t>(g_engine, RvaOtherStyles) && enginepatch::ConVarIs(g_engine, RvaOnlyStyleOfBlock, -1) && enginepatch::ConVarIs(g_engine, RvaOnlyStyle, -1) &&
           enginepatch::ConVarIs(g_engine, RvaAverageStyles, 0);
}

// How many texels to make here; 0 leaves the surface to the engine.
inline int TexelsToMake(const Request& request)
{
    const bool lightOnDisplacement = request.lightMask && (At<uint32_t>(request.surface, lightmarks::surface::Flags) & SurfaceIsDisplacement);
    const lightblocks::Lightmap map(request.surface);
    if (!request.plain || lightOnDisplacement || !map.texinfo) return 0;
    const int texels = map.width * map.height;
    return texels > 0 && texels <= MostTexels ? texels : 0;
}

inline void HandOver(const Request& request)
{
    const char* const lighting = LightingOf(request.surface);
    int size[2], offset[2];
    for (size_t axis = 0; axis < 2; axis++)
    {
        size[axis] = At<int16_t>(lighting, lightmarks::lighting::Extent + 2 * axis) + 1;
        offset[axis] = At<int16_t>(lighting, LightingOffsetInPage + 2 * axis);
    }
    const ptrdiff_t sortId = At<int16_t>(request.surface, SurfaceSortId);
    const int page = At<int>(At<const char*>(g_engine, RvaSortInfos) + sortId * static_cast<ptrdiff_t>(SortInfoSize), SortInfoPage);
    const Blocks blocks = request.Images();
    const auto bump = [&](int image) { return request.bumped ? blocks.Image(image) : nullptr; };
    void* const materials = At<void*>(g_engine, RvaMaterialSystem);
    enginepatch::Method<UpdateLightmapFn>(materials, UpdateLightmapSlot)(materials, page, size, offset, blocks.Image(0), bump(1), bump(2), bump(3));
}

// The engine's blocks as they would be after it had made these one after the other: of each, what the later ones do not cover.
inline void LeaveInEngine(std::span<const Request> made)
{
    const Blocks engine = lightblocks::EngineBlocks();
    size_t covered[lightblocks::Images] = {};
    for (auto request = made.rbegin(); request != made.rend(); ++request)
        for (int image = 0; image < request->ImageCount(); image++)
        {
            const size_t end = request->ImageFloats();
            if (end <= covered[image]) continue;
            memcpy(engine.Image(image) + covered[image], request->Images().Image(image) + covered[image], (end - covered[image]) * sizeof(float));
            covered[image] = end;
        }
}

inline void MakeInEngine(const Request& request)
{
    Shipped<MakeBlockFn>(MakeBlock)(request.lights, request.surface, request.transform, request.lightMask, request.bumped, request.plain);
    g_report.leftToEngine++;
}

// As many requests from the front as there is memory for, which is shared out to them.
inline std::span<Request> NextBatch(std::span<Request> requests, std::vector<__m128>& memory)
{
    float* const start = reinterpret_cast<float*>(memory.data());
    size_t used = 0, count = 0;
    for (; count < requests.size(); count++)
    {
        Request& request = requests[count];
        request.texels = TexelsToMake(request);
        const size_t wanted = request.ImageFloats() * static_cast<size_t>(request.ImageCount());
        if (used + wanted > BatchFloats) break;
        request.block = start + used;
        used += wanted;
    }
    return requests.first(count);
}

inline void MakeBatch(std::span<const Request> batch)
{
    static const int scope = g_core->ProfId("light blocks");
    G64ShareLoop(g_core, static_cast<uint32_t>(batch.size()), 1, TeamThreads, scope, [batch](uint32_t from, uint32_t to, int)
    {
        for (const Request& request : batch.subspan(from, to - from))
            if (request.texels) Make(request);
    });
    size_t left = 0;    // the blocks up to here are in the engine's memory as well
    for (size_t i = 0; i < batch.size(); i++)
    {
        if (batch[i].texels)
        {
            HandOver(batch[i]);
            g_report.made++;
            continue;
        }
        LeaveInEngine(batch.subspan(left, i - left));
        MakeInEngine(batch[i]);
        left = i + 1;
    }
    LeaveInEngine(batch.subspan(left));
}

inline void MakeRequested()
{
    if (g_requests.empty()) return;
    g_report.updates++;
    std::span<Request> waiting = g_requests;
    if (waiting.size() < FewestForTeam || !At<const void*>(g_engine, RvaSortInfos) || !StylesAreAddedPlainly())
        for (const Request& request : waiting) MakeInEngine(request);
    else
    {
        static std::vector<__m128> memory(BatchFloats / FloatsPerTexel);
        while (!waiting.empty())
        {
            const std::span<Request> batch = NextBatch(waiting, memory);
            MakeBatch(batch);
            waiting = waiting.subspan(batch.size());
        }
    }
    g_requests.clear();
}

// ---- what the engine calls ------------------------------------------------------------------------------------------

inline void NoteRequest(const char* lights, const char* surface, const float* transform, uint32_t lightMask, bool bumped, bool plain)
{
    g_requests.push_back({ lights, surface, transform, lightMask, bumped, plain });
}

inline void EndAfterRequests(void* materials)
{
    MakeRequested();
    enginepatch::Method<EndUpdateFn>(materials, EndUpdateSlot)(materials);
}

// ---- patching -------------------------------------------------------------------------------------------------------

inline enginepatch::CodePatch g_endPatches[std::size(EndCalls)];
inline enginepatch::CallPatch g_makePatch;

// Game thread, between frames: no update is under way.
inline const char* Remove()
{
    const char* why = g_makePatch.Remove();     // first: a request noted without an end call would stay unmade
    for (enginepatch::CodePatch& patch : g_endPatches)
        if (const char* const failed = patch.Remove()) why = failed;
    return why;
}

// Game thread, between frames, after lightblocks::Install. nullptr when installed, else why not.
inline const char* Install(unsigned char* engine, const G64Core* core)
{
    if (!G64HasTeam(core)) return "no frame helpers";
    if (!lightblocks::g_stylePatch.Installed()) return "the functions for single blocks are not rewritten";   // their hashes are checked there
    for (const FunctionSite& site : { MakeBlock, MakeSurface, EndUpdate, MakeAll, ToLocal, BumpDirections })
        if (!enginepatch::MatchesBuild(engine, site)) return "the lightmap update differs from the known build (or is already rewritten)";
    for (const FunctionSite& site : Mirrored)
        if (!enginepatch::MatchesBuild(engine, site)) return "a function for lightmap blocks differs from the known build";
    if (!enginepatch::CallsFunction(engine, MakeBlockCall, MakeBlock.rva)) return "the call for a block goes elsewhere";

    constexpr size_t StubSize = 16;
    static unsigned char* const stubs = enginepatch::AllocateNear(engine, StubSize * (std::size(EndCalls) + 1));
    if (!stubs) return "no memory near the module";
    g_engine = reinterpret_cast<char*>(engine);
    g_core = core;
    const char* why = nullptr;
    for (size_t i = 0; i < std::size(EndCalls) && !why; i++)
        why = g_endPatches[i].WriteCall(engine + EndCalls[i], ShippedEndCall, OwnEndCall, 0, stubs + i * StubSize, reinterpret_cast<const void*>(&EndAfterRequests));
    if (!why && !g_makePatch.Write(engine + MakeBlockCall, stubs + std::size(EndCalls) * StubSize, reinterpret_cast<const void*>(&NoteRequest)))
        why = "a code page could not be unprotected";
    if (why) Remove();
    return why;
}
}
