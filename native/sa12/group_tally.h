// Why static-prop draws held for grouping (instancing.h) are drawn alone all the same, counted on sampled frames. Held draws are grouped
// batch by batch: everything held when a batch ends is recorded then, so a draw can lack company because the frame has no other of its
// mesh, because the others bind something else, or because they were held in another batch. Included by draw.h.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace sa12
{
// What ended a batch.
enum class BatchEnd : uint8_t { SliceBound, BlendedDraw, OtherDraw, ListWork, Count };

// Why a draw was drawn alone.
enum class AloneBecause : uint8_t
{
    OnlyOfItsMesh,          // the frame holds no other draw of these vertices and indices
    OtherPipeline,          // the others are drawn with another shader combination or state
    OtherTextures,          // ... or other textures or samplers
    OtherColorBuffer,       // ... or have their static lighting colours in another buffer, or none
    OtherConstants,         // same batch, but another D9Fixed buffer, viewport or upload block
    AfterSliceBound,        // the nearest of its kind is in another batch, and this ended the earlier of the two (BatchEnd's order)
    AfterBlendedDraw,
    AfterOtherDraw,
    AfterListWork,
    Count
};

struct GroupTotals
{
    uint64_t frames = 0, held = 0, batches = 0;
    uint64_t drawn = 0;         // draw calls made of the held draws
    uint64_t kinds = 0;         // draw calls had each frame been one batch
    std::array<uint64_t, size_t(AloneBecause::Count)> alone{};
};

class GroupTally
{
public:
    // One draw call made of held draws, by hashes of what it binds.
    struct Call
    {
        uint64_t mesh = 0, pipeline = 0, textures = 0, colors = 0;
        uint32_t draws = 0;
        uint32_t batch = 0;
    };

    bool sampling = false;      // this frame is counted
    uint32_t every = 64;        // sampled frames: one in this many; 0: none
    GroupTotals totals;

    void Add(Call call)
    {
        call.batch = uint32_t(ends.size());
        calls.push_back(call);
    }
    void EndBatch(BatchEnd why) { ends.push_back(why); }
    void Clear() { calls.clear(); ends.clear(); }
    // A kept slice's batches follow those so far.
    void MoveInto(GroupTally& to)
    {
        for (Call call : calls)
        {
            call.batch += uint32_t(to.ends.size());
            to.calls.push_back(call);
        }
        to.ends.insert(to.ends.end(), ends.begin(), ends.end());
        Clear();
    }
    // The frame is over: a sampled one is counted, and whether the next is sampled is decided.
    void EndFrame()
    {
        if (sampling && !calls.empty()) Count();
        Clear();
        sampling = every && ++frame % every == 0;
    }

private:
    std::vector<Call> calls;
    std::vector<BatchEnd> ends;     // of each batch, in order
    uint64_t frame = 0;

    static bool SameKind(const Call& a, const Call& b)
    {
        return a.mesh == b.mesh && a.pipeline == b.pipeline && a.textures == b.textures && a.colors == b.colors;
    }
    void Count()
    {
        totals.frames++;
        totals.batches += ends.size();
        totals.drawn += calls.size();
        // by mesh; the batches stay in order within one
        std::stable_sort(calls.begin(), calls.end(), [](const Call& a, const Call& b) { return a.mesh < b.mesh; });
        for (size_t first = 0, end; first < calls.size(); first = end)
        {
            for (end = first + 1; end < calls.size() && calls[end].mesh == calls[first].mesh;) end++;
            for (size_t i = first; i < end; i++)
            {
                totals.held += calls[i].draws;
                const auto same = [&](const Call& c) { return SameKind(c, calls[i]); };
                if (std::none_of(calls.begin() + first, calls.begin() + i, same)) totals.kinds++;
                if (calls[i].draws == 1) totals.alone[size_t(Reason(first, end, i))]++;
            }
        }
    }
    // Why calls[i], one draw, had no company; [first, end) are the calls of its mesh.
    AloneBecause Reason(size_t first, size_t end, size_t i) const
    {
        if (end - first == 1) return AloneBecause::OnlyOfItsMesh;
        const Call& lone = calls[i];
        bool samePipeline = false, sameTextures = false, sameKind = false;
        uint32_t nearest = ~0u, endedBy = 0;
        for (size_t k = first; k < end; k++)
        {
            const Call& c = calls[k];
            if (k == i || c.pipeline != lone.pipeline) continue;
            samePipeline = true;
            if (c.textures != lone.textures) continue;
            sameTextures = true;
            if (c.colors != lone.colors) continue;
            sameKind = true;
            const uint32_t earlier = (std::min)(c.batch, lone.batch), apart = (std::max)(c.batch, lone.batch) - earlier;
            if (apart < nearest) { nearest = apart; endedBy = earlier; }
        }
        if (!samePipeline) return AloneBecause::OtherPipeline;
        if (!sameTextures) return AloneBecause::OtherTextures;
        if (!sameKind) return AloneBecause::OtherColorBuffer;
        if (nearest == 0) return AloneBecause::OtherConstants;
        return AloneBecause(uint32_t(AloneBecause::AfterSliceBound) + uint32_t(ends[endedBy]));
    }
};
static_assert(uint32_t(AloneBecause::AfterSliceBound) + uint32_t(BatchEnd::Count) == uint32_t(AloneBecause::Count), "a reason for each batch end");
}  // namespace sa12
