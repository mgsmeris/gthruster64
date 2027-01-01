// Offline test of lightcache.h with the installed engine.dll and the collision data, world lights and
// visibility of the game's own maps, which the engine's own loader (CollisionBSPData_Load) reads from memory.
//
// Light cache entries all over a map are lit by the engine's function (1DEA00) and by the rewrite. Every byte of every entry
// must be the same. "bench" times both; a path behind "test" or "bench" takes another map.
#include "patch.h"
#include "../lightcache.h"

#include <array>
#include <cstdio>
#include <random>
#include <string>

namespace
{
using enginepatch::At;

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
unsigned char* Image() { return reinterpret_cast<unsigned char*>(g_en); }
template <class T> void Poke(size_t rva, const T& value)
{
    DWORD old;
    VirtualProtect(g_en + rva, sizeof value, PAGE_READWRITE, &old);
    At<T>(g_en, rva) = value;
}
template <class Function> Function* Engine(size_t rva) { return reinterpret_cast<Function*>(g_en + rva); }

using Random = std::mt19937;
float Between(Random& random, float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; }

// ---- what the engine asks of other modules --------------------------------------------------------------------------

int ReturnZero() { return 0; }
struct FakeObject
{
    void* vtable[0x500 / 8];
    void* object = vtable;
    FakeObject() { for (void*& slot : vtable) slot = reinterpret_cast<void*>(&ReturnZero); }
    template <class Function> void Set(size_t slot, Function* function) { vtable[slot / 8] = reinterpret_cast<void*>(function); }
};
FakeObject g_surfaceProperties, g_collision, g_materials, g_hardware, g_studioRender, g_tracer;

// IEngineTrace::TraceRay for a filter that meets the world only: CM_BoxTrace, and as much of the trace as callers have room for.
int g_traces;
void TraceWorld(void*, const void* ray, uint32_t mask, void*, void* trace)
{
    constexpr size_t RvaBoxTrace = 0x1890A0, SharedBytes = 0x54;
    g_traces++;
    alignas(16) char whole[0x80];
    Engine<void(const void*, int, uint32_t, bool, void*)>(RvaBoxTrace)(ray, 0, mask, true, whole);
    memcpy(trace, whole, SharedBytes);
}

// ---- the map ----------------------------------------------------------------------------------------------------------

constexpr size_t RvaMapHeader = 0x7E5CA0, RvaMapInMemory = 0x7E5B70, RvaCollisionData = 0x898C40, HeaderBytes = 0x40C;
constexpr size_t RvaLoadCollision = 0x18C950, RvaDisplacementLeaves = 0x18F6A0;
constexpr size_t RvaLeafCluster = 0x189DC0, RvaClusterVisibility = 0x189850, RvaPointLeaf = 0x18A0D0;
constexpr int LeafLump = 10, LightLump = 15, PhysicsLump = 29, HdrLightLump = 54;
struct LeafRecord { int contents; int16_t cluster, area, minimum[3], maximum[3]; uint16_t firstFace, faceCount, firstBrush, brushCount; int16_t water, padding; };
static_assert(sizeof(LeafRecord) == 32);

using Point = std::array<float, 3>;
const uint8_t* VisibilityAt(const Point& at)
{
    const int cluster = Engine<int(int)>(RvaLeafCluster)(Engine<int(const float*)>(RvaPointLeaf)(at.data()));
    return Engine<const uint8_t*(int)>(RvaClusterVisibility)(cluster);
}

class World
{
public:
    bool Load(const std::string& path)
    {
        FILE* file = nullptr;
        if (fopen_s(&file, path.c_str(), "rb")) return false;
        std::fseek(file, 0, SEEK_END);
        file_.resize(static_cast<size_t>(std::ftell(file)));
        std::rewind(file);
        const bool read = std::fread(file_.data(), 1, file_.size(), file) == file_.size();
        std::fclose(file);
        if (!read) return false;

        // The engine's memory for a level: the next free byte, the end, and what every piece is rounded up to.
        constexpr size_t HunkBytes = 256u << 20, RvaHunkNext = 0xDA0540, RvaHunkEnd = 0xDA0548, RvaHunkAlign = 0xDA0564;
        char* const hunk = static_cast<char*>(VirtualAlloc(nullptr, HunkBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!hunk) return false;
        Poke(RvaHunkNext, hunk);
        Poke(RvaHunkEnd, hunk + HunkBytes);
        Poke(RvaHunkAlign, 16);
        At<int>(Entry(PhysicsLump), 4) = 0;     // belongs to vphysics
        memcpy(g_en + RvaMapHeader, file_.data(), HeaderBytes);
        Poke(RvaMapInMemory, file_.data());
        constexpr size_t DisplacementGlobals[] = { 0x89AF10, 0x89AF18, 0x89AF20 };     // of the map before
        for (const size_t rva : DisplacementGlobals) Poke<void*>(rva, nullptr);
        Engine<void(const char*, void*)>(RvaLoadCollision)(path.c_str(), g_en + RvaCollisionData);
        Engine<void(void*)>(RvaDisplacementLeaves)(g_en + RvaCollisionData);

        const auto leaves = Lump<LeafRecord>(LeafLump, leafCount_);
        leaves_ = leaves;
        int bytes;
        const char* lights = Lump<char>(HdrLightLump, bytes);
        if (!bytes) lights = Lump<char>(LightLump, bytes);
        lightCount_ = bytes / static_cast<int>(lightcache::WlSize);
        lights_ = lights;
        constexpr size_t LeafSize = 0x50, LeafFlags = 0x12, LeafList = 0x18, LightCount = 0x128, LightList = 0x130;
        constexpr uint16_t SeesSky = 1;
        engineLeaves_.resize(static_cast<size_t>(leafCount_) * LeafSize);
        for (int i = 0; i < leafCount_; i++) At<uint16_t>(engineLeaves_.data(), static_cast<size_t>(i) * LeafSize + LeafFlags) = SeesSky;
        At<char*>(world_, LeafList) = engineLeaves_.data();
        At<int>(world_, LightCount) = lightCount_;
        At<const char*>(world_, LightList) = lights_;
        Poke<char*>(lightcache::RvaWorldBrush, world_);
        return lightCount_ > 0;
    }
    int Lights() const { return lightCount_; }
    const char* Light(int i) const { return lights_ + static_cast<size_t>(i) * lightcache::WlSize; }

    // Where players light things up: near the lights. Their places come from the map, so some points are inside a wall.
    Point PointNearLight(Random& random) const
    {
        for (;;)
        {
            Point at;
            memcpy(at.data(), Light(static_cast<int>(random() % static_cast<unsigned>(lightCount_))), sizeof at);
            for (float& axis : at) axis += Between(random, -250.0f, 250.0f);
            if (VisibilityAt(at)) return at;
        }
    }

    Point PointInside(Random& random) const
    {
        for (;;)
        {
            const LeafRecord& leaf = leaves_[random() % static_cast<unsigned>(leafCount_)];
            if (leaf.cluster < 0) continue;
            Point at;
            for (size_t axis = 0; axis < 3; axis++) at[axis] = Between(random, leaf.minimum[axis], std::min<float>(leaf.maximum[axis], leaf.minimum[axis] + 600.0f));
            if (VisibilityAt(at)) return at;
        }
    }

private:
    char* Entry(int which) { return file_.data() + 8 + static_cast<size_t>(which) * 16; }
    template <class T> const T* Lump(int which, int& count)
    {
        count = At<int>(Entry(which), 4) / static_cast<int>(sizeof(T));
        return reinterpret_cast<const T*>(file_.data() + At<int>(Entry(which), 0));
    }
    std::vector<char> file_, engineLeaves_;
    const LeafRecord* leaves_ = nullptr;
    const char* lights_ = nullptr;
    int leafCount_ = 0, lightCount_ = 0;
    char world_[0x200] = {};
};

// ---- the entries --------------------------------------------------------------------------------------------------------

constexpr size_t WholeEntry = 0x240;
constexpr size_t RvaLeastBrightness = 0x8B3938;     // console variable
struct alignas(16) Entry
{
    char bytes[WholeEntry];
    bool operator==(const Entry& other) const { return !memcmp(bytes, other.bytes, sizeof bytes); }
};

enum class By { Engine, Walk };
Entry Lit(const Point& at, bool staticProp, By by)
{
    Entry entry;
    memset(entry.bytes, 0, sizeof entry.bytes);
    for (size_t i = 0; i < 18; i++) At<float>(entry.bytes, 0x18 + 4 * i) = 0.01f * static_cast<float>(i);     // the ambient light before it
    const uint8_t* const visible = VisibilityAt(at);
    if (by == By::Engine) Engine<std::remove_pointer_t<lightcache::OrigFn>>(lightcache::RvaFn)(entry.bytes, at.data(), visible, staticProp, false);
    else lightcache::Walk(entry.bytes, at.data(), visible, staticProp, false);
    return entry;
}

void TestEntries(const World& world, Random& random, int count)
{
    int lit = 0, different = 0;
    g_traces = 0;
    for (int i = 0; i < count; i++)
    {
        Point at = i % 4 ? world.PointNearLight(random) : world.PointInside(random);
        if (i % 20 == 0) memcpy(at.data(), world.Light(static_cast<int>(random() % static_cast<unsigned>(world.Lights()))), sizeof at);    // at a light
        if (!VisibilityAt(at)) at = world.PointInside(random);
        const bool staticProp = i % 3 == 0;
        const Entry shipped = Lit(at, staticProp, By::Engine);
        lit += At<int>(shipped.bytes, 0x60) > 0;
        different += !(Lit(at, staticProp, By::Walk) == shipped);
    }
    std::printf("  %d entries, %d with a light in them, %d differ; %d traces\n", count, lit, different, g_traces);
    Check(!different, "every entry is the same");
    Check(lit > count / 20, "entries have lights");
}

double Microseconds()
{
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return static_cast<double>(now.QuadPart) * 1e6 / static_cast<double>(frequency.QuadPart);
}

void Bench(const World& world, Random& random)
{
    std::vector<Point> points;
    for (int i = 0; i < 2000; i++) points.push_back(world.PointNearLight(random));
    const auto time = [&](By by)
    {
        double best = 1e9;
        for (int pass = 0; pass < 5; pass++)
        {
            const double start = Microseconds();
            for (const Point& at : points) Lit(at, false, by);
            best = std::min(best, (Microseconds() - start) / static_cast<double>(points.size()));
        }
        return best;
    };
    const double engine = time(By::Engine), walk = time(By::Walk);
    std::printf("  an entry: engine %.2f us, rewritten walk %.2f\n", engine, walk);
}
}

int main(int argc, char** argv)
{
    SetDllDirectoryW(GameBin);
    g_en = reinterpret_cast<char*>(LoadLibraryW((std::wstring(GameBin) + L"\\engine.dll").c_str()));
    if (!g_en) { std::printf("lightcache: engine.dll not loaded\nFAILED\n"); return 1; }
    Random random(31);
    g_hardware.Set<int(void*)>(0xC0, [](void*) { return 4; });     // lights a model can have
    static const float CubeDirections[6][4] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
    g_studioRender.Set<int(void*)>(0x70, [](void*) { return 6; });
    g_studioRender.Set<const void*(void*)>(0x78, [](void*) -> const void* { return CubeDirections; });
    Poke<void*>(0xDBD200, &g_studioRender.object);
    g_tracer.Set(0x20, &TraceWorld);
    Poke<void*>(0x89AF00, &g_surfaceProperties.object);
    Poke<void*>(0x89AF08, &g_collision.object);
    Poke<void*>(0xDBD180, &g_materials.object);
    Poke<void*>(0xDBD1A0, &g_hardware.object);
    Poke<void*>(0x4F3BD8, &g_tracer.object);
    for (size_t style = 0; style < 128; style++) (&At<int>(g_en, 0x7E3D50))[style] = 264;
    for (const size_t variable : { lightcache::RvaZbufCvar, size_t(0x8B3478) })
        std::printf("  variable %zX: %d\n", variable, At<int>(At<char*>(g_en, variable), 0x58));
    lightcache::g_engine = Image();
    lightcache::g_addLight = reinterpret_cast<lightcache::AddLightFn>(g_en + lightcache::RvaAddLight);
    lightcache::g_inBox = reinterpret_cast<lightcache::InBoxFn>(g_en + lightcache::RvaInBox);

    Check(!lightcache::CheckSite(Image()), "the known build");
    std::vector<std::string> maps = { std::string(MapFolder) + "gm_construct.bsp", std::string(MapFolder) + "gm_flatgrass.bsp" };
    if (argc > 2) maps = { argv[2] };
    for (const std::string& map : maps)
    {
        World world;
        if (!world.Load(map)) { Check(false, "the map is there"); continue; }
        std::printf("%s: %d lights\n", map.c_str(), world.Lights());
        if (argc > 1 && !strcmp(argv[1], "bench")) Bench(world, random);
        else
        {
            TestEntries(world, random, 20000);
            // Weak lights count and turned-off ones too: the limit for brightness is a console variable.
            float& least = At<float>(At<char*>(g_en, RvaLeastBrightness), 0x54);
            const float shipped = std::exchange(least, 0.0f);
            TestEntries(world, random, 4000);
            least = shipped;
        }
    }
    if (g_failures) std::printf("FAILED (%d)\n", g_failures);
    else std::printf("lightcache: PASSED\n");
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_failures ? 1u : 0u);    // the engine was never started: its own clean-up must not run
}
