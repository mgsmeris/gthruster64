// GPU memory of static meshes: their vertex and index buffers are ranges of shared buffers instead of a buffer each. Making a
// buffer costs 0.1 to 0.2 ms, and the first frame of a map draws a thousand and more meshes for the first time. Included by mesh.h.
//
//   - A shared buffer (chunk) holds ChunkSize bytes; the smallest free range that fits is used and neighbouring free ranges join.
//   - A mesh above MaxShared keeps a buffer of its own (Mesh::Grow).
//   - The range of a deleted mesh comes back through Retire, once the GPU is past it. A chunk with nothing in it is released, but
//     for one.
//   - Between copies a chunk rests in the state draws read it in, so that a range can be filled while others are in use.
// Render thread only.
#pragma once
#include <d3d12.h>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <vector>

namespace sa12
{
class MeshHeap
{
public:
    static constexpr uint64_t ChunkSize = 16ull << 20;
    static constexpr uint64_t MaxShared = 2ull << 20;
    static constexpr uint64_t Step = 256;
    struct Range { uint32_t chunk = ~0u; uint64_t offset = 0, size = 0; };
    // the tests' view and the log
    struct Numbers { uint64_t chunks = 0, usedBytes = 0, ranges = 0, made = 0, released = 0; };

    void Init(ID3D12Device* d) { Destroy(); dev = d; }
    void Destroy() { chunks.clear(); bySize.clear(); numbers = {}; dev = nullptr; }

    // Memory for `bytes` of a mesh: the chunk's resource, or nullptr when the size is not for a chunk or none could be made.
    ID3D12Resource* Take(uint64_t bytes, Range& out)
    {
        if (!dev || !bytes || bytes > MaxShared) return nullptr;
        bytes = (bytes + Step - 1) / Step * Step;
        auto fit = bySize.lower_bound({ bytes, 0, 0 });
        if (fit == bySize.end())
        {
            if (!NewChunk()) return nullptr;
            fit = bySize.lower_bound({ bytes, 0, 0 });
        }
        const auto [size, index, offset] = *fit;
        bySize.erase(fit);
        Chunk& c = *chunks[index];
        c.free.erase(offset);
        if (size > bytes) AddFree(index, offset + bytes, size - bytes);
        c.used += bytes;
        numbers.usedBytes += bytes; numbers.ranges++;
        out = { index, offset, bytes };
        return c.memory.Get();
    }

    // The range of a mesh that is gone. `memory` is the resource Take gave with it: a range of an earlier device's chunk is ignored.
    void Give(const Range& r, const IUnknown* memory)
    {
        if (r.chunk >= chunks.size() || !chunks[r.chunk] || chunks[r.chunk]->memory.Get() != memory) return;
        Chunk& c = *chunks[r.chunk];
        c.used -= r.size;
        numbers.usedBytes -= r.size; numbers.ranges--;
        uint64_t from = r.offset, size = r.size;
        auto next = c.free.lower_bound(from);
        if (next != c.free.begin())
            if (auto before = std::prev(next); before->first + before->second == from)
            {
                from = before->first; size += before->second;
                bySize.erase({ before->second, r.chunk, before->first });
                c.free.erase(before);
            }
        if (next != c.free.end() && next->first == r.offset + r.size)
        {
            size += next->second;
            bySize.erase({ next->second, r.chunk, next->first });
            c.free.erase(next);
        }
        AddFree(r.chunk, from, size);
        if (!c.used) ReleaseSpare(r.chunk);
    }

    // The state of a chunk, for the copy into one of its ranges (Renderer::Copy).
    D3D12_RESOURCE_STATES& State(const Range& r) { return chunks[r.chunk]->state; }
    const Numbers& Count() const { return numbers; }

private:
    struct Chunk
    {
        ComPtr<ID3D12Resource> memory;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        uint64_t used = 0;
        std::map<uint64_t, uint64_t> free;      // offset, size
    };
    ID3D12Device* dev = nullptr;
    std::vector<std::unique_ptr<Chunk>> chunks;                     // an index stays a chunk's while it lives
    std::set<std::tuple<uint64_t, uint32_t, uint64_t>> bySize;      // free ranges: size, chunk, offset
    Numbers numbers;

    void AddFree(uint32_t chunk, uint64_t offset, uint64_t size)
    {
        chunks[chunk]->free[offset] = size;
        bySize.insert({ size, chunk, offset });
    }
    bool NewChunk()
    {
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = ChunkSize; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        auto fresh = std::make_unique<Chunk>();
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&fresh->memory)))) return false;
        uint32_t index = 0;
        while (index < chunks.size() && chunks[index]) index++;
        if (index == chunks.size()) chunks.emplace_back();
        chunks[index] = std::move(fresh);
        AddFree(index, 0, ChunkSize);
        numbers.chunks++; numbers.made++;
        return true;
    }
    // An empty chunk goes when another empty one is there to take the next mesh.
    void ReleaseSpare(uint32_t empty)
    {
        for (uint32_t i = 0; i < chunks.size(); i++)
        {
            if (i == empty || !chunks[i] || chunks[i]->used) continue;
            bySize.erase({ ChunkSize, empty, 0 });
            chunks[empty].reset();
            numbers.chunks--; numbers.released++;
            return;
        }
    }
};
}  // namespace sa12
