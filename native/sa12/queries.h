// Occlusion queries of the D3D12 shader API: one query heap, results resolved into a readback
// buffer that stays mapped, read once the GPU is past the frame that ended the query.
// Included by shaderapi12.cpp after frame.h.
#pragma once
#include <d3d12.h>
#include <cstdint>
#include <vector>

namespace sa12
{
class Queries
{
public:
    static constexpr UINT Max = 4096;

    bool Init(ID3D12Device* d)
    {
        D3D12_QUERY_HEAP_DESC qd{ D3D12_QUERY_HEAP_TYPE_OCCLUSION, Max, 0 };
        if (FAILED(d->CreateQueryHeap(&qd, IID_PPV_ARGS(&heap)))) return false;
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = Max * 8; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&results)))) return false;
        if (FAILED(results->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return false;
        slots.assign(Max, Slot{});
        freeList.clear();
        openCount = 0;
        for (UINT i = Max; i-- > 0;) freeList.push_back(i);
        return true;
    }
    void Destroy()
    {
        if (results && mapped) results->Unmap(0, nullptr);
        mapped = nullptr; results.Reset(); heap.Reset(); slots.clear(); freeList.clear(); openCount = 0;
    }

    uintptr_t Create()
    {
        if (freeList.empty() || !heap) return 0;
        UINT i = freeList.back(); freeList.pop_back();
        slots[i] = Slot{ true };
        return uintptr_t(i) + 1;
    }
    void Destroy(uintptr_t h)
    {
        Slot* s = Get(h);
        if (!s) return;
        if (s->open) openCount--;
        *s = Slot{};
        freeList.push_back(UINT(h - 1));
    }
    void Begin(uintptr_t h, Frame& f)
    {
        Slot* s = Get(h);
        if (!s) return;
        if (s->open) return;
        f.EndHold("pixels were counted");
        f.List()->BeginQuery(heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, UINT(h - 1));
        // a scene drawn at a lower resolution (render_scale.h) covers fewer pixels: the game gets the count of the full size
        s->pixelScale = f.scaled ? float(f.width) * float(f.height) / (float(f.scaled->width) * float(f.scaled->height)) : 1.0f;
        s->open = true; s->generation = f.generation; s->ended = false;
        openCount++;
    }
    void End(uintptr_t h, Frame& f)
    {
        Slot* s = Get(h);
        if (!s || !s->open) return;
        s->open = false;
        openCount--;
        // a query must begin and end in one command list; a list submitted in between loses it
        if (s->generation != f.generation) { s->failed = true; s->ended = true; return; }
        auto* l = f.List();
        l->EndQuery(heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, UINT(h - 1));
        l->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, UINT(h - 1), 1, results.Get(), UINT64(h - 1) * 8);
        s->fence = f.Pending(); s->ended = true; s->failed = false;
    }
    // OCCLUSION_QUERY_RESULT_PENDING (-1) until the GPU has passed it. flush only makes sure the GPU
    // gets to it, as D3DGETDATA_FLUSH does: a query still being recorded is submitted, nothing waits.
    // COcclusionQueryMgr asks again until it has the result.
    // Queries begun and not yet ended. A parallel run would split such a query across lists, so none starts while one is open.
    UINT Open() const { return openCount; }

    int Result(uintptr_t h, bool flush, Frame& f)
    {
        Slot* s = Get(h);
        if (!s || !s->ended) return -2;
        if (s->failed) return -2;
        if (f.Completed() < s->fence)
        {
            if (flush && (s->fence > f.fenceValue || f.Holding())) f.Submit(Frame::ForQuery);
            if (f.Completed() < s->fence) return -1;
        }
        uint64_t n = mapped[h - 1];
        if (s->pixelScale != 1.0f) n = uint64_t(double(n) * s->pixelScale + 0.5);
        return n > 0x7FFFFFFF ? 0x7FFFFFFF : int(n);
    }

private:
    struct Slot { bool used = false, open = false, ended = false, failed = false; uint64_t generation = 0, fence = 0; float pixelScale = 1.0f; };
    Slot* Get(uintptr_t h) { return h > 0 && h <= slots.size() && slots[h - 1].used ? &slots[h - 1] : nullptr; }
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> results;
    uint64_t* mapped = nullptr;
    std::vector<Slot> slots;
    std::vector<UINT> freeList;
    UINT openCount = 0;
};
}  // namespace sa12
