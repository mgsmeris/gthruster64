// The leaves of the world that a box touches, as the engine finds them for one renderable (engine.dll F0A30, walk F4AA0), for many boxes
// at once. The walk only reads the map, so the boxes are shared out over the frame helpers; the leaves of each box come out in the
// engine's order. Every comparison has the engine's outcome, NaNs included.
#pragma once
#include <array>
#include <vector>

#include "../core/g64core.h"
#include "treewalks.h"

namespace boxleaves
{
using enginepatch::FunctionSite;
using treewalks::At;

constexpr FunctionSite EnumerateLeavesInBox = { 0xF0A30, 0x136, 0xD0DFF11CE38CA89Cull };
constexpr FunctionSite WalkBox = { 0xF4AA0, 0x1C7, 0x6F150D08A702883Bull };
constexpr FunctionSite BoxesMeet = { 0x1920E0, 0x7C, 0x846B073910F08853ull };
constexpr size_t RvaWorldModel = 0x8ABBC0;   // null: no map, and no leaves

struct Box
{
    float minimum[3], maximum[3];
};

class Query
{
public:
    Query(const Box& box, const char* leaves, std::vector<int>& found) : minimum_(box.minimum), maximum_(box.maximum), leaves_(leaves), found_(found)
    {
        const __m128 low = Load3(box.minimum), high = Load3(box.maximum);
        centre_ = _mm_mul_ps(_mm_add_ps(high, low), _mm_set1_ps(0.5f));
        extents_ = _mm_sub_ps(high, centre_);
    }

    void Walk(const char* node)
    {
        for (;;)
        {
            const int contents = At<int>(node, treewalks::node::Contents);
            if (contents == treewalks::Solid || Misses(node)) return;
            if (contents >= 0)
            {
                found_.push_back(treewalks::LeafIndex(leaves_, node));
                return;
            }
            const Sides sides = SidesOf(At<const char*>(node, treewalks::node::Plane));
            const char* const back = treewalks::Child(node, 1);
            if (sides == Sides::Back) node = back;
            else if (sides == Sides::Front) node = treewalks::Child(node, 0);
            else
            {
                treewalks::Prefetch(back);
                Walk(treewalks::Child(node, 0));
                node = back;
            }
        }
    }

private:
    enum class Sides { Front, Back, Both };

    static __m128 Load3(const float* v) { return _mm_setr_ps(v[0], v[1], v[2], 0.0f); }

    bool Misses(const char* node) const
    {
        constexpr int ThreeAxes = 7;
        const __m128 apart = _mm_sub_ps(_mm_loadu_ps(&At<float>(node, treewalks::node::Centre)), centre_);
        const __m128 reach = _mm_add_ps(_mm_loadu_ps(&At<float>(node, treewalks::node::Extents)), extents_);
        const __m128 distance = _mm_andnot_ps(_mm_set1_ps(-0.0f), apart);
        return (_mm_movemask_ps(_mm_cmpgt_ps(distance, reach)) & ThreeAxes) != 0;
    }

    Sides SidesOf(const char* plane) const
    {
        const uint8_t type = At<uint8_t>(plane, treewalks::plane::Type);
        const float distance = At<float>(plane, treewalks::plane::Distance);
        if (type <= 2)
        {
            if (distance >= maximum_[type]) return Sides::Back;
            return distance > minimum_[type] ? Sides::Both : Sides::Front;
        }
        const float* const normal = &At<float>(plane, 0);
        float furthest[3], nearest[3];
        for (int axis = 0; axis < 3; axis++)
        {
            const bool positive = normal[axis] >= 0.0f;
            furthest[axis] = positive ? maximum_[axis] : minimum_[axis];
            nearest[axis] = positive ? minimum_[axis] : maximum_[axis];
        }
        if (!(Along(furthest, normal) > distance)) return Sides::Back;
        return Along(nearest, normal) >= distance ? Sides::Front : Sides::Both;
    }

    static float Along(const float* corner, const float* normal) { return corner[0] * normal[0] + corner[1] * normal[1] + corner[2] * normal[2]; }

    const float* minimum_;
    const float* maximum_;
    const char* leaves_;
    std::vector<int>& found_;
    __m128 centre_, extents_;
};

// The answers to one set of boxes. Kept between uses for its memory. Game thread; the helpers write lists of their own.
class Answers
{
public:
    struct Leaves
    {
        const int* first;
        int count;
    };

    void Find(const G64Core* core, const char* engine, const std::vector<Box>& boxes)
    {
        ranges_.resize(boxes.size());
        for (Found& list : found_) list.leaves.clear();
        if (!At<const void*>(engine, RvaWorldModel))
        {
            ranges_.assign(boxes.size(), Range{});
            return;
        }
        const char* const world = At<const char*>(engine, lightmarks::RvaWorld);
        const char* const leaves = At<const char*>(world, treewalks::world::Leaves);
        const char* const root = At<const char*>(world, treewalks::world::Nodes);
        const auto walk = [&](uint32_t from, uint32_t to, int thread)
        {
            std::vector<int>& found = found_[static_cast<size_t>(thread)].leaves;
            for (uint32_t i = from; i < to; i++)
            {
                const size_t begin = found.size();
                Query(boxes[i], leaves, found).Walk(root);
                ranges_[i] = { begin, static_cast<int>(found.size() - begin), thread };
            }
        };
        constexpr uint32_t WorthSharing = 12, BoxesAPiece = 6;
        const uint32_t count = static_cast<uint32_t>(boxes.size());
        if (count < WorthSharing) walk(0, count, 0);
        else G64ShareLoop(core, count, BoxesAPiece, MostThreads, core ? ProfId(core) : -1, walk);
    }

    Leaves Of(size_t box) const
    {
        const Range& range = ranges_[box];
        return { found_[static_cast<size_t>(range.thread)].leaves.data() + range.begin, range.count };
    }

private:
    static constexpr int MostThreads = 4;
    struct Range
    {
        size_t begin;
        int count, thread;
    };
    struct Found   // on cache lines of its own
    {
        std::vector<int> leaves;
        char apart[64 - sizeof(std::vector<int>)];
    };

    static int ProfId(const G64Core* core)
    {
        static const int id = core->ProfId("leaves of boxes");
        return id;
    }

    std::array<Found, MostThreads> found_;
    std::vector<Range> ranges_;
};
}
