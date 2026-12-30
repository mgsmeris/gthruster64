// Static props keep the lighting the map load gave them (engine.dll, CStaticPropMgr and CModelRender).
//
// The load computes a colour per vertex of every static prop in CStaticPropMgr::PrecacheLighting (224CA0, near the end of the
// load). The first frame in the map then does it all again: R_LevelInit (F0450) raised "lightmaps need a rebuild" long before,
// and the check in front of the view (ECA50) answers that flag with all lightmaps and with
// CStaticPropMgr::RecomputeStaticLighting (2253D0). On rp_paralake_city_v6, 16305 props, that was 1.2 to 1.5 s of the first frame.
//
// The colours are a function of what UpdateStaticPropColorData (10EFE0) reads. After the load's pass this takes a hash of those
// inputs per prop, and the first recompute after it skips the props whose hash is still the same and whose colours are still
// there; every other prop goes through the engine's own function. The inputs:
//   for all props: whether HDR is on (it selects the light cache flags), the value of light style 0 and the linear to vertex colour
//                  table (DADE90, rebuilt by ECA50 itself);
//   per prop:      the light cache state (1E3A70's result: ambient cube and local lights), each local light and the value of its
//                  style, origin and angles, the model's header and hardware data, and the colour meshes.
// Not covered, so always lit by the engine: props without a light cache entry, props with colours read from disk, and
// everything while r_debugrandomstaticlighting or r_proplightingfromdisk 2 paint the props in debug colours.
//
// The engine's recompute of a prop has one more effect, which a skipped prop still gets: with r_decalstaticprops the light
// cache state is copied into the model instance, for the decals on the prop.
//
// Both functions are only called through the manager's vtable (3EF5D8), so the hook is two of its slots and no code is
// written. Game thread only. The hashes are used once: a recompute later in the game (a changed setting) is the engine's.
#pragma once
#include <windows.h>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include "engine/patch.h"

namespace proprelight
{
// engine.dll of the December 2026 build (sha256 f65f5e99...52a1d)
constexpr size_t RvaManager = 0x4F5940;              // the CStaticPropMgr object; its first field is the vtable
constexpr size_t RvaPrecache = 0x224CA0, RvaRecompute = 0x2253D0;
constexpr size_t SlotPrecache = 0x18 / 8, SlotRecompute = 0x30 / 8;
constexpr size_t RvaModelRender = 0x4D8078;          // pointer to the CModelRender object
constexpr size_t RvaModelCache = 0xDBD258;           // pointer to MDLCache004
constexpr size_t RvaHardwareConfig = 0xDBD1A0;       // pointer to the material system's hardware configuration
constexpr size_t RvaLightcacheGetStatic = 0x1E3A70;
constexpr size_t RvaVertexColourTable = 0xDADE90, VertexColourEntries = 4096;
constexpr size_t RvaStyleValues = 0x7E3D50;          // int per light style, 264 is full
constexpr uint32_t StyleCount = 0x80;
constexpr size_t RvaDebugRandomLighting = 0x7E29A8, RvaLightingFromDisk = 0x7E2A28, RvaDecalState = 0x7E28C8;   // pointers to console variables

// The functions whose reads are listed above, by their first unwind range (the rest follows with the build).
constexpr enginepatch::FunctionSite Sites[] = {
    { RvaRecompute, 121, 0xd7264a0c718044bcull },
    { RvaLightcacheGetStatic, 0x99, 0xecb4c12bf066237eull },
    { 0x10EFE0, 0x1C7, 0xdaff839b9be21aecull },      // UpdateStaticPropColorData
    { 0x104570, 0x130, 0x13cf3d92f7d8b8d2ull },      // CModelRender::RecomputeStaticLighting
    { 0x108F10, 0x150, 0xe88d13ef37cb781full },      // the colours of one mesh's vertices
    { 0x10AD40, 0x157, 0x369e9dfb5893c439ull },      // finds or makes a prop's colour meshes
};

// A static prop in the manager's array.
constexpr size_t PropSize = 0x100, PropRenderable = 0x08, PropInstance = 0x3A;
constexpr size_t ManagerProps = 0x38, ManagerPropCount = 0x48;
constexpr size_t SlotShouldDraw = 0x18 / 8;          // of the prop's IClientRenderable part, asked by both loops
constexpr size_t SlotOrigin = 0x08 / 8, SlotAngles = 0x10 / 8;
// CModelRender and its model instances
constexpr size_t RenderColourCache = 0x10, RenderInstances = 0x18, SlotRecomputeOne = 0x70 / 8;
constexpr size_t InstanceSize = 0x148, InstanceModel = 0x08, InstanceFlags = 0x12E, InstanceLight = 0x130, InstanceColours = 0x138;
constexpr size_t InstanceDecalState = 0x88, LightingStateSize = 0x70;
constexpr uint16_t HasLightCache = 1, HasDiskColours = 2, NoInstance = 0xFFFF;
constexpr size_t SlotCacheGet = 0x68 / 8;            // Get(handle, frame lock)
constexpr size_t ColourFlags = 0x30;
constexpr uint32_t ColourStateBits = 0x1F, ColoursReady = 2;   // the other bits: invalid, retry, and two that lighting clears
constexpr size_t ModelStudioHandle = 0x60;
constexpr size_t SlotStudioHeader = 0x50 / 8, SlotHardwareData = 0x58 / 8, SlotLock = 0xD0 / 8, SlotUnlock = 0xD8 / 8;
constexpr size_t HeaderChecksum = 0x08;
constexpr size_t SlotHdrEnabled = 0x150 / 8;
// LightingState_t (the ambient cube, the number of lights, the lights) and dworldlight_t
constexpr size_t StateLightCount = 0x48, StateLights = 0x50, LightSize = 0x58, LightStyle = 0x2C;
constexpr int MaxLocalLights = 4;
constexpr unsigned LightStatic = 1, LightStaticAndStyles = 5;

using ManagerFn = void(__fastcall*)(unsigned char* manager);

struct Report
{
    int props = 0, kept = 0, lit = 0;
    int unlit = 0;   // the engine's function lit nothing: the model's mesh data was not in the model cache
    bool sharedInputsChanged = false;
    double hashMs = 0, recomputeMs = 0;
};

inline unsigned char* g_engine;                       // while hooked
inline ManagerFn g_precache, g_recompute;             // the engine's own
inline std::vector<uint64_t> g_hashes;                // per prop after the load's pass; 0: not known. Empty: no pass to compare with
inline uint64_t g_sharedHash;
inline double g_hashMs;
inline void (*g_onRecomputed)(const Report&);

template <class T> T& At(void* base, size_t offset) { return *reinterpret_cast<T*>(static_cast<unsigned char*>(base) + offset); }
template <class Result, class... Args> Result Call(void* object, size_t slot, Args... args)
{
    return reinterpret_cast<Result(__fastcall*)(void*, Args...)>((*static_cast<void***>(object))[slot])(object, args...);
}

class InputHash
{
public:
    explicit InputHash(uint64_t seed) : hash_(seed) {}
    void Bytes(const void* data, size_t size)
    {
        const auto* p = static_cast<const unsigned char*>(data);
        for (; size >= sizeof(uint64_t); p += sizeof(uint64_t), size -= sizeof(uint64_t)) { uint64_t word; memcpy(&word, p, sizeof word); Mix(word); }
        uint64_t rest = 0;
        memcpy(&rest, p, size);
        if (size) Mix(rest);
    }
    template <class T> void Value(const T& value) { Bytes(&value, sizeof value); }
    uint64_t Result() const { return hash_ ? hash_ : 1; }
private:
    void Mix(uint64_t word)
    {
        hash_ = (hash_ ^ word) * 0x9E3779B97F4A7C15ull;
        hash_ ^= hash_ >> 32;
    }
    uint64_t hash_;
};

inline const char* CheckSite(const unsigned char* engine)
{
    for (const enginepatch::FunctionSite& site : Sites)
        if (!enginepatch::MatchesBuild(engine, site)) return "static prop lighting differs from the known build";
    const auto* vtable = *reinterpret_cast<const unsigned char* const* const*>(engine + RvaManager);
    if (vtable[SlotPrecache] != engine + RvaPrecache || vtable[SlotRecompute] != engine + RvaRecompute)
        return "the static prop manager's functions are not the known ones";
    return nullptr;
}

inline int StyleValue(uint32_t style) { return At<int>(g_engine, RvaStyleValues + style * sizeof(int)); }

// A console variable's number; nothing while its value is kept as text, which only the engine's own reader understands.
inline std::optional<int> VariableValue(size_t rva)
{
    constexpr size_t TextValue = 0x78, NumberValue = 0x58;
    auto* variable = At<unsigned char*>(g_engine, rva);
    const char* text = At<const char*>(variable, TextValue);
    if (text && *text) return std::nullopt;
    return At<int>(variable, NumberValue);
}
// Whether the settings are ones this file knows the effect of.
inline bool KnownSettings()
{
    constexpr int ShowDiskState = 2;
    const std::optional<int> random = VariableValue(RvaDebugRandomLighting), disk = VariableValue(RvaLightingFromDisk);
    return random == 0 && disk && disk != ShowDiskState && VariableValue(RvaDecalState);
}

inline bool HdrEnabled() { return Call<bool>(At<void*>(g_engine, RvaHardwareConfig), SlotHdrEnabled); }

// The inputs all props share.
inline uint64_t SharedHash(bool hdr)
{
    InputHash hash(0);
    hash.Value(hdr);
    hash.Value(StyleValue(0));
    hash.Bytes(g_engine + RvaVertexColourTable, VertexColourEntries * sizeof(float));
    return hash.Result();
}

inline unsigned char* Instance(unsigned char* render, uint16_t index) { return At<unsigned char*>(render, RenderInstances) + size_t(index) * InstanceSize; }

inline unsigned char* LightcacheGetStatic(unsigned char* entry, unsigned flags)
{
    using Fn = unsigned char*(__fastcall*)(unsigned char* entry, void** cubemap, unsigned flags);
    return reinterpret_cast<Fn>(g_engine + RvaLightcacheGetStatic)(entry, nullptr, flags);
}

// The hash of a prop's own inputs; 0 when it has to be lit by the engine. The model cache is locked by the caller.
inline uint64_t PropHash(unsigned char* prop, unsigned char* render, void* modelCache, bool hdr)
{
    const uint16_t index = At<uint16_t>(prop, PropInstance);
    if (index == NoInstance) return 0;
    unsigned char* instance = Instance(render, index);
    unsigned char* light = At<unsigned char*>(instance, InstanceLight);
    if ((At<uint16_t>(instance, InstanceFlags) & (HasLightCache | HasDiskColours)) != HasLightCache || !light) return 0;

    void* colours = Call<void*>(At<void*>(render, RenderColourCache), SlotCacheGet, At<void*>(instance, InstanceColours), true);
    if (!colours || (At<uint32_t>(colours, ColourFlags) & ColourStateBits) != ColoursReady) return 0;
    const uint16_t studio = At<uint16_t>(At<void*>(instance, InstanceModel), ModelStudioHandle);
    void* header = Call<void*>(modelCache, SlotStudioHeader, studio);
    void* hardware = Call<void*>(modelCache, SlotHardwareData, studio);
    if (!header || !hardware) return 0;

    InputHash hash(0);
    hash.Value(colours);
    hash.Value(header);
    hash.Value(At<int>(header, HeaderChecksum));
    hash.Value(hardware);
    void* renderable = prop + PropRenderable;
    constexpr size_t VectorSize = 3 * sizeof(float);
    hash.Bytes(Call<const void*>(renderable, SlotOrigin), VectorSize);
    hash.Bytes(Call<const void*>(renderable, SlotAngles), VectorSize);

    unsigned char* state = LightcacheGetStatic(light, hdr ? LightStatic : LightStaticAndStyles);
    const int lights = At<int>(state, StateLightCount);
    if (lights < 0 || lights > MaxLocalLights) return 0;
    hash.Bytes(state, StateLightCount + sizeof(int));
    for (int i = 0; i < lights; i++)
    {
        unsigned char* local = At<unsigned char*>(state, StateLights + i * sizeof(void*));
        const uint32_t style = At<uint32_t>(local, LightStyle);
        hash.Bytes(local, LightSize);
        if (style < StyleCount) hash.Value(StyleValue(style));
    }
    return hash.Result();
}

inline double MsSince(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

inline bool ShouldDraw(unsigned char* prop) { return Call<bool>(prop + PropRenderable, SlotShouldDraw); }

inline void CopyDecalState(unsigned char* instance)
{
    memcpy(instance + InstanceDecalState, LightcacheGetStatic(At<unsigned char*>(instance, InstanceLight), LightStatic), LightingStateSize);
}

inline void __fastcall Precache(unsigned char* manager)
{
    g_precache(manager);
    g_hashes.clear();
    if (!KnownSettings()) return;
    const auto start = std::chrono::steady_clock::now();
    const bool hdr = HdrEnabled();
    void* modelCache = At<void*>(g_engine, RvaModelCache);
    unsigned char* render = At<unsigned char*>(g_engine, RvaModelRender);
    unsigned char* props = At<unsigned char*>(manager, ManagerProps);
    g_sharedHash = SharedHash(hdr);
    g_hashes.resize(size_t(At<int>(manager, ManagerPropCount)));
    Call<void>(modelCache, SlotLock);
    for (size_t i = 0; i < g_hashes.size(); i++) g_hashes[i] = PropHash(props + i * PropSize, render, modelCache, hdr);
    Call<void>(modelCache, SlotUnlock);
    g_hashMs = MsSince(start);
}

inline void __fastcall Recompute(unsigned char* manager)
{
    const std::vector<uint64_t> hashes = std::move(g_hashes);
    g_hashes.clear();
    const int count = At<int>(manager, ManagerPropCount);
    if (hashes.empty() || hashes.size() != size_t(count) || !KnownSettings()) { g_recompute(manager); return; }

    const auto start = std::chrono::steady_clock::now();
    const bool hdr = HdrEnabled();
    void* modelCache = At<void*>(g_engine, RvaModelCache);
    unsigned char* render = At<unsigned char*>(g_engine, RvaModelRender);
    Report report;
    report.props = count;
    report.hashMs = g_hashMs;
    const bool decalState = VariableValue(RvaDecalState) != 0;
    report.sharedInputsChanged = SharedHash(hdr) != g_sharedHash;
    for (int i = count - 1; i >= 0; i--)   // the engine's order
    {
        unsigned char* prop = At<unsigned char*>(manager, ManagerProps) + size_t(i) * PropSize;
        if (!ShouldDraw(prop)) continue;
        bool keep = false;
        if (!report.sharedInputsChanged && hashes[size_t(i)])
        {
            Call<void>(modelCache, SlotLock);
            keep = PropHash(prop, render, modelCache, hdr) == hashes[size_t(i)];
            Call<void>(modelCache, SlotUnlock);
        }
        const uint16_t instance = At<uint16_t>(prop, PropInstance);
        if (keep)
        {
            if (decalState) CopyDecalState(Instance(render, instance));
            report.kept++;
            continue;
        }
        if (Call<bool>(render, SlotRecomputeOne, instance)) report.lit++;
        else report.unlit++;
    }
    report.recomputeMs = MsSince(start);
    if (g_onRecomputed) g_onRecomputed(report);
}

inline bool SwapSlot(void** slot, void* expected, void* replacement)
{
    return *slot == expected && enginepatch::WriteCode(slot, &replacement, sizeof replacement);
}

// Between frames and outside a load, on the game thread.
inline bool Hook(unsigned char* engine)
{
    void** vtable = At<void**>(engine, RvaManager);
    g_engine = engine;
    g_precache = reinterpret_cast<ManagerFn>(engine + RvaPrecache);
    g_recompute = reinterpret_cast<ManagerFn>(engine + RvaRecompute);
    return SwapSlot(&vtable[SlotPrecache], reinterpret_cast<void*>(g_precache), reinterpret_cast<void*>(&Precache)) &&
           SwapSlot(&vtable[SlotRecompute], reinterpret_cast<void*>(g_recompute), reinterpret_cast<void*>(&Recompute));
}

// A slot another module has replaced since stays as it is.
inline bool Unhook(unsigned char* engine)
{
    void** vtable = At<void**>(engine, RvaManager);
    const bool precache = SwapSlot(&vtable[SlotPrecache], reinterpret_cast<void*>(&Precache), reinterpret_cast<void*>(g_precache));
    const bool recompute = SwapSlot(&vtable[SlotRecompute], reinterpret_cast<void*>(&Recompute), reinterpret_cast<void*>(g_recompute));
    g_hashes.clear();
    return precache && recompute;
}
}
