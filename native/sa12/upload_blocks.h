// The mapped upload memory that the streams of mesh.h are made of, and blocks of it kept ready. Included by mesh.h.
//
// Making a block takes milliseconds. A frame that writes more than any before it, as the first view of a place does, needs one
// at once, in the middle of its draws. So a few are made ahead on a pool thread, and made up again when one was taken.
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace sa12
{
struct UploadBlock
{
    Microsoft::WRL::ComPtr<ID3D12Resource> res;
    uint8_t* cpu = nullptr;
    uint64_t size = 0;

    HRESULT Make(ID3D12Device* dev, uint64_t bytes)
    {
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = bytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&res));
        D3D12_RANGE none{ 0, 0 };
        if (SUCCEEDED(hr)) hr = res->Map(0, &none, reinterpret_cast<void**>(&cpu));
        size = bytes;
        return hr;
    }
};

// Any thread. Streams of one device share it.
class SpareUploadBlocks
{
public:
    static constexpr uint64_t BlockSize = 8ull << 20;
    static constexpr size_t Kept = 2;

    void Start(ID3D12Device* dev)
    {
        Stop();
        auto fresh = std::make_shared<State>();
        fresh->dev = dev;
        {
            std::lock_guard<std::mutex> g(m);
            state = fresh;
        }
        Order(fresh);
    }
    // A block that is being made is dropped by the pool thread when it is done.
    void Stop()
    {
        std::lock_guard<std::mutex> g(m);
        state.reset();
    }
    // False: none is ready, and the caller makes its own.
    bool Take(UploadBlock& out)
    {
        std::shared_ptr<State> s;
        {
            std::lock_guard<std::mutex> g(m);
            s = state;
        }
        if (!s) return false;
        bool taken = false;
        {
            std::lock_guard<std::mutex> g(s->m);
            if (!s->ready.empty())
            {
                out = std::move(s->ready.back());
                s->ready.pop_back();
                taken = true;
            }
        }
        Order(s);
        return taken;
    }
    size_t Ready() const
    {
        std::lock_guard<std::mutex> g(m);
        if (!state) return 0;
        std::lock_guard<std::mutex> h(state->m);
        return state->ready.size();
    }

private:
    // The pool thread holds it too, so either side may be done first.
    struct State
    {
        std::mutex m;
        Microsoft::WRL::ComPtr<ID3D12Device> dev;
        std::vector<UploadBlock> ready;
        bool making = false;
    };
    mutable std::mutex m;
    std::shared_ptr<State> state;

    static void Order(const std::shared_ptr<State>& s)
    {
        {
            std::lock_guard<std::mutex> g(s->m);
            if (s->making || s->ready.size() >= Kept) return;
            s->making = true;
        }
        auto own = std::make_unique<std::shared_ptr<State>>(s);
        if (TrySubmitThreadpoolCallback(&MakeUp, own.get(), nullptr)) { own.release(); return; }
        std::lock_guard<std::mutex> g(s->m);
        s->making = false;
    }
    static void CALLBACK MakeUp(PTP_CALLBACK_INSTANCE, void* arg)
    {
        const std::unique_ptr<std::shared_ptr<State>> own(static_cast<std::shared_ptr<State>*>(arg));
        State& s = **own;
        for (;;)
        {
            UploadBlock block;
            const bool made = own->use_count() > 1 && SUCCEEDED(block.Make(s.dev.Get(), BlockSize));    // the last owner: stopped
            std::lock_guard<std::mutex> g(s.m);
            if (made) s.ready.push_back(std::move(block));
            if (made && s.ready.size() < Kept) continue;
            s.making = false;
            return;
        }
    }
};
}  // namespace sa12
