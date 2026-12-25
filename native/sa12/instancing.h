// Instanced props (docs/instanced-props.md): opaque static-prop draws that differ only in their registers and in where their static
// lighting colours start are held back and drawn as one instanced draw per group (Renderer::ReleaseHeld, draw.h). This header holds
// what that needs beside the renderer: the instanced root signature's extra parameters, the instance table's entry, and the
// pipelines of the instanced shader variants, which a thread of their own makes so that no draw waits for one.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sa12
{
using Microsoft::WRL::ComPtr;

// The draw path's 43 root parameters, then the instanced variant's four root views (sm3::Instanced* registers).
enum : UINT { DrawRootParams = 43, RootVsBlock = 43, RootTable = 44, RootPsBlock = 45, RootColors = 46, InstancedRootParams = 47 };

// One instance as the instanced shaders read it (uint4): byte offsets of its vertex and pixel register blocks, and of its first
// static lighting colour (sm3::InstancedNoColors without one).
struct InstanceEntry { uint32_t vsOffset, psOffset, colorOffset, unused; };
static_assert(sizeof(InstanceEntry) == 16, "the shaders read a uint4");

// The instanced variants' pipelines. Until one is made, the props it would draw are drawn one by one, as they would be without
// instancing. A parallel run's worker asks the home renderer's (under the lock) and keeps what it found in a cache of its own,
// which a new epoch empties.
class InstancedPipelines
{
public:
    enum class State { Unknown, Making, Ready, Failed };
    // What a pipeline is made from. The bytecode and the input layout are copies: the shaders and layouts they come from may go
    // (a device made again) before the thread gets to the job.
    struct Job
    {
        uint64_t key = 0;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        std::vector<uint8_t> vs, ps;
        D3D12_INPUT_ELEMENT_DESC layout[32]{};
        ComPtr<ID3D12RootSignature> root;
    };

    InstancedPipelines() = default;
    InstancedPipelines(const InstancedPipelines&) = delete;
    InstancedPipelines& operator=(const InstancedPipelines&) = delete;
    // Renderer::Destroy clears it (joining the thread). Without that, at process exit, the thread may be gone already (holding the
    // lock), so it is not waited for: it owns the state it reads, which goes with the last of them.
    ~InstancedPipelines()
    {
        if (!thread.joinable()) return;
        state->stop.store(true, std::memory_order_relaxed);
        state->work.notify_all();
        thread.detach();
    }

    // The pipeline of `key` when it is Ready.
    State Find(uint64_t key, ID3D12PipelineState*& out)
    {
        std::lock_guard<std::mutex> g(state->lock);
        auto it = state->made.find(key);
        if (it == state->made.end()) return State::Unknown;
        out = it->second.p.Get();
        return it->second.state;
    }
    // A pipeline made elsewhere (the warm-up).
    void Add(uint64_t key, ComPtr<ID3D12PipelineState>&& p)
    {
        std::lock_guard<std::mutex> g(state->lock);
        state->made.emplace(key, Entry{ std::move(p), State::Ready });
    }
    // Asks for the pipeline once. `now`: made on the calling thread (the offline tests draw every frame alike).
    void Request(ID3D12Device* dev, Job&& job, bool now)
    {
        {
            std::lock_guard<std::mutex> g(state->lock);
            if (!state->made.emplace(job.key, Entry{}).second) return;
            if (!now)
            {
                state->device = dev;
                state->queue.push_back(std::move(job));
                if (!thread.joinable()) thread = std::thread([s = state] { Run(*s); });
                state->work.notify_one();
                return;
            }
        }
        ComPtr<ID3D12PipelineState> p = Make(dev, job);
        std::lock_guard<std::mutex> g(state->lock);
        state->Done(state->made[job.key], std::move(p));
    }
    // Stops the thread (a job in progress finishes) and drops every pipeline.
    void Clear()
    {
        {
            std::lock_guard<std::mutex> g(state->lock);
            state->stop.store(true, std::memory_order_relaxed);
            state->queue.clear();
        }
        state->work.notify_all();
        if (thread.joinable()) thread.join();
        std::lock_guard<std::mutex> g(state->lock);
        state->made.clear();
        state->device.Reset();
        state->stop.store(false, std::memory_order_relaxed);
        epoch.fetch_add(1, std::memory_order_release);
    }
    uint64_t Epoch() const { return epoch.load(std::memory_order_acquire); }
    uint64_t Failed() const { std::lock_guard<std::mutex> g(state->lock); return state->failed; }

private:
    struct Entry { ComPtr<ID3D12PipelineState> p; State state = State::Making; };
    // What the thread reads; it holds a reference of its own, so a thread left running at exit never reads freed memory.
    struct Shared
    {
        std::mutex lock;
        std::condition_variable work;
        std::atomic<bool> stop{ false };
        uint64_t failed = 0;
        ComPtr<ID3D12Device> device;
        std::deque<Job> queue;
        std::unordered_map<uint64_t, Entry> made;
        void Done(Entry& e, ComPtr<ID3D12PipelineState>&& p)
        {
            e.state = p ? State::Ready : State::Failed;
            if (!p) failed++;
            e.p = std::move(p);
        }
    };
    std::shared_ptr<Shared> state = std::make_shared<Shared>();
    std::thread thread;
    std::atomic<uint64_t> epoch{ 1 };

    static ComPtr<ID3D12PipelineState> Make(ID3D12Device* dev, Job& job)
    {
        job.desc.pRootSignature = job.root.Get();
        job.desc.VS = { job.vs.data(), job.vs.size() };
        job.desc.PS = { job.ps.data(), job.ps.size() };
        job.desc.InputLayout.pInputElementDescs = job.layout;
        ComPtr<ID3D12PipelineState> p;
        if (FAILED(dev->CreateGraphicsPipelineState(&job.desc, IID_PPV_ARGS(&p)))) return nullptr;
        return p;
    }
    static void Run(Shared& s)
    {
        std::unique_lock<std::mutex> g(s.lock);
        for (;;)
        {
            s.work.wait(g, [&s] { return s.stop.load(std::memory_order_relaxed) || !s.queue.empty(); });
            if (s.stop.load(std::memory_order_relaxed)) return;
            Job job = std::move(s.queue.front());
            s.queue.pop_front();
            ComPtr<ID3D12Device> dev = s.device;
            g.unlock();
            ComPtr<ID3D12PipelineState> p = Make(dev.Get(), job);
            g.lock();
            auto it = s.made.find(job.key);
            if (it != s.made.end()) s.Done(it->second, std::move(p));   // a Clear meanwhile dropped the key: the pipeline goes with it
        }
    }
};
}  // namespace sa12
