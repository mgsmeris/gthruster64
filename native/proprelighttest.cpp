// Offline test of proprelight.h against the installed engine.dll.
//
// The engine's static prop manager gets a few fake props: their model instances, light cache entries, colour meshes and
// headers are memory of this test, the model cache, the hardware configuration, the colour cache and CModelRender are
// fakes in the engine's globals. LightcacheGetStatic is the engine's own. The load's pass and the first recompute then go
// through the manager's vtable as the engine calls them. Each input of a prop is changed in turn: exactly that prop must be
// lit again; an input of all props must light all of them; and a second recompute must light everything.
#include "proprelight.h"

#include <array>
#include <cstdio>
#include <functional>
#include <vector>

namespace
{
const wchar_t* const GameBin = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
const wchar_t* const EnginePath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";
constexpr size_t RvaPrecacheDisabled = 0x821958;   // the byte that makes PrecacheLighting return at once
constexpr size_t LightEntrySize = 0x248, EntryState = 0x100, EntryFlags = 0x220;
constexpr int Props = 6, StyledProp = 3;
constexpr int TestStyle = 5;

int g_failures;
void Check(bool ok, const char* what)
{
    if (!ok) { std::printf("  FAIL: %s\n", what); g_failures++; }
}

unsigned char* g_en;
template <class T> T& At(void* base, size_t offset) { return proprelight::At<T>(base, offset); }

struct FakeObject { void** vtable; };

// ---- what the props are made of ---------------------------------------------------------------------------------

struct FakeProp
{
    float origin[3], angles[3];
    bool draws = true;
    unsigned char light[LightEntrySize];
    unsigned char worldLight[proprelight::LightSize];
    unsigned char colours[0x40];
    unsigned char model[0x80];
    unsigned char header[0x200];
    unsigned char hardware[0x20];
};
std::array<FakeProp, Props> g_props;
alignas(16) unsigned char g_propArray[Props * proprelight::PropSize];
alignas(16) unsigned char g_instances[Props * proprelight::InstanceSize];

FakeProp& PropOf(void* renderable) { return g_props[size_t(static_cast<unsigned char*>(renderable) - g_propArray) / proprelight::PropSize]; }
const float* Origin(void* renderable) { return PropOf(renderable).origin; }
const float* Angles(void* renderable) { return PropOf(renderable).angles; }
bool Draws(void* renderable) { return PropOf(renderable).draws; }
void* g_renderableVtable[8];

int g_locks;
void Lock(void*) { g_locks++; }
void Unlock(void*) { g_locks--; }
void* Header(void*, uint16_t studio) { return g_props[studio].header; }
void* Hardware(void*, uint16_t studio) { return g_props[studio].hardware; }
void* g_modelCacheVtable[32];
FakeObject g_modelCache = { g_modelCacheVtable };

bool g_hdr;
bool HdrOn(void*) { return g_hdr; }
void* g_hardwareVtable[64];
FakeObject g_hardware = { g_hardwareVtable };

void* ColourMesh(void*, void* handle, bool) { return handle; }
void* g_colourCacheVtable[32];
FakeObject g_colourCache = { g_colourCacheVtable };

std::vector<int> g_lit;
int g_withoutMesh = -1;   // the engine's function answers false for this instance, as it does without mesh data
uint64_t RecomputeOne(void*, uint16_t instance) { g_lit.push_back(instance); return instance != g_withoutMesh; }
void* g_renderVtable[32];
alignas(16) unsigned char g_render[0x40];

template <class Fn> void* Slot(Fn* fn) { return reinterpret_cast<void*>(fn); }

void MakeWorld()
{
    using namespace proprelight;
    g_renderableVtable[SlotOrigin] = Slot(Origin);
    g_renderableVtable[SlotAngles] = Slot(Angles);
    g_renderableVtable[SlotShouldDraw] = Slot(Draws);
    g_modelCacheVtable[SlotLock] = Slot(Lock);
    g_modelCacheVtable[SlotUnlock] = Slot(Unlock);
    g_modelCacheVtable[SlotStudioHeader] = Slot(Header);
    g_modelCacheVtable[SlotHardwareData] = Slot(Hardware);
    g_hardwareVtable[SlotHdrEnabled] = Slot(HdrOn);
    g_colourCacheVtable[SlotCacheGet] = Slot(ColourMesh);
    g_renderVtable[SlotRecomputeOne] = Slot(RecomputeOne);

    g_hdr = true;
    memset(g_propArray, 0, sizeof g_propArray);
    memset(g_instances, 0, sizeof g_instances);
    for (int i = 0; i < Props; i++)
    {
        FakeProp& p = g_props[size_t(i)];
        p = {};
        for (int axis = 0; axis < 3; axis++) { p.origin[axis] = float(i * 100 + axis); p.angles[axis] = float(i * 10 + axis); }
        At<int>(p.header, HeaderChecksum) = 1000 + i;
        At<uint32_t>(p.colours, ColourFlags) = ColoursReady;
        At<uint16_t>(p.model, ModelStudioHandle) = uint16_t(i);
        At<unsigned>(p.light, EntryFlags) = LightStatic;
        for (int f = 0; f < 18; f++) At<float>(p.light, EntryState + size_t(f) * sizeof(float)) = float(i) + float(f) / 32.0f;
        At<int>(p.light, EntryState + StateLightCount) = 1;
        At<void*>(p.light, EntryState + StateLights) = p.worldLight;
        At<uint32_t>(p.worldLight, LightStyle) = i == StyledProp ? TestStyle : 0;

        unsigned char* instance = g_instances + size_t(i) * InstanceSize;
        At<void*>(instance, InstanceModel) = p.model;
        At<uint16_t>(instance, InstanceFlags) = HasLightCache;
        At<void*>(instance, InstanceLight) = p.light;
        At<void*>(instance, InstanceColours) = p.colours;

        unsigned char* prop = g_propArray + size_t(i) * PropSize;
        At<void**>(prop, PropRenderable) = g_renderableVtable;
        At<uint16_t>(prop, PropInstance) = uint16_t(i);
    }
    At<void**>(g_render, 0) = g_renderVtable;
    At<void*>(g_render, RenderColourCache) = &g_colourCache;
    At<void*>(g_render, RenderInstances) = g_instances;

    At<void*>(g_en, RvaModelRender) = g_render;
    At<void*>(g_en, RvaModelCache) = &g_modelCache;
    At<void*>(g_en, RvaHardwareConfig) = &g_hardware;
    At<unsigned char>(g_en, RvaPrecacheDisabled) = 1;
    At<int>(g_en, RvaStyleValues) = 264;
    At<int>(g_en, RvaStyleValues + TestStyle * sizeof(int)) = 264;
    At<void*>(g_en + RvaManager, ManagerProps) = g_propArray;
    At<int>(g_en + RvaManager, ManagerPropCount) = Props;
}

void CallManager(size_t slot) { proprelight::Call<void>(g_en + proprelight::RvaManager, slot); }

// The props lit by the first recompute after a load, `change` having happened in between.
std::vector<int> LitAfter(const std::function<void()>& change)
{
    MakeWorld();
    CallManager(proprelight::SlotPrecache);
    change();
    g_lit.clear();
    CallManager(proprelight::SlotRecompute);
    Check(g_locks == 0, "the model cache is unlocked as often as locked");
    return g_lit;
}

const std::vector<int> Everything = { 5, 4, 3, 2, 1, 0 };   // the engine's order

void TestInputs()
{
    using namespace proprelight;
    FakeProp& p = g_props[2];
    unsigned char* instance = g_instances + 2 * InstanceSize;
    const std::vector<int> onlyTwo = { 2 };
    Check(LitAfter([] {}).empty(), "nothing changed: no prop is lit again");
    Check(LitAfter([&] { p.origin[1] += 1; }) == onlyTwo, "moved prop");
    Check(LitAfter([&] { p.angles[2] += 1; }) == onlyTwo, "turned prop");
    Check(LitAfter([&] { At<float>(p.light, EntryState + 0x44) += 1; }) == onlyTwo, "ambient cube");
    Check(LitAfter([&] { At<int>(p.light, EntryState + StateLightCount) = 0; }) == onlyTwo, "number of local lights");
    Check(LitAfter([&] { p.worldLight[LightSize - 1] ^= 1; }) == onlyTwo, "a local light");
    Check(LitAfter([&] { At<int>(p.header, HeaderChecksum)++; }) == onlyTwo, "another model");
    Check(LitAfter([&] { At<uint32_t>(p.colours, ColourFlags) = 1; }) == onlyTwo, "colours marked invalid");
    Check(LitAfter([&] { At<uint32_t>(p.colours, ColourFlags) = ColoursReady | 0x10; }) == onlyTwo, "colours to be tried again");
    Check(LitAfter([&] { At<void*>(instance, InstanceColours) = nullptr; }) == onlyTwo, "colours dropped from the cache");
    Check(LitAfter([&] { At<uint16_t>(instance, InstanceFlags) |= HasDiskColours; }) == onlyTwo, "colours from disk");
    Check(LitAfter([&] { At<void*>(instance, InstanceLight) = nullptr; }) == onlyTwo, "no light cache entry");
    Check(LitAfter([] { At<int>(g_en, RvaStyleValues + TestStyle * sizeof(int)) = 100; }) == std::vector<int>{ StyledProp }, "the style of one prop's light");

    Check(LitAfter([] { g_hdr = false; }) == Everything, "HDR switched");
    Check(LitAfter([] { At<int>(g_en, RvaStyleValues) = 100; }) == Everything, "light style 0");
    Check(LitAfter([] { At<float>(g_en, RvaVertexColourTable + 100 * sizeof(float)) += 1; }) == Everything, "the colour table");
    Check(LitAfter([] { At<int>(g_en + RvaManager, ManagerPropCount) = Props - 1; }) == std::vector<int>{ 4, 3, 2, 1, 0 }, "another number of props");
    Check(LitAfter([] { g_props[1].draws = false; g_props[1].origin[0]++; }).empty(), "a prop that does not draw is passed over");

    LitAfter([] {});
    g_lit.clear();
    CallManager(SlotRecompute);
    Check(g_lit == Everything, "the second recompute is the engine's");
}

void TestUnlit()
{
    static proprelight::Report report;
    proprelight::g_onRecomputed = [](const proprelight::Report& r) { report = r; };
    g_withoutMesh = 2;
    LitAfter([] { g_props[2].origin[1] += 1; g_props[3].origin[1] += 1; });
    g_withoutMesh = -1;
    proprelight::g_onRecomputed = nullptr;
    Check(report.unlit == 1 && report.lit == 1, "a prop the engine did not light is counted apart from the one it lit");
}

void TestDecalState()
{
    using namespace proprelight;
    LitAfter([] { memset(g_instances + 2 * InstanceSize + InstanceDecalState, 0, LightingStateSize); });
    const bool copied = !memcmp(g_instances + 2 * InstanceSize + InstanceDecalState, LightcacheGetStatic(g_props[2].light, LightStatic), StateLightCount + sizeof(int));
    Check(copied == (*VariableValue(RvaDecalState) != 0), "a kept prop's instance has the light state for decals exactly while the setting is on");
}
}

int main()
{
    SetDllDirectoryW(GameBin);
    g_en = reinterpret_cast<unsigned char*>(LoadLibraryW(EnginePath));
    SetDllDirectoryW(nullptr);
    if (!g_en) { std::printf("proprelight: engine.dll not loaded\nFAILED\n"); return 1; }
    const char* why = proprelight::CheckSite(g_en);
    if (why) { std::printf("proprelight: %s\nFAILED\n", why); return 1; }

    void** vtable = At<void**>(g_en, proprelight::RvaManager);
    const std::vector<void*> before(vtable, vtable + 16);
    Check(proprelight::Hook(g_en), "hooked");
    Check(proprelight::KnownSettings(), "the engine's default settings are known ones");
    TestInputs();
    TestUnlit();
    TestDecalState();
    Check(proprelight::CheckSite(g_en) != nullptr, "a second install is refused");
    Check(proprelight::Unhook(g_en) && std::equal(before.begin(), before.end(), vtable), "removal restores the vtable");
    std::printf(g_failures ? "proprelight: %d failures\nFAILED\n" : "proprelight: ok\n", g_failures);
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_failures ? 1 : 0);   // engine.dll does not unload outside the game
}
