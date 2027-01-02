// Generated frames: between two frames of the game the renderer can show one made by AMD's FSR frame generation. The module
// g64framegen.dll (native/framegen) wraps AMD's runtime, which this renderer does not link; it lies beside the renderer's module
// with AMD's loader and frame generation DLLs next to it and exports G64FrameGenerationModule.
//
// AMD's runtime brings its own swap chain, which presents from a thread of its own. Whether the window gets that one or the
// system's is decided once, when the device is made (gfx_frame_generation): the window's chain is never replaced during play.
// Generation itself starts and stops on that chain as the game goes (render/frame_generation_policy.h).
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdint>

// What the generator is made for. Any change needs another one.
struct G64FgFormat
{
    uint32_t width, height;             // of the window's buffers; the scene may be drawn smaller, never larger
    DXGI_FORMAT swapFormat;             // B8G8R8A8_UNORM, or R10G10B10A2_UNORM with HDR; the picture without interface has the same
    uint32_t reversedDepth, hdr;
};

// The scene of one frame, recorded into `list` once it is complete.
struct G64FgView
{
    ID3D12GraphicsCommandList* list;
    ID3D12Resource *depth, *motion;     // both in PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE; motion as in aa_module.h
    uint32_t renderWidth, renderHeight; // of the scene
    float jitterX, jitterY;             // as in aa_module.h
    float frameMs;                      // since the frame before
    float nearPlane, farPlane, verticalFov;
    float eye[3], up[3], right[3], forward[3];      // world space; the axes have length 1
    uint32_t reset;                     // 1: the frame before does not continue into this one
};

// Off: only the game's frames are shown, and AMD's thread rests. Hold: this frame is shown alone, and generation goes on with the next.
enum class G64FgMode : uint32_t { Off, Hold, Generate };

struct G64FgFrame
{
    uint64_t id;                        // rises by 1 with every frame presented
    G64FgMode mode;
    // Generate only: the finished scene without the interface, in the swap chain's format and in
    // PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE while Present runs. Where nothing was drawn over the scene it must equal
    // the presented picture bit for bit: AMD's shader takes any difference for interface.
    ID3D12Resource* hudless;
    uint32_t reset;
};

// Called by the module inside Present, on the thread that presents.
struct G64FgHost
{
    void* owner;
    // Right before and after the generation is recorded into `list`, for its GPU time.
    void (*generating)(void* owner, ID3D12GraphicsCommandList* list, bool begins);
    void (*log)(const char* line);      // any thread
};

struct G64FgModuleApi
{
    uint32_t version;                   // G64FgModuleVersion
    // Before the window's swap chain is made, on the thread that makes the device and before any other module of ours uses AMD's
    // loader: the runtime is loaded and asked whether it can work on this device. False (logged): not available.
    bool (*start)(ID3D12Device* device, const G64FgHost* host);
    // AMD's swap chain for the window, in place of the system's. `out` carries one reference, the caller's.
    HRESULT (*makeChain)(IDXGIFactory* factory, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc, ID3D12CommandQueue* queue, IDXGISwapChain4** out);
    // The caller has released its back buffers and the GPU is idle; it releases its reference right after.
    void (*dropChain)();
    // The generator for this format. Takes long: on the renderer's builder thread, while the last configure was Off.
    bool (*makeContext)(const G64FgFormat* format);
    void (*dropContext)();              // the last configure was Off, its presents are done and the GPU is idle
    // Before every Present while there is a generator: once per frame with Hold or Generate; Off may come at any time between frames
    // and the first frame generated after it is a reset. False: the runtime refused, or the generation of the frame before failed;
    // the frame is then shown alone.
    bool (*configure)(const G64FgFrame* frame);
    // After configure(Generate) with the same id. False: call configure(Hold) for this frame instead.
    bool (*prepare)(const G64FgView* view, uint64_t id);
    // Until everything handed to Present has been shown. Before ResizeBuffers and before anything of the chain is released.
    void (*waitForPresents)();
    // Graphics memory in bytes that the chain and a generator of this format take; 0: unknown.
    uint64_t (*memory)(const G64FgFormat* format);
    // Both AMD versions in words, for the log; the string stays until stop.
    const char* (*versions)();
    void (*stop)();                     // generator and chain are gone and the GPU is idle
};
constexpr uint32_t G64FgModuleVersion = 1;
using G64FgModuleEntry = const G64FgModuleApi* (*)();       // the export "G64FrameGenerationModule"

// What the settings page, the log and the recorder ask (Sa12FrameGenerationState, any thread).
struct G64FrameGenerationState
{
    uint32_t available;                 // the module and its files are there and the card can use it, or nothing was tried yet
    uint32_t chosen;                    // the option as set now
    uint32_t chain;                     // the window has AMD's swap chain: the option works without a restart
    uint32_t running;                   // frames are being generated now
    uint32_t refreshHz;                 // of the monitor that shows the window; 0: unknown
    uint64_t generated;                 // generated frames shown so far
    const char* reason;                 // why nothing is generated now, in a few words; a literal
};

// Exports of g64render.dll
extern "C"
{
// Before the device is made: the window gets AMD's chain. Later: on or off on the chain it has; "on" without that chain takes
// effect when the game starts the next time.
void Sa12SetFrameGeneration(bool on);
void Sa12FrameGenerationState(G64FrameGenerationState* out);
// The shortest time between two frames of the game while generating, so that both pictures can be shown; 0: no limit now.
uint64_t Sa12FrameGenerationCapNanoseconds();
}
