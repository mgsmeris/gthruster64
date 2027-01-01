// Offline test of shadowcut.h with the installed engine.dll, which is mapped but not started.
//
// The engine's function and the rewrite cut the same shadows against the same made-up displacements: the answers, the decals and every
// fragment (order, corners, numbers) must come out the same. Displacements of power 2 to 4 with vertices taken out, shadows of many
// sizes and directions, with and without planes of their own, near the terrain's border and beside it. Then the same with the decals
// cut ahead by the frame helpers, with a shadow that changes in between, then the patch and taking it back. "bench <core dll>" times
// the first view of a place.
#include "shadowcut.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>

namespace
{
using namespace shadowcut;

const wchar_t* const EnginePath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";
constexpr size_t RvaManagerVirtuals = 0x3D0800, RvaAllocatorImport = 0x398BD0;
constexpr size_t RvaPointCacheReady = 0x6DFA04, RvaClipperReady = 0x81E930;   // the epochs of two function-local statics

// The engine's code reads its thread's epoch of such statics at 20h of the thread's own memory; this program lends it its own.
thread_local volatile char t_epochs[256];

int g_failures;
void Check(bool ok, const char* what)
{
    if (ok) return;
    std::printf("  FAIL: %s\n", what);
    g_failures++;
}

unsigned char* g_image;
using Random = std::mt19937;
float Between(Random& random, float low, float high) { return std::uniform_real_distribution<float>(low, high)(random); }
int Below(Random& random, int limit) { return static_cast<int>(random() % static_cast<unsigned>(limit)); }

// The tables of one power as the engine lays them out.
struct Grid
{
    int power, side;
    std::vector<int16_t> edges, children, corners;
    alignas(8) char memory[0x70] = {};
    struct Node { uint16_t first; uint8_t indexCount, flags; };
    std::vector<Node> nodes;
    std::vector<uint16_t> indices;

    explicit Grid(int p) : power(p), side((1 << p) + 1)
    {
        const size_t numbers = static_cast<size_t>(side) * static_cast<size_t>(side) * 8;
        edges.resize(numbers);
        children.resize(numbers);
        corners.resize(numbers);
        int below[4] = {};
        for (int level = p - 2, size = 1; level >= 0; level--, size = size * 4 + 1) below[level] = size;
        nodes.resize(MostNodes);
        Build(side / 2, side / 2, 0, 0, below);
        At<int16_t*>(memory, grid::EdgeVertices) = edges.data();
        At<int16_t*>(memory, grid::ChildNodes) = children.data();
        At<int16_t*>(memory, grid::CornerVertices) = corners.data();
        At<int16_t>(memory, grid::Root) = At<int16_t>(memory, grid::Root + 2) = static_cast<int16_t>(side / 2);
        At<int>(memory, grid::Side) = side;
        memcpy(memory + grid::NodesBelowChild, below, sizeof below);
    }

private:
    void Build(int x, int y, int node, int level, const int* below)
    {
        static constexpr int Around[8][2] = { { -1, -1 }, { 0, -1 }, { 1, -1 }, { 1, 0 }, { 1, 1 }, { 0, 1 }, { -1, 1 }, { -1, 0 } };
        const int half = side / 2 >> level, quarter = half / 2;
        const size_t at = static_cast<size_t>(y * side + x) * 8;
        size_t corner = 0, edge = 0;
        for (int i = 0; i < 8; i++)
        {
            std::vector<int16_t>& table = i % 2 ? edges : corners;
            size_t& entry = i % 2 ? edge : corner;
            table[at + entry++] = static_cast<int16_t>(x + Around[i][0] * half);
            table[at + entry++] = static_cast<int16_t>(y + Around[i][1] * half);
        }
        Node& n = nodes[static_cast<size_t>(node)];
        n.flags = 1;
        if (level + 1 == power)
        {
            n.first = static_cast<uint16_t>(indices.size());
            n.indexCount = 24;
            for (int i = 0; i < 8; i++)
            {
                const int* const a = Around[i];
                const int* const b = Around[(i + 1) % 8];
                for (const int v : { y * side + x, (y + a[1] * half) * side + x + a[0] * half, (y + b[1] * half) * side + x + b[0] * half }) indices.push_back(static_cast<uint16_t>(v));
            }
            return;
        }
        for (int i = 0, child = node + 1; i < 4; i++, child += below[level])
        {
            const int childX = x + (i & 1 ? quarter : -quarter), childY = y + (i & 2 ? quarter : -quarter);
            children[at + static_cast<size_t>(i) * 2] = static_cast<int16_t>(childX);
            children[at + static_cast<size_t>(i) * 2 + 1] = static_cast<int16_t>(childY);
            Build(childX, childY, child, level + 1, below);
        }
    }
};

struct Displacement
{
    static constexpr int FirstVertex = 7, Step = 48;
    alignas(8) char memory[0x400] = {};
    std::vector<char> vertices;
    std::vector<uint16_t> indices;
    float x, y;

    Displacement(Random& random, const Grid& shape, float left, float top, float size, bool holes) : x(left), y(top)
    {
        const int count = shape.side * shape.side;
        vertices.resize(static_cast<size_t>(count) * Step);
        for (int v = 0; v < count; v++)
        {
            float* const at = reinterpret_cast<float*>(vertices.data() + static_cast<size_t>(v) * Step);
            at[0] = left + size * static_cast<float>(v % shape.side) / static_cast<float>(shape.side - 1);
            at[1] = top + size * static_cast<float>(v / shape.side) / static_cast<float>(shape.side - 1);
            at[2] = Between(random, -20.0f, 20.0f);
            at[3] = Between(random, -0.3f, 0.3f);
            at[4] = Between(random, -0.3f, 0.3f);
            at[5] = 0.95f;
            if (!holes || Below(random, 12)) At<uint32_t>(memory, displacement::ActiveVertices + static_cast<size_t>(v >> 5) * 4) |= 1u << (v & 31);
        }
        for (const uint16_t index : shape.indices) indices.push_back(static_cast<uint16_t>(index + FirstVertex));
        At<int>(memory, displacement::FirstVertex) = FirstVertex;
        At<int>(memory, displacement::PositionStep) = At<int>(memory, displacement::NormalStep) = Step;
        At<char*>(memory, displacement::Positions) = vertices.data();
        At<char*>(memory, displacement::Normals) = vertices.data() + 12;
        At<uint16_t*>(memory, displacement::Indices) = indices.data();
        At<uint8_t>(memory, displacement::IndexStep) = 1;
        At<int>(memory, displacement::Power) = shape.power;
        At<const char*>(memory, displacement::Grid) = shape.memory;
        At<const Grid::Node*>(memory, displacement::NodeTriangles) = shape.nodes.data();
    }
    Displacement(const Displacement&) = delete;
    Displacement& operator=(const Displacement&) = delete;
};

// A place: displacements, shadows over them, and the shadow manager that lists the decals.
struct Place
{
    std::vector<std::unique_ptr<Displacement>> displacements;
    std::vector<char> shadows, decals, entries, surfaces;
    std::vector<uint16_t> queue;
    std::vector<size_t> displacementOf;   // by decal
    alignas(8) char memory[0x200] = {};
    void* self = memory;
    bool begun = false;

    Place(Random& random, const Grid* const (&shapes)[3], int shadowCount, int decalCount, int listCount, bool odd)
        : shadows(static_cast<size_t>(shadowCount) * manager::ShadowSize), decals(static_cast<size_t>(decalCount) * decal::Size),
          entries(static_cast<size_t>(decalCount) * manager::EntrySize), surfaces(static_cast<size_t>(decalCount) * 0x40), queue(static_cast<size_t>(listCount) + 1, NoHandle)
    {
        constexpr float Size = 512.0f;
        for (int i = 0; i < 24; i++)
            displacements.push_back(std::make_unique<Displacement>(random, *shapes[odd ? Below(random, 3) : 2], Size * static_cast<float>(i % 6), Size * static_cast<float>(i / 6), Size, odd));
        for (int i = 0; i < shadowCount; i++) Project(random, i, odd);
        for (int i = 0; i < decalCount; i++)
        {
            char* const entry = entries.data() + static_cast<size_t>(i) * manager::EntrySize;
            const int shadow = Below(random, shadowCount);
            displacementOf.push_back(odd && !Below(random, 5) ? static_cast<size_t>(Below(random, 24)) : Under(shadow));
            At<uint16_t>(decals.data() + static_cast<size_t>(i) * decal::Size, decal::Shadow) = static_cast<uint16_t>(shadow);
            char* const surface = surfaces.data() + static_cast<size_t>(i) * 0x40;
            At<char*>(surface, manager::SurfaceDisplacement) = displacements[displacementOf.back()]->memory;
            At<char*>(entry, manager::EntrySurface) = surface;
            At<uint16_t>(entry, manager::EntryShadow) = static_cast<uint16_t>(shadow);
            At<uint16_t>(entry, manager::EntryDisplacementDecal) = static_cast<uint16_t>(i);
            uint16_t& list = queue[static_cast<size_t>(i % listCount) + 1];
            At<uint16_t>(entry, manager::EntryNext) = list;
            list = static_cast<uint16_t>(i);
        }
        At<unsigned char*>(memory, 0) = g_image + RvaManagerVirtuals;
        At<char*>(memory, manager::Shadows) = shadows.data();
        At<char*>(memory, manager::ListEntries) = entries.data();
        At<uint16_t*>(memory, manager::Queue) = queue.data();
        At<int>(memory, manager::QueueCount) = static_cast<int>(queue.size());
    }
    Place(const Place&) = delete;
    Place& operator=(const Place&) = delete;

    // A shadow cast about straight down onto some place of the terrain.
    void Project(Random& random, int number, bool odd)
    {
        char* const shadow = shadows.data() + static_cast<size_t>(number) * manager::ShadowSize;
        const float size = Between(random, 60.0f, odd ? 900.0f : 260.0f), turn = Between(random, 0.0f, 6.28f), slope = Between(random, 0.0f, 0.6f);
        const float centre[3] = { Between(random, 0.0f, 3072.0f), Between(random, 0.0f, 2048.0f), Between(random, odd ? -10.0f : 20.0f, 60.0f) };
        const float rows[3][3] = { { std::cos(turn) / size, std::sin(turn) / size, slope / size }, { -std::sin(turn) / size, std::cos(turn) / size, slope / size }, { slope, 0.0f, -1.0f } };
        for (int row = 0; row < 3; row++)
        {
            float* const out = reinterpret_cast<float*>(shadow) + row * 4;
            std::copy(rows[row], rows[row] + 3, out);
            out[3] = (row < 2 ? 0.5f : 0.0f) - (rows[row][0] * centre[0] + rows[row][1] * centre[1] + rows[row][2] * centre[2]);
        }
        At<float>(shadow, 0x44) = odd ? Between(random, 10.0f, 150.0f) : 200.0f;
        At<float>(shadow, 0x50) = centre[0];
        At<float>(shadow, 0x54) = centre[1];
        const int planes = odd ? Below(random, 5) : 0;
        At<uint16_t>(shadow, ShadowNumbers::PlaneCountAt) = static_cast<uint16_t>(planes);
        for (int i = 0; i < planes; i++)
        {
            float* const normal = &At<float>(shadow, ShadowNumbers::NormalsAt + static_cast<size_t>(i) * 12);
            const float angle = Between(random, 0.0f, 6.28f);
            normal[0] = Below(random, 8) ? std::cos(angle) : 0.0f;
            normal[1] = Below(random, 8) ? std::sin(angle) : 1.0f;
            normal[2] = 0.0f;
            At<float>(shadow, ShadowNumbers::DistancesAt + static_cast<size_t>(i) * 4) = normal[0] * centre[0] + normal[1] * centre[1] + Between(random, -100.0f, 300.0f);
        }
    }
    size_t Under(int shadow) const
    {
        const char* const at = shadows.data() + static_cast<size_t>(shadow) * manager::ShadowSize;
        return static_cast<size_t>(At<float>(at, 0x50) / 512.0f) + 6 * static_cast<size_t>(At<float>(at, 0x54) / 512.0f);
    }
    char* DecalAt(size_t i) { return decals.data() + i * decal::Size; }
    size_t DecalCount() const { return decals.size() / decal::Size; }

    // The decals as the engine makes them, no fragment in use.
    void Begin()
    {
        GiveBack();
        At<char*>(g_image, RvaDecals) = decals.data();
        At<void*>(g_image, RvaShadowManager) = self;
        for (size_t i = 0; i < DecalCount(); i++)
        {
            char* const d = DecalAt(i);
            memset(d, 0, decal::NodesSize);
            At<uint8_t>(d, decal::Flags) = decal::OfShadow;
            At<uint32_t>(d, decal::VertexCount) = 0;
            At<uint16_t>(d, decal::FirstFragment) = NoHandle;
        }
        begun = true;
        // The engine's pool: a list in an array, which stays as large as it is.
        unsigned char* const at = g_image + RvaFragmentPool;
        void* const allocated = At<void*>(at, 0);
        const int room = At<int>(at, 8);
        memset(at, 0, 0x28);
        At<void*>(at, 0) = At<void*>(at, 0x20) = allocated;
        At<int>(at, 8) = room;
        for (const size_t handle : { 0x10, 0x12, 0x14, 0x1A }) At<uint16_t>(at, handle) = NoHandle;
    }
    ~Place() { GiveBack(); }

    void GiveBack()
    {
        if (!begun) return;
        for (size_t i = 0; i < DecalCount(); i++)
            for (uint16_t f = At<uint16_t>(DecalAt(i), decal::FirstFragment); f != NoHandle;)
            {
                char* const record = FragmentAt(f);
                std::free(At<void*>(record, fragment::Vertices));
                f = At<uint16_t>(record, fragment::Next);
            }
        begun = false;
    }
    static char* FragmentAt(uint16_t number) { return At<char*>(g_image, RvaFragmentPool) + static_cast<size_t>(number) * fragment::Size; }
};

// Everything the cuts left behind.
struct Left
{
    std::vector<int> answers;
    std::vector<char> decals, fragments, pool;
    std::vector<uint16_t> links;
    bool operator==(const Left&) const = default;
};

Left Ask(Place& place, CutDecalFn* cut)
{
    Left left;
    const uint16_t* const queue = place.queue.data();
    for (size_t list = 0; list < place.queue.size(); list++)
        for (uint16_t at = queue[list]; at != NoHandle; at = At<uint16_t>(place.entries.data() + static_cast<size_t>(at) * manager::EntrySize, manager::EntryNext))
        {
            int vertices = -1, indices = -1;
            left.answers.push_back(cut(place.displacements[place.displacementOf[at]]->memory, at, &vertices, &indices));
            left.answers.push_back(vertices);
            left.answers.push_back(indices);
        }
    left.decals = place.decals;
    left.pool.assign(g_image + RvaFragmentPool + 0x10, g_image + RvaFragmentPool + 0x1C);
    for (size_t i = 0; i < place.DecalCount(); i++)
        for (uint16_t at = At<uint16_t>(place.DecalAt(i), decal::FirstFragment); at != NoHandle; at = At<uint16_t>(Place::FragmentAt(at), fragment::Next))
        {
            const char* const record = Place::FragmentAt(at);
            left.links.insert(left.links.end(), { at, At<uint16_t>(record, fragment::Previous), At<uint16_t>(record, fragment::Next) });
            const int corners = At<int>(record, 0);
            const char* const numbers = At<const char*>(record, fragment::Vertices);
            left.fragments.insert(left.fragments.end(), record, record + 4);
            left.fragments.insert(left.fragments.end(), numbers, numbers + static_cast<size_t>(corners) * sizeof(FragmentVertex));
        }
    return left;
}

// The engine's own count of them goes back to 0 with every new one.
int FragmentCount(const Place& place)
{
    int count = 0;
    for (size_t i = 0; i < place.DecalCount(); i++)
    {
        const char* const d = place.decals.data() + i * decal::Size;
        count += (At<uint16_t>(d, decal::VertexCount) - At<uint16_t>(d, decal::TriangleCount)) / 2;
    }
    return count;
}

CutDecalFn* Shipped() { return reinterpret_cast<CutDecalFn*>(g_image + CutDecalSite.rva); }

const G64Core* LoadCore(const char* path)
{
    const HMODULE dll = LoadLibraryA(path);
    const auto get = dll ? reinterpret_cast<G64CoreGetFn>(GetProcAddress(dll, "G64CoreGet")) : nullptr;
    const G64Core* const core = get ? get() : nullptr;
    if (!G64HasTeam(core)) return nullptr;
    core->SetGameThread(GetCurrentThreadId());
    core->TeamThreads();
    Sleep(200);   // the helpers start
    return core;
}

void Test(const Grid* const (&shapes)[3], const G64Core* core)
{
    Random random(85);
    size_t fragments = 0, untouched = 0, asked = 0;
    for (int run = 0; run < 40; run++)
    {
        Place place(random, shapes, 60, 400, 9, run != 0);
        place.Begin();
        const Left shipped = Ask(place, Shipped());
        for (size_t i = 0; i < shipped.answers.size(); i += 3) untouched += !shipped.answers[i];
        asked += shipped.answers.size() / 3;
        fragments += static_cast<size_t>(FragmentCount(place));

        Check(!Install(g_image, core), "installed");
        place.Begin();
        Check(Ask(place, Shipped()) == shipped, "decals cut one by one are the engine's");
        Check(g_report.alone == shipped.answers.size() / 3 && !g_report.left && !g_report.shared, "none was left to the engine's code");
        g_report = {};

        place.Begin();
        CutAhead(place.memory);
        Check(Ask(place, Shipped()) == shipped, "decals cut ahead are the engine's");
        Check(!core || g_report.shared == shipped.answers.size() / 3, "all were cut ahead");
        g_report = {};

        // One shadow moves after the cut ahead.
        place.Begin();
        CutAhead(place.memory);
        place.Project(random, 3, true);
        const Left moved = Ask(place, Shipped());
        Check(!Remove(), "removed");
        g_report = {};
        place.Begin();
        Check(Ask(place, Shipped()) == moved, "a shadow that changed is cut again");
        if (g_failures) { std::printf("  place %d\n", run); return; }
    }
    std::printf("  %zu decals, %zu touch nothing, %zu fragments\n", asked, untouched, fragments);
    Check(fragments > 100000 && untouched > 500, "the places have both");
}

void TestPatch()
{
    const std::vector<unsigned char> code(g_image + 0xD0000, g_image + 0x160000);
    Check(!Install(g_image, nullptr), "installed");
    Check(memcmp(code.data(), g_image + 0xD0000, code.size()) != 0, "the code is patched");
    Check(!Remove(), "removed");
    Check(!memcmp(code.data(), g_image + 0xD0000, code.size()), "the engine's code is back");
    DWORD old;
    VirtualProtect(g_image + 0x145A00, 1, PAGE_EXECUTE_READWRITE, &old);
    g_image[0x145A00] ^= 1;
    Check(Install(g_image, nullptr) != nullptr, "another build is refused");
    g_image[0x145A00] ^= 1;
    Check(!memcmp(code.data(), g_image + 0xD0000, code.size()), "a refused build is not touched");
}

double Ms(int64_t ticks)
{
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return static_cast<double>(ticks) * 1e3 / static_cast<double>(frequency.QuadPart);
}

// 190 decals that are cut in one frame: with the caches emptied, as in the first view of a place, and with them warm.
void Bench(const Grid* const (&shapes)[3], const G64Core* core)
{
    Random random(13);
    Place place(random, shapes, 190, 190, 12, false);
    static std::vector<char> other(96u << 20);   // more than the caches hold
    enum Way { Engine, Alone, Shared };
    for (const bool cold : { true, false })
    for (const Way way : { Engine, Alone, Shared })
    {
        if (way == Shared && !core) continue;
        if (way != Engine) Install(g_image, core);
        std::vector<double> times, ahead;
        for (int run = 0; run < 41; run++)
        {
            place.Begin();
            if (cold)
                for (size_t i = 0; i < other.size(); i += 64) other[i]++;
            if (core) core->TeamFrameBegin();
            if (core && way == Shared)   // an earlier loop of the frame, as the helpers are awake then
                G64ShareLoop(core, 64u, 1u, 4, -1, [](uint32_t, uint32_t, int) { for (int i = 0; i < 200; i++) _mm_pause(); });
            LARGE_INTEGER start, cut, end;
            QueryPerformanceCounter(&start);
            if (way == Shared) CutAhead(place.memory);
            QueryPerformanceCounter(&cut);
            for (size_t i = 0; i < place.DecalCount(); i++)
            {
                const uint16_t number = static_cast<uint16_t>(i);
                int vertices, indices;
                if (way != Shared) Shipped()(place.displacements[place.displacementOf[i]]->memory, number, &vertices, &indices);
            }
            if (way == Shared)
                for (const uint16_t first : place.queue)
                    for (uint16_t at = first; at != NoHandle; at = At<uint16_t>(place.entries.data() + static_cast<size_t>(at) * manager::EntrySize, manager::EntryNext))
                    {
                        int vertices, indices;
                        Shipped()(place.displacements[place.displacementOf[at]]->memory, at, &vertices, &indices);
                    }
            QueryPerformanceCounter(&end);
            if (core) core->TeamFrameEnd();
            times.push_back(Ms(end.QuadPart - start.QuadPart));
            ahead.push_back(Ms(cut.QuadPart - start.QuadPart));
        }
        std::nth_element(times.begin(), times.begin() + 20, times.end());
        std::nth_element(ahead.begin(), ahead.begin() + 20, ahead.end());
        std::printf("  %s, %s: %.2f ms for %d fragments", cold ? "caches emptied" : "warm", way == Engine ? "the engine" : way == Alone ? "rewritten, alone" : "rewritten, shared", times[20], FragmentCount(place));
        if (way == Shared) std::printf(" (%.2f cutting, the rest handing over)", ahead[20]);
        std::printf("\n");
        if (way != Engine) Remove();
    }
}

// tier0's allocator, an import that is not connected here.
struct Allocator
{
    static void* Allocate(void*, size_t bytes) { return std::malloc(bytes); }
    static void* Reallocate(void*, void* block, size_t bytes) { return std::realloc(block, bytes); }
    static void Free(void*, void* block) { std::free(block); }
    void* virtuals[8] = {};
    void* self = virtuals;
    void* import = &self;
    Allocator()
    {
        virtuals[1] = reinterpret_cast<void*>(&Allocate);
        virtuals[3] = reinterpret_cast<void*>(&Reallocate);
        virtuals[5] = reinterpret_cast<void*>(&Free);
    }
};

void Connect()
{
    static Allocator allocator;
    const void* const import = &allocator.import;
    enginepatch::WriteCode(g_image + RvaAllocatorImport, &import, sizeof import);
    // The engine's function-local statics count as made.
    At<int>(g_image, RvaPointCacheReady) = At<int>(g_image, RvaClipperReady) = INT_MIN;
    t_epochs[0] = 1;
}
}

int main(int argc, char** argv)
{
    // Mapped with its relocations, but without its imports and without running anything of it.
    g_image = reinterpret_cast<unsigned char*>(LoadLibraryExW(EnginePath, nullptr, DONT_RESOLVE_DLL_REFERENCES));
    if (!g_image) { std::printf("shadowcut: engine.dll not loaded\nFAILED\n"); return 1; }
    Connect();
    const bool bench = argc > 1 && !strcmp(argv[1], "bench");
    const char* const corePath = argc > 1 ? argv[argc - 1] : nullptr;
    const G64Core* const core = corePath && !(bench && argc == 2) ? LoadCore(corePath) : nullptr;
    std::printf("  %s\n", core ? "with the frame helpers" : "no core dll given: nothing is shared");
    const Grid power2(2), power3(3), power4(4);
    const Grid* const shapes[3] = { &power2, &power3, &power4 };
    if (bench) Bench(shapes, core);
    else
    {
        Test(shapes, core);
        TestPatch();
    }
    if (g_failures) std::printf("FAILED (%d)\n", g_failures);
    else std::printf("shadowcut: PASSED\n");
    std::fflush(stdout);
    ExitProcess(g_failures ? 1u : 0u);   // the frame helpers still run
}
