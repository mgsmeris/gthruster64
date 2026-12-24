// NVIDIA DLAA (deep-learning anti-aliasing at the native resolution) as an anti-aliasing method. It
// needs NVIDIA's NGX runtime, which this renderer does not link: a separate module, g64dlaa.dll
// beside the renderer's own module (native/dlaa/g64dlaa.cpp, with NVIDIA's nvngx_dlss.dll next to
// it), wraps it and exports G64DlaaModule. The renderer loads that module when the device is made
// and starts it on the device; without the module, or on a card or driver NGX refuses, DLAA is not
// offered.
//
// The renderer gives the module what the temporal method (taa.h) works from: the scene's colour, its
// depth, the motion of each pixel since the last frame and the sub-pixel offset the scene's
// projection had, and takes the result from an output texture it then copies into the back buffer.
//
// Included by taa.h.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <atomic>
#include <string>
#include <thread>
#include <wrl/client.h>
#include <vector>

// What the module is given for a frame. Every texture is the back buffer's size. The inputs are in the
// shader resource state of both pixel and non-pixel shaders, the output in the unordered access state;
// the module records its work into `list` and leaves the descriptor heaps and the compute state bound as
// it likes (the renderer binds its own again).
struct G64DlaaFrame
{
    ID3D12GraphicsCommandList* list;
    ID3D12Resource* color;          // the scene: DXGI_FORMAT_B8G8R8A8_UNORM
    ID3D12Resource* depth;          // the scene's depth buffer: R24G8_TYPELESS, or R32G8X24_TYPELESS with reversed depth
    ID3D12Resource* motion;         // DXGI_FORMAT_R16G16_FLOAT: per pixel, where it was in the last frame minus where
                                    // it is, in texture coordinates (0 to 1 across the picture)
    ID3D12Resource* output;         // DXGI_FORMAT_R8G8B8A8_UNORM
    uint32_t width, height;
    float jitterX, jitterY;         // the offset of the scene's projection in pixels (x right, y down)
    uint32_t reset;                 // 1: the last frame's result does not continue into this one (first frame, a cut)
    uint32_t reversedDepth;         // 1: 1 is the near plane and 0 the far one
};

// A DLAA instance for frames of one size and depth convention, owned by the module.
struct G64DlaaFeature;

struct G64DlaaModule
{
    uint32_t version;               // G64DlaaVersion
    // NGX started on this device; true: DLAA runs on it. `dataFolder` takes NGX's own files (it must be
    // writable); `log` gets a line saying why DLAA is not available. Once per device, before anything else.
    bool (*start)(ID3D12Device* device, const wchar_t* dataFolder, void (*log)(const char* line));
    // An instance for frames like `frame` (its size and depth convention), its set-up recorded into
    // frame->list. Null: NGX refused it (logged).
    G64DlaaFeature* (*create)(const G64DlaaFrame* frame);
    bool (*evaluate)(G64DlaaFeature* feature, const G64DlaaFrame* frame);
    // Once the GPU has finished every frame that used the instance.
    void (*release)(G64DlaaFeature* feature);
    // Every instance released and the GPU idle: NGX stops on the device start was given.
    void (*stop)();
};
constexpr uint32_t G64DlaaVersion = 2;
using G64DlaaEntry = const G64DlaaModule* (*)();      // the export "G64DlaaModule"

namespace sa12
{
class DlaaRuntime
{
public:
    // When a device is made: the module from `folder` (the renderer module's own; loaded once per process)
    // started on it.
    void Start(const std::wstring& folder, ID3D12Device* d, ID3D12CommandQueue* q, const std::wstring& dataFolder, void (*log)(const char*))
    {
        if (!loadTried) Load(folder);
        refused = false;
        device = d; queue = q;
        started = module && module->start(device, dataFolder.c_str(), log);
    }
    bool Available() const { return started && !refused; }

    // Whether an instance for this size and depth convention is ready. Making one takes NGX tens of milliseconds
    // (it loads and prepares its network), so it is made on a thread of its own with its own command list, and
    // false is returned (the caller draws the frame another way) until that list has run on the GPU.
    bool Ready(uint32_t w, uint32_t h, uint32_t reversed, uint64_t pending)
    {
        if (!Available()) return false;
        if (building)
        {
            wanted = true;
            if (!built.load(std::memory_order_acquire)) return false;
            TakeBuilt();
            if (refused) return false;
        }
        if (feature && w == width && h == height && reversed == reversedDepth) return true;
        Retire(pending);
        wanted = true;
        width = w; height = h; reversedDepth = reversed;
        built.store(false, std::memory_order_relaxed);
        building = true;
        builder = std::thread([this] { Build(); });
        return false;
    }

    // The frame's result into frame.output, with the instance Ready made; false when the module refused it (it
    // is not offered again on this device). An instance's first frame starts it over: it has no frame before.
    bool Evaluate(G64DlaaFrame frame)
    {
        if (building || !feature) return false;
        if (!evaluated) frame.reset = 1;
        if (!module->evaluate(feature, &frame)) { refused = true; return false; }
        evaluated = true;
        return true;
    }

    // The instance is released once the frames up to `fence` are done with it (another method is chosen,
    // or the pictures are made again at another size). One still being made is released when it is done, unless
    // Ready asks for one again before that.
    void Retire(uint64_t fence)
    {
        wanted = false;
        if (feature) retired.push_back({ feature, fence });
        feature = nullptr;
    }

    // Once a frame: the instances the GPU has finished with (up to the frame `completed`) are released. Not while
    // one is being made: NGX is called from one thread at a time.
    void Collect(uint64_t completed)
    {
        if (building && built.load(std::memory_order_acquire)) TakeBuilt();
        if (building) return;
        if (feature && !wanted) Retire(0);      // the method was switched away while it was made: no frame used it
        size_t done = 0;
        while (done < retired.size() && retired[done].fence <= completed) module->release(retired[done++].feature);
        if (done) retired.erase(retired.begin(), retired.begin() + done);
    }

    // The GPU is idle and the device about to be released: every instance goes and NGX stops on it.
    void Release()
    {
        if (!started) return;
        if (building) TakeBuilt();
        Collect(UINT64_MAX);
        if (feature) module->release(feature);
        feature = nullptr;
        module->stop();
        started = false;
    }

private:
    struct RetiredFeature { G64DlaaFeature* feature; uint64_t fence; };

    const G64DlaaModule* module = nullptr;
    bool loadTried = false, started = false, refused = false;
    G64DlaaFeature* feature = nullptr;                  // the current instance; none while one is being made
    bool evaluated = false;                             // `feature` has run a frame
    bool wanted = false;                                // the method is in use: Ready was called since the last Retire
    uint32_t width = 0, height = 0, reversedDepth = 0;  // what `feature` was, or is being, made for; `builder` reads them
    std::vector<RetiredFeature> retired;                // in the order of their fences
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    std::thread builder;
    bool building = false;                              // the render thread's view: `builder` runs or is to be joined
    G64DlaaFeature* made = nullptr;                     // `builder`'s result, the render thread's once `built` is set
    std::atomic<bool> built{ false };                   // set by `builder` once its work ran on the GPU

    // The finished builder's instance becomes the current one; none: NGX refused it, and DLAA is not offered again on
    // this device.
    void TakeBuilt()
    {
        builder.join();
        building = false;
        feature = made;
        made = nullptr;
        evaluated = false;
        if (!feature) refused = true;
    }

    // On `builder`: the instance's creation recorded into a list of its own, run on the device's queue and waited
    // for. `made` stays null when anything fails.
    void Build()
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Fence> fence;
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (done && SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
            SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) &&
            SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        {
            G64DlaaFrame frame{};
            frame.list = list.Get();
            frame.width = width; frame.height = height; frame.reversedDepth = reversedDepth;
            made = module->create(&frame);
            if (SUCCEEDED(list->Close()))
            {
                ID3D12CommandList* lists[] = { list.Get() };
                queue->ExecuteCommandLists(1, lists);
                if (SUCCEEDED(queue->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, done))) WaitForSingleObject(done, INFINITE);
                else { if (made) module->release(made); made = nullptr; }
            }
            else if (made) { module->release(made); made = nullptr; }
        }
        if (done) CloseHandle(done);
        built.store(true, std::memory_order_release);
    }

    void Load(const std::wstring& folder)
    {
        loadTried = true;
        const std::wstring path = folder + L"\\g64dlaa.dll";
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
        HMODULE dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        auto entry = dll ? reinterpret_cast<G64DlaaEntry>(GetProcAddress(dll, "G64DlaaModule")) : nullptr;
        const G64DlaaModule* m = entry ? entry() : nullptr;
        if (m && m->version == G64DlaaVersion && m->start && m->create && m->evaluate && m->release && m->stop) module = m;
        else if (dll) FreeLibrary(dll);
    }
};
}  // namespace sa12
