// Shared buffers for static props' lighting colours (docs/instanced-props.md). The engine makes a colour mesh per prop (its own pooling,
// r_proplightingpooling, is off by default), and draws whose colours lie in different buffers cannot be instances of one draw: the
// vertex shader reads the colours from one buffer at each instance's offset. Small static colour meshes get ranges of a few large
// buffers here instead of a buffer each. Only while shaderapi_instanced_props is on. Included by mesh.h.
#pragma once
#include <algorithm>
#include <map>
#include <memory>
#include <vector>

namespace sa12
{
class ColorPool
{
public:
    static constexpr int VertexBytes = 4;                   // a colour a vertex and nothing else
    static constexpr uint64_t BlockBytes = 4ull << 20;
    static constexpr uint64_t MaxRange = BlockBytes / 8;    // a larger mesh keeps a buffer of its own

    struct Block
    {
        GpuBuffer buffer;
        std::map<uint64_t, uint64_t> free;                  // offset to bytes, neighbours merged
    };
    struct Range
    {
        std::shared_ptr<Block> block;                       // null: not in the pool
        uint64_t offset = 0, bytes = 0;
    };

    ID3D12Device* dev = nullptr;
    bool enabled = false;

    // Makes `range` at least `need` bytes; true when it was (re)made and must be filled whole.
    bool Grow(Range& range, uint64_t need, const Frame& frame)
    {
        if (range.block && range.bytes >= need) return false;
        Free(range, frame);
        Collect(frame.Completed());
        for (const auto& block : blocks)
            if (Take(block, need, range)) return true;
        auto block = std::make_shared<Block>();
        MakeMeshBuffer(dev, block->buffer, BlockBytes);
        block->free.emplace(0, BlockBytes);
        blocks.push_back(block);
        Take(block, need, range);
        return true;
    }
    // The range is used again once the GPU is past the frames that may read it.
    void Free(Range& range, const Frame& frame)
    {
        if (range.block) freed.push_back({ std::move(range), frame.Pending() });
        range = Range{};
    }
    void Clear() { freed.clear(); blocks.clear(); }

private:
    struct Freed { Range range; uint64_t fence; };
    std::vector<std::shared_ptr<Block>> blocks;
    std::deque<Freed> freed;                                // in the order freed, so in fence order

    static bool Take(const std::shared_ptr<Block>& block, uint64_t need, Range& out)
    {
        for (auto at = block->free.begin(); at != block->free.end(); ++at)
        {
            if (at->second < need) continue;
            const uint64_t offset = at->first, rest = at->second - need;
            block->free.erase(at);
            if (rest) block->free.emplace(offset + need, rest);
            out = Range{ block, offset, need };
            return true;
        }
        return false;
    }
    void Collect(uint64_t completed)
    {
        for (; !freed.empty() && freed.front().fence <= completed; freed.pop_front())
        {
            const Range& r = freed.front().range;
            auto at = r.block->free.emplace(r.offset, r.bytes).first;
            if (auto next = std::next(at); next != r.block->free.end() && at->first + at->second == next->first)
            {
                at->second += next->second;
                r.block->free.erase(next);
            }
            if (at == r.block->free.begin()) continue;
            if (auto before = std::prev(at); before->first + before->second == at->first)
            {
                before->second += at->second;
                r.block->free.erase(at);
            }
        }
    }
};
}  // namespace sa12
