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
#include <string>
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
    void Start(const std::wstring& folder, ID3D12Device* device, const std::wstring& dataFolder, void (*log)(const char*))
    {
        if (!loadTried) Load(folder);
        refused = false;
        started = module && module->start(device, dataFolder.c_str(), log);
    }
    bool Available() const { return started && !refused; }

    // The frame's result into frame.output; false when the module cannot run (it is not offered again on
    // this device). `pending` is the fence of the frame being recorded.
    bool Evaluate(const G64DlaaFrame& frame, uint64_t pending)
    {
        if (!Available()) return false;
        if (feature && (frame.width != width || frame.height != height || frame.reversedDepth != reversedDepth)) Retire(pending);
        if (!feature)
        {
            feature = module->create(&frame);
            if (!feature) { refused = true; return false; }
            width = frame.width; height = frame.height; reversedDepth = frame.reversedDepth;
        }
        if (module->evaluate(feature, &frame)) return true;
        refused = true;
        return false;
    }

    // The instance is released once the frames up to `fence` are done with it (another method is chosen,
    // or the pictures are made again at another size).
    void Retire(uint64_t fence)
    {
        if (feature) retired.push_back({ feature, fence });
        feature = nullptr;
    }

    // Once a frame: the instances the GPU has finished with (up to the frame `completed`) are released.
    void Collect(uint64_t completed)
    {
        size_t done = 0;
        while (done < retired.size() && retired[done].fence <= completed) module->release(retired[done++].feature);
        retired.erase(retired.begin(), retired.begin() + done);
    }

    // The GPU is idle and the device about to be released: every instance goes and NGX stops on it.
    void Release()
    {
        if (!started) return;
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
    G64DlaaFeature* feature = nullptr;
    uint32_t width = 0, height = 0, reversedDepth = 0;  // what `feature` was made for
    std::vector<RetiredFeature> retired;                // in the order of their fences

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
