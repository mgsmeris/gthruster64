// Offline test of the static prop loop (propdraw.h): propdrawtest.exe
// Loads the installed engine.dll and runs its own DrawStaticPropArrayFast and ours on the same made-up scenes, with interfaces that
// keep the state a draw is made with. Every draw has to have the same model, LOD, lighting, colour and cube map in both; ours may
// only leave out the props the renderer calls hidden.
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "propdraw.h"

using namespace propdraw;

static int g_fail;
static void Expect(bool ok, const std::string& what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what.c_str()); if (!ok) g_fail++; }

static const wchar_t* const EngineFolder = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";

// ---- the made-up scene

constexpr int kGroupsPerMesh = 2, kMaxSceneLods = 5;

struct SceneModel
{
    alignas(8) char model[0x80] = {};
    alignas(8) char header[0x100] = {};
    sr::StudioHardwareData hardware = {};
    sr::StudioLodData lods[kMaxSceneLods] = {};
    sr::StudioMeshData meshes[kMaxSceneLods][3] = {};
    sr::StudioMeshGroup groups[kMaxSceneLods][3][kGroupsPerMesh] = {};
    bool loaded = true;
    std::vector<void*> materials;   // SceneMaterial
    bool proxies = false, repeats = false;
};

struct SceneMaterial { float color[4]; const void* lightmap = nullptr; };   // the last draw's; the fourth of the colour is unused

struct SceneRenderable { void** vtable; float color[3]; };

struct ColorData { alignas(8) char bytes[0x38] = {}; sr::ColorMeshInfo meshes[2] = {}; };

struct LightEntry { alignas(8) char bytes[0x240] = {}; Lighting with[2] = {}; void* cubemap = nullptr; };   // with[0]: baked left out

struct Scene
{
    std::vector<std::unique_ptr<SceneModel>> models;
    std::vector<std::unique_ptr<SceneRenderable>> renderables;
    std::vector<std::unique_ptr<ColorData>> colors;
    std::vector<std::unique_ptr<LightEntry>> lights;
    std::vector<std::unique_ptr<char[]>> worldLights;
    std::vector<std::unique_ptr<float[]>> matrices, origins;
    std::vector<char> instances;
    std::vector<uint8_t> shadowed;
    std::vector<Prop> props;
    std::vector<std::unique_ptr<SceneMaterial>> materials;
    std::map<const float*, bool> hidden;
};
static Scene* g_scene;

// ---- what the interfaces keep, and the draws

struct Draw
{
    char kind;                  // 'M'odel, 'D'ecals, 'S'hadows
    const float* matrix;
    const void *header, *hardware, *decals, *entity, *colors;
    int skin, lod, flags;
    float color[3], cube[6][3];
    int lightCount;
    sr::LightDesc lights[MaxLights];
    float lightingOrigin[3];
    void* cubemap;
    bool operator==(const Draw& o) const { return memcmp(this, &o, sizeof *this) == 0; }
};
static Draw g_state;
static std::vector<Draw> g_draws;
static int g_locks, g_acquired, g_pushed, g_openPasses;

static uint64_t Unexpected() { printf("  FAIL  an interface call the test does not know\n"); g_fail++; return 0; }
static void Nothing() {}

struct VTable
{
    void* slots[256];
    VTable() { for (void*& s : slots) s = reinterpret_cast<void*>(&Unexpected); }
    template <class Fn> void Set(size_t offset, Fn* fn) { slots[offset / 8] = reinterpret_cast<void*>(fn); }
};
static VTable g_contextTable, g_matSysTable, g_cacheTable, g_studioTable, g_shadowTable, g_colorTable, g_renderableTable;
struct Object { void** vtable; };
static Object g_context{ g_contextTable.slots }, g_matSys{ g_matSysTable.slots }, g_cache{ g_cacheTable.slots }, g_studio{ g_studioTable.slots },
              g_shadow{ g_shadowTable.slots }, g_colorCache{ g_colorTable.slots };

static void LeaveColour(const sr::DrawModelInfo* info);
static const SceneModel* ModelWith(const void* hardware);

static void RecordDraw(char kind, const sr::DrawModelInfo* info, const float* matrix, int flags)
{
    Draw d;
    memcpy(&d, &g_state, sizeof d);
    d.kind = kind; d.matrix = matrix; d.flags = flags;
    d.header = info->studioHdr; d.hardware = info->hardwareData; d.decals = kind == 'D' ? info->decals : nullptr; d.entity = info->clientEntity;
    if (kind == 'M' || kind == 'P') LeaveColour(info);
    d.colors = info->colorMeshes; d.skin = info->skin; d.lod = info->lod;
    g_draws.push_back(d);
}

// What the draw leaves in the model's materials.
static void LeaveColour(const sr::DrawModelInfo* info)
{
    for (void* material : ModelWith(info->hardwareData)->materials)
    {
        auto* left = static_cast<SceneMaterial*>(material);
        memcpy(left->color, g_state.color, 12);
        left->lightmap = info->colorMeshes ? static_cast<const sr::ColorMeshInfo*>(info->colorMeshes)->lightmap : nullptr;
    }
}

static const SceneModel* ModelWith(const void* hardware)
{
    return CONTAINING_RECORD(hardware, SceneModel, hardware);
}

static SceneModel* ModelOf(uint16_t handle) { return g_scene->models[handle].get(); }

static void FillTables()
{
    g_contextTable.Set(CtxAcquire, +[](void*) { ++g_acquired; });
    g_contextTable.Set(CtxRelease, +[](void*) { --g_acquired; });
    g_contextTable.Set(CtxLocalCubemap, +[](void*, void* texture) { g_state.cubemap = texture; });
    g_contextTable.Set(CtxAmbientLight, +[](void*, float r, float g, float b) { if (r != 0 || g != 0 || b != 0) Unexpected(); });
    g_contextTable.Set(CtxMatrixMode, +[](void*, int mode) { if (mode != MatrixModeModel) Unexpected(); });
    g_contextTable.Set(CtxPushMatrix, +[](void*) { ++g_pushed; });
    g_contextTable.Set(CtxPopMatrix, +[](void*) { --g_pushed; });
    g_contextTable.Set(CtxLoadIdentity, &Nothing);
    g_contextTable.Set(CtxAfterShadows, &Nothing);
    g_contextTable.Set(CtxCallQueue, +[](void*) -> void* { return nullptr; });
    g_contextTable.Set(CtxPixelDiameter, +[](void*, const float* p, float radius) -> float {
        if (radius != 0.5f) Unexpected();
        const float d = sqrtf(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        return d < 1.0f ? 0.0f : 900.0f / d;
    });
    g_contextTable.Set(CtxLightingOrigin, +[](void*, const float* p) { memcpy(g_state.lightingOrigin, p, 12); });
    g_matSysTable.Set(MatSysContext, +[](void*) -> void* { return &g_context; });
    g_cacheTable.Set(CacheHeader, +[](void*, uint16_t h) -> void* { return ModelOf(h)->header; });
    g_cacheTable.Set(CacheHardware, +[](void*, uint16_t h) -> void* { return ModelOf(h)->loaded ? &ModelOf(h)->hardware : nullptr; });
    g_cacheTable.Set(CacheBeginLock, +[](void*) { ++g_locks; });
    g_cacheTable.Set(CacheEndLock, +[](void*) { --g_locks; });
    g_studioTable.Set(StudioCube, +[](void*, const float* cube) { memcpy(g_state.cube, cube, sizeof g_state.cube); });
    g_studioTable.Set(StudioLights, +[](void*, int count, const sr::LightDesc* lights) {
        g_state.lightCount = count;
        memset(g_state.lights, 0, sizeof g_state.lights);
        memcpy(g_state.lights, lights, sizeof *lights * size_t(count));
    });
    g_studioTable.Set(StudioView, &Nothing);
    g_studioTable.Set(StudioColor, +[](void*, const float* c) { memcpy(g_state.color, c, 12); });
    g_studioTable.Set(StudioAlpha, +[](void*, float a) { if (a != 1.0f) Unexpected(); });
    g_studioTable.Set(StudioClearShadows, &Nothing);
    g_studioTable.Set(0xF0, +[](void*, const sr::DrawModelInfo* i, const float* m, int f) { RecordDraw('M', i, m, f); });
    g_studioTable.Set(0xF8, +[](void*, const sr::DrawModelInfo* i, const float* m) { RecordDraw('D', i, m, 0); });
    g_studioTable.Set(0x100, +[](void*, const sr::DrawModelInfo* i, const float* m, int f) { RecordDraw('S', i, m, f); });
    g_shadowTable.Set(ShadowsOnModel, +[](void*, uint16_t instance) -> bool { return g_scene->shadowed[instance] != 0; });
    g_shadowTable.Set(0x118, &Nothing);
    g_colorTable.Set(ColorCacheGet, +[](void*, void* handle, bool) -> void* { return handle; });
    g_renderableTable.Set(0x00, +[](void* r) -> void* { return r; });
    g_renderableTable.Set(RenderableColor, +[](SceneRenderable* r, float* c) { memcpy(c, r->color, 12); });
}

static const Lighting* FakeDynamicLight(void* cache, void** cubemap, uint32_t flags)
{
    auto* entry = static_cast<LightEntry*>(cache);
    if (flags != 6 && flags != 7) Unexpected();
    *cubemap = entry->cubemap;
    return &entry->with[flags & 1];
}
static bool FakeUpdateColors() { return false; }   // the baked lighting could not be made now

class TestPass final : public sr::PropPass
{
public:
    void* studioRender() override { return &g_studio; }
    bool ready() override { return isReady; }
    void begin() override { ++g_openPasses; }
    void end() override { --g_openPasses; }
    bool hidden(const void*, const float* matrix) override { return g_scene->hidden.count(matrix) != 0; }
    bool overridden() override { return false; }
    Proxies proxiesOf(const void* hardware) override { const SceneModel* m = ModelWith(hardware); return m->proxies ? Proxies::Counted : m->repeats ? Proxies::Repeatable : Proxies::None; }
    bool holdsWhite(const void* hardware, int) override
    {
        const auto& list = ModelWith(hardware)->materials;
        return std::all_of(list.begin(), list.end(), [](void* m) { const float* c = static_cast<SceneMaterial*>(m)->color; return c[0] == 1 && c[1] == 1 && c[2] == 1; });
    }
    void passBy(const void* info, const float* matrix, int flags) override { RecordDraw('P', static_cast<const sr::DrawModelInfo*>(info), matrix, flags); }
    void draw(const void* info, const float* matrix, int flags) override { RecordDraw('M', static_cast<const sr::DrawModelInfo*>(info), matrix, flags); }
    bool isReady = true;
};
static TestPass g_testPass;

// ---- scenes

struct Rates { double decals, shadows, missingColors, unloadedColors, noLight, lit, hidden, unloadedModel, styles, coloured = 0.0, proxies = 0.0, repeats = 0.0, lightmaps = 0.0; };

static std::unique_ptr<Scene> MakeScene(std::mt19937& random, int modelCount, int propCount, const Rates& rate)
{
    auto scene = std::make_unique<Scene>();
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    const auto chance = [&](double p) { return unit(random) < p; };
    const auto pick = [&](int n) { return static_cast<int>(random() % static_cast<unsigned>(n)); };
    std::vector<bool> colouredModels;
    for (int m = 0; m < modelCount; ++m)
    {
        auto model = std::make_unique<SceneModel>();
        const uint16_t handle = static_cast<uint16_t>(m);
        const uint32_t flags = (chance(0.6) ? ModelVertexLit : 0) | (chance(0.2) ? ModelBumpMapped : 0) | (chance(0.3) ? ModelEnvCubemap : 0);
        memcpy(model->model + ModelHandle, &handle, 2);
        memcpy(model->model + ModelFlags, &flags, 4);
        model->header[HeaderFlags] = chance(0.9) ? HeaderStaticProp : 0;
        model->loaded = !chance(rate.unloadedModel);
        model->hardware.numLods = 1 + pick(kMaxSceneLods);
        model->hardware.rootLod = pick(model->hardware.numLods);
        model->hardware.numStudioMeshes = 1 + pick(3);
        model->hardware.lods = model->lods;
        for (int l = 0; l < model->hardware.numLods; ++l)
        {
            model->lods[l].meshData = model->meshes[l];
            model->lods[l].switchPoint = l ? float(l * (5 + pick(20))) : 0.0f;
            for (int s = 0; s < 3; ++s) { model->meshes[l][s].numGroups = 1 + pick(kGroupsPerMesh); model->meshes[l][s].groups = model->groups[l][s]; }
        }
        if (model->hardware.numLods > 1 && chance(0.4)) model->lods[model->hardware.numLods - 1].switchPoint = -1.0f;
        for (int k = pick(3); k >= 0; --k)
        {
            if (!scene->materials.empty() && chance(0.1)) { model->materials.push_back(scene->materials[random() % scene->materials.size()].get()); continue; }
            scene->materials.push_back(std::make_unique<SceneMaterial>(chance(0.7) ? SceneMaterial{ { 1, 1, 1 } } : SceneMaterial{ { 0.5f, 0.25f, 1 } }));
            model->materials.push_back(scene->materials.back().get());
        }
        model->proxies = chance(rate.proxies);
        model->repeats = rate.repeats > 0.0 && !model->proxies && chance(rate.repeats);
        const bool coloured = chance(rate.coloured);
        colouredModels.push_back(coloured);
        scene->models.push_back(std::move(model));
    }
    scene->instances.assign(size_t(propCount) * InstanceSize, 0);
    scene->shadowed.assign(size_t(propCount), 0);
    for (int i = 0; i < propCount; ++i)
    {
        const int m = pick(modelCount);
        SceneModel& model = *scene->models[size_t(m)];
        auto matrix = std::make_unique<float[]>(12);
        for (int k = 0; k < 12; ++k) matrix[size_t(k)] = float(unit(random) * 4000.0 - 2000.0);
        if (chance(0.02)) matrix[3] = matrix[7] = matrix[11] = 0.0f;
        auto origin = std::make_unique<float[]>(3);
        for (int k = 0; k < 3; ++k) origin[size_t(k)] = float(unit(random));
        auto renderable = std::make_unique<SceneRenderable>();
        renderable->vtable = g_renderableTable.slots;
        for (float& c : renderable->color) c = !colouredModels[size_t(m)] || chance(0.5) ? 1.0f : float(unit(random));

        char* instance = scene->instances.data() + size_t(i) * InstanceSize;
        void* self = renderable.get();
        memcpy(instance, &self, 8);
        if (chance(rate.decals)) { void* decals = matrix.get(); memcpy(instance + InstanceDecals, &decals, 8); }
        scene->shadowed[size_t(i)] = chance(rate.shadows);
        if (!chance(rate.missingColors))
        {
            auto colors = std::make_unique<ColorData>();
            const int count = CountColorMeshes(model.hardware);
            void* meshes = colors->meshes;
            if (rate.lightmaps > 0.0 && chance(rate.lightmaps)) colors->meshes[0].lightmap = colors.get();
            memcpy(colors->bytes, &count, 4);
            memcpy(colors->bytes + ColorMeshes, &meshes, 8);
            colors->bytes[ColorFlags] = chance(rate.unloadedColors) ? char(chance(0.5) ? 0 : ColorRetry) : char(chance(0.5) ? ColorValid : ColorLoaded | ColorCreated);
            void* handle = colors.get();
            memcpy(instance + InstanceColorMesh, &handle, 8);
            scene->colors.push_back(std::move(colors));
        }
        if (!chance(rate.noLight))
        {
            auto entry = std::make_unique<LightEntry>();
            const int styles = chance(rate.styles);
            memcpy(entry->bytes + 0x224, &styles, 4);
            entry->cubemap = chance(0.8) ? static_cast<void*>(scene->models[size_t(pick(modelCount))]->header) : nullptr;
            for (int full = 0; full < 2; ++full)
            {
                if (!full && !chance(rate.lit)) continue;   // nothing on top of the baked light
                Lighting& light = entry->with[full];
                for (auto& side : light.cube) for (float& v : side) v = float(unit(random));
                light.count = pick(MaxLights + 1);
                for (int l = 0; l < light.count; ++l)
                {
                    auto world = std::make_unique<char[]>(0x58);
                    auto* values = reinterpret_cast<float*>(world.get());
                    for (int k = 0; k < 0x58 / 4; ++k) values[k] = float(unit(random));
                    const int type = pick(6), style = chance(0.3) ? 200 : pick(128);
                    memcpy(world.get() + 0x28, &type, 4);
                    memcpy(world.get() + 0x2C, &style, 4);
                    light.lights[l] = world.get();
                    scene->worldLights.push_back(std::move(world));
                }
            }
            void* handle = entry.get();
            memcpy(instance + InstanceLightCache, &handle, 8);
            instance[InstanceFlags] = InstanceHasLightCache;
            scene->lights.push_back(std::move(entry));
        }
        if (chance(rate.hidden)) scene->hidden[matrix.get()] = true;
        scene->props.push_back({ matrix.get(), model.model, self, origin.get(), uint16_t(pick(3)), uint16_t(i) });
        scene->matrices.push_back(std::move(matrix));
        scene->origins.push_back(std::move(origin));
        scene->renderables.push_back(std::move(renderable));
    }
    return scene;
}

static std::vector<Draw> Run(DrawFn fn, const Scene& scene, uint64_t* result)
{
    alignas(8) char modelRender[0x100] = {};
    const char* instances = scene.instances.data();
    void* cache = &g_colorCache;
    memcpy(modelRender + 0x10, &cache, 8);
    memcpy(modelRender + 0x18, &instances, 8);
    memset(&g_state, 0, sizeof g_state);
    g_draws.clear();
    *result = fn(modelRender, scene.props.data(), static_cast<int>(scene.props.size()), false);
    return g_draws;
}

// A cube map that was left over from another prop, or lights behind an unlit draw, are not the draw's own: only what it uses is compared.
static void Normalise(std::vector<Draw>& draws, const Scene& scene)
{
    for (Draw& d : draws)
    {
        // WorldLightToMaterialLight (110970) leaves these fields as they were on the stack: the cone of a light without one, and
        // the last two of every light.
        constexpr int kSpot = 3;
        for (int l = 0; l < d.lightCount; ++l)
        {
            sr::LightDesc& light = d.lights[l];
            light.oneOverThetaDotMinusPhiDot = light.range2 = 0.0f;
            if (light.type != kSpot) light.falloff = light.theta = light.phi = light.thetaDot = light.phiDot = 0.0f;
        }
        bool env = false;
        for (const auto& m : scene.models) env |= m->header == d.header && (At<uint32_t>(m->model, ModelFlags) & ModelEnvCubemap);
        bool dark = d.lightCount == 0;
        for (const auto& side : d.cube) for (const float v : side) dark &= v == 0.0f;
        const auto prop = std::find_if(scene.props.begin(), scene.props.end(), [&](const Prop& p) { return p.modelToWorld == d.matrix; });
        const auto* entry = At<const LightEntry*>(scene.instances.data() + size_t(prop->instance) * InstanceSize, InstanceLightCache);
        // Without baked colours for a prop that has to have them, and none made now, the engine looks up no light and no cube map for it.
        // Such a prop always goes to the engine's loop.
        const auto model = std::find_if(scene.models.begin(), scene.models.end(), [&](const auto& m) { return m->header == d.header; });
        const bool baked = ((*model)->header[HeaderFlags] & HeaderStaticProp) && !(At<uint32_t>((*model)->model, ModelFlags) & ModelBumpMapped);
        const bool noLookup = baked && !At<void*>(scene.instances.data() + size_t(prop->instance) * InstanceSize, InstanceColorMesh);
        if (!env || d.kind != 'M' || !entry || !entry->cubemap || noLookup) d.cubemap = nullptr;
        const bool unlit = d.kind != 'M' || std::all_of(&d.cube[0][0], &d.cube[0][0] + 18, [](float v) { return v == 0.0f; });
        if (unlit || dark) { d.lightCount = 0; memset(d.lights, 0, sizeof d.lights); memset(d.lightingOrigin, 0, sizeof d.lightingOrigin); }
        if (d.kind == 'S') { memset(d.cube, 0, sizeof d.cube); }
    }
    std::stable_sort(draws.begin(), draws.end(), [](const Draw& a, const Draw& b) { return a.matrix != b.matrix ? a.matrix < b.matrix : a.kind < b.kind; });
}

static void Compare(const char* name, std::mt19937& random, int scenes, int models, int props, const Rates& rate, bool wholeOrder)
{
    std::map<std::string, size_t> fields;   // what differs, for the report of a failure
    size_t drawn = 0, left = 0, wrong = 0, order = 0, results = 0, balance = 0, colours = 0, proxies = 0, proxied = 0, missed = 0;
    const Counts before = g_counts;
    for (int i = 0; i < scenes; ++i)
    {
        const auto scene = MakeScene(random, models, props, rate);
        g_scene = scene.get();
        uint64_t engineResult = 0, ourResult = 0;
        std::vector<SceneMaterial> start, afterEngine, afterOurs;
        for (const auto& material : scene->materials) start.push_back(*material);
        std::vector<Draw> engine = Run(g_original, *scene, &engineResult);
        for (size_t m = 0; m < start.size(); ++m) { afterEngine.push_back(*scene->materials[m]); *scene->materials[m] = start[m]; }
        std::vector<Draw> ours = Run(&DrawProps, *scene, &ourResult);
        for (const auto& material : scene->materials) afterOurs.push_back(*material);
        colours += memcmp(afterEngine.data(), afterOurs.data(), start.size() * sizeof(SceneMaterial)) != 0;
        const auto calls = [&](const std::vector<Draw>& draws) {
            std::vector<const float*> list;
            for (const Draw& d : draws) if (d.kind == 'M' && ModelWith(d.hardware)->proxies) list.push_back(d.matrix);
            return list;
        };
        const auto called = calls(engine);
        proxied += called.size();
        proxies += called != calls(ours);
        // Every material a prop of the engine's went through with repeatable proxies has to be gone through here as well.
        const auto gone = [&](const std::vector<Draw>& draws) {
            std::set<std::tuple<const void*, int, int>> list;
            for (const Draw& d : draws) if ((d.kind == 'M' || d.kind == 'P') && ModelWith(d.hardware)->repeats) list.insert({ d.hardware, d.skin, d.lod });
            return list;
        };
        missed += gone(engine) != gone(ours);
        std::erase_if(ours, [&](const Draw& d) { return d.kind == 'P' || scene->hidden.count(d.matrix) != 0; });
        results += engineResult != ourResult;
        balance += g_locks != 0 || g_acquired != 0 || g_pushed != 0 || g_openPasses != 0;
        if (wholeOrder)
            for (size_t d = 0; d < (std::min)(engine.size(), ours.size()); ++d)
                order += engine[d].header != ours[d].header || engine[d].skin != ours[d].skin || engine[d].lod != ours[d].lod;
        left += std::erase_if(engine, [&](const Draw& d) { return scene->hidden.count(d.matrix) != 0; });
        Normalise(engine, *scene);
        Normalise(ours, *scene);
        drawn += ours.size();
        if (engine.size() != ours.size()) { ++wrong; continue; }
        for (size_t d = 0; d < engine.size(); ++d)
        {
            if (engine[d] == ours[d]) continue;
            ++wrong;
            const auto *a = reinterpret_cast<const unsigned char*>(&engine[d]), *b = reinterpret_cast<const unsigned char*>(&ours[d]);
            size_t last = SIZE_MAX;
            if (engine[d].cubemap != ours[d].cubemap)
            {
                const auto prop = std::find_if(scene->props.begin(), scene->props.end(), [&](const Prop& q) { return q.modelToWorld == ours[d].matrix; });
                const char* instance = scene->instances.data() + size_t(prop->instance) * InstanceSize;
                const char* colors = At<const char*>(instance, InstanceColorMesh);
                const void* own = At<const LightEntry*>(instance, InstanceLightCache)->cubemap;
                const auto flags = At<uint32_t>(prop->model, ModelFlags);
                ++fields[std::string("cube map: ") + (At<void*>(instance, InstanceDecals) ? "decals " : "") + (scene->shadowed[prop->instance] ? "shadowed " : "") +
                         (colors ? "colours " + std::to_string(colors[ColorFlags]) : "no colours") + (flags & ModelVertexLit ? " vertexlit" : "") +
                         (flags & ModelBumpMapped ? " bump" : "") + (scene->hidden.count(ours[d].matrix) ? " hidden" : "") +
                         (engine[d].cubemap == own ? ", engine binds its own" : ", engine leaves another") + (ours[d].cubemap == own ? ", ours its own" : ", ours another")];
            }
            for (size_t k = 0; k < sizeof(Draw); ++k)
                if (a[k] != b[k] && k / 4 != last)
                {
                    last = k / 4;
                    const size_t lights = offsetof(Draw, lights);
                    const bool inLight = last * 4 >= lights && last * 4 < lights + sizeof(Draw::lights);
                    ++fields[inLight ? "light +" + std::to_string((last * 4 - lights) % sizeof(sr::LightDesc)) + " type " +
                                           std::to_string(engine[d].lights[(last * 4 - lights) / sizeof(sr::LightDesc)].type)
                                     : "draw +" + std::to_string(last * 4)];
                }
        }
    }
    char line[256];
    snprintf(line, sizeof line, "%s: %zu draws the same as the engine's, %zu of hidden props left out (%llu of %llu props went to the engine)", name, drawn, left,
             g_counts.toEngine - before.toEngine, g_counts.props - before.props);
    Expect(wrong == 0 && drawn > 0, line);
    if (wrong) printf("        %zu differ\n", wrong);
    for (const auto& [field, count] : fields) printf("        %s: %zu\n", field.c_str(), count);
    if (wholeOrder) Expect(order == 0, std::string(name) + ": in the engine's order");
    Expect(colours == 0, std::string(name) + ": the same colour and lightmap are left in every material");
    Expect(proxies == 0, std::string(name) + ": the props with proxies are gone through in the engine's order, hidden or not (" + std::to_string(proxied) + ")");
    Expect(missed == 0, std::string(name) + ": every model, skin and LOD with repeatable proxies is gone through");
    Expect(results == 0 && balance == 0, std::string(name) + ": the same result, and every lock and matrix given back");
}

static void Time(std::mt19937& random)
{
    for (const double repeats : { 0.0, 0.06 })
    {
        const Rates city = { 0.01, 0.0, 0.0, 0.0, 0.0, 0.1, 0.36, 0.0, 0.0, 0.0, 0.0, repeats };
        const auto scene = MakeScene(random, 120, 574, city);
        g_scene = scene.get();
        const auto measure = [&](DrawFn fn) {
            LARGE_INTEGER start, end, rate;
            QueryPerformanceFrequency(&rate);
            double best = 1e9;
            for (int round = 0; round < 200; ++round)
            {
                uint64_t result;
                QueryPerformanceCounter(&start);
                Run(fn, *scene, &result);
                QueryPerformanceCounter(&end);
                best = (std::min)(best, double(end.QuadPart - start.QuadPart) * 1e6 / double(rate.QuadPart));
            }
            return best;
        };
        const double engine = measure(g_original), ours = measure(&DrawProps);
        printf("        574 props, 36 %% hidden, %.0f %% of the models with repeatable proxies, without the renderer: engine %.0f us, ours %.0f us\n", repeats * 100, engine, ours);
    }
}

template <class T> static void WriteGlobal(char* engine, size_t rva, T value)
{
    DWORD old;
    VirtualProtect(engine + rva, sizeof value, PAGE_READWRITE, &old);
    memcpy(engine + rva, &value, sizeof value);
}

int main()
{
    printf("static prop loop\n");
    SetDllDirectoryW(EngineFolder);
    auto* engine = reinterpret_cast<unsigned char*>(LoadLibraryW((std::wstring(EngineFolder) + L"\\engine.dll").c_str()));
    if (!engine) { printf("  FAIL  engine.dll does not load (%lu)\n", GetLastError()); return 1; }
    const char* why = Check(engine);
    Expect(!why, why ? why : "the installed engine.dll is the known build");
    if (why) return 1;

    unsigned char* stub = enginepatch::AllocateNear(engine, 4096);
    Expect(stub != nullptr, "memory near the engine");
    if (!stub) return 1;
    FillTables();
    g_engine = reinterpret_cast<char*>(engine);
    const struct { size_t rva; const void* to; } fakes[] = { { RvaDynamicLight, reinterpret_cast<const void*>(&FakeDynamicLight) },
                                                             { 0x10EFE0, reinterpret_cast<const void*>(&FakeUpdateColors) } };
    unsigned char* at = stub + 64;
    for (const auto& fake : fakes)
    {
        enginepatch::WriteAbsoluteJump(at, fake.to);
        const auto jump = enginepatch::Rel32(0xE9, engine + fake.rva, at);
        enginepatch::WriteCode(engine + fake.rva, jump.bytes, sizeof jump.bytes);
        at += 16;
    }
    WriteGlobal<void*>(g_engine, RvaMaterialSystem, &g_matSys);
    WriteGlobal<void*>(g_engine, RvaStudioRender, &g_studio);
    WriteGlobal<void*>(g_engine, RvaModelCache, &g_cache);
    WriteGlobal<void*>(g_engine, RvaShadowManager, &g_shadow);
    alignas(8) static char off[0x80] = {}, none[0x80] = {};
    const int minusOne = -1;
    memcpy(none + 0x58, &minusOne, 4);
    WriteGlobal<void*>(g_engine, RvaLod, none);
    WriteGlobal<void*>(g_engine, RvaLodOverride, none);
    WriteGlobal<void*>(g_engine, RvaSpecular, off);
    WriteGlobal<void*>(g_engine, 0x809D98, off);
    for (int i = 0; i < CountedStyles; ++i) WriteGlobal<int>(g_engine, RvaLightStyles + size_t(i) * 4, i * 5);

    unsigned char before[sizeof Entry];
    memcpy(before, engine + Loop.rva, sizeof before);
    Expect(Hook(engine, stub, &g_testPass), "the loop is replaced");
    Expect(Check(engine) != nullptr, "a replaced loop is not replaced again");

    std::mt19937 random(64);
    Compare("plain props", random, 40, 30, 300, { 0, 0, 0, 0, 0, 0.3, 0, 0.05, 0.1 }, true);
    Compare("hidden props", random, 40, 30, 300, { 0, 0, 0, 0, 0, 0.3, 0.4, 0.05, 0.1 }, false);
    Compare("all kinds", random, 40, 30, 300, { 0.1, 0.1, 0.1, 0.1, 0.0, 0.3, 0.3, 0.05, 0.1 }, false);
    Compare("coloured props and proxies", random, 60, 30, 300, { 0.1, 0.1, 0.1, 0.1, 0.0, 0.3, 0.4, 0.05, 0.1, 0.1, 0.1 }, false);
    Compare("repeatable proxies", random, 60, 30, 300, { 0.1, 0.1, 0.1, 0.1, 0.0, 0.3, 0.4, 0.05, 0.1, 0.0, 0.0, 0.3 }, false);
    // Each draw of a material leaves the prop's lightmap in it: every draw has to come in the engine's order.
    Compare("props with a lightmap texture", random, 40, 30, 300, { 0, 0, 0, 0, 0, 0.3, 0, 0.05, 0.1, 0, 0, 0, 0.1 }, true);
    Compare("hidden props with a lightmap texture", random, 40, 30, 300, { 0.1, 0.1, 0.1, 0.1, 0, 0.3, 0.4, 0.05, 0.1, 0, 0, 0, 0.1 }, false);
    Compare("one model", random, 20, 1, 50, { 0, 0, 0, 0, 0, 0.5, 0.2, 0, 0.1 }, false);
    Compare("a single prop", random, 40, 1, 1, { 0, 0, 0, 0, 0, 0.5, 0, 0, 0.1 }, false);

    g_testPass.isReady = false;
    const uint64_t passes = g_counts.passes;
    Compare("renderer not connected", random, 3, 10, 50, { 0, 0, 0, 0, 0, 0.3, 0, 0, 0 }, true);
    Expect(g_counts.passes == passes, "renderer not connected: the engine's loop runs");
    g_testPass.isReady = true;
    Time(random);

    Expect(Unhook(engine) && !memcmp(before, engine + Loop.rva, sizeof before), "removal puts the engine's bytes back");
    printf(g_fail ? "%d failed\n" : "all passed\n", g_fail);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_fail ? 1u : 0u);   // the engine's own exit code expects a running game
}
