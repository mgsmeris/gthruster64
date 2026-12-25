// Closed command lists of a frame that wait for one that goes to the GPU before them (sky_coverage.h). The frame goes on recording
// and submitting as ever; its submissions collect here in order until the owner has recorded the list for the front.
// Included by frame.h.
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <vector>

namespace sa12
{
using Microsoft::WRL::ComPtr;

// Who asked for the lists to be held.
class HoldOwner
{
public:
    // The hold ends (`why`): records what is to run right after the list the hold began with. Null: nothing.
    virtual ID3D12CommandList* RecordFront(const char* why) = 0;
protected:
    ~HoldOwner() = default;
};

class HeldLists
{
public:
    bool Active() const { return owner != nullptr; }
    // The hold begins with the list recorded so far (closed), which is submitted before the owner's.
    bool Begin(ID3D12Device* dev, ID3D12CommandAllocator* alloc, ComPtr<ID3D12GraphicsCommandList>& first, HoldOwner& by)
    {
        if (!Take(dev, alloc, first)) return false;
        owner = &by;
        return true;
    }
    // A closed list joins the others, and `list` is another list object to go on with: recording into the same one again would lose
    // what it holds. False (nothing changed): there is no other object.
    bool Take(ID3D12Device* dev, ID3D12CommandAllocator* alloc, ComPtr<ID3D12GraphicsCommandList>& list)
    {
        if (spare.empty())
        {
            ComPtr<ID3D12GraphicsCommandList> made;
            if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&made)))) return false;
            made->Close();
            spare.push_back(std::move(made));
        }
        waiting.push_back(std::move(list));
        list = std::move(spare.back());
        spare.pop_back();
        return true;
    }
    // Every list goes to the GPU, the owner's second.
    void Submit(ID3D12CommandQueue* queue, const char* why)
    {
        HoldOwner* const by = owner;
        owner = nullptr;
        order.clear();
        order.push_back(waiting.front().Get());
        if (ID3D12CommandList* front = by->RecordFront(why)) order.push_back(front);
        for (size_t i = 1; i < waiting.size(); i++) order.push_back(waiting[i].Get());
        queue->ExecuteCommandLists(UINT(order.size()), order.data());
        for (ComPtr<ID3D12GraphicsCommandList>& l : waiting) spare.push_back(std::move(l));
        waiting.clear();
    }
    // The device goes, or its frame is not submitted.
    void Release() { owner = nullptr; waiting.clear(); spare.clear(); order.clear(); }

private:
    HoldOwner* owner = nullptr;
    std::vector<ComPtr<ID3D12GraphicsCommandList>> waiting, spare;
    std::vector<ID3D12CommandList*> order;
};
}   // namespace sa12
