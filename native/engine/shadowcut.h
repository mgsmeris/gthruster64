// Shadows on terrain, cut against the displacement's triangles by several threads.
//
// A shadow on a displacement is a decal. CDispInfo's D8890 answers how many vertices and indices a decal has. The first time it is asked
// it cuts the shadow: it marks the nodes of the displacement that the shadow's box touches (D4480), then clips every triangle of the
// marked nodes to the four sides of the shadow's texture, to its near side and to up to four planes of its own (DAC80, D69B0, 14D6D0),
// and allocates a fragment for each polygon that is left (D8140). A view of a new place cuts all its decals in one frame, and a shadow
// that moves is cut again every frame.
//
//   CutDecal      D8890 rewritten: the same floating-point operations in the same order, without the lists of pointers and the global
//                 state between the steps, and with each vertex of the displacement projected once per decal.
//   RenderList    takes the place of the call of RenderShadowList (150120) in RenderShadows. Before the first list of a call it cuts the
//                 uncut decals of all its lists with the frame helpers, into memory of ours. D8890 hands each result to the engine when it
//                 is asked for that decal, so fragments are made on the game thread, in the engine's order and for the same decals.
//
// The corners of a fragment are a block of the engine's allocator, which any thread may use. The thread that cuts a polygon allocates and
// fills its block; making the fragment then only links it.
//
// A result is used only if the decal is still uncut, on the same displacement, and the shadow's numbers are those it was cut with.
// Helpers read engine memory that only the game thread writes, while the game thread waits for them, and write only to ours and to new blocks.
#pragma once
#include "detour.h"
#include "../core/g64core.h"

#include <emmintrin.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <vector>

namespace shadowcut
{
using enginepatch::At;
using enginepatch::FunctionSite;

constexpr FunctionSite CutDecalSite = { 0xD8890, 0xE3, 0xF07847AB2C03A277ull };
constexpr size_t CutDecalMoved = 5;   // mov [rsp+8], rbx
constexpr FunctionSite RenderListSite = { 0x150120, 0x730, 0xF1904417283DDA06ull };
// What D8890 reaches and is rewritten with it, or what is relied on. The entries of 150850 (shadowstat.h) and D8140 (dispshadow.h) have
// hooks of ours: those two are compared behind them.
constexpr FunctionSite Relied[] = {
    { 0xD4480, 0x109, 0x9776D9154E46175Full },    // marks the nodes a shadow touches
    { 0xD4590, 0x636, 0xFDA3C11C1DAC0E26ull },    // the same for one node and those below it
    { 0xD2F00, 0x11C, 0x8F831323CC10F7E7ull },    // projects a vertex for it
    { 0xDAC80, 0x1AC, 0xCB4ECEA25BB3117Full },    // cuts the triangles of a node and those below it
    { 0xD69B0, 0x3C2, 0x533882912AB56CADull },    // cuts one triangle
    { 0xD8145, 0x1EE, 0x5D8B9CE0A0CA0C84ull },    // makes a fragment
    { 0xD7D30, 0x22C, 0x7C822CF5FAF8E35Bull },    // its entry in the pool
    { 0xD8670, 0x138, 0x0634507E554B7A6Dull },    // gives the fragments of a decal back
    { 0x1EA1F0, 0x1F, 0x5C642E960F4C73B3ull },    // operator new and operator delete
    { 0x1EA210, 0x1F, 0x432D1F7CA0395F73ull },
    { 0x14C9E0, 0xF, 0x683178A66C52EACCull },     // the shadow manager's: the shadow of a number
    { 0x14DA90, 0x36, 0x32825735E706FB25ull },    // its ProjectAndClipVertices
    { 0x14D6D0, 0x3BC, 0x35EF62A4B916E11Cull },
    { 0x14E240, 0x500, 0xF9895F2B73E71B29ull },   // projects the corners
    { 0x145960, 0x285, 0x7453A9E13554897Cull },   // clips to y < 1
    { 0x145030, 0x26B, 0xF4A7DB2A4254F811ull },   // to y > 0
    { 0x1452A0, 0x26B, 0x6725C090017B46B5ull },   // to x > 0
    { 0x1456E0, 0x275, 0x2DBD4B13E7A90436ull },   // to x < 1
    { 0x144E50, 0xD7, 0x77AE4C4F39221680ull },    // where an edge crosses the near side
    { 0x149F30, 0x7A, 0x767219E84380F7D8ull },    // keeps such a corner on the texture's border
    { 0x145510, 0x1CD, 0xB5D669A3641216E5ull },   // clips to a plane
    { 0x144F30, 0xFE, 0x5730959928646D61ull },
    { 0x191A70, 0x6A, 0x7B447B430821864Dull },    // where a ray meets a plane
    { 0x14C690, 0x2EA, 0xFC6D7D60415A57A9ull },   // gathers the decals of a list, which asks D8890
    { 0x150857, 0xFA, 0x34D8DA03144A50F6ull },    // RenderShadows
};
constexpr size_t RvaRenderListCall = 0x1508FB, RvaMakeFragment = 0xD8140, RvaTakeEntry = 0xD7D30, RvaNew = 0x1EA1F0, RvaDelete = 0x1EA210;
constexpr size_t RvaShadowManager = 0x4D9088, RvaDecals = 0x4D7CF8, RvaFragmentPool = 0x4D7D20;

namespace decal
{
constexpr size_t Nodes = 0, NodesSize = 12, Flags = 0xC, VertexCount = 0xE, TriangleCount = 0x10, Shadow = 0x14, FirstFragment = 0x16, Size = 0x1C;
constexpr uint8_t NodesMarked = 1, OfShadow = 2, TouchesNothing = 4, Cut = 8;
}
// An entry of the pool, and the first and last entry the pool notes.
namespace fragment { constexpr size_t Corners = 0, Vertices = 8, Previous = 0x10, Next = 0x12, Size = 0x18; }
namespace pool { constexpr size_t Entries = 0, First = 0x10, Last = 0x12; }
namespace displacement
{
constexpr size_t FirstVertex = 0x38, PositionStep = 0x40, NormalStep = 0x4C, Positions = 0x98, Normals = 0xB0, Indices = 0x130, IndexStep = 0x140;
constexpr size_t ActiveVertices = 0x198, Power = 0x20C, Grid = 0x260, NodeTriangles = 0x2E0;
}
// What all displacements of one power share.
namespace grid
{
constexpr size_t EdgeVertices = 0x08, ChildNodes = 0x10, CornerVertices = 0x18, Root = 0x38, Side = 0x3C, NodesBelowChild = 0x50;
constexpr size_t PerVertex = 4;   // entries of two 16-bit numbers in the first three tables
}
namespace manager
{
constexpr size_t Shadows = 0x10, ListEntries = 0x40, Queue = 0xC0, QueueCount = 0xD0;
constexpr size_t ShadowSize = 0x160, ShadowFade = 0x5C, EntrySize = 0x20;
constexpr size_t EntrySurface = 0, EntryShadow = 0x10, EntryDisplacementDecal = 0x12, EntryNext = 0x16, SurfaceDisplacement = 0x1C;
constexpr uint8_t Invisible = 0xFF;
}

constexpr uint16_t NoHandle = 0xFFFF;
constexpr int MostVertices = 289, MostNodes = 85;   // of a displacement of power 4
constexpr int MostPoints = 48;                      // of one polygon while it is clipped, those cut off included; at the limit a step is left out

// What the cut reads of a shadow.
struct ShadowNumbers
{
    static constexpr size_t PlaneCountAt = 0xF8, NormalsAt = 0xFC, DistancesAt = 0x12C, MostPlanes = 4;
    float toTexture[3][4];   // rows; x and y are 0 to 1 within the texture, z is the distance from the near side
    float farthest;          // z
    uint32_t planeCount;
    float normals[MostPlanes][3], distances[MostPlanes];

    static ShadowNumbers Of(const char* shadow)
    {
        ShadowNumbers n;
        memcpy(n.toTexture, shadow, sizeof n.toTexture);
        n.farthest = At<float>(shadow, 0x44);
        n.planeCount = At<uint16_t>(shadow, PlaneCountAt);
        memcpy(n.normals, shadow + NormalsAt, sizeof n.normals);
        memcpy(n.distances, shadow + DistancesAt, sizeof n.distances);
        return n;
    }
    bool operator==(const ShadowNumbers& other) const { return !memcmp(this, &other, sizeof *this); }
};
static_assert(sizeof(ShadowNumbers) == 30 * sizeof(float));   // without gaps

// A corner of a polygon: in the world, and projected by the shadow. The fourth numbers are not used.
struct Point
{
    alignas(16) float position[4];
    alignas(16) float texture[4];
    // One bit for each side of the shadow's volume it lies inside of (InsideOf). A NaN is inside of the sides at 0 and outside of those
    // at 1, as in the engine.
    uint32_t inside;
};
enum : uint32_t { RightOf0 = 1, Above0 = 2, BehindNear = 4, LeftOf1 = 8, Below1 = 16, AllSides = 31 };

inline uint32_t InsideOf(__m128 texture)
{
    const int notAt0 = ~_mm_movemask_ps(_mm_cmple_ps(texture, _mm_setzero_ps())) & 7;
    const int within1 = _mm_movemask_ps(_mm_cmplt_ps(texture, _mm_set1_ps(1.0f))) & 3;
    return static_cast<uint32_t>(notAt0 | within1 << 3);
}

// A corner as the engine keeps it in a fragment.
struct FragmentVertex { float position[3], texture[3]; };
static_assert(sizeof(FragmentVertex) == 0x18);

inline __m128 Load3(const float* v) { return _mm_movelh_ps(_mm_castpd_ps(_mm_load_sd(reinterpret_cast<const double*>(v))), _mm_load_ss(v + 2)); }

// The shadow's projection by columns.
class Projection
{
public:
    explicit Projection(const ShadowNumbers& shadow)
    {
        __m128 rows[4] = { _mm_loadu_ps(shadow.toTexture[0]), _mm_loadu_ps(shadow.toTexture[1]), _mm_loadu_ps(shadow.toTexture[2]), _mm_setzero_ps() };
        _MM_TRANSPOSE4_PS(rows[0], rows[1], rows[2], rows[3]);
        std::copy(rows, rows + 4, columns_);
    }
    __m128 operator()(__m128 v) const
    {
        const __m128 x = _mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 0, 0, 0)), y = _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1)), z = _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 2, 2, 2));
        return _mm_add_ps(_mm_add_ps(_mm_mul_ps(y, columns_[1]), _mm_mul_ps(x, columns_[0])), _mm_add_ps(_mm_mul_ps(z, columns_[2]), columns_[3]));
    }

private:
    __m128 columns_[4];
};

// ---------------------------------------------------------------- clipping a triangle

inline float Dot(const float* normal, const float* v) { return (normal[1] * v[1] + normal[0] * v[0]) + normal[2] * v[2]; }

inline Point Between(const Point& from, const Point& to, float share)
{
    const __m128 s = _mm_set1_ps(share);
    const auto mix = [s](const float* a, const float* b) { return _mm_add_ps(_mm_mul_ps(_mm_sub_ps(_mm_load_ps(b), _mm_load_ps(a)), s), _mm_load_ps(a)); };
    Point p;
    _mm_store_ps(p.position, mix(from.position, to.position));
    const __m128 texture = mix(from.texture, to.texture);
    _mm_store_ps(p.texture, texture);
    p.inside = InsideOf(texture);
    return p;
}

// The sides of the shadow's volume, each with what lies inside and where an edge that leaves it or comes in is cut.
template <int Axis>
struct SideAtZero
{
    bool Inside(const Point& p) const { return p.inside & RightOf0 << Axis; }
    Point Crossing(const Point& from, const Point& to) const
    {
        return Between(from, to, from.texture[Axis] / (from.texture[Axis] - to.texture[Axis]));
    }
};
template <int Axis>
struct SideAtOne
{
    bool Inside(const Point& p) const { return p.inside & LeftOf1 << Axis; }
    Point Crossing(const Point& from, const Point& to) const
    {
        return Between(from, to, (1.0f - from.texture[Axis]) / (to.texture[Axis] - from.texture[Axis]));
    }
};
struct NearSide : SideAtZero<2>
{
    // Where the corner that is cut off lies on the texture's border, so does the new one.
    Point Crossing(const Point& from, const Point& to) const
    {
        constexpr double OnBorder = 0.001;
        Point p = SideAtZero<2>::Crossing(from, to);
        const Point& cutOff = Inside(from) ? to : from;
        for (const int axis : { 0, 1 })
        {
            const float at = cutOff.texture[axis];
            if (std::abs(at) < OnBorder) p.texture[axis] = 0.0f;
            else if (std::abs(at - 1.0f) < OnBorder) p.texture[axis] = 1.0f;
        }
        return p;
    }
};
struct ShadowPlane
{
    const float* normal;
    float distance;
    bool Inside(const Point& p) const { return distance > Dot(normal, p.position); }
    Point Crossing(const Point& from, const Point& to) const
    {
        const float along[3] = { to.position[0] - from.position[0], to.position[1] - from.position[1], to.position[2] - from.position[2] };
        const float approach = Dot(normal, along);
        const bool meets = approach < 0.0f || approach > 0.0f;
        return Between(from, to, meets ? (distance - Dot(normal, from.position)) / approach : 0.0f);
    }
};

class Polygon
{
public:
    Polygon(const Point& a, const Point& b, const Point& c)
    {
        lists_[0][0] = a;
        lists_[0][1] = b;
        lists_[0][2] = c;
    }
    int Count() const { return count_; }
    const Point* Points() const { return lists_[current_]; }

    template <class Side>
    void Clip(const Side& side)
    {
        const Point* const from = lists_[current_];
        uint64_t inside = 0;
        for (int i = 0; i < count_; i++) inside |= static_cast<uint64_t>(side.Inside(from[i])) << i;
        if (inside == (1ull << count_) - 1) return;
        if (!inside) { count_ = 0; return; }

        Point* const to = lists_[current_ ^ 1];
        int kept = 0, made = made_, previous = count_ - 1;
        for (int i = 0; i < count_; previous = i++)
        {
            const bool now = inside >> i & 1, before = inside >> previous & 1;
            if (now != before)
            {
                if (made == MostPoints) { made_ = made; return; }
                made++;
                to[kept++] = side.Crossing(from[previous], from[i]);
            }
            if (now) to[kept++] = from[i];
        }
        made_ = made;
        count_ = kept;
        current_ ^= 1;
    }

private:
    Point lists_[2][MostPoints];
    int current_ = 0, count_ = 3;
    int made_ = 3;   // corners so far, the first three included
};

// ---------------------------------------------------------------- cutting one decal

inline unsigned char* g_engine;

inline FragmentVertex* NewVertices(int count)
{
    return static_cast<FragmentVertex*>(reinterpret_cast<void* (*)(size_t)>(g_engine + RvaNew)(static_cast<size_t>(count) * sizeof(FragmentVertex)));
}
inline void DeleteVertices(FragmentVertex* vertices) { reinterpret_cast<void (*)(void*)>(g_engine + RvaDelete)(vertices); }

// A polygon that is left of a triangle, in a block of the engine's allocator.
struct Piece
{
    FragmentVertex* vertices;
    int corners;
};

// One decal and its cut. The pieces are noted by the thread that cut it.
struct Cutting
{
    char* displacement;
    uint16_t decal;
    uint8_t flags;                       // as the decal had them
    std::array<uint32_t, 3> nodes;       // one bit each: the shadow touches it. The decal's own if it has them already
    ShadowNumbers shadow;

    bool understood;                     // false: a displacement the rewrite does not cover, which the engine cuts
    bool touches;
    int thread;
    size_t firstPiece, pieceCount;
};

// The working memory of a thread.
class Cutter
{
public:
    Cutter() = default;
    Cutter(Cutter&&) = default;
    Cutter& operator=(Cutter&&) = default;
    ~Cutter() { Drop(0); }

    // The pieces of all decals cut so far. Who takes a block leaves null.
    std::vector<Piece>& Pieces() { return pieces_; }
    // Forgets the pieces from `first` on, with the blocks nobody took.
    void Drop(size_t first)
    {
        for (size_t i = first; i < pieces_.size(); i++)
            if (pieces_[i].vertices) DeleteVertices(pieces_[i].vertices);
        pieces_.resize(first);
    }

    void Cut(Cutting& c, int thread)
    {
        c.thread = thread;
        c.firstPiece = pieces_.size();
        cutting_ = &c;
        displacement_ = c.displacement;
        grid_ = At<const char*>(displacement_, displacement::Grid);
        side_ = At<int>(grid_, grid::Side);
        power_ = At<int>(displacement_, displacement::Power);
        understood_ = true;
        BeginDecal();

        const Projection project(c.shadow);
        const int root = VertexOf(grid_ + grid::Root);
        if (c.flags & decal::NodesMarked) c.touches = !(c.flags & decal::TouchesNothing);
        else
        {
            c.nodes = {};
            c.touches = MarkNodes(project);
        }
        if (c.touches && understood_) CutNode(project, root, 0, 0);
        c.understood = understood_;
        if (!understood_) Drop(c.firstPiece);
        c.pieceCount = pieces_.size() - c.firstPiece;
    }

private:
    // A projected vertex of the displacement.
    struct Corner
    {
        Point point;
        uint32_t outside;   // the sides it is beyond, for triangles of which nothing can be left
        bool beforeFar;
    };

    void BeginDecal()
    {
        if (++use_ != 0) return;
        cornerUse_.fill(0);
        use_ = 1;
    }

    int VertexOf(const char* entry) const { return At<int16_t>(entry, 2) * side_ + At<int16_t>(entry, 0); }
    bool CheckVertex(int vertex)
    {
        if (static_cast<unsigned>(vertex) < MostVertices) return true;
        understood_ = false;
        return false;
    }

    // The nodes of a displacement without nodes below them, with the nine vertices whose box stands for the node. They follow from the
    // engine's tables, which are made once for each power.
    struct Leaf
    {
        std::array<uint16_t, 9> vertices;
        std::array<uint8_t, 4> path;   // the node of each level from the root to this one
    };
    struct Shape
    {
        const char* grid = nullptr;
        std::vector<Leaf> leaves;
    };
    static constexpr int MostPower = 4;

    const Shape* ShapeOfGrid()
    {
        if (power_ < 1 || power_ > MostPower || side_ != (1 << power_) + 1) return nullptr;
        Shape& shape = shapes_[static_cast<size_t>(power_) - 1];
        if (shape.grid == grid_) return &shape;
        shape = {};
        if (!AddLeaves(shape, VertexOf(grid_ + grid::Root), 0, 0, {})) return nullptr;
        shape.grid = grid_;
        return &shape;
    }
    bool AddLeaves(Shape& shape, int vertex, int node, int level, std::array<uint8_t, 4> path)
    {
        if (!CheckVertex(vertex) || node >= MostNodes) return false;
        path[static_cast<size_t>(level)] = static_cast<uint8_t>(node);
        const size_t entry = static_cast<size_t>(vertex) * grid::PerVertex * 4;
        if (level + 1 < power_)
        {
            const char* child = At<const char*>(grid_, grid::ChildNodes) + entry;
            int childNode = node + 1;
            for (int i = 0; i < 4; i++, child += 4, childNode += At<int>(grid_, grid::NodesBelowChild + static_cast<size_t>(level) * 4))
                if (!AddLeaves(shape, VertexOf(child), childNode, level + 1, path)) return false;
            return true;
        }
        Leaf leaf = { { static_cast<uint16_t>(vertex) }, path };
        size_t count = 1;
        for (size_t i = 0; i < grid::PerVertex; i++)
            for (const size_t table : { grid::EdgeVertices, grid::CornerVertices })
            {
                const int around = VertexOf(At<const char*>(grid_, table) + entry + i * 4);
                if (!CheckVertex(around) || around >= side_ * side_) return false;
                leaf.vertices[count++] = static_cast<uint16_t>(around);
            }
        shape.leaves.push_back(leaf);
        return true;
    }

    // Notes the nodes whose box the shadow touches, with those above them. Whether there are any.
    bool MarkNodes(const Projection& project)
    {
        const Shape* const shape = ShapeOfGrid();
        if (!shape) return understood_ = false;
        const char* at = At<const char*>(displacement_, displacement::Positions);
        const ptrdiff_t step = At<int>(displacement_, displacement::PositionStep);
        for (int i = 0; i < side_ * side_; i++, at += step) nodePoints_[static_cast<size_t>(i)] = project(Load3(&At<float>(at, 0)));

        bool any = false;
        for (const Leaf& leaf : shape->leaves)
        {
            if (!Touches(leaf)) continue;
            any = true;
            for (int level = 0; level < power_; level++)
            {
                const uint8_t node = leaf.path[static_cast<size_t>(level)];
                cutting_->nodes[node >> 5] |= 1u << (node & 31);
            }
        }
        return any;
    }
    bool Touches(const Leaf& leaf) const
    {
        __m128 low = nodePoints_[leaf.vertices[0]], high = low;
        for (size_t i = 1; i < leaf.vertices.size(); i++)
        {
            const __m128 point = nodePoints_[leaf.vertices[i]];
            low = _mm_min_ps(point, low);
            high = _mm_max_ps(point, high);
        }
        const float farthest = cutting_->shadow.farthest;
        constexpr int All = 7;
        return !(_mm_movemask_ps(_mm_cmpgt_ps(low, _mm_setr_ps(1.0f, 1.0f, farthest, 1.0f))) & All)
            && (_mm_movemask_ps(_mm_cmpge_ps(high, _mm_setzero_ps())) & All) == All;
    }

    void CutNode(const Projection& project, int vertex, int node, int level)
    {
        if (!(cutting_->nodes[static_cast<size_t>(node) >> 5] >> (node & 31) & 1)) return;
        constexpr uint8_t TrianglesBelow = 1;
        struct Triangles { uint16_t first; uint8_t indexCount, flags; };
        const Triangles& triangles = At<const Triangles>(At<const char*>(displacement_, displacement::NodeTriangles), static_cast<size_t>(node) * sizeof(Triangles));

        if (level + 1 < power_ && triangles.flags & TrianglesBelow)
        {
            const char* child = At<const char*>(grid_, grid::ChildNodes) + static_cast<size_t>(vertex) * grid::PerVertex * 4;
            int childNode = node + 1;
            for (int i = 0; i < 4; i++, child += 4, childNode += At<int>(grid_, grid::NodesBelowChild + static_cast<size_t>(level) * 4))
            {
                const int childVertex = VertexOf(child);
                if (!CheckVertex(childVertex) || childNode >= MostNodes) { understood_ = false; return; }
                if (At<uint32_t>(displacement_, displacement::ActiveVertices + static_cast<size_t>(childVertex >> 5) * 4) >> (childVertex & 31) & 1)
                    CutNode(project, childVertex, childNode, level + 1);
            }
        }
        for (int i = 0; i < triangles.indexCount && understood_; i += 3) CutTriangle(project, triangles.first + i);
    }

    const Corner* CornerAt(const Projection& project, int index)
    {
        const uint16_t* const indices = At<const uint16_t*>(displacement_, displacement::Indices);
        const int vertex = indices[index * At<uint8_t>(displacement_, displacement::IndexStep)] - At<int>(displacement_, displacement::FirstVertex);
        if (!CheckVertex(vertex)) return nullptr;
        Corner& corner = corners_[static_cast<size_t>(vertex)];
        if (cornerUse_[vertex] == use_) return &corner;
        cornerUse_[vertex] = use_;

        // Shadows lie a little above the terrain.
        constexpr float AboveTerrain = 0.1f;
        const float* const position = &At<float>(At<const char*>(displacement_, displacement::Positions), static_cast<ptrdiff_t>(vertex) * At<int>(displacement_, displacement::PositionStep));
        const float* const normal = &At<float>(At<const char*>(displacement_, displacement::Normals), static_cast<ptrdiff_t>(vertex) * At<int>(displacement_, displacement::NormalStep));
        const __m128 raised = _mm_add_ps(_mm_mul_ps(Load3(normal), _mm_set1_ps(AboveTerrain)), Load3(position));
        const __m128 projected = project(raised);
        _mm_store_ps(corner.point.position, raised);
        _mm_store_ps(corner.point.texture, projected);

        // A polygon whose corners are all beyond one side has nothing left. Up to this size that also holds for the rounded corners the
        // steps before it make: 1 - x and the sum that gives x back are exact.
        constexpr float ExactBelow = 8388608.0f;
        const __m128 exact = _mm_cmple_ps(projected, _mm_set1_ps(ExactBelow));
        const __m128 beyond1 = _mm_and_ps(_mm_cmpge_ps(projected, _mm_set1_ps(1.0f)), exact);
        corner.point.inside = InsideOf(projected);
        corner.outside = (~corner.point.inside & (RightOf0 | Above0 | BehindNear)) | static_cast<uint32_t>(_mm_movemask_ps(beyond1) & 3) << 3;
        corner.beforeFar = cutting_->shadow.farthest > corner.point.texture[2];
        return &corner;
    }

    void CutTriangle(const Projection& project, int firstIndex)
    {
        const Corner* const a = CornerAt(project, firstIndex);
        const Corner* const b = CornerAt(project, firstIndex + 1);
        const Corner* const c = CornerAt(project, firstIndex + 2);
        if (!a || !b || !c) return;
        if (!(a->beforeFar || b->beforeFar || c->beforeFar) || a->outside & b->outside & c->outside) return;

        Polygon polygon(a->point, b->point, c->point);
        if ((a->point.inside & b->point.inside & c->point.inside) != AllSides)
        {
            polygon.Clip(SideAtOne<1>());
            polygon.Clip(SideAtZero<1>());
            polygon.Clip(SideAtZero<0>());
            polygon.Clip(SideAtOne<0>());
            polygon.Clip(NearSide());
        }
        const ShadowNumbers& shadow = cutting_->shadow;
        for (uint32_t i = 0; i < shadow.planeCount; i++) polygon.Clip(ShadowPlane{ shadow.normals[i], shadow.distances[i] });
        if (polygon.Count() >= 3) Keep(polygon.Points(), polygon.Count());
    }

    void Keep(const Point* points, int corners)
    {
        FragmentVertex* const vertices = NewVertices(corners);
        for (int i = 0; i < corners; i++)
        {
            memcpy(vertices[i].position, points[i].position, sizeof vertices[i].position);
            memcpy(vertices[i].texture, points[i].texture, sizeof vertices[i].texture);
        }
        pieces_.push_back({ vertices, corners });
    }

    std::vector<Piece> pieces_;
    std::array<Shape, MostPower> shapes_;
    Cutting* cutting_ = nullptr;
    const char* displacement_ = nullptr;
    const char* grid_ = nullptr;
    int side_ = 0, power_ = 0;
    bool understood_ = false;

    // Projected vertices of the decal at work; an entry counts if its use is the current one.
    uint32_t use_ = 0;
    std::array<uint32_t, MostVertices> cornerUse_{};
    std::array<__m128, MostVertices> nodePoints_;
    std::array<Corner, MostVertices> corners_;
};

// ---------------------------------------------------------------- the engine's side, on the game thread

using CutDecalFn = bool(char* displacement, uint16_t decal, int* vertexCount, int* indexCount);
using RenderListFn = void(char* manager, void* context, uint16_t first, const void* modelToWorld);
using MakeFragmentFn = char*(char* displacement, uint16_t decal, int corners);
using TakeEntryFn = uint16_t(char* pool, bool unlinked);

struct Report { uint64_t shared, alone, left, passes, ticks, mostTicks; };   // left: cut by the engine's own code. Ticks and passes are those of sharing
inline Report g_report;

inline const G64Core* g_core;             // null: the game thread cuts alone
inline std::vector<Cutter> g_cutters;     // one per thread of a loop
inline std::vector<Cutting> g_ahead;      // cut for the running RenderShadows, in the order the lists ask for them
inline size_t g_nextAhead;                // the first that has not been asked for
inline CutDecalFn* g_shippedCut;
inline enginepatch::Detour g_cutDetour;
inline enginepatch::CallPatch g_listCall;

inline char* DecalAt(uint16_t number) { return At<char*>(g_engine, RvaDecals) + static_cast<size_t>(number) * decal::Size; }

inline const char* ShadowOf(const char* manager, uint16_t number) { return At<const char*>(manager, manager::Shadows) + static_cast<size_t>(number) * manager::ShadowSize; }

inline Cutting Describe(char* displacement, uint16_t number, const char* manager)
{
    const char* const d = DecalAt(number);
    Cutting c = {};
    c.displacement = displacement;
    c.decal = number;
    c.flags = At<uint8_t>(d, decal::Flags);
    memcpy(c.nodes.data(), d + decal::Nodes, decal::NodesSize);
    c.shadow = ShadowNumbers::Of(ShadowOf(manager, At<uint16_t>(d, decal::Shadow)));
    return c;
}
inline bool Covered(const Cutting& c)
{
    return c.flags & decal::OfShadow && c.shadow.planeCount <= ShadowNumbers::MostPlanes;
}

// A decal's first fragment is made by the engine's function, whose calls tell the cache of finished vertices (dispshadow.h) that the decal
// is another one. Its block gives way to ours.
inline char* MakeFirstFragment(const Cutting& c, int corners)
{
    char* const made = reinterpret_cast<MakeFragmentFn*>(g_engine + RvaMakeFragment)(c.displacement, c.decal, corners);
    DeleteVertices(At<FragmentVertex*>(made, fragment::Vertices));
    return made;
}

// The further ones, in front of those the decal has: D8140 without the block. The pool's list of all entries has no use, and holds no
// more in the engine than what the last call wrote. Null when all 65,535 entries are taken, where the engine writes behind the pool.
inline char* MakeNextFragment(char* d)
{
    char* const pool = reinterpret_cast<char*>(g_engine + RvaFragmentPool);
    const uint16_t entry = reinterpret_cast<TakeEntryFn*>(g_engine + RvaTakeEntry)(pool, true);
    if (entry == NoHandle) return nullptr;
    char* const entries = At<char*>(pool, pool::Entries);
    char* const made = entries + static_cast<size_t>(entry) * fragment::Size;
    uint16_t& first = At<uint16_t>(d, decal::FirstFragment);
    At<uint16_t>(made, fragment::Previous) = NoHandle;
    At<uint16_t>(made, fragment::Next) = first;
    At<uint16_t>(entries + static_cast<size_t>(first) * fragment::Size, fragment::Previous) = entry;
    At<uint16_t>(pool, pool::First) = entry;
    At<uint16_t>(pool, pool::Last) = NoHandle;
    first = entry;
    return made;
}

// Writes the cut into the decal as D8890 leaves it, without the last flag. False: the shadow touches nothing.
inline bool Deliver(const Cutting& c)
{
    const uint16_t number = c.decal;
    char* d = DecalAt(number);
    if (!(c.flags & decal::NodesMarked))
    {
        memcpy(d + decal::Nodes, c.nodes.data(), decal::NodesSize);
        At<uint8_t>(d, decal::Flags) = static_cast<uint8_t>((c.flags | decal::NodesMarked) & ~decal::TouchesNothing) | (c.touches ? uint8_t{ 0 } : decal::TouchesNothing);
    }
    if (!c.touches) return false;

    std::vector<Piece>& pieces = g_cutters[static_cast<size_t>(c.thread)].Pieces();
    for (size_t i = 0; i < c.pieceCount; i++)
    {
        Piece& piece = pieces[c.firstPiece + i];
        char* const made = i == 0 ? MakeFirstFragment(c, piece.corners) : MakeNextFragment(d);
        if (!made) break;
        At<int>(made, fragment::Corners) = piece.corners;
        At<FragmentVertex*>(made, fragment::Vertices) = std::exchange(piece.vertices, nullptr);
        At<uint16_t>(d, decal::VertexCount) = static_cast<uint16_t>(At<uint16_t>(d, decal::VertexCount) + piece.corners);
        At<uint16_t>(d, decal::TriangleCount) = static_cast<uint16_t>(At<uint16_t>(d, decal::TriangleCount) + piece.corners - 2);
    }
    return true;
}

// The result for the decal as it is now, or null. Lists ask in the order of g_ahead, so the search starts behind the last answer.
inline const Cutting* FindAhead(const Cutting& now)
{
    const auto at = std::find_if(g_ahead.begin() + static_cast<ptrdiff_t>(g_nextAhead), g_ahead.end(), [&now](const Cutting& c) { return c.decal == now.decal; });
    if (at == g_ahead.end()) return nullptr;
    g_nextAhead = static_cast<size_t>(at - g_ahead.begin()) + 1;
    const bool same = at->displacement == now.displacement && at->flags == now.flags && at->shadow == now.shadow
        && (!(now.flags & decal::NodesMarked) || at->nodes == now.nodes);
    return same ? &*at : nullptr;
}

inline bool CutDecal(char* displacement, uint16_t number, int* vertexCount, int* indexCount)
{
    char* const d = DecalAt(number);
    if (!(At<uint8_t>(d, decal::Flags) & decal::Cut))
    {
        Cutting now = Describe(displacement, number, At<const char*>(g_engine, RvaShadowManager));
        const Cutting* done = FindAhead(now);
        if (done) g_report.shared++;
        else if (Covered(now))
        {
            // Behind what the game thread cut ahead; taken back when it is delivered.
            g_cutters[0].Cut(now, 0);
            done = &now;
            g_report.alone++;
        }
        if (!done || !done->understood)
        {
            g_report.left++;
            return g_shippedCut(displacement, number, vertexCount, indexCount);
        }
        const bool touches = Deliver(*done);
        if (done == &now) g_cutters[0].Drop(now.firstPiece);
        if (!touches) return false;
        At<uint8_t>(d, decal::Flags) |= decal::Cut;
    }
    *vertexCount = At<uint16_t>(d, decal::VertexCount);
    *indexCount = 3 * At<uint16_t>(d, decal::TriangleCount);
    return true;
}

inline void DropAhead()
{
    for (Cutter& cutter : g_cutters) cutter.Drop(0);
    g_ahead.clear();
    g_nextAhead = 0;
}

// The decals the lists of this RenderShadows will ask D8890 to cut.
inline void GatherUncut(const char* manager)
{
    const uint16_t* const queue = At<const uint16_t*>(manager, manager::Queue);
    const char* const entries = At<const char*>(manager, manager::ListEntries);
    for (int list = 0; list < At<int>(manager, manager::QueueCount); list++)
        for (uint16_t at = queue[list]; at != NoHandle;)
        {
            const char* const entry = entries + static_cast<size_t>(at) * manager::EntrySize;
            at = At<uint16_t>(entry, manager::EntryNext);
            const uint16_t number = At<uint16_t>(entry, manager::EntryDisplacementDecal);
            if (number == NoHandle || At<uint8_t>(DecalAt(number), decal::Flags) & decal::Cut) continue;
            if (At<uint8_t>(ShadowOf(manager, At<uint16_t>(entry, manager::EntryShadow)), manager::ShadowFade) == manager::Invisible) continue;
            const Cutting c = Describe(At<char*>(At<const char*>(entry, manager::EntrySurface), manager::SurfaceDisplacement), number, manager);
            if (Covered(c)) g_ahead.push_back(c);
        }
}

inline void CutAhead(const char* manager)
{
    DropAhead();
    if (g_cutters.size() < 2) return;
    GatherUncut(manager);
    if (g_ahead.size() < 2)   // nothing to share
    {
        g_ahead.clear();
        return;
    }
    static const int scope = g_core->ProfId("terrain shadow cut");
    LARGE_INTEGER start, end;
    QueryPerformanceCounter(&start);
    G64ShareLoop(g_core, static_cast<uint32_t>(g_ahead.size()), 1, static_cast<int>(g_cutters.size()), scope, [](uint32_t from, uint32_t to, int thread) noexcept {
        for (uint32_t i = from; i < to; i++) g_cutters[static_cast<size_t>(thread)].Cut(g_ahead[i], thread);
    });
    QueryPerformanceCounter(&end);
    const auto ticks = static_cast<uint64_t>(end.QuadPart - start.QuadPart);
    g_report.passes++;
    g_report.ticks += ticks;
    g_report.mostTicks = (std::max)(g_report.mostTicks, ticks);
}

inline void RenderList(char* manager, void* context, uint16_t first, const void* modelToWorld)
{
    // A list is named by its first entry, which is in no other.
    const uint16_t* const queue = At<const uint16_t*>(manager, manager::Queue);
    const int count = At<int>(manager, manager::QueueCount);
    const auto isList = [](uint16_t entry) { return entry != NoHandle; };
    if (*std::find_if(queue, queue + count, isList) == first) CutAhead(manager);
    reinterpret_cast<RenderListFn*>(g_engine + RenderListSite.rva)(manager, context, first, modelToWorld);
}

// ---------------------------------------------------------------- installing

inline bool Installed() { return g_cutDetour.Installed(); }

// Game thread, between frames. nullptr when both are in place, else why nothing was changed. core may be null, and must outlive the hooks.
inline const char* Install(unsigned char* engine, const G64Core* core)
{
    for (const FunctionSite& site : Relied)
        if (!enginepatch::MatchesBuild(engine, site)) return "a function of the terrain shadows differs from the known build";
    if (!enginepatch::MatchesBuild(engine, RenderListSite) || !enginepatch::CallsFunction(engine, RvaRenderListCall, RenderListSite.rva))
        return "the drawing of a shadow list differs from the known build";
    static unsigned char* const stub = enginepatch::AllocateNear(engine, enginepatch::AbsoluteJumpSize);
    if (!stub) return "no memory near the module";

    g_engine = engine;
    g_core = core;
    g_cutters = std::vector<Cutter>(G64HasTeam(core) ? static_cast<size_t>((std::max)(core->TeamThreads(), 1)) : 1);
    if (const char* why = g_cutDetour.Install(engine, CutDecalSite, CutDecalMoved, &CutDecal, g_shippedCut)) return why;
    if (g_listCall.Write(engine + RvaRenderListCall, stub, reinterpret_cast<const void*>(&RenderList))) return nullptr;
    g_cutDetour.Remove();
    return "a code page could not be unprotected";
}

// nullptr when both are the engine's again, else why not.
inline const char* Remove()
{
    const char* const list = g_listCall.Remove();
    const char* const cut = g_cutDetour.Remove();
    DropAhead();
    return list ? list : cut;
}
}
