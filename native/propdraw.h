// Static props (prop_pass): CModelRender::DrawStaticPropArrayFast of engine.dll (rva 105030), rewritten.
//
// The engine walks the array of props several times: a linear search for each prop's model, a check of its baked lighting that reads
// the model's whole mesh tree, the LOD, a sort, the lighting state, and only then the draw. studiorender.dll finds out there that the
// prop is hidden behind the world, after everything has been done for it. Here:
//   - a prop that is hidden is dropped first, before anything is looked up for it but its model's hardware data;
//   - the models of the array are looked up through a hash table, once per pass, with everything that is the same for all their props;
//   - a prop's baked lighting is taken from the data cache once instead of three or four times.
// The props that are left get the same draws, in the same order, with the same state.
//
// Props the engine does more for go to its own function, as an array of their own: those with decals, those a projected texture
// falls on, those whose baked lighting is missing, still loading or of another mesh, and those without a light cache entry. So do
// whole arrays drawn for shadow depth, or while r_lod, a material override or the material system's call queue is in use.
//
// Lua can read a material's colour and can be called by its proxies, so a hidden prop is not dropped without a trace:
//   - an array with a model whose proxies may be Lua goes to the engine's function as it is, hidden props too. Not only the props of that
//     model: the engine's sort leaves equal ones in an order that depends on the whole array;
//   - proxies nobody can count (sr::PropPass::Proxies::Repeatable, as those of a city's lamps and signs) run at least once in a pass;
//   - so does one with a model that has a prop with a colour of its own on the map: the material keeps the colour of the prop drawn last;
//   - for the others the materials are left white.
//
// The entry of the function is replaced with a jump; a trampoline keeps the original callable. Removal writes the bytes back.
#pragma once
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "engine/patch.h"
#include "sr/gmod/studio_gmod.h"
#include "sr/prop_pass.h"

namespace propdraw
{
// engine.dll, Dec 2026 build (sha256 f65f5e99...)
inline constexpr enginepatch::FunctionSite Loop = { 0x105030, 0x1EF3, 0xCC061EC97B19179Bull };
inline constexpr enginepatch::FunctionSite Called[] = {
    { 0x1E3A70, 0x99, 0xECB4C12BF066237Eull },    // LightcacheGetDynamic(cache, &cubemap, flags)
    { 0x1E5220, 0x0B, 0xB1FC10B67D048AA8ull },    // whether an entry's baked light has styles that changed
    { 0x110970, 0x324, 0x08179F66C3749293ull },   // WorldLightToMaterialLight(worldLight, &light)
};
constexpr size_t RvaDynamicLight = 0x1E3A70, RvaStylesChanged = 0x1E5220, RvaConvertLight = 0x110970;
constexpr size_t RvaMaterialSystem = 0xDBD180, RvaStudioRender = 0xDBD200, RvaModelCache = 0xDBD258;   // interface pointers
constexpr size_t RvaShadowManager = 0x4D9088;
constexpr size_t RvaLod = 0x7E25C8, RvaLodOverride = 0x7E3948, RvaSpecular = 0x7E2C28;                 // console variables
constexpr size_t RvaLightStyles = 0x7E3D50;      // int[128], 264 is full light
constexpr size_t RvaViewOrigin = 0x6DFAD8, RvaViewRight = 0x4D7DA8, RvaViewUp = 0x4D7DB8, RvaViewForward = 0x4D7D98;
inline constexpr unsigned char Entry[5] = { 0x44, 0x88, 0x4C, 0x24, 0x20 };   // mov [rsp+20h], r9b
constexpr size_t StubSize = 48;

// One prop of the array (0x28 bytes, filled at 222E10).
struct Prop
{
    const float* modelToWorld;
    const char* model;           // model_t
    void* renderable;
    const float* lightingOrigin;
    uint16_t skin;
    uint16_t instance;           // index of its ModelInstance_t
};
static_assert(sizeof(Prop) == 0x28);

// LightingState_t.
struct Lighting
{
    float cube[6][3];
    int32_t count;
    const char* lights[4];
};
static_assert(sizeof(Lighting) == 0x70 && offsetof(Lighting, count) == 0x48 && offsetof(Lighting, lights) == 0x50);

constexpr int NoLighting = -1;
constexpr int MaxLights = 4, CountedStyles = 128;
constexpr float FullStyle = 1.0f / 264.0f;
constexpr int DrawFlags = 8;                      // what the engine passes for a colour pass
constexpr int MatrixModeModel = 10;
constexpr float DarkCube = 1e-4f;                 // a cube below this on every side adds nothing

// ModelInstance_t
constexpr size_t InstanceSize = 0x148, InstanceDecals = 0x10, InstanceFlags = 0x12E, InstanceLightCache = 0x130, InstanceColorMesh = 0x138;
constexpr uint8_t InstanceHasLightCache = 1;
// model_t
constexpr size_t ModelFlags = 0x3C, ModelHandle = 0x60;
constexpr uint32_t ModelVertexLit = 0x4, ModelBumpMapped = 0x200, ModelEnvCubemap = 0x400;
// studiohdr_t
constexpr size_t HeaderFlags = 0x98;
constexpr uint8_t HeaderStaticProp = 0x10;
// CColorMeshData: the number of colour meshes, the meshes, and how far its loading is.
constexpr size_t ColorMeshes = 0x08, ColorFlags = 0x30;
constexpr uint8_t ColorValid = 0x2, ColorLoaded = 0x4, ColorCreated = 0x8, ColorRetry = 0x10;

// Interface slots, as byte offsets into the vtable.
constexpr size_t CtxAcquire = 0x00, CtxRelease = 0x08, CtxLocalCubemap = 0x18, CtxAmbientLight = 0x60, CtxMatrixMode = 0x90, CtxPushMatrix = 0x98,
                 CtxPopMatrix = 0xA0, CtxLoadIdentity = 0xE8, CtxPixelDiameter = 0x258, CtxAfterShadows = 0x410, CtxCallQueue = 0x488,
                 CtxLightingOrigin = 0x4D8;
constexpr size_t MatSysContext = 0x310;
constexpr size_t CacheHeader = 0x50, CacheHardware = 0x58, CacheBeginLock = 0xD0, CacheEndLock = 0xD8;
constexpr size_t ColorCacheGet = 0x68;
constexpr size_t StudioCube = 0x80, StudioLights = 0x90, StudioView = 0x98, StudioColor = 0xD8, StudioAlpha = 0xE0, StudioClearShadows = 0x140;
constexpr size_t ShadowsOnModel = 0x150;
constexpr size_t RenderableColor = 0x70;

template <class Result = void, class... Args>
inline Result Call(void* object, size_t slot, Args... args)
{
    using Fn = Result (*)(void*, Args...);
    return (*reinterpret_cast<Fn*>(*static_cast<char**>(object) + slot))(object, args...);
}

template <class T>
inline T At(const void* base, size_t offset)
{
    T value;
    memcpy(&value, static_cast<const char*>(base) + offset, sizeof value);
    return value;
}

using DrawFn = uint64_t (*)(char* modelRender, const Prop* props, int count, bool shadowDepth);
using DynamicLightFn = const Lighting* (*)(void* cache, void** cubemap, uint32_t flags);
using StylesChangedFn = bool (*)(void* cache);
using ConvertLightFn = bool (*)(const char* worldLight, sr::LightDesc* light);

struct Counts
{
    uint64_t passes = 0, props = 0, hidden = 0, lit = 0;
    uint64_t toEngine = 0, decals = 0, shadows = 0, colors = 0, lightCache = 0, traced = 0;   // props handed to the engine's own function, and why
};

inline char* g_engine;
inline DrawFn g_original;
inline sr::PropPass* g_pass;
inline Counts g_counts;
inline bool g_running;      // a pass is being drawn: a material's proxy may draw another view

// What is the same for every prop of a model.
struct Model
{
    const char* model;
    const char* header;
    const sr::StudioHardwareData* hardware;
    int colorMeshes;            // its mesh groups over all LODs: what baked lighting made for it must have
    float largest;              // the pixels of its largest prop: near models are drawn first
    bool vertexLit, envCubemap, bakedLight;
    bool traced;                // counted proxies: see above
    bool repeats;               // repeatable ones
    int whiteSkin, otherSkin;   // the skin last asked for whose materials are white already, or are not; -1 for none
    int passedSkin, passedLod;  // with repeatable proxies: the hidden prop last gone through; -1 for none
    uint32_t pass;
};

struct Record
{
    const Prop* prop;
    const char* colors;         // ColorMeshInfo_t[], null without baked lighting
    void* cubemap;
    int model;
    int16_t lod;
    int lighting;               // index into Scratch::lighting
};

// Kept between passes so that none allocates.
struct Scratch
{
    std::vector<Model> models;
    std::vector<int> table;     // open addressing: index into models, or -1
    std::vector<Record> records;
    std::vector<Lighting> lighting;
    std::vector<Prop> toEngine;
    std::vector<int> modelOf;       // per prop
    std::vector<Record> passedBy;   // hidden props whose materials are not white
};
inline Scratch g_scratch;

// The models that have a prop with a colour, or with a lightmap texture. A static prop keeps both as long as the map, so each is asked
// once: `asked` has a mark of the prop and its place for every ModelInstance_t. Another prop in the place of one means another map.
struct Colours
{
    std::vector<uint32_t> asked;
    std::vector<const char*> models;
    // Bits of a mark, for a prop that was hidden whenever it was gone through.
    static constexpr uint32_t LightmapKnown = 2;    // it has none
    static constexpr uint32_t LightmapLoaded = 4;   // the engine has been asked once to load what tells
    static constexpr uint32_t Bits = LightmapKnown | LightmapLoaded;
    bool Has(const char* model) const { return std::find(models.begin(), models.end(), model) != models.end(); }
};
inline Colours g_colours;

// ConVar::GetInt as the engine inlines it; false when the variable has a text of its own, which the engine parses each time.
inline bool PlainInt(size_t rva, int* value)
{
    const char* variable = At<const char*>(g_engine, rva);
    const char* text = At<const char*>(variable, 0x78);
    if (text && *text) return false;
    *value = At<int>(variable, 0x58);
    return true;
}

inline int CountColorMeshes(const sr::StudioHardwareData& hardware)
{
    int count = 0;
    for (int lod = hardware.rootLod; lod < hardware.numLods; ++lod)
        for (int mesh = 0; mesh < hardware.numStudioMeshes; ++mesh) count += hardware.lods[lod].meshData[mesh].numGroups;
    return count;
}

inline void FillModel(void* modelCache, const char* model, Model* out)
{
    const auto handle = At<uint16_t>(model, ModelHandle);
    const auto flags = At<uint32_t>(model, ModelFlags);
    *out = Model{};
    out->model = model;
    out->whiteSkin = out->otherSkin = out->passedSkin = out->passedLod = -1;
    out->hardware = Call<const sr::StudioHardwareData*>(modelCache, CacheHardware, handle);
    if (!out->hardware) return;
    out->header = Call<const char*>(modelCache, CacheHeader, handle);
    const sr::PropPass::Proxies proxies = g_pass->proxiesOf(out->hardware);
    out->traced = proxies == sr::PropPass::Proxies::Counted;
    out->repeats = proxies == sr::PropPass::Proxies::Repeatable;
    out->colorMeshes = CountColorMeshes(*out->hardware);
    out->largest = 1.0f;
    out->vertexLit = (flags & ModelVertexLit) != 0;
    out->envCubemap = (flags & ModelEnvCubemap) != 0;
    out->bakedLight = out->header && (static_cast<uint8_t>(out->header[HeaderFlags]) & HeaderStaticProp) && !(flags & ModelBumpMapped);
}

// The index of the prop's model in Scratch::models, added at its first prop. `table` has more than twice as many places as props.
inline int FindModel(Scratch& s, void* modelCache, const char* model)
{
    const size_t mask = s.table.size() - 1;
    size_t at = (reinterpret_cast<uintptr_t>(model) >> 4) * 0x9E3779B97F4A7C15ull >> 40 & mask;
    for (; s.table[at] >= 0; at = (at + 1) & mask)
        if (s.models[static_cast<size_t>(s.table[at])].model == model) return s.table[at];
    s.table[at] = static_cast<int>(s.models.size());
    FillModel(modelCache, model, &s.models.emplace_back());
    return s.table[at];
}

inline int16_t LodFor(const sr::StudioHardwareData& hardware, float pixels)
{
    const int root = hardware.rootLod;
    if (hardware.numLods == 0) return static_cast<int16_t>((std::max)(0, root));
    const float metric = pixels == 0.0f ? 0.0f : 100.0f / pixels;
    // A last LOD with a negative switch point is the shadow's.
    int last = hardware.numLods - 1;
    if (hardware.lods[last].switchPoint < 0.0f) --last;
    int lod = root;
    while (lod < last && !(metric < hardware.lods[lod + 1].switchPoint)) ++lod;
    return static_cast<int16_t>((std::max)(root, root < last ? lod : last));
}

inline bool AddsNothing(const Lighting& light)
{
    if (light.count != 0) return false;
    for (const auto& side : light.cube)
        for (const float value : side)
            if (value <= -DarkCube || value >= DarkCube) return false;
    return true;
}

enum class Baked { Absent, Usable, Engine };

// The prop's baked vertex lighting. Engine: something has to be loaded, made or thrown away for it.
inline Baked BakedLighting(char* modelRender, const char* instance, const Model& model, const char** colors)
{
    const auto handle = At<void*>(instance, InstanceColorMesh);
    void* cache = At<void*>(modelRender, 0x10);
    const char* data = handle ? Call<const char*>(cache, ColorCacheGet, handle, true) : nullptr;
    if (data && At<int>(data, 0) != model.colorMeshes) return Baked::Engine;
    if (!model.bakedLight) return Baked::Absent;
    if (!data) return Baked::Engine;
    const auto flags = static_cast<uint8_t>(data[ColorFlags]);
    if ((flags & ColorRetry) || ((flags & ColorLoaded) && !(flags & ColorCreated))) return Baked::Engine;
    if (!(flags & (ColorValid | ColorLoaded))) return Baked::Absent;
    *colors = At<const char*>(data, ColorMeshes);
    return Baked::Usable;
}

// Fills the record of a visible prop; false when the engine's function has to draw it.
inline bool Prepare(Scratch& s, char* modelRender, const Prop& prop, const Model& model, bool cubemaps, Record* record)
{
    const char* instance = At<const char*>(modelRender, 0x18) + size_t(prop.instance) * InstanceSize;
    if (At<void*>(instance, InstanceDecals)) { ++g_counts.decals; return false; }
    void* shadows = At<void*>(g_engine, RvaShadowManager);
    if (Call<bool>(shadows, ShadowsOnModel, prop.instance)) { ++g_counts.shadows; return false; }
    const Baked baked = BakedLighting(modelRender, instance, model, &record->colors);
    if (baked == Baked::Engine) { ++g_counts.colors; return false; }

    const bool cubemap = cubemaps || model.envCubemap;
    if (!model.vertexLit && !cubemap) return true;
    void* entry = (static_cast<uint8_t>(instance[InstanceFlags]) & InstanceHasLightCache) ? At<void*>(instance, InstanceLightCache) : nullptr;
    if (!entry) { ++g_counts.lightCache; return false; }
    // Baked lighting leaves the static part (bit 0) out, unless light styles have changed it.
    const bool stylesChanged = baked == Baked::Usable && reinterpret_cast<StylesChangedFn>(g_engine + RvaStylesChanged)(entry);
    void* texture = nullptr;
    const Lighting* light = reinterpret_cast<DynamicLightFn>(g_engine + RvaDynamicLight)(entry, &texture, baked == Baked::Usable && !stylesChanged ? 6u : 7u);
    if (cubemap) record->cubemap = texture;
    if (model.vertexLit && !AddsNothing(*light))
    {
        record->lighting = static_cast<int>(s.lighting.size());
        s.lighting.push_back(*light);
    }
    return true;
}

inline void SetLighting(void* context, void* studio, const Prop& prop, const Lighting& light)
{
    Call(studio, StudioCube, static_cast<const float*>(light.cube[0]));
    float origin[3];
    memcpy(origin, prop.lightingOrigin, sizeof origin);
    Call(context, CtxLightingOrigin, static_cast<const float*>(origin));

    sr::LightDesc lights[MaxLights] = {};
    const auto convert = reinterpret_cast<ConvertLightFn>(g_engine + RvaConvertLight);
    const int* styles = reinterpret_cast<const int*>(g_engine + RvaLightStyles);
    int count = 0;
    for (int i = 0; i < light.count && light.count <= MaxLights; ++i)
    {
        sr::LightDesc& out = lights[count];
        if (!convert(light.lights[i], &out)) continue;
        const auto style = At<uint32_t>(light.lights[i], 0x2C);
        const float scale = style < CountedStyles ? static_cast<float>(styles[style]) * FullStyle : 1.0f;
        out.color.x *= scale;
        out.color.y *= scale;
        out.color.z *= scale;
        ++count;
    }
    Call(studio, StudioLights, count, static_cast<const sr::LightDesc*>(lights));
}

// The state the engine sets around its draws.
inline void BeginDraws(void* context, void* studio)
{
    const float white[3] = { 1.0f, 1.0f, 1.0f }, dark[6][3] = {};
    Call(studio, StudioColor, static_cast<const float*>(white));
    Call(studio, StudioAlpha, 1.0f);
    Call(studio, StudioView, g_engine + RvaViewOrigin, g_engine + RvaViewRight, g_engine + RvaViewUp, g_engine + RvaViewForward);
    Call(context, CtxMatrixMode, MatrixModeModel);
    Call(context, CtxPushMatrix);
    Call(context, CtxLoadIdentity);
    Call(studio, StudioClearShadows);
    Call(context, CtxAfterShadows);
    Call(studio, StudioCube, static_cast<const float*>(dark[0]));
    Call(context, CtxAmbientLight, 0.0f, 0.0f, 0.0f);
}

inline void DrawRecord(const Scratch& s, void* context, void* studio, const Record& record, void** boundCubemap)
{
    const Model& model = s.models[static_cast<size_t>(record.model)];
    const Prop& prop = *record.prop;
    if (record.cubemap && record.cubemap != *boundCubemap)
    {
        Call(context, CtxLocalCubemap, record.cubemap);
        *boundCubemap = record.cubemap;
    }
    float color[3] = { 1.0f, 1.0f, 1.0f };
    Call(prop.renderable, RenderableColor, static_cast<float*>(color));
    Call(studio, StudioColor, static_cast<const float*>(color));
    if (record.lighting != NoLighting) SetLighting(context, studio, prop, s.lighting[static_cast<size_t>(record.lighting)]);

    sr::DrawModelInfo info = {};
    info.studioHdr = const_cast<char*>(model.header);
    info.hardwareData = const_cast<sr::StudioHardwareData*>(model.hardware);
    info.skin = static_cast<int16_t>(prop.skin);
    info.clientEntity = prop.renderable;
    info.lod = record.lod;
    info.colorMeshes = reinterpret_cast<sr::ColorMeshInfo*>(const_cast<char*>(record.colors));
    g_pass->draw(&info, prop.modelToWorld, DrawFlags);
}

// Never 0. For every prop of every pass, so one multiplication.
inline uint32_t MarkOf(const Prop& prop)
{
    uint64_t across;
    uint32_t height;
    const float origin[3] = { prop.modelToWorld[3], prop.modelToWorld[7], prop.modelToWorld[11] };
    memcpy(&across, origin, sizeof across);
    memcpy(&height, &origin[2], sizeof height);
    const uint64_t both = (reinterpret_cast<uintptr_t>(prop.renderable) + height ^ across) * 0x9E3779B97F4A7C15ull;
    return (static_cast<uint32_t>(both >> 32) | 1) & ~Colours::Bits;
}

inline void AskColour(const Prop& prop)
{
    float color[3] = { 1.0f, 1.0f, 1.0f };
    Call(prop.renderable, RenderableColor, static_cast<float*>(color));
    if ((color[0] != 1.0f || color[1] != 1.0f || color[2] != 1.0f) && !g_colours.Has(prop.model)) g_colours.models.push_back(prop.model);
}

// Finds the model of every prop. False when the array is the engine's because of one of them.
inline bool FindModels(Scratch& s, const Prop* props, int count, void* modelCache)
{
    size_t places = 64;
    while (places < size_t(count) * 2 + 1) places *= 2;
    s.table.assign(places, -1);
    s.models.clear();
    s.modelOf.resize(size_t(count));
    if (g_colours.asked.empty()) g_colours.asked.resize(size_t(UINT16_MAX) + 1);
    bool mayRestart = true;
    for (int i = 0; i < count; ++i)
    {
        const Prop& prop = props[i];
        s.modelOf[size_t(i)] = i > 0 && prop.model == props[i - 1].model ? s.modelOf[size_t(i) - 1] : FindModel(s, modelCache, prop.model);
        uint32_t& asked = g_colours.asked[prop.instance];
        const uint32_t mark = MarkOf(prop);
        if ((asked & ~Colours::Bits) == mark) continue;
        if (asked && mayRestart)
        {
            std::fill(g_colours.asked.begin(), g_colours.asked.end(), 0);
            g_colours.models.clear();
            mayRestart = false;
            i = -1;
            continue;
        }
        asked = mark;   // two props with one instance: asked in every pass
        AskColour(prop);
    }
    return std::none_of(s.models.begin(), s.models.end(), [](const Model& model) { return model.hardware && (model.traced || g_colours.Has(model.model)); });
}

// Whether the materials of a hidden prop still have to be made white, or their proxies to run.
inline bool ToPassBy(Model& model, int skin)
{
    if (model.repeats) return true;
    if (model.whiteSkin == skin) return false;
    if (model.otherSkin == skin) return true;
    const bool white = g_pass->holdsWhite(model.hardware, skin);
    (white ? model.whiteSkin : model.otherSkin) = skin;
    return !white;
}

// White is the studio renderer's colour as BeginDraws leaves it.
inline void PassBy(const Scratch& s)
{
    for (const Record& record : s.passedBy)
    {
        const Model& model = s.models[static_cast<size_t>(record.model)];
        sr::DrawModelInfo info = {};
        info.studioHdr = const_cast<char*>(model.header);
        info.hardwareData = const_cast<sr::StudioHardwareData*>(model.hardware);
        info.skin = static_cast<int16_t>(record.prop->skin);
        info.clientEntity = record.prop->renderable;
        info.lod = record.lod;
        g_pass->passBy(&info, record.prop->modelToWorld, DrawFlags);
    }
}

// Whether a hidden prop has a lightmap texture, which the engine's draw of it would leave in the materials. ToEngine: it has to load the
// prop's baked lighting before anybody knows, which it does only where it draws; asked for once, then in one pass of 64.
enum class HiddenLightmap { No, Yes, ToEngine };
inline HiddenLightmap LightmapOf(char* modelRender, const Prop& prop, const Model& model)
{
    uint32_t& known = g_colours.asked[prop.instance];
    if (known & Colours::LightmapKnown) return HiddenLightmap::No;
    if ((known & Colours::LightmapLoaded) && ((g_counts.passes + prop.instance) & 63)) return HiddenLightmap::No;
    const char* colors = nullptr;
    const char* instance = At<const char*>(modelRender, 0x18) + size_t(prop.instance) * InstanceSize;
    const Baked baked = BakedLighting(modelRender, instance, model, &colors);
    if (baked == Baked::Usable && At<void*>(colors, offsetof(sr::ColorMeshInfo, lightmap))) return HiddenLightmap::Yes;
    if (baked == Baked::Usable || (baked == Baked::Absent && !model.bakedLight)) known |= Colours::LightmapKnown;
    known |= Colours::LightmapLoaded;
    return baked == Baked::Engine ? HiddenLightmap::ToEngine : HiddenLightmap::No;
}

// Sorts the props into those hidden (passedBy if they leave something), those to draw here (records) and those for the engine (toEngine).
// False when the array is the engine's: a prop has a lightmap texture, which every draw of its materials leaves in them or takes away,
// so the order of all of them counts.
inline bool Gather(Scratch& s, char* modelRender, const Prop* props, int count, void* context, bool cubemaps)
{
    s.records.clear();
    s.lighting.clear();
    s.toEngine.clear();
    s.passedBy.clear();
    for (int i = 0; i < count; ++i)
    {
        const Prop& prop = props[i];
        const int index = s.modelOf[size_t(i)];
        Model& model = s.models[static_cast<size_t>(index)];
        if (!model.hardware) continue;
        const bool hidden = g_pass->hidden(model.hardware, prop.modelToWorld);
        if (hidden)
        {
            const HiddenLightmap lightmap = LightmapOf(modelRender, prop, model);
            if (lightmap == HiddenLightmap::Yes)
            {
                g_colours.models.push_back(prop.model);
                return false;
            }
            if (lightmap == HiddenLightmap::ToEngine) { s.toEngine.push_back(prop); continue; }
        }
        g_counts.hidden += hidden;
        if (hidden && !ToPassBy(model, static_cast<int16_t>(prop.skin))) continue;
        Record record = { &prop, nullptr, nullptr, index, 0, NoLighting };
        if (!hidden && !Prepare(s, modelRender, prop, model, cubemaps, &record)) { s.toEngine.push_back(prop); continue; }
        if (record.colors && At<void*>(record.colors, offsetof(sr::ColorMeshInfo, lightmap)))
        {
            g_colours.models.push_back(prop.model);
            return false;
        }
        const float origin[3] = { prop.modelToWorld[3], prop.modelToWorld[7], prop.modelToWorld[11] };
        const float pixels = Call<float>(context, CtxPixelDiameter, static_cast<const float*>(origin), 0.5f);
        record.lod = LodFor(*model.hardware, pixels);
        if (hidden)
        {
            const int skin = static_cast<int16_t>(prop.skin);
            if (!model.repeats || model.passedSkin != skin || model.passedLod != record.lod) s.passedBy.push_back(record);
            model.passedSkin = skin;
            model.passedLod = record.lod;
            continue;
        }
        model.largest = (std::max)(model.largest, pixels);
        s.records.push_back(record);
    }
    return true;
}

// The engine's order: models by their largest prop, then skin, then LOD; the props that need lighting after the others.
inline void SortRecords(Scratch& s)
{
    std::sort(s.records.begin(), s.records.end(), [&s](const Record& a, const Record& b) {
        const bool litA = a.lighting != NoLighting, litB = b.lighting != NoLighting;
        if (litA != litB) return litB;
        if (a.model != b.model)
        {
            const float sizeA = s.models[static_cast<size_t>(a.model)].largest, sizeB = s.models[static_cast<size_t>(b.model)].largest;
            return sizeA != sizeB ? sizeA > sizeB : a.model < b.model;
        }
        if (a.prop->skin != b.prop->skin) return static_cast<int16_t>(a.prop->skin) < static_cast<int16_t>(b.prop->skin);
        if (a.lod != b.lod) return a.lod < b.lod;
        return a.prop < b.prop;
    });
}

inline uint64_t DrawProps(char* modelRender, const Prop* props, int count, bool shadowDepth)
{
    int lod = -1, lodOverride = -1, specular = 0;
    if (shadowDepth || count <= 0 || g_running || !g_pass->ready() || !PlainInt(RvaLod, &lod) || !PlainInt(RvaLodOverride, &lodOverride) ||
        !PlainInt(RvaSpecular, &specular) || lod >= 0 || lodOverride >= 0 || g_pass->overridden())
        return g_original(modelRender, props, count, shadowDepth);

    void* modelCache = At<void*>(g_engine, RvaModelCache);
    void* studio = At<void*>(g_engine, RvaStudioRender);
    void* context = Call<void*>(At<void*>(g_engine, RvaMaterialSystem), MatSysContext);
    if (!context || Call<void*>(context, CtxCallQueue)) return g_original(modelRender, props, count, shadowDepth);

    g_running = true;
    Scratch& s = g_scratch;
    Call(modelCache, CacheBeginLock);
    Call(context, CtxAcquire);
    const bool ours = FindModels(s, props, count, modelCache) && Gather(s, modelRender, props, count, context, specular != 0);
    if (ours && (!s.records.empty() || !s.passedBy.empty()))
    {
        SortRecords(s);
        BeginDraws(context, studio);
        g_pass->begin();
        void* boundCubemap = nullptr;
        for (const Record& record : s.records) DrawRecord(s, context, studio, record, &boundCubemap);
        PassBy(s);
        g_pass->end();
        Call(context, CtxMatrixMode, MatrixModeModel);
        Call(context, CtxPopMatrix);
    }
    Call(modelCache, CacheEndLock);
    Call(context, CtxRelease);

    if (!ours)
    {
        g_running = false;
        g_counts.traced += static_cast<uint64_t>(count);
        return g_original(modelRender, props, count, shadowDepth);
    }

    ++g_counts.passes;
    g_counts.props += static_cast<uint64_t>(count);
    g_counts.lit += s.lighting.size();
    g_counts.toEngine += s.toEngine.size();
    if (!s.toEngine.empty()) g_original(modelRender, s.toEngine.data(), static_cast<int>(s.toEngine.size()), shadowDepth);
    g_running = false;
    return static_cast<uint64_t>(count);
}

// nullptr when the engine is the known build, unwritten; else why not.
inline const char* Check(const unsigned char* engine)
{
    if (!enginepatch::MatchesBuild(engine, Loop)) return "the prop loop differs from the known build (or is already rewritten)";
    for (const enginepatch::FunctionSite& site : Called)
        if (!enginepatch::MatchesBuild(engine, site)) return "a lighting function differs from the known build";
    return nullptr;
}

// Game thread, between frames. `stub` is StubSize bytes of executable memory near the engine.
inline bool Hook(unsigned char* engine, unsigned char* stub, sr::PropPass* pass)
{
    g_engine = reinterpret_cast<char*>(engine);
    g_pass = pass;
    unsigned char* trampoline = stub + 16;
    memcpy(trampoline, Entry, sizeof Entry);
    enginepatch::WriteAbsoluteJump(trampoline + sizeof Entry, engine + Loop.rva + sizeof Entry);
    g_original = reinterpret_cast<DrawFn>(trampoline);
    enginepatch::WriteAbsoluteJump(stub, reinterpret_cast<const void*>(&DrawProps));
    FlushInstructionCache(GetCurrentProcess(), stub, StubSize);
    const auto jump = enginepatch::Rel32(0xE9, engine + Loop.rva, stub);
    return enginepatch::WriteCode(engine + Loop.rva, jump.bytes, sizeof jump.bytes);
}

inline bool Unhook(unsigned char* engine) { return enginepatch::WriteCode(engine + Loop.rva, Entry, sizeof Entry); }
}
