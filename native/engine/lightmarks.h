// The surfaces each dynamic light reaches (R_PushDlights, engine.dll EB260). Every frame the engine walks the world's BSP
// tree once per living light (EAE30, leaves in EAFD0) and marks the surfaces in reach (EB320): the light's bit and the frame
// in the surface's lighting record, and a flag in the surface. Each step reads a node and its plane, each test the surface,
// its plane, its texinfo and its lighting record, all in different places of memory.
//
// The same walk over a copy made for it: the nodes in the order they are visited, each with its plane, and next to each
// other everything the tests of one node or leaf need, displacements included. Parts of the tree without surfaces are left
// out. The arithmetic and the outcome of every comparison, also with a NaN, are the engine's.
//
// What is copied is written during a map load only: the planes, texture vectors, extents and the tree by Map_LoadModel
// (11D600), the displacements by the function at DEA60, which R_LevelInit calls after it, and again when the graphics device
// was lost. Its last step computes their bounds from their vertices (D6F60, called from nowhere else). Both drop the copy,
// and the second makes the new one. As a check of that, the first walks over a new copy and one walk in 61 after them are
// followed or preceded by the engine's, in turns for each light, and the second of the two must find nothing left to mark.
// If it does, the engine's walk stays in use. The surfaces of a compared walk have the marks of both.
//
// The leaves' list of displacements has no count in the engine: the function at 18F6A0 allocates one entry for every
// displacement a leaf holds, all leaves together, and keeps the pointer only. The count beside it, which Mod_LoadLeafs
// (120000) copies to the world at +1ACh with the pointer and each leaf's first entry and number, is never set. The sum of
// the leaves' numbers is therefore the length of the list, and the bound for what a leaf may name in it.
//
// Game thread only.
#pragma once
#include "detour.h"

#include <intrin.h>
#include <array>
#include <bit>
#include <cmath>
#include <new>
#include <vector>

namespace lightmarks
{
using enginepatch::FunctionSite;

constexpr FunctionSite PushLights = { 0xEB260, 0xB4, 0xfce04dec27b06e25ull };
constexpr FunctionSite WalkNodes = { 0xEAE30, 0x1A0, 0x9f16003567dc2d9full };
constexpr FunctionSite WalkLeaf = { 0xEAFD0, 0x281, 0x551748504665c71eull };
constexpr FunctionSite TestSurface = { 0xEB320, 0x1AF, 0x43e2ded066ff722aull };
constexpr FunctionSite RectInReach = { 0x1931C0, 0x76, 0x19efbfded9698fa1ull };
constexpr FunctionSite SphereInReach = { 0x192830, 0xAA, 0xfc95991f9ff159e0ull };
constexpr FunctionSite DisplacementAt = { 0xDA9A0, 0x17, 0xc67a2adfc49da33dull };
constexpr FunctionSite DisplacementBounds = { 0xDAE30, 0x25, 0x125676c52ba49596ull };    // CDispInfo, slot 3
constexpr FunctionSite DisplacementSurface = { 0xDB220, 0x08, 0xf77b18d221d0e8a5ull };   // slot 5
constexpr FunctionSite LoadDisplacements = { 0x1161A0, 0x68, 0x149cb9ac3575a173ull };
constexpr FunctionSite LoadModel = { 0x11D000, 0x2EA, 0xed12c7373d021ea5ull };
constexpr FunctionSite LoadNodes = { 0x120E30, 0x3D4, 0xfa9d4510eb4acb68ull };
constexpr FunctionSite LoadLeaves = { 0x120000, 0x24A, 0x10d87af4ad790b9cull };
constexpr FunctionSite ListLeafDisplacements = { 0x18F6A0, 0x21F, 0x431bcf16de98c58aull };
constexpr size_t RvaWalkCall = 0xEB2E5;                              // in PushLights: WalkNodes(light, bit, root)
constexpr size_t RvaMapLoadCall = 0x11D248, RvaMapLoad = 0x11D600;   // in LoadModel: Map_LoadModel(loader, model)
constexpr size_t RvaDisplacementCall = 0x1161EE, RvaDisplacementLoad = 0xDEA60;   // in LoadDisplacements: (model, restoring)
constexpr size_t RvaDisplacementVtable = 0x3CA768;
constexpr size_t RvaWorld = 0x8ABBC8, RvaFrame = 0x4D8194;           // host_state.worldbrush, r_framecount

namespace model { constexpr size_t World = 0x60; }
namespace world
{
constexpr size_t LeafCount = 0x10, Leaves = 0x18, NodeCount = 0x90, Nodes = 0x98, TexinfoCount = 0xA8, Texinfos = 0xB0;
constexpr size_t DisplacementCount = 0xC8, DisplacementList = 0xD0, References = 0x1B0;
constexpr size_t SurfaceCount = 0xD8, Surfaces = 0xE8, Lighting = 0xF0, MarkCount = 0x110, MarkSurfaces = 0x118;
}
namespace node
{
constexpr size_t Size = 0x60, Contents = 0x00, Plane = 0x40, Front = 0x48, Back = 0x50, FirstSurface = 0x58, SurfaceCount = 0x5A;
}
namespace leaf
{
constexpr size_t Size = 0x50, FirstMark = 0x44, MarkCount = 0x46, FirstReference = 0x4C, ReferenceCount = 0x4E;
}
namespace surface
{
constexpr size_t Size = 0x28, Flags = 0x00, Plane = 0x04, Texinfo = 0x1A, Displacement = 0x1C;
constexpr uint32_t OnNode = 0x2, Lit = 0x80000;
}
namespace displacement { constexpr size_t Size = 0x308, ListFirst = 0x08, Minimum = 0x10, Maximum = 0x1C, Surface = 0x1F0; }
namespace lighting
{
constexpr size_t Size = 0x28, Minimum = 0x00, Extent = 0x04, LightBits = 0x10, LightFrame = 0x14;
}
namespace texinfo { constexpr size_t Size = 0x58, LightmapVectors = 0x20, LuxelsPerUnit = 0x40; }
namespace light { constexpr size_t Origin = 0x04, Radius = 0x10; }

constexpr float FarthestBehind = -15.0f;   // a light further behind a surface does not reach it
constexpr uint32_t CheckInterval = 61;     // a prime: every light has its turn, however many there are
constexpr uint32_t FirstChecks = 2 * 32;   // walks over a new copy that are all compared: each light there can be, in either order

template <class T> T& At(char* base, size_t offset) { return *reinterpret_cast<T*>(base + offset); }
template <class T> const T& At(const char* base, size_t offset) { return *reinterpret_cast<const T*>(base + offset); }

using WalkFn = int(char* light, uint32_t bit, char* node);   // the number of surfaces marked
using MapLoadFn = void(void* loader, char* model);
using DisplacementLoadFn = bool(char* model, bool restoring);

struct Plane
{
    float normal[3];
    float distance;
};
static_assert(sizeof(Plane) == 16);

inline float DistanceTo(const Plane& plane, const float (&point)[3])
{
    return point[1] * plane.normal[1] + point[0] * plane.normal[0] + point[2] * plane.normal[2] - plane.distance;
}

struct Reach
{
    float origin[3];
    float radius;

    // Which side of a plane is out of reach. A NaN counts as behind, as in the engine.
    bool Before(float distance) const { return distance > radius; }
    bool Behind(float distance) const { return !(distance >= -radius); }
    bool operator==(const Reach& other) const { return !memcmp(this, &other, sizeof *this); }
};
static_assert(sizeof(Reach) == 16);

// RectInReach and SphereInReach: whether a circle reaches into a rectangle, or a sphere into a box.
template <int Axes>
bool Touches(const float (&minimum)[Axes], const float (&maximum)[Axes], const float (&centre)[Axes], float radius)
{
    float squared = 0.0f;
    for (int axis = 0; axis < Axes; axis++)
    {
        float outside;
        if (!(centre[axis] >= minimum[axis])) outside = centre[axis] - minimum[axis];
        else if (centre[axis] > maximum[axis]) outside = maximum[axis] - centre[axis];
        else continue;
        squared += outside * outside;
    }
    return radius * radius > squared;
}

// The pointers and counts the copy was made from.
struct WorldData
{
    char* world;
    char* nodes;
    char* leaves;
    char* surfaces;
    char* lighting;
    const char* texinfos;
    char* const* markSurfaces;
    const char* displacements;
    const uint16_t* references;
    int nodeCount, leafCount, surfaceCount, texinfoCount, markCount, displacementCount;

    static WorldData Of(char* from)
    {
        const char* const list = At<const char*>(from, world::DisplacementList);
        return { .world = from,
                 .nodes = At<char*>(from, world::Nodes),
                 .leaves = At<char*>(from, world::Leaves),
                 .surfaces = At<char*>(from, world::Surfaces),
                 .lighting = At<char*>(from, world::Lighting),
                 .texinfos = At<const char*>(from, world::Texinfos),
                 .markSurfaces = At<char* const*>(from, world::MarkSurfaces),
                 .displacements = list ? At<const char*>(list, displacement::ListFirst) : nullptr,
                 .references = At<const uint16_t*>(from, world::References),
                 .nodeCount = At<int>(from, world::NodeCount),
                 .leafCount = At<int>(from, world::LeafCount),
                 .surfaceCount = At<int>(from, world::SurfaceCount),
                 .texinfoCount = At<int>(from, world::TexinfoCount),
                 .markCount = At<int>(from, world::MarkCount),
                 .displacementCount = list ? At<int>(from, world::DisplacementCount) : 0 };
    }
    bool operator==(const WorldData&) const = default;
};

class WorldWalk
{
public:
    // Copies the world. nullptr, or why it cannot be used; it is then not tried again for the same world.
    const char* Build(const char* engine, char* from)
    {
        Drop();
        source_ = WorldData::Of(from);
        displacementVtable_ = engine + RvaDisplacementVtable;
        for (int i = 0; i < source_.leafCount; i++) referenceCount_ += At<uint16_t>(source_.leaves + i * leaf::Size, leaf::ReferenceCount);
        try
        {
            root_ = AddBranch(source_.nodes);
        }
        catch (const std::bad_alloc&)
        {
            refused_ = "out of memory";
        }
        if (refused_)
        {
            Release();
            return refused_;
        }
        nodes_.shrink_to_fit();
        leaves_.shrink_to_fit();
        tests_.shrink_to_fit();
        displacements_.shrink_to_fit();
        return nullptr;
    }
    void Drop()
    {
        Release();
        source_ = {};
        referenceCount_ = 0;
        refused_ = nullptr;
    }

    bool MadeFrom(char* from) const { return source_ == WorldData::Of(from); }
    bool Usable() const { return !refused_; }
    size_t Bytes() const
    {
        return nodes_.size() * sizeof(Node) + leaves_.size() * sizeof(Leaf) + tests_.size() * sizeof(SurfaceTest) + displacements_.size() * sizeof(DisplacementTest);
    }

    // WalkNodes from the root.
    int Mark(const char* light, uint32_t bit, int frame) const { return MarkBranch(root_, { At<Reach>(light, light::Origin), bit, frame }); }

private:
    // A branch of the tree: the index of a node, that of a leaf with LeafBit, or nothing to test.
    using Branch = uint32_t;
    static constexpr Branch LeafBit = 0x80000000, Empty = 0xFFFFFFFF;

    struct Node
    {
        Plane plane;
        Branch front, back;
        uint32_t firstTest, testCount;
    };
    static_assert(sizeof(Node) == 32);
    struct Leaf
    {
        uint32_t firstDisplacement, displacementCount;
        uint32_t firstTest, testCount;
    };
    struct SurfaceTest
    {
        Plane plane;
        float lightmapVectors[2][4];
        float minimum[2], maximum[2];
        float luxelsPerUnit;
        uint32_t surface;
    };
    static_assert(sizeof(SurfaceTest) == 72);
    struct DisplacementTest
    {
        float minimum[3], maximum[3];
        uint32_t surface;
    };
    struct Walk
    {
        Reach reach;
        uint32_t bit;
        int frame;
    };

    void Release()
    {
        root_ = Empty;
        nodes_ = {};
        leaves_ = {};
        tests_ = {};
        displacements_ = {};
    }

    static uint32_t Size(const auto& list) { return static_cast<uint32_t>(list.size()); }
    static bool Holds(const char* first, int count, size_t size, const char* element)
    {
        return element >= first && element < first + static_cast<size_t>(count) * size;
    }

    Branch AddBranch(char* from)
    {
        if (refused_) return Empty;
        if (Holds(source_.leaves, source_.leafCount, leaf::Size, from)) return AddLeaf(from);
        if (!Holds(source_.nodes, source_.nodeCount, node::Size, from) || At<int>(from, node::Contents) >= 0) return Refuse("a branch of the tree is neither a node nor a leaf");
        if (nodes_.size() == static_cast<size_t>(source_.nodeCount)) return Refuse("the tree has more nodes than the map");

        const Branch index = Size(nodes_);
        const uint32_t firstTest = Size(tests_);
        nodes_.push_back({ At<Plane>(At<const char*>(from, node::Plane), 0), Empty, Empty, firstTest, 0 });
        // The engine takes the first surface for an index behind the last; nodes without surfaces have such an index.
        const int listed = At<uint16_t>(from, node::FirstSurface), count = At<uint16_t>(from, node::SurfaceCount);
        const int first = listed < source_.surfaceCount ? listed : 0;
        for (int i = 0; i < count; i++) AddTest(first + i);
        const uint32_t testCount = Size(tests_) - firstTest;
        const Branch front = AddBranch(At<char*>(from, node::Front));
        const Branch back = AddBranch(At<char*>(from, node::Back));
        if (!testCount && front == Empty && back == Empty)
        {
            nodes_.pop_back();   // the last one: its branches added nothing
            return Empty;
        }
        nodes_[index].front = front;
        nodes_[index].back = back;
        nodes_[index].testCount = testCount;
        return index;
    }

    Branch AddLeaf(char* from)
    {
        if (At<int>(from, node::Contents) < 0) return Refuse("a leaf looks like a node");
        const uint32_t firstDisplacement = Size(displacements_), firstTest = Size(tests_);
        // The engine adds the leaf's first entry and a counter the same way, both taken from 16 bits (EB020).
        const uint32_t firstReference = At<uint16_t>(from, leaf::FirstReference), references = At<uint16_t>(from, leaf::ReferenceCount);
        if (references && (!source_.references || firstReference + references > referenceCount_)) return Refuse("a leaf lists more displacements than the map");
        for (uint32_t i = firstReference; i < firstReference + references; i++) AddDisplacement(source_.references[i]);
        const int first = At<uint16_t>(from, leaf::FirstMark), count = At<uint16_t>(from, leaf::MarkCount);
        if (count && first + count > source_.markCount) return Refuse("a leaf lists more surfaces than the map");
        for (int i = first; i < first + count; i++)
        {
            const char* const marked = source_.markSurfaces[i];
            if (!Holds(source_.surfaces, source_.surfaceCount, surface::Size, marked)) return Refuse("a leaf lists a surface outside the map");
            if (!(At<uint32_t>(marked, surface::Flags) & surface::OnNode)) AddTest(static_cast<int>((marked - source_.surfaces) / surface::Size));
        }
        const Leaf added = { firstDisplacement, Size(displacements_) - firstDisplacement, firstTest, Size(tests_) - firstTest };
        if (!added.displacementCount && !added.testCount) return Empty;
        leaves_.push_back(added);
        return (Size(leaves_) - 1) | LeafBit;
    }

    void AddDisplacement(int index)
    {
        if (index >= source_.displacementCount) { Refuse("a leaf lists a displacement outside the map"); return; }
        const char* const listed = source_.displacements + index * displacement::Size;
        if (At<const char*>(listed, 0) != displacementVtable_) { Refuse("a displacement is of another class"); return; }
        const char* const on = At<const char*>(listed, displacement::Surface);
        if (!on) return;   // passed over by the engine too
        if (!Holds(source_.surfaces, source_.surfaceCount, surface::Size, on)) { Refuse("a displacement lies on a surface outside the map"); return; }
        const char* const from = At<const char*>(on, surface::Displacement);
        if (!Holds(source_.displacements, source_.displacementCount, displacement::Size, from) || At<const char*>(from, 0) != displacementVtable_)
        {
            Refuse("a surface has a displacement outside the map");
            return;
        }
        DisplacementTest test;
        memcpy(test.minimum, from + displacement::Minimum, sizeof test.minimum);
        memcpy(test.maximum, from + displacement::Maximum, sizeof test.maximum);
        test.surface = static_cast<uint32_t>((on - source_.surfaces) / surface::Size);
        displacements_.push_back(test);
    }

    void AddTest(int index)
    {
        if (index >= source_.surfaceCount) { Refuse("a node lists a surface outside the map"); return; }
        const char* const from = source_.surfaces + index * surface::Size;
        const int texinfoIndex = At<uint16_t>(from, surface::Texinfo) >> 1;
        if (texinfoIndex >= source_.texinfoCount) { Refuse("a surface has no texinfo"); return; }   // the engine stops the game when it tests this one
        const char* const texture = source_.texinfos + texinfoIndex * texinfo::Size;
        const char* const record = source_.lighting + index * lighting::Size;

        SurfaceTest test;
        test.plane = At<Plane>(At<const char*>(from, surface::Plane), 0);
        memcpy(test.lightmapVectors, texture + texinfo::LightmapVectors, sizeof test.lightmapVectors);
        for (int axis = 0; axis < 2; axis++)
        {
            test.minimum[axis] = At<int16_t[2]>(record, lighting::Minimum)[axis];
            test.maximum[axis] = static_cast<float>(At<int16_t[2]>(record, lighting::Extent)[axis]) + test.minimum[axis];
        }
        test.luxelsPerUnit = At<float>(texture, texinfo::LuxelsPerUnit);
        test.surface = static_cast<uint32_t>(index);
        tests_.push_back(test);
    }

    Branch Refuse(const char* why)
    {
        if (!refused_) refused_ = why;
        return Empty;
    }

    int MarkBranch(Branch branch, const Walk& walk) const
    {
        int marked = 0;
        while (branch != Empty)
        {
            if (branch & LeafBit) return marked + MarkLeaf(leaves_[branch & ~LeafBit], walk);
            const Node& at = nodes_[branch];
            const float distance = DistanceTo(at.plane, walk.reach.origin);
            if (walk.reach.Before(distance)) { branch = at.front; continue; }
            if (walk.reach.Behind(distance)) { branch = at.back; continue; }
            for (uint32_t i = 0; i < at.testCount; i++)
            {
                const SurfaceTest& test = tests_[at.firstTest + i];
                marked += MarkIfReached(test, DistanceTo(test.plane, walk.reach.origin), walk);
            }
            marked += MarkBranch(at.front, walk);
            branch = at.back;
        }
        return marked;
    }

    // The engine's function at EAFD0.
    int MarkLeaf(const Leaf& at, const Walk& walk) const
    {
        int marked = 0;
        for (uint32_t i = 0; i < at.displacementCount; i++)
        {
            const DisplacementTest& test = displacements_[at.firstDisplacement + i];
            if (Touches(test.minimum, test.maximum, walk.reach.origin, walk.reach.radius)) marked += SetMarks(test.surface, walk);
        }
        for (uint32_t i = 0; i < at.testCount; i++)
        {
            const SurfaceTest& test = tests_[at.firstTest + i];
            const float distance = DistanceTo(test.plane, walk.reach.origin);
            if (!walk.reach.Before(distance) && !walk.reach.Behind(distance)) marked += MarkIfReached(test, distance, walk);
        }
        return marked;
    }

    // The engine's function at EB320.
    int MarkIfReached(const SurfaceTest& test, float distance, const Walk& walk) const
    {
        const Reach& reach = walk.reach;
        if (!(distance >= FarthestBehind)) return 0;
        const float squaredReach = reach.radius * reach.radius - distance * distance;   // on the surface's plane
        if (!(squaredReach > 0.0f)) return 0;
        float centre[2];
        for (int axis = 0; axis < 2; axis++)
        {
            const float (&vector)[4] = test.lightmapVectors[axis];
            centre[axis] = reach.origin[1] * vector[1] + reach.origin[0] * vector[0] + reach.origin[2] * vector[2] + vector[3];
        }
        if (!Touches(test.minimum, test.maximum, centre, std::sqrt(test.luxelsPerUnit * squaredReach * test.luxelsPerUnit))) return 0;
        return SetMarks(test.surface, walk);
    }

    // 1 if the surface did not have these marks yet.
    int SetMarks(uint32_t index, const Walk& walk) const
    {
        char* const record = source_.lighting + index * lighting::Size;
        uint32_t& bits = At<uint32_t>(record, lighting::LightBits);
        int& litFrame = At<int>(record, lighting::LightFrame);
        if (litFrame == walk.frame && (bits & walk.bit)) return 0;
        bits |= walk.bit;
        litFrame = walk.frame;
        At<uint32_t>(source_.surfaces + index * surface::Size, surface::Flags) |= surface::Lit;
        return 1;
    }

    WorldData source_ = {};
    uint32_t referenceCount_ = 0;   // entries in source_.references: what all leaves list together
    const char* displacementVtable_ = nullptr;
    const char* refused_ = nullptr;
    Branch root_ = Empty;
    std::vector<Node> nodes_;
    std::vector<Leaf> leaves_;
    std::vector<SurfaceTest> tests_;
    std::vector<DisplacementTest> displacements_;
};

// Since the last report.
struct Report
{
    uint64_t walks;        // one per living light and frame
    uint64_t standing;     // of them by a light whose origin and radius are those of its last walk
    uint64_t marked;       // surfaces
    uint64_t checked;      // walks compared with the engine's
    uint64_t ticks;        // of the time stamp counter, for the walks that were not compared
};

inline char* g_engine;
inline WalkFn* g_shippedWalk;
inline MapLoadFn* g_shippedMapLoad;
inline DisplacementLoadFn* g_shippedDisplacementLoad;
inline WorldWalk g_walk;
inline std::array<Reach, 32> g_lastReach;   // per light
inline uint32_t g_reachKnown;               // the lights in g_lastReach, one bit each
inline Report g_report;
inline const char* g_refused;               // why the engine's walk is used on this map
inline bool g_differs;                      // a check failed: the engine's walk is used from then on
inline uint32_t g_firstChecks;              // walks left that are compared because the copy is new
inline uint32_t g_untilCheck = CheckInterval;
inline uint32_t g_checkEngineFirst;         // per light, one bit each: the engine's walk came first in its last check

inline void DropWorld()
{
    g_walk.Drop();
    g_refused = nullptr;
    g_reachKnown = 0;
}

inline void TakeWorld(char* from)
{
    DropWorld();
    g_refused = g_walk.Build(g_engine, from);
    g_firstChecks = FirstChecks;
}

// The second walk must find every surface marked by the first. A walk that marks too little is noticed when it is the
// first, one that marks too much when it is the second, so the order changes with every check of a light.
inline int CheckedMark(char* light, uint32_t bit, char* root, int frame)
{
    g_checkEngineFirst ^= bit;
    int marked, missing;
    if (g_checkEngineFirst & bit)
    {
        marked = g_shippedWalk(light, bit, root);
        missing = g_walk.Mark(light, bit, frame);
    }
    else
    {
        marked = g_walk.Mark(light, bit, frame);
        missing = g_shippedWalk(light, bit, root);
    }
    g_report.checked++;
    if (missing)
    {
        g_differs = true;
        DropWorld();
    }
    return marked + missing;
}

// In place of WalkNodes, for the world only.
inline int MarkWorld(char* light, uint32_t bit, char* root)
{
    char* const from = At<char*>(g_engine, RvaWorld);
    if (g_differs) return g_shippedWalk(light, bit, root);
    if (!g_walk.MadeFrom(from)) TakeWorld(from);
    if (!g_walk.Usable()) return g_shippedWalk(light, bit, root);

    const Reach reach = At<Reach>(light, light::Origin);
    Reach& last = g_lastReach[std::countr_zero(bit)];
    if ((g_reachKnown & bit) && reach == last) g_report.standing++;
    last = reach;
    g_reachKnown |= bit;

    const int frame = At<int>(g_engine, RvaFrame);
    int marked;
    if (g_firstChecks || --g_untilCheck == 0)
    {
        if (g_firstChecks) g_firstChecks--;
        else g_untilCheck = CheckInterval;
        marked = CheckedMark(light, bit, root, frame);
    }
    else
    {
        const uint64_t start = __rdtsc();
        marked = g_walk.Mark(light, bit, frame);
        g_report.ticks += __rdtsc() - start;
    }
    g_report.walks++;
    g_report.marked += static_cast<uint64_t>(marked);
    return marked;
}

// In place of the only call of Map_LoadModel.
inline void LoadMap(void* loader, char* model)
{
    DropWorld();
    g_shippedMapLoad(loader, model);
}

// In place of the only call of the displacements' load. The copy is made here, so that the first light of a map does not pay for it.
inline bool LoadMapDisplacements(char* model, bool restoring)
{
    DropWorld();
    const bool loaded = g_shippedDisplacementLoad(model, restoring);
    if (!g_differs) TakeWorld(At<char*>(model, model::World));
    return loaded;
}

inline enginepatch::CallPatch g_walkPatch, g_loadPatch, g_displacementPatch;

// Game thread, not under a map load.
inline const char* Remove()
{
    const char* why = nullptr;
    for (enginepatch::CallPatch* patch : { &g_walkPatch, &g_loadPatch, &g_displacementPatch })
        if (const char* failed = patch->Remove()) why = failed;
    DropWorld();
    return why;
}

// Game thread, between frames. nullptr when installed, else why not.
inline const char* Install(unsigned char* engine)
{
    for (const FunctionSite& site : { PushLights, WalkNodes, WalkLeaf, TestSurface, RectInReach, SphereInReach, DisplacementAt, DisplacementBounds, DisplacementSurface,
                                      LoadDisplacements, LoadModel, LoadNodes, LoadLeaves, ListLeafDisplacements })
        if (!enginepatch::MatchesBuild(engine, site)) return "a function differs from the known build (or is already rewritten)";
    if (!enginepatch::CallsFunction(engine, RvaWalkCall, WalkNodes.rva) || !enginepatch::CallsFunction(engine, RvaMapLoadCall, RvaMapLoad) ||
        !enginepatch::CallsFunction(engine, RvaDisplacementCall, RvaDisplacementLoad))
        return "a call differs from the known build";
    // Kept for the life of the process, as another module may have copied the calls.
    static unsigned char* const stubs = enginepatch::AllocateNear(engine, 3 * enginepatch::AbsoluteJumpSize);
    if (!stubs) return "no memory near the module";

    g_engine = reinterpret_cast<char*>(engine);
    g_shippedWalk = reinterpret_cast<WalkFn*>(engine + WalkNodes.rva);
    g_shippedMapLoad = reinterpret_cast<MapLoadFn*>(engine + RvaMapLoad);
    g_shippedDisplacementLoad = reinterpret_cast<DisplacementLoadFn*>(engine + RvaDisplacementLoad);
    constexpr size_t Stub = enginepatch::AbsoluteJumpSize;
    if (g_loadPatch.Write(engine + RvaMapLoadCall, stubs, reinterpret_cast<const void*>(&LoadMap)) &&
        g_displacementPatch.Write(engine + RvaDisplacementCall, stubs + Stub, reinterpret_cast<const void*>(&LoadMapDisplacements)) &&
        g_walkPatch.Write(engine + RvaWalkCall, stubs + 2 * Stub, reinterpret_cast<const void*>(&MarkWorld)))
        return nullptr;
    Remove();
    return "a code page could not be unprotected";
}
}
