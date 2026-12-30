// Offline test of lightmarks.h with the installed engine.dll, which is mapped but not started, and the real trees of the game's
// own maps, laid out in memory as Map_LoadModel leaves them.
//
// The engine's R_PushDlights and the same function with the walk replaced run from the same state: light bits, light frames and
// flags of every surface must come out the same, also from one frame to the next, with NaNs, lights exactly on planes, reaches
// from nothing to everything, and leaves with displacements. The numbers of newly marked surfaces must be the same too.
// The world is published as the game leaves it, without a count of the leaves' displacement list.
// Then: a light in every displacement, maps the copy has to refuse, a new map in the memory of the old one, a copy that has
// gone stale, and the patches.
// "bench" also times both.
#include "lightmarks.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <random>
#include <string>

namespace
{
using lightmarks::At;

const wchar_t* const EnginePath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";
const char* const MapFolder = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\maps\\";

int g_failures;
void Check(bool ok, const char* what)
{
    if (ok) return;
    std::printf("  FAIL: %s\n", what);
    g_failures++;
}

unsigned char* g_image;
char* g_en;

// Globals R_PushDlights reads: r_dynamic's value, the lights that changed in this frame (none), the lights.
constexpr size_t RvaDynamicLights = 0x652F00, RvaChangedLights = 0x7DFF84, RvaLights = 0x6DB2A0;

template <class T> void Poke(size_t rva, const T& value)
{
    DWORD old;
    VirtualProtect(g_image + rva, sizeof value, PAGE_READWRITE, &old);
    memcpy(g_image + rva, &value, sizeof value);
}

struct DynamicLight
{
    int flags;
    float origin[3];
    float radius;
    int color;
    double die;
    char rest[0x28];
};
static_assert(sizeof(DynamicLight) == 0x48);
constexpr int LightCount = 32;
constexpr int NoWorldLight = 1;   // flag: the light leaves the world alone

// ---- the map ----------------------------------------------------------------------------------------------------

namespace bsp
{
enum Lump { Planes = 1, Vertices = 3, Nodes = 5, Texinfos = 6, Faces = 7, Leaves = 10, Edges = 12, SurfaceEdges = 13, LeafFaces = 16, HdrFaces = 58 };
struct PlaneRecord { float normal[3], distance; int type; };
struct NodeRecord { int plane, children[2]; int16_t minimum[3], maximum[3]; uint16_t firstFace, faceCount; int16_t area, padding; };
struct LeafRecord { int contents; int16_t cluster, area, minimum[3], maximum[3]; uint16_t firstFace, faceCount, firstBrush, brushCount; int16_t water, padding; };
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
    int originalFace;
    uint16_t primitiveCount, firstPrimitive;
    uint32_t smoothingGroups;
};
struct TexinfoRecord { float texture[2][4], lightmap[2][4]; int flags, texdata; };
static_assert(sizeof(PlaneRecord) == 20 && sizeof(NodeRecord) == 32 && sizeof(LeafRecord) == 32 && sizeof(FaceRecord) == 56 && sizeof(TexinfoRecord) == 72);
}

// The parts of a CDispInfo that WalkLeaf asks for. The functions in the vtable are the engine's.
struct Displacement
{
    const char* vtable;
    char unused[8];
    float minimum[3], maximum[3];
    char between[0x1F0 - 0x28];
    char* surface;
    char rest[0x308 - 0x1F8];
};
static_assert(sizeof(Displacement) == lightmarks::displacement::Size && offsetof(Displacement, surface) == lightmarks::displacement::Surface);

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
        AddSurfaces();
        AddTree();
        AddDisplacements();
        Publish();
        return true;
    }

    char* Data() { return world_; }
    char* Root() { return nodes_.data(); }
    int Surfaces() const { return surfaceCount_; }
    int Leaves() const { return static_cast<int>(leaves_.size() / lightmarks::leaf::Size); }
    int DisplacedLeaves() const { return displacedLeaves_; }
    std::vector<Displacement>& Displacements() { return displacements_; }
    std::vector<uint16_t>& LeafDisplacements() { return leafDisplacements_; }
    bsp::PlaneRecord& PlaneAt(int i) { return planes_[static_cast<size_t>(i)]; }
    int Planes() const { return static_cast<int>(planes_.size()); }
    char* Surface(int i) { return surfaces_.data() + static_cast<size_t>(i) * lightmarks::surface::Size; }
    char* Node(int i) { return nodes_.data() + static_cast<size_t>(i) * lightmarks::node::Size; }
    char* Leaf(int i) { return leaves_.data() + static_cast<size_t>(i) * lightmarks::leaf::Size; }
    const bsp::LeafRecord& LeafBounds(int i) const { return leafRecords_[i]; }

    // Everything the marks change.
    struct State
    {
        std::vector<char> surfaces, lighting;
        bool operator==(const State&) const = default;
    };
    State Save() const { return { surfaces_, lighting_ }; }
    void Restore(const State& state)   // in place: the engine holds the addresses
    {
        std::copy(state.surfaces.begin(), state.surfaces.end(), surfaces_.begin());
        std::copy(state.lighting.begin(), state.lighting.end(), lighting_.begin());
    }

private:
    template <class T> const T* Lump(int which, int& count) const
    {
        constexpr size_t Directory = 8, Entry = 16;
        const char* const entry = file_.data() + Directory + static_cast<size_t>(which) * Entry;
        count = At<int>(entry, 4) / static_cast<int>(sizeof(T));
        return reinterpret_cast<const T*>(file_.data() + At<int>(entry, 0));
    }

    void AddSurfaces()
    {
        namespace lm = lightmarks;
        int planeCount, count;
        const auto planes = Lump<bsp::PlaneRecord>(bsp::Planes, planeCount);
        planes_.assign(planes, planes + planeCount);
        const auto texinfos = Lump<bsp::TexinfoRecord>(bsp::Texinfos, texinfoCount_);
        texinfos_.resize(static_cast<size_t>(texinfoCount_) * lm::texinfo::Size);
        for (int i = 0; i < texinfoCount_; i++)
        {
            char* const to = texinfos_.data() + static_cast<size_t>(i) * lm::texinfo::Size;
            const auto& vector = texinfos[i].lightmap;
            memcpy(to, texinfos[i].texture, sizeof texinfos[i].texture);
            memcpy(to + lm::texinfo::LightmapVectors, vector, sizeof vector);
            At<float>(to, lm::texinfo::LuxelsPerUnit) = std::sqrt(vector[0][0] * vector[0][0] + vector[0][1] * vector[0][1] + vector[0][2] * vector[0][2]);
        }
        faces_ = Lump<bsp::FaceRecord>(bsp::HdrFaces, surfaceCount_);
        if (!surfaceCount_) faces_ = Lump<bsp::FaceRecord>(bsp::Faces, surfaceCount_);
        surfaces_.resize(static_cast<size_t>(surfaceCount_) * lm::surface::Size);
        lighting_.resize(static_cast<size_t>(surfaceCount_) * lm::lighting::Size);
        for (int i = 0; i < surfaceCount_; i++)
        {
            char* const surface = Surface(i);
            At<uint32_t>(surface, lm::surface::Flags) = faces_[i].onNode ? lm::surface::OnNode : 0;
            At<const void*>(surface, lm::surface::Plane) = &planes_[faces_[i].plane];
            At<uint16_t>(surface, lm::surface::Texinfo) = static_cast<uint16_t>(faces_[i].texinfo * 2);
            char* const record = lighting_.data() + static_cast<size_t>(i) * lm::lighting::Size;
            for (size_t axis = 0; axis < 2; axis++)
            {
                At<int16_t>(record, lm::lighting::Minimum + 2 * axis) = static_cast<int16_t>(faces_[i].lightmapMinimum[axis]);
                At<int16_t>(record, lm::lighting::Extent + 2 * axis) = static_cast<int16_t>(faces_[i].lightmapSize[axis]);
            }
        }
        const auto listed = Lump<uint16_t>(bsp::LeafFaces, count);
        for (int i = 0; i < count; i++) markSurfaces_.push_back(Surface(listed[i]));
    }

    void AddTree()
    {
        namespace lm = lightmarks;
        const auto nodes = Lump<bsp::NodeRecord>(bsp::Nodes, nodeCount_);
        leafRecords_ = Lump<bsp::LeafRecord>(bsp::Leaves, leafCount_);
        nodes_.resize(static_cast<size_t>(nodeCount_) * lm::node::Size);
        leaves_.resize(static_cast<size_t>(leafCount_) * lm::leaf::Size);
        const auto child = [&](int index) { return index >= 0 ? Node(index) : Leaf(~index); };
        for (int i = 0; i < nodeCount_; i++)
        {
            char* const node = Node(i);
            At<int>(node, lm::node::Contents) = -1;
            At<const void*>(node, lm::node::Plane) = &planes_[static_cast<size_t>(nodes[i].plane)];
            At<char*>(node, lm::node::Front) = child(nodes[i].children[0]);
            At<char*>(node, lm::node::Back) = child(nodes[i].children[1]);
            At<uint16_t>(node, lm::node::FirstSurface) = nodes[i].firstFace;
            At<uint16_t>(node, lm::node::SurfaceCount) = nodes[i].faceCount;
        }
        for (int i = 0; i < leafCount_; i++)
        {
            char* const leaf = Leaf(i);
            At<int>(leaf, lm::node::Contents) = leafRecords_[i].contents & 0x7FFFFFFF;
            At<uint16_t>(leaf, lm::leaf::FirstMark) = leafRecords_[i].firstFace;
            At<uint16_t>(leaf, lm::leaf::MarkCount) = leafRecords_[i].faceCount;
        }
    }

    // The map's displacements in the leaves their base touches; the engine takes the bent surface, the test the flat one and some room.
    void AddDisplacements()
    {
        namespace lm = lightmarks;
        int count;
        const auto vertices = Lump<float[3]>(bsp::Vertices, count);
        const auto edges = Lump<uint16_t[2]>(bsp::Edges, count);
        const auto surfaceEdges = Lump<int>(bsp::SurfaceEdges, count);
        constexpr float Room = 64.0f;
        for (int i = 0; i < surfaceCount_; i++)
        {
            if (faces_[i].displacement < 0) continue;
            Displacement added = { g_en + lm::RvaDisplacementVtable, {}, { 1e9f, 1e9f, 1e9f }, { -1e9f, -1e9f, -1e9f }, {}, Surface(i), {} };
            for (int e = 0; e < faces_[i].edgeCount; e++)
            {
                const int edge = surfaceEdges[faces_[i].firstEdge + e];
                const float* const point = vertices[edge >= 0 ? edges[edge][0] : edges[-edge][1]];
                for (int axis = 0; axis < 3; axis++)
                {
                    added.minimum[axis] = std::min(added.minimum[axis], point[axis] - Room);
                    added.maximum[axis] = std::max(added.maximum[axis], point[axis] + Room);
                }
            }
            displacements_.push_back(added);
        }
        for (Displacement& d : displacements_) At<Displacement*>(d.surface, lm::surface::Displacement) = &d;
        for (int i = 0; i < leafCount_; i++)
        {
            const size_t first = leafDisplacements_.size();
            for (size_t d = 0; d < displacements_.size(); d++)
            {
                bool apart = false;
                for (int axis = 0; axis < 3; axis++)
                    apart |= displacements_[d].maximum[axis] < leafRecords_[i].minimum[axis] || displacements_[d].minimum[axis] > leafRecords_[i].maximum[axis];
                if (!apart) leafDisplacements_.push_back(static_cast<uint16_t>(d));
            }
            At<uint16_t>(Leaf(i), lm::leaf::FirstReference) = static_cast<uint16_t>(first);
            At<uint16_t>(Leaf(i), lm::leaf::ReferenceCount) = static_cast<uint16_t>(leafDisplacements_.size() - first);
            displacedLeaves_ += leafDisplacements_.size() > first;
        }
        displacementList_[1] = displacements_.data();
    }

    void Publish()
    {
        namespace w = lightmarks::world;
        At<int>(world_, w::LeafCount) = leafCount_;
        At<char*>(world_, w::Leaves) = leaves_.data();
        At<int>(world_, w::NodeCount) = nodeCount_;
        At<char*>(world_, w::Nodes) = nodes_.data();
        At<int>(world_, w::TexinfoCount) = texinfoCount_;
        At<char*>(world_, w::Texinfos) = texinfos_.data();
        At<int>(world_, w::SurfaceCount) = surfaceCount_;
        At<char*>(world_, w::Surfaces) = surfaces_.data();
        At<char*>(world_, w::Lighting) = lighting_.data();
        At<int>(world_, w::MarkCount) = static_cast<int>(markSurfaces_.size());
        At<char**>(world_, w::MarkSurfaces) = markSurfaces_.data();
        At<int>(world_, w::DisplacementCount) = static_cast<int>(displacements_.size());
        At<void**>(world_, w::DisplacementList) = displacementList_;
        At<uint16_t*>(world_, w::References) = leafDisplacements_.data();   // the count beside it stays 0, as the engine leaves it
    }

    std::vector<char> file_, texinfos_, surfaces_, lighting_, nodes_, leaves_;
    std::vector<bsp::PlaneRecord> planes_;
    std::vector<char*> markSurfaces_;
    std::vector<Displacement> displacements_;
    std::vector<uint16_t> leafDisplacements_;
    const bsp::FaceRecord* faces_ = nullptr;
    const bsp::LeafRecord* leafRecords_ = nullptr;
    int texinfoCount_ = 0, surfaceCount_ = 0, nodeCount_ = 0, leafCount_ = 0, displacedLeaves_ = 0;
    void* displacementList_[2] = {};
    char world_[0x200] = {};
};

// ---- lights -----------------------------------------------------------------------------------------------------

using Random = std::mt19937;
float Between(Random& random, float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; }

DynamicLight LightInMap(World& world, Random& random, float radius)
{
    constexpr int Solid = 1;
    int leaf;
    do leaf = static_cast<int>(random() % static_cast<unsigned>(world.Leaves()));
    while (world.LeafBounds(leaf).contents & Solid);
    DynamicLight light = {};
    for (int axis = 0; axis < 3; axis++)
        light.origin[axis] = Between(random, world.LeafBounds(leaf).minimum[axis], world.LeafBounds(leaf).maximum[axis]);
    light.radius = radius;
    light.die = 1.0;
    return light;
}

// Lights as Lua can make them, the odd ones included.
DynamicLight AnyLight(World& world, Random& random)
{
    constexpr float NaN = std::numeric_limits<float>::quiet_NaN(), Infinite = std::numeric_limits<float>::infinity();
    constexpr float Radii[] = { 1e-20f, 1.0f, 15.0f, 64.0f, 200.0f, 400.0f, 800.0f, 3000.0f, 1e6f, 1e19f, 1e30f, Infinite, NaN };
    DynamicLight light = LightInMap(world, random, random() % 3 ? Between(random, 50.0f, 900.0f) : Radii[random() % std::size(Radii)]);
    switch (random() % 16)
    {
    case 0: light.origin[random() % 3] = NaN; break;
    case 1: light.origin[random() % 3] = random() % 2 ? Infinite : -Infinite; break;
    case 2: light.radius = 0.0f; break;
    case 3: light.die = -1.0; break;
    case 4: light.flags = NoWorldLight; break;
    case 5: case 6:   // exactly on a plane along an axis, or exactly as far from it as the light reaches
        for (int tries = 0; tries < 100; tries++)
        {
            const bsp::PlaneRecord& plane = world.PlaneAt(static_cast<int>(random() % static_cast<unsigned>(world.Planes())));
            if (plane.type > 2) continue;
            light.origin[plane.type] = plane.distance * plane.normal[plane.type];
            if (random() % 2) { light.radius = 256.0f; light.origin[plane.type] += random() % 2 ? 256.0f : -256.0f; }
            break;
        }
        break;
    default: break;
    }
    return light;
}

void SetFrame(int frame) { At<int>(g_en, lightmarks::RvaFrame) = frame; }
DynamicLight* Lights() { return reinterpret_cast<DynamicLight*>(g_en + RvaLights); }
void PushLights() { reinterpret_cast<void (*)()>(g_image + lightmarks::PushLights.rva)(); }

// The engine's function with and without the replaced walk; the patches must be out when it is called.
void PushRewritten()
{
    const char* const why = lightmarks::Install(g_image);
    Check(!why, why ? why : "");
    // No walk is compared: the engine's walk would hide what ours leaves out.
    lightmarks::TakeWorld(At<char*>(g_en, lightmarks::RvaWorld));
    lightmarks::g_firstChecks = 0;
    lightmarks::g_untilCheck = std::numeric_limits<uint32_t>::max();
    PushLights();
    Check(!lightmarks::Remove(), "the patches come out");
}

// ---- the tests --------------------------------------------------------------------------------------------------

template <int Axes>
void TestTouches(const enginepatch::FunctionSite& site, const char* what)
{
    const auto shipped = reinterpret_cast<bool (*)(const float*, const float*, const float*, float)>(g_image + site.rva);
    Random random(5);
    const float odd[] = { 0.0f, -0.0f, 1.0f, -1.0f, 1e20f, -1e20f, std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(),
                          std::numeric_limits<float>::quiet_NaN() };
    const auto any = [&] { return random() % 8 ? Between(random, -40.0f, 40.0f) : odd[random() % std::size(odd)]; };
    int differences = 0;
    for (int i = 0; i < 4000000; i++)
    {
        float minimum[Axes], maximum[Axes], centre[Axes];
        for (int axis = 0; axis < Axes; axis++)
        {
            minimum[axis] = any();
            maximum[axis] = random() % 8 ? minimum[axis] + Between(random, 0.0f, 20.0f) : any();
            centre[axis] = any();
        }
        const float radius = any();
        differences += shipped(minimum, maximum, centre, radius) != lightmarks::Touches(minimum, maximum, centre, radius);
    }
    Check(!differences, what);
}

// Whole frames, one after the other, both versions from the same state each time.
void TestFrames(World& world, int frames)
{
    Random random(11);
    int differences = 0;
    uint64_t marked = 0;
    lightmarks::g_report = {};
    for (int frame = 1; frame <= frames; frame++)
    {
        SetFrame(random() % 4 ? frame : frame - 1);   // the frame number starts anew with a map, so old marks can be of the same frame
        const unsigned count = 1 + random() % LightCount;
        for (unsigned i = 0; i < LightCount; i++)
        {
            if (i >= count) Lights()[i] = {};
            else if (random() % 3) Lights()[i] = AnyLight(world, random);
        }
        const World::State before = world.Save();
        PushLights();
        const World::State expected = world.Save();
        world.Restore(before);
        PushRewritten();
        differences += world.Save() != expected;
        marked += before != expected;
        world.Restore(expected);
    }
    Check(!differences, "light bits, light frames and surface flags are the engine's in every frame");
    Check(marked > static_cast<uint64_t>(frames) / 2, "the lights reach surfaces");
    std::printf("  %d frames: %llu walks, %llu surfaces marked\n", frames, lightmarks::g_report.walks, lightmarks::g_report.marked);
}

// One light at a time, with the count of the surfaces it was the first to mark.
void TestCounts(World& world, int lights)
{
    Random random(17);
    lightmarks::WorldWalk walk;
    const char* const refused = walk.Build(g_en, world.Data());
    Check(!refused, refused ? refused : "");
    const auto shippedWalk = reinterpret_cast<lightmarks::WalkFn*>(g_image + lightmarks::WalkNodes.rva);
    int differences = 0;
    for (int i = 0; i < lights; i++)
    {
        const int frame = 100000 + i / 8;   // eight lights share a frame
        SetFrame(frame);
        DynamicLight light = AnyLight(world, random);
        char* const at = reinterpret_cast<char*>(&light);
        const uint32_t bit = 1u << random() % 4;
        const World::State before = world.Save();
        const int expected = shippedWalk(at, bit, world.Root());
        const World::State after = world.Save();
        world.Restore(before);
        differences += walk.Mark(at, bit, frame) != expected || world.Save() != after;
    }
    Check(!differences, "every light marks as many new surfaces as with the engine's walk");
}

// A light in the middle of every displacement. The engine's walk must mark displacements at all, or the comparison says nothing.
void TestDisplacements(World& world)
{
    namespace lm = lightmarks;
    lm::WorldWalk walk;
    const char* const refused = walk.Build(g_en, world.Data());
    Check(!refused, refused ? refused : "");
    const auto shippedWalk = reinterpret_cast<lm::WalkFn*>(g_image + lm::WalkNodes.rva);
    constexpr uint32_t Bit = 1;
    int frame = 700000, differences = 0, reached = 0;
    for (const Displacement& bent : world.Displacements())
    {
        DynamicLight light = {};
        for (int axis = 0; axis < 3; axis++) light.origin[axis] = (bent.minimum[axis] + bent.maximum[axis]) / 2;
        light.radius = 100.0f;
        char* const at = reinterpret_cast<char*>(&light);
        SetFrame(++frame);
        const World::State before = world.Save();
        const int expected = shippedWalk(at, Bit, world.Root());
        const World::State after = world.Save();
        const size_t surface = static_cast<size_t>(bent.surface - world.Surface(0)) / lm::surface::Size;
        const char* const record = after.lighting.data() + surface * lm::lighting::Size;
        reached += At<int>(record, lm::lighting::LightFrame) == frame && (At<uint32_t>(record, lm::lighting::LightBits) & Bit) != 0;
        world.Restore(before);
        differences += walk.Mark(at, Bit, frame) != expected || world.Save() != after;
    }
    Check(reached > 0, "the engine's walk marks displacements");
    Check(!differences, "a light in a displacement marks what the engine's walk marks");
    std::printf("  %d of %zu displacements marked by a light in their middle\n", reached, world.Displacements().size());
}

void TestRefusals(World& world)
{
    namespace lm = lightmarks;
    lm::WorldWalk walk;
    const auto refuses = [&](auto& field, auto broken, const char* what)
    {
        const auto kept = field;
        field = static_cast<std::remove_reference_t<decltype(field)>>(broken);
        Check(walk.Build(g_en, world.Data()) != nullptr && !walk.Usable() && walk.MadeFrom(world.Data()), what);
        field = kept;
    };
    int withSurfaces = 0;
    while (!At<uint16_t>(world.Node(withSurfaces), lm::node::SurfaceCount)) withSurfaces++;
    int listing = 0;
    while (!At<uint16_t>(world.Leaf(listing), lm::leaf::MarkCount) || At<uint16_t>(world.Leaf(listing), lm::leaf::ReferenceCount)) listing++;
    const int onNode = At<uint16_t>(world.Node(withSurfaces), lm::node::FirstSurface);
    refuses(At<uint16_t>(world.Surface(onNode), lm::surface::Texinfo), 0xFFFE, "a texinfo behind the last is refused");
    refuses(At<uint16_t>(world.Node(withSurfaces), lm::node::SurfaceCount), 0xFFFF, "a node with too many surfaces is refused");
    refuses(At<uint16_t>(world.Leaf(listing), lm::leaf::MarkCount), 0xFFFF, "a leaf with too many surfaces is refused");
    refuses(At<char*>(world.Node(withSurfaces), lm::node::Front), world.Root(), "a tree that leads back to its root is refused");
    refuses(At<char*>(world.Node(withSurfaces), lm::node::Back), world.Surface(0), "a branch outside the tree is refused");
    Displacement& bent = world.Displacements().front();
    refuses(bent.vtable, g_en, "a displacement of another class is refused");
    refuses(bent.surface, world.Root(), "a displacement on a surface outside the map is refused");
    int displaced = 0;
    while (!At<uint16_t>(world.Leaf(displaced), lm::leaf::ReferenceCount)) displaced++;
    uint16_t& firstReference = At<uint16_t>(world.Leaf(displaced), lm::leaf::FirstReference);
    const size_t listed = At<uint16_t>(world.Leaf(displaced), lm::leaf::ReferenceCount);
    refuses(firstReference, world.LeafDisplacements().size() + 1 - listed, "a leaf whose displacements end one behind the list is refused");
    refuses(world.LeafDisplacements()[firstReference], world.Displacements().size(), "a leaf with a displacement outside the map is refused");
    refuses(At<uint16_t*>(world.Data(), lm::world::References), nullptr, "leaves with displacements and no list of them are refused");
    Check(!walk.Build(g_en, world.Data()) && walk.Usable(), "the repaired map is taken");
}

// How far the planes of the "new map" are from those of the old one.
constexpr float PlaneShift = 200.0f;

// With the patches in, as in the game.
void TestUse(World& world)
{
    namespace lm = lightmarks;
    const std::vector<unsigned char> code(g_image + lm::PushLights.rva, g_image + lm::PushLights.rva + lm::PushLights.size);
    const std::vector<unsigned char> load(g_image + lm::LoadModel.rva, g_image + lm::LoadModel.rva + lm::LoadModel.size);
    const std::vector<unsigned char> bend(g_image + lm::LoadDisplacements.rva, g_image + lm::LoadDisplacements.rva + lm::LoadDisplacements.size);
    Check(!lm::Install(g_image), "installed");
    Check(lm::g_walkPatch.Installed() && lm::g_loadPatch.Installed() && lm::g_displacementPatch.Installed(), "the three calls are patched");
    Check(lm::Install(g_image) != nullptr, "a second install is refused");

    Random random(23);
    for (int i = 0; i < LightCount; i++) Lights()[i] = LightInMap(world, random, 400.0f);
    lm::g_report = {};
    lm::g_untilCheck = lm::CheckInterval;
    constexpr int Frames = 1000;
    for (int frame = 0; frame < Frames; frame++)
    {
        SetFrame(200000 + frame);
        for (int i = LightCount / 2; i < LightCount; i++) Lights()[i].origin[0] += 0.25f;
        PushLights();
    }
    Check(lm::g_report.walks == LightCount * Frames && lm::g_report.standing == LightCount / 2 * (Frames - 1), "walks and lights that stand still are counted");
    Check(lm::g_report.checked == lm::FirstChecks + (LightCount * Frames - lm::FirstChecks) / lm::CheckInterval,
          "the first walks over the new copy are compared with the engine's, then one in 61");
    Check(!lm::g_differs, "the engine's walk finds nothing left to mark, nor ours after it");

    // Another map in the same memory. The fake loads stand in for the engine's behind the replaced calls.
    static World* loaded;
    loaded = &world;
    lm::g_shippedMapLoad = [](void*, char*)
    {
        Check(!lm::g_walk.MadeFrom(loaded->Data()), "the copy is dropped before the load");
        for (int i = 0; i < loaded->Planes(); i++) loaded->PlaneAt(i).distance += PlaneShift;
    };
    lm::g_shippedDisplacementLoad = [](char*, bool)
    {
        for (Displacement& d : loaded->Displacements()) d.maximum[2] += PlaneShift;
        return true;
    };
    alignas(16) char model[0x80] = {};
    At<char*>(model, lm::model::World) = world.Data();
    lm::LoadMap(nullptr, model);
    Check(lm::LoadMapDisplacements(model, false), "the result of the load is passed on");
    Check(lm::g_walk.MadeFrom(world.Data()) && !lm::g_refused && !lm::g_reachKnown, "the new map is copied when it is loaded");
    Check(lm::g_firstChecks == lm::FirstChecks, "and its first walks will be compared");
    lm::g_firstChecks = 0;
    lm::g_untilCheck = std::numeric_limits<uint32_t>::max();
    const World::State before = world.Save();
    SetFrame(300000);
    PushLights();
    const World::State ours = world.Save();
    world.Restore(before);
    for (int i = 0; i < LightCount; i++) lm::g_shippedWalk(reinterpret_cast<char*>(Lights() + i), 1u << i, world.Root());
    Check(world.Save() == ours, "the new map's surfaces are marked");

    // Planes that change without a load: a check notices, and the engine's walk takes over.
    for (int i = 0; i < world.Planes(); i++) world.PlaneAt(i).distance -= PlaneShift;
    lm::g_untilCheck = lm::CheckInterval;
    for (int frame = 0; frame < 200 && !lm::g_differs; frame++)
    {
        SetFrame(400000 + frame);
        PushLights();
    }
    Check(lm::g_differs, "a stale copy is noticed");
    const World::State stale = world.Save();
    SetFrame(500000);
    PushLights();
    const World::State taken = world.Save();
    world.Restore(stale);
    for (int i = 0; i < LightCount; i++) lm::g_shippedWalk(reinterpret_cast<char*>(Lights() + i), 1u << i, world.Root());
    Check(world.Save() == taken, "then the engine's walk is used");
    lm::g_differs = false;

    Check(!lm::Remove(), "the patches come out");
    Check(std::equal(code.begin(), code.end(), g_image + lm::PushLights.rva) && std::equal(load.begin(), load.end(), g_image + lm::LoadModel.rva) &&
              std::equal(bend.begin(), bend.end(), g_image + lm::LoadDisplacements.rva),
          "removal restores every byte");
    unsigned char& changed = g_image[lm::TestSurface.rva + 0x20];
    const unsigned char kept = changed;
    const unsigned char other = kept ^ 1;
    enginepatch::WriteCode(&changed, &other, 1);
    Check(lm::Install(g_image) && !lm::g_walkPatch.Installed(), "another build is refused");
    enginepatch::WriteCode(&changed, &kept, 1);
}

// ---- time -------------------------------------------------------------------------------------------------------

double Median(std::vector<double>& values)
{
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

void Bench(World& world)
{
    namespace lm = lightmarks;
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    static std::vector<char> other(96u << 20);   // more than the caches hold
    const auto emptyCaches = [&]
    {
        for (size_t i = 0; i < other.size(); i += 64) other[i]++;
    };
    const auto time = [&](const std::function<void()>& run)
    {
        LARGE_INTEGER start, end;
        QueryPerformanceCounter(&start);
        run();
        QueryPerformanceCounter(&end);
        return static_cast<double>(end.QuadPart - start.QuadPart) * 1e6 / static_cast<double>(frequency.QuadPart);
    };

    lm::WorldWalk walk;
    const double build = time([&] { walk.Build(g_en, world.Data()); });
    std::printf("  copy: %.2f ms, %.1f MB for %d surfaces\n", build / 1000.0, static_cast<double>(walk.Bytes()) / 1048576.0, world.Surfaces());
    Random random(29);
    int frame = 600000;
    for (const bool cold : { true, false })
        for (const float radius : { 200.0f, 400.0f, 800.0f })
        {
            constexpr int Runs = 101, Lit = 16;
            std::vector<double> shipped, rewritten;
            lm::g_report = {};
            for (int run = 0; run < Runs; run++)
            {
                for (int i = 0; i < LightCount; i++) Lights()[i] = i < Lit ? LightInMap(world, random, radius) : DynamicLight{};
                for (const bool ours : { false, true })
                {
                    if (ours)
                    {
                        Check(!lm::Install(g_image), "installed");
                        lm::g_untilCheck = lm::CheckInterval;
                        lm::TakeWorld(world.Data());   // as after a load
                        lm::g_firstChecks = 0;         // the time is that of a copy in use
                    }
                    SetFrame(frame++);
                    if (cold) emptyCaches();
                    else PushLights();
                    SetFrame(frame++);
                    (ours ? rewritten : shipped).push_back(time(PushLights));
                    if (ours) lm::Remove();
                }
            }
            const double before = Median(shipped), after = Median(rewritten);
            std::printf("  %s, radius %.0f, %d lights: %.1f us, now %.1f (%.0f%% less); per light %.0f surfaces\n", cold ? "caches emptied" : "in the caches",
                        radius, Lit, before, after, 100.0 * (before - after) / before, static_cast<double>(lm::g_report.marked) / static_cast<double>(lm::g_report.walks));
        }
}
}

int main(int argc, char** argv)
{
    // Mapped with its relocations, but without its imports and without running anything of it.
    g_image = reinterpret_cast<unsigned char*>(LoadLibraryExW(EnginePath, nullptr, DONT_RESOLVE_DLL_REFERENCES));
    if (!g_image) { std::printf("lightmarks: engine.dll not loaded\nFAILED\n"); return 1; }
    g_en = reinterpret_cast<char*>(g_image);
    const bool bench = argc > 1 && !strcmp(argv[1], "bench");

    Poke(RvaDynamicLights, true);
    Poke(RvaChangedLights, 0u);
    Poke(lightmarks::RvaFrame, 0);
    DWORD old;
    VirtualProtect(g_image + RvaLights, LightCount * sizeof(DynamicLight), PAGE_READWRITE, &old);

    TestTouches<2>(lightmarks::RectInReach, "the circle test answers as the engine's");
    TestTouches<3>(lightmarks::SphereInReach, "the sphere test answers as the engine's");
    for (const char* const map : { "gm_construct", "gm_flatgrass" })
    {
        World world;
        if (!world.Load(std::string(MapFolder) + map + ".bsp")) { Check(false, "the map can be read"); continue; }
        std::printf("%s: %d surfaces, %d leaves, %d of them with displacements\n", map, world.Surfaces(), world.Leaves(), world.DisplacedLeaves());
        if (!world.DisplacedLeaves()) { Check(false, "the map has displacements in its leaves"); continue; }
        Poke(lightmarks::RvaWorld, world.Data());
        if (bench) { Bench(world); continue; }
        TestFrames(world, 1500);
        TestCounts(world, 3000);
        TestDisplacements(world);
        TestRefusals(world);
        TestUse(world);
    }
    if (g_failures) std::printf("FAILED (%d)\n", g_failures);
    else std::printf("lightmarks: PASSED\n");
    return g_failures ? 1 : 0;
}
