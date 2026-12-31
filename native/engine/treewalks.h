// Two searches of the world's BSP tree that the engine makes for every view, in fewer steps:
//   F7D40  the world list of a view (F6600): leaves and surfaces in view, front to back. Leaves are F72A0.
//   F87B0  the water a view may see (R_GetVisibleFogVolume, F77A0): the first leaf with water in view. On most views there is none, and
//          the engine learns that by visiting everything in view. Here the map's few leaves with water are asked first.
// The four side planes of a frustum are tested at once, and a child is fetched into the cache before its turn. Every comparison is made
// from the engine's operations in the engine's order, so rounding and NaNs come out alike. What a visited leaf or surface then adds to
// the lists is left to the engine's functions, which are called for the same ones in the same order.
//
// Game thread only.
#pragma once
#include "detour.h"
#include "lightmarks.h"   // the layout of the tree

#include <climits>
#include <iterator>
#include <vector>

namespace treewalks
{
using enginepatch::FunctionSite;
using lightmarks::At;

constexpr FunctionSite BuildWorldList = { 0xF6600, 0x545, 0x5211C966143C7A65ull };
constexpr FunctionSite WalkNodes = { 0xF7D40, 0x223, 0xEF2D1593F6A02D15ull };
constexpr FunctionSite WalkLeaf = { 0xF72A0, 0x24D, 0x159AFA693CB61793ull };
constexpr FunctionSite GetVisibleWater = { 0xF77A0, 0x328, 0xE9979DDA3CB05579ull };
constexpr FunctionSite FindWater = { 0xF87B0, 0x154, 0x3B0B7F01A5E26DFDull };
constexpr FunctionSite CullNode = { 0x136FF0, 0x76, 0x6EAD80AC56364CDDull };
constexpr FunctionSite CullBox = { 0x137070, 0x213, 0xBDEE3A5EDC586678ull };
constexpr size_t RvaWorldCall = 0xF6894, RvaWaterCall = 0xF79F0;   // in BuildWorldList and GetVisibleWater
constexpr size_t RvaLoadLeavesCall = 0x11DF04;                       // in Map_LoadModel
constexpr size_t RvaAddLeaf = 0x101B70, RvaAddDisplacements = 0xF2990, RvaAddSurface = 0xF74F0;

constexpr size_t RvaVisFrame = 0xD969AC, RvaEye = 0x6DE758, RvaViewFrustum = 0x7E1A40;
constexpr size_t RvaAreaBits = 0x7E8190, RvaAreaFrustums = 0x7E82D0, RvaNoAreaFrustums = 0x7E8D68;
constexpr size_t RvaMarkSurfaces = 0x7E21A0, RvaOnlyLeaf = 0x7E21A4, RvaDrawLeafSurfaces = 0x7E21A8;   // console variables, read per list

namespace world = lightmarks::world;
namespace surface = lightmarks::surface;
namespace node
{
using namespace lightmarks::node;
constexpr size_t VisFrame = 0x04, Parent = 0x08, Area = 0x10, Centre = 0x20, Extents = 0x30;
}
namespace leaf
{
using namespace lightmarks::leaf;
constexpr size_t Water = 0x42, NodeMarkCount = 0x48;   // the first marks of a leaf are surfaces that lie on nodes
}
namespace plane { constexpr size_t Distance = 0x0C, Type = 0x10, Size = 0x14; }
namespace frustum { constexpr size_t AbsoluteNormals = 0x78, Size = 0xD4; }
namespace list { constexpr size_t SeenCount = 0x578, SeenSurfaces = 0x580; }

// node::Contents: a leaf has 0 or more, a node less.
constexpr int Solid = 1, PlainNode = -1, InsideNode = -2, WaterNotDrawn = 0x10;
// Which side planes a box still has to be tested against. The sign bit: they are those of its area, not those of the view.
constexpr int AllSides = 0xF, Inside = INT_MIN, AllSidesOfArea = Inside | AllSides;
constexpr uint32_t FacesBack = 1u << 6, SeenFromBothSides = 1u << 17, LeafSeenFromBothSides = 1u << 9;
constexpr int NoWater = -1;

struct WaterQuery
{
    float eye[3];
    int water, leaf;
};
using WorldFn = void(char* list, char* node, int planes);
using AddLeafFn = void(char* list, char* leaf);
using AddSurfaceFn = void(char* list, char* surface);
using WaterFn = bool(WaterQuery* query, char* node);   // false: found, the search ends
using LoadLeavesFn = void();

inline char* g_engine;

inline int LeafIndex(const char* leaves, const char* leaf) { return static_cast<int>((leaf - leaves) / static_cast<ptrdiff_t>(leaf::Size)); }

inline float DistanceTo(const float* normal, const float (&point)[3])
{
    return point[1] * normal[1] + point[0] * normal[0] + point[2] * normal[2] - normal[3];
}

// Which child of a node the point is not in front of: 0 the front one, 1 the back one. A NaN counts as behind.
inline size_t SideOf(const char* node, const float (&point)[3])
{
    const char* const plane = At<const char*>(node, node::Plane);
    const uint8_t type = At<uint8_t>(plane, plane::Type);
    const float distance = type <= 2 ? point[type] - At<float>(plane, plane::Distance) : DistanceTo(&At<float>(plane, 0), point);
    return distance >= 0.0f ? 0 : 1;
}

inline char* Child(const char* node, size_t side) { return At<char*>(node, node::Front + side * sizeof(char*)); }

// A node or leaf lies on two cache lines.
inline void Prefetch(const char* node)
{
    _mm_prefetch(node, _MM_HINT_T0);
    _mm_prefetch(node + 64, _MM_HINT_T0);
}

// What decides whether a node is in view.
class View
{
public:
    explicit View(const char* engine)
        : visFrame_(At<int>(engine, RvaVisFrame)), areaBits_(&At<uint8_t>(engine, RvaAreaBits)), areaFrustums_(At<const char*>(engine, RvaAreaFrustums)),
          viewFrustum_(engine + RvaViewFrustum), byArea_(!At<bool>(engine, RvaNoAreaFrustums))
    {
    }

    bool PotentiallyVisible(const char* node) const { return At<int>(node, node::VisFrame) == visFrame_; }

    // CullNode and CullBox. Takes the planes the box is inside of out of `planes`.
    bool Culls(const char* node, int& planes)
    {
        const char* frustum = viewFrustum_;
        const int area = At<int16_t>(node, node::Area);
        if (byArea_ && area > 0)
        {
            if (!(areaBits_[area >> 3] & 1 << (area & 7))) return true;
            if (planes >= 0) planes = AllSidesOfArea;
            frustum = areaFrustums_ + static_cast<size_t>(area) * frustum::Size;
        }
        if (sidesOf_ != frustum)
        {
            sides_ = Sides::Of(frustum);
            sidesOf_ = frustum;
        }

        const float* const centre = &At<float>(node, node::Centre);
        const float* const extents = &At<float>(node, node::Extents);
        const __m128 distance = _mm_sub_ps(Dot(centre, sides_.x, sides_.y, sides_.z), sides_.distance);
        const __m128 reach = Dot(extents, sides_.absoluteX, sides_.absoluteY, sides_.absoluteZ);
        const int touched = _mm_movemask_ps(_mm_cmpge_ps(_mm_add_ps(reach, distance), _mm_setzero_ps()));
        const int inside = _mm_movemask_ps(_mm_cmpge_ps(_mm_sub_ps(distance, reach), _mm_setzero_ps()));
        const int tested = planes & AllSides;
        if (tested & ~touched) return true;
        planes = (planes & Inside) | (tested & ~inside);
        return false;
    }

private:
    // The side planes of a frustum, one component of all four in each register.
    struct Sides
    {
        __m128 x, y, z, distance, absoluteX, absoluteY, absoluteZ;

        static Sides Of(const char* frustum)
        {
            Sides s;
            s.x = _mm_loadu_ps(&At<float>(frustum, 0));
            s.y = _mm_loadu_ps(&At<float>(frustum, plane::Size));
            s.z = _mm_loadu_ps(&At<float>(frustum, 2 * plane::Size));
            s.distance = _mm_loadu_ps(&At<float>(frustum, 3 * plane::Size));
            _MM_TRANSPOSE4_PS(s.x, s.y, s.z, s.distance);
            const float* const n = &At<float>(frustum, frustum::AbsoluteNormals);
            s.absoluteX = _mm_setr_ps(n[0], n[3], n[6], n[9]);
            s.absoluteY = _mm_setr_ps(n[1], n[4], n[7], n[10]);
            s.absoluteZ = _mm_setr_ps(n[2], n[5], n[8], n[11]);
            return s;
        }
    };

    static __m128 Dot(const float* v, __m128 x, __m128 y, __m128 z)
    {
        return _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_load1_ps(v + 1), y), _mm_mul_ps(_mm_load1_ps(v), x)), _mm_mul_ps(_mm_load1_ps(v + 2), z));
    }

    int visFrame_;
    const uint8_t* areaBits_;
    const char* areaFrustums_;
    const char* viewFrustum_;
    bool byArea_;
    const char* sidesOf_ = nullptr;   // the frustum in sides_
    Sides sides_ = {};
};

// ---- the world list ---------------------------------------------------------------------------------------------

class WorldWalk
{
public:
    WorldWalk(char* engine, char* list)
        : view_(engine), list_(list), seen_(At<uint32_t*>(list, list::SeenSurfaces)), onlyLeaf_(At<int>(engine, RvaOnlyLeaf)),
          markSurfaces_(At<bool>(engine, RvaMarkSurfaces)), drawLeafSurfaces_(At<bool>(engine, RvaDrawLeafSurfaces)),
          addLeaf_(reinterpret_cast<AddLeafFn*>(engine + RvaAddLeaf)), addDisplacements_(reinterpret_cast<AddLeafFn*>(engine + RvaAddDisplacements)),
          addSurface_(reinterpret_cast<AddSurfaceFn*>(engine + RvaAddSurface)), shipped_(reinterpret_cast<WorldFn*>(engine + WalkNodes.rva))
    {
        const char* const from = At<const char*>(engine, lightmarks::RvaWorld);
        surfaces_ = At<char*>(from, world::Surfaces);
        surfaceCount_ = At<uint32_t>(from, world::SurfaceCount);
        marks_ = At<char* const*>(from, world::MarkSurfaces);
        leaves_ = At<const char*>(from, world::Leaves);
        memcpy(eye_, engine + RvaEye, sizeof eye_);
    }

    // The engine tests each index against the list's bits; one test does when there is a bit for every surface.
    bool Usable() const { return At<uint16_t>(list_, list::SeenCount) >= surfaceCount_; }

    void Walk(char* node, int planes)
    {
        for (;;)
        {
            const int contents = At<int>(node, node::Contents);
            if (contents == Solid || !view_.PotentiallyVisible(node)) return;
            if (planes != Inside)
            {
                if (contents == InsideNode) planes = Inside;
                else if (contents >= PlainNode && (planes || At<int16_t>(node, node::Area) > 0) && view_.Culls(node, planes)) return;
            }
            if (contents >= 0) return VisitLeaf(node);

            const size_t side = SideOf(node, eye_);
            char* const beyond = Child(node, side ^ 1);
            Prefetch(beyond);
            Walk(Child(node, side), planes);
            if (!AddNodeSurfaces(node, side)) return shipped_(list_, node, planes);
            node = beyond;
        }
    }

private:
    // The surfaces that lie on the node, face the eye and were seen from a leaf. false: the map names one that does not exist, which the
    // engine's walk reports as a fatal error.
    bool AddNodeSurfaces(const char* node, size_t side)
    {
        uint32_t index = At<uint16_t>(node, node::FirstSurface);
        if (index >= surfaceCount_) index = 0;
        const uint32_t end = index + At<uint16_t>(node, node::SurfaceCount);
        if (end > surfaceCount_) return false;
        for (; index < end; index++)
        {
            if (!(seen_[index / 32] >> index % 32 & 1)) continue;
            char* const added = surfaces_ + index * surface::Size;
            const uint32_t flags = At<uint32_t>(added, surface::Flags);
            if (flags & SeenFromBothSides || !!(flags & FacesBack) == !!side) addSurface_(list_, added);
        }
        return true;
    }

    void VisitLeaf(char* leaf)
    {
        char* const* const marks = marks_ + At<uint16_t>(leaf, leaf::FirstMark);
        _mm_prefetch(reinterpret_cast<const char*>(marks), _MM_HINT_T0);
        addLeaf_(list_, leaf);
        if (onlyLeaf_ >= 0 && LeafIndex(leaves_, leaf) != onlyLeaf_) return;
        addDisplacements_(list_, leaf);
        if (!markSurfaces_) return;
        const int onNodes = At<int16_t>(leaf, leaf::NodeMarkCount), count = At<uint16_t>(leaf, leaf::MarkCount);
        int i = 0;
        for (; i < onNodes; i++) MarkSeen(marks[i]);
        if (!drawLeafSurfaces_) return;
        for (; i < count; i++)
        {
            char* const added = marks[i];
            if (!MarkSeen(added)) continue;
            constexpr float FarthestBehind = -0.01f;
            if (At<uint32_t>(added, surface::Flags) & LeafSeenFromBothSides || DistanceTo(At<const float*>(added, surface::Plane), eye_) >= FarthestBehind)
                addSurface_(list_, added);
        }
    }

    // Whether the surface had no mark yet.
    bool MarkSeen(const char* marked)
    {
        // An exact division by 40: by 8, then times the inverse of 5.
        static_assert(surface::Size == 40);
        constexpr uint64_t InverseOf5 = 0xCCCCCCCCCCCCCCCDull;
        const uint32_t index = static_cast<uint32_t>((static_cast<uint64_t>(marked - surfaces_) >> 3) * InverseOf5);
        uint32_t& word = seen_[index / 32];
        const uint32_t before = word;
        word |= 1u << index % 32;
        return word != before;
    }

    View view_;
    char* list_;
    uint32_t* seen_;
    char* surfaces_;
    uint32_t surfaceCount_;
    char* const* marks_;
    const char* leaves_;
    float eye_[3];
    int onlyLeaf_;
    bool markSurfaces_, drawLeafSurfaces_;
    AddLeafFn* addLeaf_;
    AddLeafFn* addDisplacements_;
    AddSurfaceFn* addSurface_;
    WorldFn* shipped_;
};

// In place of the call of WalkNodes for a view.
inline void WalkWorld(char* list, char* root, int planes)
{
    WorldWalk walk(g_engine, list);
    if (walk.Usable()) walk.Walk(root, planes);
    else reinterpret_cast<WorldFn*>(g_engine + WalkNodes.rva)(list, root, planes);
}

// ---- water in view ----------------------------------------------------------------------------------------------

class WaterSearch
{
public:
    explicit WaterSearch(const char* engine) : view_(engine), leaves_(At<const char*>(At<const char*>(engine, lightmarks::RvaWorld), world::Leaves)) {}

    static bool HasWater(const char* leaf) { return At<int16_t>(leaf, leaf::Water) != NoWater && !(At<int>(leaf, node::Contents) & WaterNotDrawn); }

    // Whether the walk gets to a leaf: it does when no node above it stops it.
    bool Reaches(const char* leaf)
    {
        for (const char* node = leaf; node; node = At<const char*>(node, node::Parent))
        {
            int planes = AllSides;
            if (!view_.PotentiallyVisible(node) || view_.Culls(node, planes)) return false;
        }
        return true;
    }

    bool Walk(const char* node, WaterQuery& query)
    {
        for (;;)
        {
            const int contents = At<int>(node, node::Contents);
            int planes = AllSides;
            if (contents == Solid || !view_.PotentiallyVisible(node) || view_.Culls(node, planes)) return true;
            if (contents >= 0)
            {
                if (!HasWater(node)) return true;
                query.water = At<int16_t>(node, leaf::Water);
                query.leaf = LeafIndex(leaves_, node);
                return false;
            }
            const size_t side = SideOf(node, query.eye);
            const char* const beyond = Child(node, side ^ 1);
            Prefetch(beyond);
            if (!Walk(Child(node, side), query)) return false;
            node = beyond;
        }
    }

private:
    View view_;
    const char* leaves_;
};

struct Report
{
    uint64_t searches, withoutWalk;   // since the last report
};
inline Report g_report;
inline std::vector<const char*> g_waterLeaves;   // of g_waterWorld
inline const char* g_waterWorld;                 // null: to be listed at the next search

inline void ListWaterLeaves(const char* from)
{
    g_waterLeaves.clear();
    const char* const leaves = At<const char*>(from, world::Leaves);
    for (int i = 0, count = At<int>(from, world::LeafCount); i < count; i++)
    {
        const char* const leaf = leaves + static_cast<size_t>(i) * leaf::Size;
        if (At<int>(leaf, node::Contents) != Solid && WaterSearch::HasWater(leaf)) g_waterLeaves.push_back(leaf);
    }
    g_waterWorld = from;
}

// In place of the call of FindWater.
inline bool SearchWater(WaterQuery* query, char* root)
{
    const char* const from = At<const char*>(g_engine, lightmarks::RvaWorld);
    if (g_waterWorld != from) ListWaterLeaves(from);
    g_report.searches++;
    WaterSearch search(g_engine);
    for (const char* const leaf : g_waterLeaves)
        if (search.Reaches(leaf)) return search.Walk(root, *query);
    g_report.withoutWalk++;
    return true;
}

// In place of the only call of Mod_LoadLeafs, which fills in the leaves and their water.
inline void LoadLeaves()
{
    g_waterWorld = nullptr;
    reinterpret_cast<LoadLeavesFn*>(g_engine + lightmarks::LoadLeaves.rva)();
}

// ---- in the engine ----------------------------------------------------------------------------------------------

struct CallSite
{
    size_t rva, shipped;
    const void* target;
    enginepatch::CallPatch patch;
};
inline CallSite g_calls[] = {
    { RvaLoadLeavesCall, lightmarks::LoadLeaves.rva, reinterpret_cast<const void*>(&LoadLeaves), {} },
    { RvaWaterCall, FindWater.rva, reinterpret_cast<const void*>(&SearchWater), {} },
    { RvaWorldCall, WalkNodes.rva, reinterpret_cast<const void*>(&WalkWorld), {} },
};

inline bool Installed() { return g_calls[0].patch.Installed(); }

// Game thread, not under a map load.
inline const char* Remove()
{
    const char* why = nullptr;
    for (CallSite& call : g_calls)
        if (const char* const failed = call.patch.Remove()) why = failed;
    g_waterWorld = nullptr;
    return why;
}

// Game thread, between frames. nullptr when installed, else why not.
inline const char* Install(unsigned char* engine)
{
    for (const FunctionSite& site : { BuildWorldList, WalkNodes, WalkLeaf, GetVisibleWater, FindWater, CullNode, CullBox, lightmarks::LoadLeaves, lightmarks::LoadNodes })
        if (!enginepatch::MatchesBuild(engine, site)) return "a function differs from the known build (or is already rewritten)";
    for (const CallSite& call : g_calls)
        if (!enginepatch::CallsFunction(engine, call.rva, call.shipped)) return "a call differs from the known build";
    // Kept for the life of the process, as another module may have copied the calls.
    static unsigned char* const stubs = enginepatch::AllocateNear(engine, std::size(g_calls) * enginepatch::AbsoluteJumpSize);
    if (!stubs) return "no memory near the module";

    g_engine = reinterpret_cast<char*>(engine);
    unsigned char* stub = stubs;
    for (CallSite& call : g_calls)
    {
        if (!call.patch.Write(engine + call.rva, stub, call.target))
        {
            Remove();
            return "a code page could not be unprotected";
        }
        stub += enginepatch::AbsoluteJumpSize;
    }
    return nullptr;
}
}
