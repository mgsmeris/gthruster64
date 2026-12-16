// Texture memory of the D3D12 shader API: textures are placed in shared heaps instead of each in
// memory of its own, which the driver and Windows had to make and map on the game thread for every
// texture. Included by mesh.h.
//
//   - Two pools: textures whose largest level fits 16 tiles of 4 KB lie at 4 KB steps, the others
//     at 64 KB steps. Every block of a pool is a whole number of its steps, so no space is lost
//     between blocks.
//   - The smallest free range that fits is used; neighbouring free ranges join. An empty heap is
//     released, but for one per pool.
//   - Render targets, depth buffers, volumes and textures larger than MaxPlaced keep memory of their
//     own (Textures::Make).
//   - The memory of a deleted texture comes back through Retire, once the GPU is past it.
//   - When half of the newest heap is used, a worker thread makes the next one.
// A placed texture starts with what another left in its memory: Textures writes zeros where nothing
// was uploaded, before anything reads it.
#pragma once
#include <d3d12.h>
#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <tuple>
#include <vector>

namespace sa12
{
// Where a placed texture lies.
struct Place { uint32_t heap = ~0u; uint64_t offset = 0, size = 0; };

class TextureHeaps
{
public:
    enum Pool { Small, Large, Pools };
    static constexpr uint64_t HeapSize[Pools] = { 16ull << 20, 64ull << 20 };
    static constexpr uint64_t Step[Pools] = { D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT };
    static constexpr uint64_t MaxPlaced = 16ull << 20;
    // the tests' view and the log
    struct Numbers { uint64_t heaps = 0, heapBytes = 0, usedBytes = 0, blocks = 0, made = 0, madeAhead = 0, released = 0; };

    void Init(ID3D12Device* d)
    {
        Destroy();
        dev = d;
    }
    void Destroy()
    {
        for (auto& s : spare) { if (s) s->Take(); s.reset(); }      // waits for a heap being made
        heaps.clear(); for (auto& f : bySize) f.clear();
        numbers = {}; dev = nullptr;
    }
    // Memory for a texture of this size; nullptr when no heap could be made.
    ID3D12Heap* Take(Pool pool, uint64_t bytes, Place& out)
    {
        bytes = (bytes + Step[pool] - 1) / Step[pool] * Step[pool];
        if (!dev || !bytes || bytes > HeapSize[pool]) return nullptr;
        auto it = bySize[pool].lower_bound({ bytes, 0, 0 });
        if (it == bySize[pool].end())
        {
            if (!NewHeap(pool)) return nullptr;
            it = bySize[pool].lower_bound({ bytes, 0, 0 });
        }
        auto [size, index, offset] = *it;
        bySize[pool].erase(it);
        Heap& h = *heaps[index];
        h.free.erase(offset);
        if (size > bytes) AddFree(index, offset + bytes, size - bytes);
        h.used += bytes;
        numbers.usedBytes += bytes; numbers.blocks++;
        if (index == newest[pool] && !spare[pool] && h.used > HeapSize[pool] / 2) spare[pool] = Ahead(pool);
        out = { index, offset, bytes };
        return h.memory.Get();
    }
    // The memory of a texture that is gone (released, and the GPU past it).
    void Give(const Place& p)
    {
        if (p.heap >= heaps.size() || !heaps[p.heap]) return;
        Heap& h = *heaps[p.heap];
        Pool pool = h.pool;
        h.used -= p.size;
        numbers.usedBytes -= p.size; numbers.blocks--;
        uint64_t from = p.offset, size = p.size;
        auto next = h.free.lower_bound(from);
        if (next != h.free.begin())
            if (auto before = std::prev(next); before->first + before->second == from)
            {
                from = before->first; size += before->second;
                bySize[pool].erase({ before->second, p.heap, before->first });
                h.free.erase(before);
            }
        if (next != h.free.end() && next->first == p.offset + p.size)
        {
            size += next->second;
            bySize[pool].erase({ next->second, p.heap, next->first });
            h.free.erase(next);
        }
        AddFree(p.heap, from, size);
        if (h.used) return;
        for (uint32_t i = 0; i < heaps.size(); i++)
            if (i != p.heap && heaps[i] && heaps[i]->pool == pool && !heaps[i]->used)
            {
                bySize[pool].erase({ HeapSize[pool], p.heap, 0 });
                heaps[p.heap].reset();
                numbers.heaps--; numbers.heapBytes -= HeapSize[pool]; numbers.released++;
                return;
            }
    }
    const Numbers& Count() const { return numbers; }

private:
    struct Heap { ComPtr<ID3D12Heap> memory; Pool pool; uint64_t used = 0; std::map<uint64_t, uint64_t> free; };   // free: offset, size
    // A heap a pool thread is making. Both sides hold it, so either may be done first.
    struct Order
    {
        std::mutex m; std::condition_variable c; bool done = false; ComPtr<ID3D12Heap> memory;
        ComPtr<ID3D12Device> dev; D3D12_HEAP_DESC desc{};
        ComPtr<ID3D12Heap> Take() { std::unique_lock<std::mutex> g(m); c.wait(g, [&] { return done; }); return std::move(memory); }
    };
    ID3D12Device* dev = nullptr;
    std::vector<std::unique_ptr<Heap>> heaps;       // an index stays a heap's while it lives
    std::set<std::tuple<uint64_t, uint32_t, uint64_t>> bySize[Pools];     // free ranges: size, heap, offset
    uint32_t newest[Pools] = { ~0u, ~0u };
    std::shared_ptr<Order> spare[Pools];
    Numbers numbers;

    void AddFree(uint32_t heap, uint64_t offset, uint64_t size)
    {
        heaps[heap]->free[offset] = size;
        bySize[heaps[heap]->pool].insert({ size, heap, offset });
    }
    static D3D12_HEAP_DESC Desc(Pool pool)
    {
        D3D12_HEAP_DESC d{};
        d.SizeInBytes = HeapSize[pool]; d.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        d.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT; d.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;     // every resource heap tier has these
        return d;
    }
    bool NewHeap(Pool pool)
    {
        ComPtr<ID3D12Heap> m;
        if (spare[pool]) { m = spare[pool]->Take(); spare[pool].reset(); if (m) numbers.madeAhead++; }
        D3D12_HEAP_DESC d = Desc(pool);
        if (!m && FAILED(dev->CreateHeap(&d, IID_PPV_ARGS(&m)))) return false;
        uint32_t i = 0;
        while (i < heaps.size() && heaps[i]) i++;
        if (i == heaps.size()) heaps.emplace_back();
        heaps[i] = std::make_unique<Heap>();
        heaps[i]->memory = std::move(m); heaps[i]->pool = pool;
        AddFree(i, 0, HeapSize[pool]);
        newest[pool] = i;
        numbers.heaps++; numbers.heapBytes += HeapSize[pool]; numbers.made++;
        return true;
    }
    std::shared_ptr<Order> Ahead(Pool pool) const
    {
        auto o = std::make_shared<Order>();
        o->dev = dev; o->desc = Desc(pool);
        auto* arg = new std::shared_ptr<Order>(o);
        auto make = [](PTP_CALLBACK_INSTANCE, void* p)
        {
            std::unique_ptr<std::shared_ptr<Order>> own(static_cast<std::shared_ptr<Order>*>(p));
            Order& w = **own;
            ComPtr<ID3D12Heap> m;
            w.dev->CreateHeap(&w.desc, IID_PPV_ARGS(&m));
            w.dev.Reset();
            std::lock_guard<std::mutex> g(w.m);
            w.memory = std::move(m); w.done = true;
            w.c.notify_all();
        };
        if (TrySubmitThreadpoolCallback(make, arg, nullptr)) return o;
        delete arg;
        return nullptr;
    }
};
}  // namespace sa12
