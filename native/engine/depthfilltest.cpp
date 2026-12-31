// Offline test of depthfill.h with the installed engine.dll, which is mapped but not started.
//
// The engine's function and the rewrite add the same groups of surfaces to the same mesh builder: positions, indices, every
// field of the builder and the running number of corners must come out the same. Surfaces of 0 to 255 corners, with and without
// a list of their own triangles, on displacements, not drawn or not wanted; builders with room and builders without memory,
// whose sizes and steps are 0. Then the patch, and taking it back. "bench" times both.
#include "depthfill.h"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

namespace
{
using lightmarks::At;

const wchar_t* const EnginePath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";

int g_failures;
void Check(bool ok, const char* what)
{
    if (ok) return;
    std::printf("  FAIL: %s\n", what);
    g_failures++;
}

unsigned char* g_image;
using Random = std::mt19937;
int Below(Random& random, int limit) { return static_cast<int>(random() % static_cast<unsigned>(limit)); }

constexpr uint32_t Wanted = 0x2;
constexpr size_t BuilderSize = 0x2C0;

// A map's surfaces and one group of them after the other. `odd`: with everything the engine provides for.
struct Map
{
    static constexpr int VertexCount = 60000, PrimitiveCount = 500, BlockSurfaces = 15;
    std::vector<float> vertices = std::vector<float>(VertexCount * 3);
    std::vector<uint16_t> corners, primitiveIndices;
    std::vector<char> surfaces, surfaceData, primitives;
    std::vector<depthfill::SurfaceBlock> blocks;
    std::vector<int16_t> groups;   // the first block of each
    char world[0x200] = {};

    Map(Random& random, int surfaceCount, int groupCount, bool odd)
        : surfaces(static_cast<size_t>(surfaceCount) * lightmarks::surface::Size), surfaceData(static_cast<size_t>(surfaceCount) * depthfill::SurfaceDataSize),
          primitives(PrimitiveCount * depthfill::primitive::Size)
    {
        for (float& number : vertices) number = static_cast<float>(Below(random, 32768)) - 16384.0f;
        for (int i = 0; i < PrimitiveCount; i++)
        {
            char* const at = primitives.data() + static_cast<size_t>(i) * depthfill::primitive::Size;
            const int count = Below(random, 5) ? 3 * Below(random, 30) : 0;
            At<uint16_t>(at, depthfill::primitive::FirstIndex) = static_cast<uint16_t>(primitiveIndices.size());
            At<uint16_t>(at, depthfill::primitive::IndexCount) = static_cast<uint16_t>(count);
            At<uint16_t>(at, depthfill::primitive::VertexCount) = Below(random, 4) ? uint16_t{ 0 } : uint16_t{ 5 };
            for (int n = 0; n < count; n++) primitiveIndices.push_back(static_cast<uint16_t>(Below(random, 40)));
        }
        for (int i = 0; i < surfaceCount; i++)
        {
            char* const at = surfaces.data() + static_cast<size_t>(i) * lightmarks::surface::Size;
            const int cornerCount = odd && !Below(random, 40) ? Below(random, 256) : odd && !Below(random, 20) ? Below(random, 3) : 3 + Below(random, 6) / 2;
            uint32_t flags = static_cast<uint32_t>(cornerCount) << depthfill::surface::CornerCountShift | Wanted;
            if (odd && !Below(random, 10)) flags &= ~Wanted;
            if (odd && !Below(random, 10)) flags |= depthfill::surface::NotDrawn;
            if (odd && !Below(random, 6)) flags |= depthfill::surface::HasPrimitives;
            if (odd && !Below(random, 6)) flags |= depthfill::surface::OnDisplacement;

            At<uint32_t>(at, lightmarks::surface::Flags) = flags;
            At<int>(at, depthfill::surface::FirstCorner) = static_cast<int>(corners.size());
            At<uint16_t>(surfaceData.data() + static_cast<size_t>(i) * depthfill::SurfaceDataSize, depthfill::SurfaceDataPrimitive) = static_cast<uint16_t>(Below(random, PrimitiveCount));
            const int around = Below(random, VertexCount - 64);
            for (int c = 0; c < (std::max)(cornerCount, 2); c++) corners.push_back(static_cast<uint16_t>(around + Below(random, 64)));
        }
        for (int g = 0; g < groupCount; g++)
        {
            groups.push_back(odd && !Below(random, 12) ? int16_t{ -1 } : static_cast<int16_t>(blocks.size()));
            if (groups.back() < 0) continue;
            for (int left = 1 + Below(random, 40); left > 0; left -= BlockSurfaces)
            {
                depthfill::SurfaceBlock block = {};
                block.count = static_cast<int16_t>((std::min)(left, BlockSurfaces));
                block.next = left > BlockSurfaces ? static_cast<int16_t>(blocks.size() + 1) : int16_t{ -1 };
                for (int i = 0; i < block.count; i++) block.surfaces[i] = surfaces.data() + static_cast<size_t>(Below(random, surfaceCount)) * lightmarks::surface::Size;
                blocks.push_back(block);
            }
        }
        At<float*>(world, depthfill::world::Vertices) = vertices.data();
        At<char*>(world, depthfill::world::SurfaceData) = surfaceData.data();
        At<char*>(world, lightmarks::world::Surfaces) = surfaces.data();
        At<uint16_t*>(world, depthfill::world::Corners) = corners.data();
        At<char*>(world, depthfill::world::Primitives) = primitives.data();
        At<uint16_t*>(world, depthfill::world::PrimitiveIndices) = primitiveIndices.data();
    }
    Map(const Map&) = delete;
    Map& operator=(const Map&) = delete;
    void Use() { At<char*>(reinterpret_cast<char*>(g_image), lightmarks::RvaWorld) = world; }
};

// A mesh builder and the memory it writes to.
struct Mesh
{
    std::vector<char> positions = std::vector<char>(1u << 22);
    std::vector<uint16_t> indices = std::vector<uint16_t>(1u << 20);
    char builder[BuilderSize] = {};
    int corners = 0;

    // `memory`: false as when the renderer has none to give, every size 0.
    void Begin(unsigned seed, bool memory)
    {
        Random random(seed);
        namespace b = depthfill::builder;
        std::fill(positions.begin(), positions.end(), char{ 0 });
        std::fill(indices.begin(), indices.end(), uint16_t{ 0 });
        memset(builder, 0x5A, sizeof builder);
        corners = Below(random, 100);
        At<uint16_t*>(builder, b::Indices) = indices.data();
        At<uint8_t>(builder, b::IndexStep) = memory;
        At<uint16_t>(builder, b::FirstVertex) = static_cast<uint16_t>(Below(random, 65536));
        At<int>(builder, b::IndexAt) = memory ? Below(random, 50) : 0;
        At<int>(builder, b::VertexCount) = corners;
        At<int>(builder, b::MostVertices) = Below(random, 2) ? corners : 2000;
        for (const b::Stream& stream : b::Streams)
        {
            At<int>(builder, stream.size) = !memory ? 0 : stream.size == b::PositionSize ? 12 + 4 * Below(random, 3) : Below(random, 3) * 4;
            At<char*>(builder, stream.pointer) = positions.data();
        }
    }
    bool Same(const Mesh& other) const
    {
        namespace b = depthfill::builder;
        // The memory of the two is in different places.
        char mine[BuilderSize], theirs[BuilderSize];
        memcpy(mine, builder, sizeof mine);
        memcpy(theirs, other.builder, sizeof theirs);
        for (const b::Stream& stream : b::Streams)
        {
            At<ptrdiff_t>(mine, stream.pointer) -= reinterpret_cast<ptrdiff_t>(positions.data());
            At<ptrdiff_t>(theirs, stream.pointer) -= reinterpret_cast<ptrdiff_t>(other.positions.data());
        }
        At<void*>(mine, b::Indices) = At<void*>(theirs, b::Indices) = nullptr;
        return !memcmp(mine, theirs, sizeof mine) && corners == other.corners && positions == other.positions && indices == other.indices;
    }
};

depthfill::AddGroupFn* Shipped() { return reinterpret_cast<depthfill::AddGroupFn*>(g_image + depthfill::AddGroup.rva); }

void Fill(Map& map, Mesh& mesh, depthfill::AddGroupFn* add)
{
    depthfill::SurfaceBlock* const blocks = map.blocks.data();
    for (const int16_t& first : map.groups) add(&blocks, &first, mesh.builder, &mesh.corners, Wanted);
}

void Test()
{
    Random random(21);
    static Mesh shipped, rewritten;
    int corners = 0, indices = 0;
    for (int run = 0; run < 60; run++)
    {
        Map map(random, 3000, 60, run != 0);
        map.Use();
        const unsigned seed = random();
        const bool memory = run % 6 != 5;
        shipped.Begin(seed, memory);
        rewritten.Begin(seed, memory);
        Fill(map, shipped, Shipped());
        Fill(map, rewritten, &depthfill::AddGroupRewritten);
        if (!shipped.Same(rewritten))
        {
            std::printf("  map %d\n", run);
            Check(false, "the mesh is the engine's");
            return;
        }
        corners += At<int>(shipped.builder, depthfill::builder::VertexCount);
        if (memory) indices += At<int>(shipped.builder, depthfill::builder::IndexAt);
    }
    std::printf("  %d corners and %d indices\n", corners, indices);
    Check(corners > 100000 && indices > 100000, "surfaces are added");
}

void TestPatch()
{
    Random random(22);
    Map map(random, 3000, 60, true);
    map.Use();
    static Mesh shipped, patched;
    shipped.Begin(1, true);
    patched.Begin(1, true);
    Fill(map, shipped, Shipped());
    unsigned char* const at = g_image + depthfill::AddGroup.rva;
    const std::vector<unsigned char> code(at, at + depthfill::AddGroup.size);
    Check(!depthfill::Install(g_image), "installed");
    Check(memcmp(code.data(), at, code.size()) != 0, "the function is replaced");
    Fill(map, patched, Shipped());
    Check(shipped.Same(patched), "the rewrite answers in the engine's place");
    Check(!depthfill::Remove(), "removed");
    Check(!memcmp(code.data(), at, code.size()), "the engine's code is back");
    at[0x200] ^= 1;
    Check(depthfill::Install(g_image) != nullptr, "another build is refused");
    at[0x200] ^= 1;
}

void Bench()
{
    Random random(23);
    Map map(random, 9000, 100, false);
    map.Use();
    static Mesh mesh;
    static std::vector<char> other(96u << 20);   // more than the caches hold
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    for (const bool cold : { true, false })
    {
        double medians[2];
        for (const bool ours : { false, true })
        {
            std::vector<double> times;
            for (int run = 0; run < 101; run++)
            {
                mesh.Begin(3, true);
                if (cold)
                    for (size_t i = 0; i < other.size(); i += 64) other[i]++;
                else
                {
                    Fill(map, mesh, Shipped());
                    mesh.Begin(3, true);
                }
                LARGE_INTEGER start, end;
                QueryPerformanceCounter(&start);
                Fill(map, mesh, ours ? &depthfill::AddGroupRewritten : Shipped());
                QueryPerformanceCounter(&end);
                times.push_back(static_cast<double>(end.QuadPart - start.QuadPart) * 1e6 / static_cast<double>(frequency.QuadPart));
            }
            std::nth_element(times.begin(), times.begin() + 50, times.end());
            medians[ours] = times[50];
        }
        std::printf("  %s, %d corners: %.1f us, now %.1f (%.0f%% less)\n", cold ? "caches emptied" : "in the caches",
                    At<int>(mesh.builder, depthfill::builder::VertexCount), medians[0], medians[1], 100.0 * (medians[0] - medians[1]) / medians[0]);
    }
}
}

int main(int argc, char** argv)
{
    // Mapped with its relocations, but without its imports and without running anything of it.
    g_image = reinterpret_cast<unsigned char*>(LoadLibraryExW(EnginePath, nullptr, DONT_RESOLVE_DLL_REFERENCES));
    if (!g_image) { std::printf("depthfill: engine.dll not loaded\nFAILED\n"); return 1; }
    depthfill::g_engine = reinterpret_cast<char*>(g_image);
    DWORD old;
    VirtualProtect(g_image + depthfill::AddGroup.rva, depthfill::AddGroup.size, PAGE_EXECUTE_READWRITE, &old);
    if (argc > 1 && !strcmp(argv[1], "bench")) Bench();
    else
    {
        Test();
        TestPatch();
    }
    if (g_failures) std::printf("FAILED (%d)\n", g_failures);
    else std::printf("depthfill: PASSED\n");
    return g_failures ? 1 : 0;
}
