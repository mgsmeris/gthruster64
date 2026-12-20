// NVIDIA DLAA (deep-learning anti-aliasing at the native resolution) as an anti-aliasing method. It
// needs NVIDIA's NGX runtime, which this renderer does not link: a separate module, g64dlaa.dll
// beside the renderer's own module, wraps it and exports G64DlaaModule. The renderer loads that
// module when the device is made; without it (or on a card the module refuses) DLAA is not offered.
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

// What the module is given for a frame. Every texture is the back buffer's size and stays in the state
// named; the module records its work into `list` and leaves the descriptor heaps bound as it likes
// (the renderer binds its own again).
struct G64DlaaFrame
{
    ID3D12GraphicsCommandList* list;
    ID3D12Resource* color;          // the scene: DXGI_FORMAT_B8G8R8A8_UNORM, pixel shader resource
    ID3D12Resource* depth;          // the scene's depth buffer, pixel shader resource; read as depthFormat
    ID3D12Resource* motion;         // DXGI_FORMAT_R16G16_FLOAT, pixel shader resource: per pixel, where it was in the last
                                    // frame minus where it is, in texture coordinates (0 to 1 across the picture)
    ID3D12Resource* output;         // DXGI_FORMAT_R8G8B8A8_UNORM, unordered access
    DXGI_FORMAT depthFormat;        // the depth plane's shader resource format
    uint32_t width, height;
    float jitterX, jitterY;         // the offset of the scene's projection in pixels (x right, y down)
    uint32_t reset;                 // 1: the last frame's result does not continue into this one (first frame, a new size, a cut)
    uint32_t reversedDepth;         // 1: 1 is the near plane and 0 the far one
};

struct G64DlaaModule
{
    uint32_t version;               // G64DlaaVersion
    // Ready for frames of this size on this device and queue; false: the card or driver cannot run DLAA.
    bool (*create)(ID3D12Device* device, ID3D12CommandQueue* queue, uint32_t width, uint32_t height);
    bool (*evaluate)(const G64DlaaFrame* frame);
    // Called once the GPU has finished every frame that used the module's objects.
    void (*destroy)();
};
constexpr uint32_t G64DlaaVersion = 1;
using G64DlaaEntry = const G64DlaaModule* (*)();      // the export "G64DlaaModule"

namespace sa12
{
class DlaaRuntime
{
public:
    // When the device is made: the module from `folder` (the renderer module's own), once per process.
    void Load(const std::wstring& folder)
    {
        if (tried) return;
        tried = true;
        const std::wstring path = folder + L"\\g64dlaa.dll";
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
        HMODULE dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        auto entry = dll ? reinterpret_cast<G64DlaaEntry>(GetProcAddress(dll, "G64DlaaModule")) : nullptr;
        const G64DlaaModule* m = entry ? entry() : nullptr;
        if (m && m->version == G64DlaaVersion && m->create && m->evaluate && m->destroy) module = m;
        else if (dll) FreeLibrary(dll);
    }
    bool Available() const { return module != nullptr && !refused; }

    // The frame's result into frame.output; false when the module cannot run (it is not offered again).
    bool Evaluate(ID3D12Device* dev, ID3D12CommandQueue* queue, const G64DlaaFrame& frame)
    {
        if (!Available()) return false;
        if (frame.width != width || frame.height != height)
        {
            if (width) module->destroy();
            width = height = 0;
            if (!module->create(dev, queue, frame.width, frame.height)) { refused = true; return false; }
            width = frame.width; height = frame.height;
        }
        if (module->evaluate(&frame)) return true;
        refused = true;
        return false;
    }

    // After the GPU is idle (the device is released, or the size changes with a mode change).
    void Release()
    {
        if (module && width) module->destroy();
        width = height = 0;
    }

private:
    const G64DlaaModule* module = nullptr;
    bool tried = false, refused = false;
    uint32_t width = 0, height = 0;
};
}  // namespace sa12
