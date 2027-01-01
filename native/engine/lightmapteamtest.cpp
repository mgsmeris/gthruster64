// Offline test of lightmapteam.h with the installed engine.dll and the surfaces, samples and light styles of the game's own maps.
//
// The engine's R_RedownloadAllLightmaps and EndUpdateLightmaps run as shipped and with the patches, from the same state. What
// the material system is handed (order, page, place, every number of every image), what stays in the engine's blocks and the
// records of the surfaces must be the same. With dynamic lights and without, changing styles, displacements, surfaces without
// samples, without a plain image, bumped ones, and the engine's debugging variables.
// "bench" times both; a path behind "test" or "bench" takes another map.
#include "lightmapteam.h"
#include "testteam.h"

#include <cstdio>
#include <random>
#include <string>

namespace
{
using lightmarks::At;
namespace lm = lightmarks;

const wchar_t* const GameBin = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
const char* const MapFolder = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\maps\\";

int g_failures;
void Check(bool ok, const char* what)
{
    if (ok) return;
    std::printf("  FAIL: %s\n", what);
    g_failures++;
}

char* g_en;
template <class T> void Poke(size_t rva, const T& value)
{
    DWORD old;
    VirtualProtect(g_en + rva, sizeof value, PAGE_READWRITE, &old);
    At<T>(g_en, rva) = value;
}

using Random = std::mt19937;
float Between(Random& random, float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; }

// ---- what the engine asks of other modules --------------------------------------------------------------------------

struct Handed
{
    int page, size[2], offset[2];
    uint64_t numbers;
    bool operator==(const Handed&) const = default;
};
std::vector<Handed> g_handed;
bool g_hash = true;

uint64_t HashOf(const float* image, size_t floats, uint64_t hash)
{
    for (size_t i = 0; i < floats; i += 2)
    {
        uint64_t two;
        memcpy(&two, image + i, sizeof two);
        hash = (hash ^ two) * 1099511628211ull;
        hash ^= hash >> 29;
    }
    return hash;
}

constexpr int SortIds = 5000;
constexpr size_t Slots = 0x500 / 8;
int ReturnZero() { return 0; }
struct FakeObject
{
    void* vtable[Slots];
    void* object = vtable;
    FakeObject() { for (void*& slot : vtable) slot = reinterpret_cast<void*>(&ReturnZero); }
    template <class Function> void Set(size_t slot, Function* function) { vtable[slot / 8] = reinterpret_cast<void*>(function); }
};
FakeObject g_materials, g_context, g_flatMaterial, g_bumpedMaterial, g_onlyBumpedMaterial;

void TakeLightmap(void*, int page, const int* size, const int* offset, float* plain, float* bump1, float* bump2, float* bump3)
{
    Handed handed = { page, { size[0], size[1] }, { offset[0], offset[1] }, 0 };
    if (g_hash)
        for (const float* image : { plain, bump1, bump2, bump3 })
            handed.numbers = image ? HashOf(image, static_cast<size_t>(size[0] * size[1]) * 4, handed.numbers) : handed.numbers * 31;
    g_handed.push_back(handed);
}

// A displacement adds its lights to the engine's blocks.
void AddToDisplacement(void*, const char*, int mask) { reinterpret_cast<float*>(g_en + lightblocks::RvaBlocks)[0] += static_cast<float>(mask & 0xFF); }
uint32_t LightsOnDisplacement(void*, const char*) { return 5; }
FakeObject g_displacement;

// ---- the map ----------------------------------------------------------------------------------------------------------

namespace bsp
{
enum Lump { Planes = 1, Texinfos = 6, Faces = 7, Lighting = 8, HdrLighting = 53, HdrFaces = 58 };
struct PlaneRecord { float normal[3], distance; int type; };
struct TexinfoRecord { float texture[2][4], lightmap[2][4]; int flags, texdata; };
struct FaceRecord
{
    uint16_t plane;
    uint8_t side, onNode;
    int firstEdge;
    int16_t edgeCount, texinfo, displacement, fog;
    uint8_t styles[4];
    int lightOffset;
    float area;
    int lightmapMinimum[2], lightmapSize[2];
    char rest[0x0C];
};
static_assert(sizeof(PlaneRecord) == 20 && sizeof(FaceRecord) == 56 && sizeof(TexinfoRecord) == 72);
}

class World
{
public:
    bool Load(const std::string& path, Random& random)
    {
        FILE* file = nullptr;
        if (fopen_s(&file, path.c_str(), "rb")) return false;
        std::fseek(file, 0, SEEK_END);
        file_.resize(static_cast<size_t>(std::ftell(file)));
        std::rewind(file);
        const bool read = std::fread(file_.data(), 1, file_.size(), file) == file_.size();
        std::fclose(file);
        if (read) Build(random);
        return read;
    }
    int Surfaces() const { return surfaceCount_; }
    char* Surface(int i) { return surfaces_.data() + static_cast<size_t>(i) * lm::surface::Size; }
    char* Record(int i) { return lighting_.data() + static_cast<size_t>(i) * lm::lighting::Size; }

    struct State { std::vector<char> surfaces, lighting; bool operator==(const State&) const = default; };
    State Save() const { return { surfaces_, lighting_ }; }
    void Restore(const State& state)
    {
        std::copy(state.surfaces.begin(), state.surfaces.end(), surfaces_.begin());
        std::copy(state.lighting.begin(), state.lighting.end(), lighting_.begin());
    }

private:
    template <class T> const T* Lump(int which, int& count) const
    {
        const char* const entry = file_.data() + 8 + static_cast<size_t>(which) * 16;
        count = At<int>(entry, 4) / static_cast<int>(sizeof(T));
        return reinterpret_cast<const T*>(file_.data() + At<int>(entry, 0));
    }
    void Build(Random& random)
    {
        int count, texinfoCount;
        const auto planes = Lump<bsp::PlaneRecord>(bsp::Planes, count);
        planes_.assign(planes, planes + count);
        const auto infos = Lump<bsp::TexinfoRecord>(bsp::Texinfos, texinfoCount);
        texinfos_.resize(static_cast<size_t>(texinfoCount) * lm::texinfo::Size);
        for (int i = 0; i < texinfoCount; i++)
        {
            char* const to = texinfos_.data() + static_cast<size_t>(i) * lm::texinfo::Size;
            const auto& vector = infos[i].lightmap;
            memcpy(to + lm::texinfo::LightmapVectors, vector, sizeof vector);
            const float perUnit = std::sqrt(vector[0][0] * vector[0][0] + vector[0][1] * vector[0][1] + vector[0][2] * vector[0][2]);
            At<float>(to, lm::texinfo::LuxelsPerUnit) = perUnit;
            At<float>(to, lightblocks::UnitsPerLuxel) = perUnit ? 1.0f / perUnit : 0.0f;
            const int flags = infos[i].flags;
            At<int>(to, lightmapteam::TexinfoFlags) = flags;
            FakeObject& material = (flags & lightmapteam::BumpLight) || i % 11 == 0 ? g_bumpedMaterial : i % 37 == 0 ? g_onlyBumpedMaterial : g_flatMaterial;
            At<void*>(to, 0x50) = &material.object;
        }
        bool hdr = true;
        auto faces = Lump<bsp::FaceRecord>(bsp::HdrFaces, surfaceCount_);
        if (!surfaceCount_) { faces = Lump<bsp::FaceRecord>(bsp::Faces, surfaceCount_); hdr = false; }
        const char* const samples = Lump<char>(hdr ? bsp::HdrLighting : bsp::Lighting, count);
        surfaces_.resize(static_cast<size_t>(surfaceCount_) * lm::surface::Size);
        lighting_.resize(static_cast<size_t>(surfaceCount_) * lm::lighting::Size);
        for (int i = 0; i < surfaceCount_; i++)
        {
            const bsp::FaceRecord& face = faces[i];
            char* const surface = Surface(i);
            At<uint32_t>(surface, lm::surface::Flags) = face.displacement >= 0 ? lightmapteam::SurfaceIsDisplacement : 0;
            At<const void*>(surface, lm::surface::Plane) = &planes_[face.plane];
            At<int16_t>(surface, lightmapteam::SurfaceSortId) = static_cast<int16_t>(random() % SortIds);
            At<uint16_t>(surface, lm::surface::Texinfo) = static_cast<uint16_t>(face.texinfo * 2);
            At<void*>(surface, lm::surface::Displacement) = &g_displacement.object;
            char* const record = Record(i);
            for (size_t axis = 0; axis < 2; axis++)
            {
                At<int16_t>(record, lm::lighting::Minimum + 2 * axis) = static_cast<int16_t>(face.lightmapMinimum[axis]);
                At<int16_t>(record, lm::lighting::Extent + 2 * axis) = static_cast<int16_t>(face.lightmapSize[axis]);
                At<int16_t>(record, lightmapteam::LightingOffsetInPage + 2 * axis) = static_cast<int16_t>(random() % 512);
            }
            memcpy(record + lightmapteam::LightingStyles, face.styles, sizeof face.styles);
            At<const void*>(record, lightmapteam::LightingSamples) = face.lightOffset >= 0 ? samples + face.lightOffset : nullptr;
            styled_ += face.styles[1] != 0xFF;
        }
        std::printf("  %d surfaces, %d with more than one style\n", surfaceCount_, styled_);
        At<int>(world_, lm::world::TexinfoCount) = texinfoCount;
        At<char*>(world_, lm::world::Texinfos) = texinfos_.data();
        At<int>(world_, lm::world::SurfaceCount) = surfaceCount_;
        At<char*>(world_, lm::world::Surfaces) = surfaces_.data();
        At<char*>(world_, lm::world::Lighting) = lighting_.data();
        At<const void*>(world_, lightmapteam::WorldLightData) = samples;
        Poke<char*>(lm::RvaWorld, world_);
    }

    std::vector<char> file_, texinfos_, surfaces_, lighting_;
    std::vector<bsp::PlaneRecord> planes_;
    int surfaceCount_ = 0, styled_ = 0;
    char world_[0x200] = {};
};

// ---- lights and updates -------------------------------------------------------------------------------------------------

constexpr size_t RvaLights = 0x6DB2A0, RvaActiveLights = 0x7DFF84, RvaDynamic = 0x7E4888, RvaLightUpdates = 0x7E05E8, RvaLightmapMode = 0x7E57F8, RvaLightsAllowed = 0x652F00;
constexpr size_t RvaVisible = 0x7E06A0, RvaVisibleCount = 0x7E06B0, RvaTransforms = 0x7E06C0;
constexpr int Frame = 77, Lights = 12;

void SetNumber(size_t variable, int value) { At<int>(At<char*>(g_en, variable), 0x58) = value; }

void AddLights(World& world, Random& random)
{
    for (int i = 0; i < Lights; i++)
    {
        char* const light = g_en + RvaLights + i * lightmapteam::LightSize;
        memset(light, 0, lightmapteam::LightSize);
        const char* const surface = world.Surface(static_cast<int>(random() % static_cast<unsigned>(world.Surfaces())));
        const float* const plane = At<const float*>(surface, lm::surface::Plane);
        const float* const vectors = &At<float>(At<char*>(At<char*>(g_en, lm::RvaWorld), lm::world::Texinfos) + (At<uint16_t>(surface, lm::surface::Texinfo) >> 1) * lm::texinfo::Size, lm::texinfo::LightmapVectors);
        for (int axis = 0; axis < 3; axis++)
            At<float>(light, lm::light::Origin + 4 * static_cast<size_t>(axis)) = plane[axis] * (plane[3] + 40.0f) - vectors[axis] * vectors[3] * 256.0f - vectors[4 + axis] * vectors[7] * 256.0f;
        At<float>(light, lm::light::Radius) = Between(random, 100.0f, 2500.0f);
        for (size_t c = 0; c < 3; c++) At<uint8_t>(light, lightblocks::LightColour + c) = static_cast<uint8_t>(random());
        At<int8_t>(light, lightblocks::LightExponent) = static_cast<int8_t>(random() % 5);
        At<int>(light, lightblocks::LightStyle) = i % 3;
        At<float>(light, lightblocks::LightDirection + 8) = -1.0f;
        At<float>(light, lightblocks::LightOuterAngle) = i % 4 == 0 ? 60.0f : 0.0f;
    }
    At<uint32_t>(g_en, RvaActiveLights) = (1u << Lights) - 1;
    for (int i = 0; i < world.Surfaces(); i++)
    {
        At<uint32_t>(world.Record(i), lm::lighting::LightBits) = random() % 3 ? static_cast<uint32_t>(random() & 0xFFF) : 0;
        At<int>(world.Record(i), lm::lighting::LightFrame) = Frame;
    }
}

struct Visible { const char* surface; int transform, unused; };
struct Transform { void* owner; float matrix[12]; };
static_assert(sizeof(Visible) == 16 && sizeof(Transform) == 0x38);

struct Update
{
    std::vector<Visible> visible;       // empty: all of the map, by R_RedownloadAllLightmaps
    std::vector<Transform> transforms = { { nullptr, { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 } }, { nullptr, { 0, -1, 0, 64, 1, 0, 0, -32, 0, 0, 1, 16 } } };

    void Run()
    {
        if (visible.empty())
        {
            SetNumber(RvaLightmapMode, 0);
            reinterpret_cast<void (*)()>(g_en + lightmapteam::MakeAll.rva)();
            return;
        }
        alignas(8) char render[0x100] = {};
        At<int>(render, 0xF8) = 1;      // updates begun
        std::vector<Visible> list = visible;
        Poke(RvaVisible, list.data());
        Poke(RvaVisibleCount, static_cast<int>(list.size()));
        Poke(RvaTransforms, transforms.data());
        reinterpret_cast<void (*)(void*)>(g_en + lightmapteam::EndUpdate.rva)(render);
    }
};

Update SomeSurfaces(World& world, Random& random, int count)
{
    Update update;
    for (int i = 0; i < count; i++) update.visible.push_back({ world.Surface(static_cast<int>(random() % static_cast<unsigned>(world.Surfaces()))), static_cast<int>(random() % 8 == 0), 0 });
    return update;
}

struct Outcome
{
    std::vector<Handed> handed;
    std::vector<float> blocks;
    World::State state;
    bool operator==(const Outcome& other) const
    {
        return handed == other.handed && state == other.state && !memcmp(blocks.data(), other.blocks.data(), blocks.size() * sizeof(float));
    }
};

Outcome Run(World& world, const World::State& from, Update update)
{
    constexpr size_t Floats = lightblocks::Images * lightblocks::BlockBytes / sizeof(float);
    float* const blocks = reinterpret_cast<float*>(g_en + lightblocks::RvaBlocks);
    std::fill(blocks, blocks + Floats, 0.25f);
    world.Restore(from);
    g_handed.clear();
    update.Run();
    return { g_handed, { blocks, blocks + Floats }, world.Save() };
}

unsigned char* Image() { return reinterpret_cast<unsigned char*>(g_en); }

Outcome Compare(World& world, const Update& update, const G64Core* core, const char* what)
{
    const World::State from = world.Save();
    const Outcome shipped = Run(world, from, update);
    Check(!lightblocks::Install(Image()), "single blocks installed");
    const char* const why = lightmapteam::Install(Image(), core);
    Check(!why, why ? why : "");
    lightmapteam::g_report = {};
    const Outcome ours = Run(world, from, update);
    Check(!lightmapteam::Remove() && !lightblocks::Remove(), "removed");
    Check(shipped == ours, what);
    std::printf("  %s: %zu blocks, %llu of them left to the engine: %s\n", what, shipped.handed.size(), lightmapteam::g_report.leftToEngine, shipped == ours ? "same" : "DIFFERENT");
    world.Restore(from);
    return shipped;
}

void TestWorld(World& world, Random& random, const G64Core* core)
{
    const auto code = [] { return enginepatch::Fnv1a(Image() + 0xE3000, 0xA000); };
    const uint64_t before = code();
    SetNumber(RvaDynamic, 0);
    const Outcome dark = Compare(world, {}, core, "the whole map without lights");
    SetNumber(RvaDynamic, 1);
    AddLights(world, random);
    const Outcome lit = Compare(world, {}, core, "the whole map with lights");
    int reached = 0;
    for (size_t i = 0; i < dark.handed.size(); i++) reached += !(dark.handed[i] == lit.handed[i]);
    std::printf("  the lights reached %d surfaces\n", reached);
    Check(reached > 100, "lights reach surfaces");
    for (const int count : { 1, 7, 90, 700 }) Compare(world, SomeSurfaces(world, random, count), core, "surfaces in view");
    SetNumber(lightmapteam::RvaOnlyStyle, 1);
    Compare(world, SomeSurfaces(world, random, 300), core, "only one style shown");
    Check(lightmapteam::g_report.made == 0, "then the engine makes the blocks");
    SetNumber(lightmapteam::RvaOnlyStyle, -1);
    Check(code() == before, "the engine's code is back");
}

double Milliseconds()
{
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return static_cast<double>(now.QuadPart) * 1e3 / static_cast<double>(frequency.QuadPart);
}

void Bench(World& world, Random& random, const G64Core* core)
{
    AddLights(world, random);
    SetNumber(RvaDynamic, 1);
    g_hash = false;
    const World::State from = world.Save();
    const auto time = [&](const Update& update, int runs)
    {
        double best = 1e9;
        for (int i = 0; i < runs; i++)
        {
            world.Restore(from);
            g_handed.clear();
            Update own = update;
            testteam::g_team.Begin();
            const double start = Milliseconds();
            own.Run();
            best = std::min(best, Milliseconds() - start);
        }
        return best;
    };
    const auto row = [&](const char* what, const Update& update, int runs)
    {
        const double shipped = time(update, runs);
        lightblocks::Install(Image());
        const double single = time(update, runs);
        lightmapteam::Install(Image(), core);
        const double team = time(update, runs);
        lightmapteam::Remove();
        lightblocks::Remove();
        std::printf("  %s: engine %.3f ms, single blocks rewritten %.3f, on the team %.3f\n", what, shipped, single, team);
    };
    row("whole map", {}, 5);
    for (const int count : { 2, 10, 50, 300, 1500 }) row((std::to_string(count) + " surfaces").c_str(), SomeSurfaces(world, random, count), 200);
}
}

int main(int argc, char** argv)
{
    SetDllDirectoryW(GameBin);
    g_en = reinterpret_cast<char*>(LoadLibraryW((std::wstring(GameBin) + L"\\engine.dll").c_str()));
    if (!g_en) { std::printf("lightmapteam: engine.dll not loaded\nFAILED\n"); return 1; }
    lightblocks::g_engine = lightmapteam::g_engine = g_en;
    const G64Core* const core = testteam::Start();
    Random random(21);

    using NeedsFn = int(void*, int);
    g_flatMaterial.Set<NeedsFn>(0x100, [](void*, int property) { return static_cast<int>(property == 0); });
    g_bumpedMaterial.Set<NeedsFn>(0x100, [](void*, int) { return 1; });
    g_onlyBumpedMaterial.Set<NeedsFn>(0x100, [](void*, int property) { return static_cast<int>(property == 3); });
    g_materials.Set<void*(void*)>(0x310, [](void*) -> void* { return &g_context.object; });
    g_materials.Set<int(void*)>(0x2E8, [](void*) { return SortIds; });
    g_materials.Set(lightmapteam::UpdateLightmapSlot, &TakeLightmap);
    g_context.Set<void*(void*)>(0x488, [](void*) -> void* { return nullptr; });
    g_displacement.Set(0x30, &AddToDisplacement);
    g_displacement.Set(0x38, &LightsOnDisplacement);
    Poke<void*>(lightmapteam::RvaMaterialSystem, &g_materials.object);
    struct SortInfo { void* material; int page, unused; };
    static std::vector<SortInfo> sortInfos;
    for (int i = 0; i < SortIds; i++) sortInfos.push_back({ &g_flatMaterial.object, i / 3, 0 });
    Poke(lightmapteam::RvaSortInfos, sortInfos.data());
    Poke(lm::RvaFrame, Frame);
    Poke<uint8_t>(RvaLightsAllowed, 1);
    SetNumber(RvaLightUpdates, 1);
    SetNumber(RvaLightmapMode, 0);
    for (int style = 0; style < static_cast<int>(lightblocks::StyleCount); style++)
        (&At<int>(g_en, lightblocks::RvaStyleValues))[style] = style == 2 ? 0 : static_cast<int>(random() % 550);
    for (const size_t variable : { lightmapteam::RvaOnlyStyleOfBlock, lightmapteam::RvaOnlyStyle, lightmapteam::RvaAverageStyles })
        std::printf("  variable %zX: %d\n", variable, At<int>(At<char*>(g_en, variable), 0x58));

    std::vector<std::string> maps = { std::string(MapFolder) + "gm_construct.bsp", std::string(MapFolder) + "gm_flatgrass.bsp" };
    if (argc > 2) maps = { argv[2] };
    for (const std::string& map : maps)
    {
        std::printf("%s\n", map.c_str());
        World world;
        if (!world.Load(map, random)) { Check(false, "the map is there"); continue; }
        if (argc > 1 && !strcmp(argv[1], "bench")) Bench(world, random, core);
        else TestWorld(world, random, core);
    }
    if (g_failures) std::printf("FAILED (%d)\n", g_failures);
    else std::printf("lightmapteam: PASSED\n");
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_failures ? 1u : 0u);    // the engine was never started: its own clean-up must not run
}
