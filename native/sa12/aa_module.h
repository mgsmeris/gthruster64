// Anti-aliasing methods that a separate module brings: NVIDIA DLAA (g64dlaa.dll, native/dlaa) and AMD FSR at the native
// resolution (g64fsr.dll, native/fsr). Each module wraps the vendor's own runtime, which this renderer does not link, lies
// beside the renderer's module with the vendor's DLLs next to it, and exports G64AaModule. When the device is made the
// renderer loads it and starts it on the device, on a thread of its own (NVIDIA's start takes seconds); without the module, or
// on a card or driver the vendor's runtime refuses, the method is not offered.
//
// The renderer gives a module what the temporal method (taa.h) works from: the scene's colour, its
// depth, the motion of each pixel since the last frame and the sub-pixel offset the scene's
// projection had, and takes the result from an output texture it then copies into the back buffer.
//
// Included by taa.h.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <wrl/client.h>
#include <vector>

// What the module is given for a frame. Every texture is the back buffer's size. The inputs are in the
// shader resource state of both pixel and non-pixel shaders, the output in the unordered access state;
// the module records its work into `list` and leaves the descriptor heaps and the compute state bound as
// it likes (the renderer binds its own again).
struct G64AaFrame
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
    float nearPlane, farPlane;      // of the scene's projection, in world units
    float verticalFov;              // in radians
};

// An instance for frames of one size and depth convention, owned and defined by the module.
struct G64AaFeature;

struct G64AaModuleApi
{
    uint32_t version;               // G64AaModuleVersion
    // The vendor's runtime started on this device; true: the method runs on it. `dataFolder` takes the runtime's own files (it
    // must be writable); `log` gets a line saying why the method is not available. Once per device, before anything else.
    bool (*start)(ID3D12Device* device, const wchar_t* dataFolder, void (*log)(const char* line));
    // An instance for frames like `frame` (its size and depth convention), its set-up recorded into
    // frame->list. Null: the runtime refused it (logged).
    G64AaFeature* (*create)(const G64AaFrame* frame);
    bool (*evaluate)(G64AaFeature* feature, const G64AaFrame* frame);
    // Once the GPU has finished every frame that used the instance.
    void (*release)(G64AaFeature* feature);
    // Every instance released and the GPU idle: the runtime stops on the device start was given.
    void (*stop)();
};
constexpr uint32_t G64AaModuleVersion = 3;
using G64AaModuleEntry = const G64AaModuleApi* (*)();      // the export "G64AaModule"

namespace sa12
{
class AaModuleRuntime
{
public:
    uint64_t passes = 0;                    // frames the module resolved
    std::string error;                      // why the method stopped; cleared when it is chosen again

    // vendorObjects: held while the module starts, makes or releases an instance, for a vendor whose runtime another module of ours
    // uses too (AmdObjects in frame_generation.h); null: nobody else does.
    AaModuleRuntime(const wchar_t* moduleFile, const char* methodName, std::mutex* vendorObjects = nullptr) : file(moduleFile), name(methodName), vendor(vendorObjects) {}
    const char* Name() const { return name; }
    // Offline tests: another module in place of this one, from the next Start on. The string must stay.
    void UseFile(const wchar_t* moduleFile) { file = moduleFile; }

    // When a device is made: the module from `folder` (the renderer module's own; loaded once per process) is started on it,
    // on the builder. Nothing is started where the module is not there.
    void Start(const std::wstring& folder, ID3D12Device* d, ID3D12CommandQueue* q, const std::wstring& dataFolder, void (*log)(const char*))
    {
        refused = started = false;
        device = d; queue = q;
        const std::wstring path = folder + L"\\" + file;
        if (triedFile == file ? !module : GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
        BeginWork(Work::Starting, [this, path, dataFolder, log]
        {
            const std::unique_lock<std::mutex> objects = HoldVendor();
            if (triedFile != file) Load(path);
            started = module && module->start(device, dataFolder.c_str(), log);
        });
    }
    // At the start of a frame: takes the end of the start. True when it has just ended without the module running; the method is
    // not available from then on. The answer changes only here, so that it holds for the whole of a frame.
    bool TakeStart() { return work == Work::Starting && FinishWork() && !started; }
    bool Starting() const { return work == Work::Starting; }
    // Whether the method can be chosen: not refused so far. While the module starts it can, and its frames are drawn another way
    // (Ready) until it runs.
    bool Available() const { return work == Work::Starting || (started && !refused); }

    // Whether an instance for this size and depth convention is ready. Making one takes tens of milliseconds
    // (DLAA loads and prepares its network), so it is made on a thread of its own with its own command list, and
    // false is returned (the caller draws the frame another way) until that list has run on the GPU.
    bool Ready(uint32_t w, uint32_t h, uint32_t reversed, uint64_t pending)
    {
        if (!Available() || work == Work::Starting) return false;
        if (work != Work::None)
        {
            wanted = true;
            if (!FinishWork() || refused) return false;
        }
        if (feature && w == width && h == height && reversed == reversedDepth) return true;
        Retire(pending);
        wanted = true;
        width = w; height = h; reversedDepth = reversed;
        BeginWork(Work::Building, [this] { Build(); });
        return false;
    }

    // The frame's result into frame.output, with the instance Ready made; false when the module refused it (it
    // is not offered again on this device). An instance's first frame starts it over: it has no frame before.
    bool Evaluate(G64AaFrame frame)
    {
        if (work != Work::None || !feature) return false;
        if (!evaluated) frame.reset = 1;
        if (!module->evaluate(feature, &frame)) { refused = true; return false; }
        evaluated = true;
        passes++;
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

    // Once a frame: the instances the GPU has finished with (up to the frame `completed`) are released. Not while the
    // builder is at work: a module is called from one thread at a time.
    void Collect(uint64_t completed)
    {
        if (work == Work::Starting || (work != Work::None && !FinishWork())) return;
        if (feature && !wanted) Retire(0);      // the method was switched away while it was made: no frame used it
        size_t done = 0;
        while (done < retired.size() && retired[done].fence <= completed) done++;
        if (!done) return;
        // on this thread below while the method is in use: another module's work, which takes long, is not waited for
        std::unique_lock<std::mutex> objects;
        if (feature && vendor && !(objects = std::unique_lock<std::mutex>(*vendor, std::try_to_lock))) return;
        std::vector<RetiredFeature> finished(retired.begin(), retired.begin() + done);
        retired.erase(retired.begin(), retired.begin() + done);
        // FSR takes 5 ms to let go of one at 2560x1440: on the builder, unless the method is in use (after a change of size)
        if (feature)
        {
            ReleaseAll(finished);
            return;
        }
        BeginWork(Work::Releasing, [this, finished = std::move(finished)]
        {
            const std::unique_lock<std::mutex> held = HoldVendor();
            ReleaseAll(finished);
        });
    }

    // The GPU is idle and the device about to be released: every instance goes and the module stops on it. A start still running
    // is waited for: the vendor's runtime holds the device until it is told to stop.
    void Release()
    {
        if (work != Work::None) JoinWork();
        if (!started) return;
        const std::unique_lock<std::mutex> objects = HoldVendor();
        ReleaseAll(retired);
        retired.clear();
        if (feature) module->release(feature);
        feature = nullptr;
        module->stop();
        started = false;
    }

private:
    struct RetiredFeature { G64AaFeature* feature; uint64_t fence; };

    // What `builder` does, as the render thread sees it: until it has joined the thread. The module is the builder's meanwhile.
    enum class Work { None, Starting, Building, Releasing };

    const wchar_t* file;
    const char* const name;
    std::mutex* const vendor;
    const wchar_t* triedFile = nullptr;                 // the file `module` was loaded from, or could not be
    const G64AaModuleApi* module = nullptr;
    bool started = false, refused = false;              // `started` is the builder's while it starts the module
    G64AaFeature* feature = nullptr;                  // the current instance; none while one is being made
    bool evaluated = false;                             // `feature` has run a frame
    bool wanted = false;                                // the method is in use: Ready was called since the last Retire
    uint32_t width = 0, height = 0, reversedDepth = 0;  // what `feature` was, or is being, made for; `builder` reads them
    std::vector<RetiredFeature> retired;                // in the order of their fences
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    std::thread builder;
    Work work = Work::None;
    G64AaFeature* made = nullptr;                     // `builder`'s result, the render thread's once `workDone` is set
    std::atomic<bool> workDone{ false };                // set by `builder` at its end; an instance is made on the GPU too then

    template <class Task> void BeginWork(Work kind, Task task)
    {
        workDone.store(false, std::memory_order_relaxed);
        work = kind;
        builder = std::thread([this, task = std::move(task)] { task(); workDone.store(true, std::memory_order_release); });
    }
    // Whether the builder is done; it is joined then and its result taken.
    bool FinishWork()
    {
        if (!workDone.load(std::memory_order_acquire)) return false;
        JoinWork();
        return true;
    }
    void JoinWork()
    {
        builder.join();
        if (std::exchange(work, Work::None) == Work::Building) TakeBuilt();
    }
    std::unique_lock<std::mutex> HoldVendor() const { return vendor ? std::unique_lock<std::mutex>(*vendor) : std::unique_lock<std::mutex>(); }
    void ReleaseAll(const std::vector<RetiredFeature>& features) const { for (const RetiredFeature& r : features) module->release(r.feature); }
    // The finished builder's instance becomes the current one; none: the module refused it, and the method is not
    // offered again on this device.
    void TakeBuilt()
    {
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
            G64AaFrame frame{};
            frame.list = list.Get();
            frame.width = width; frame.height = height; frame.reversedDepth = reversedDepth;
            {
                const std::unique_lock<std::mutex> objects = HoldVendor();
                made = module->create(&frame);
            }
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
    }

    // On `builder`: `module` stays null when the file is not a module of this version.
    void Load(const std::wstring& path)
    {
        triedFile = file;
        module = nullptr;
        HMODULE dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        auto entry = dll ? reinterpret_cast<G64AaModuleEntry>(GetProcAddress(dll, "G64AaModule")) : nullptr;
        const G64AaModuleApi* m = entry ? entry() : nullptr;
        if (m && m->version == G64AaModuleVersion && m->start && m->create && m->evaluate && m->release && m->stop) module = m;
        else if (dll) FreeLibrary(dll);
    }
};
}  // namespace sa12
