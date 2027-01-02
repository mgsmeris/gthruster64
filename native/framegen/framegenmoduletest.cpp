// Offline test of g64framegen.dll on the real graphics card. The module's source is part of this program, so that the test can
// give its callback a texture of its own and can have AMD's runtime fail; the built DLL is only loaded and asked for its table.
//   framegenmoduletest            a generated picture against the one that belongs in the middle, interface, resets; then AMD's
//                                 swap chain on a window that is never shown: 1,000 presents with changes of mode, size and
//                                 format. With the validation layer. Exits 1 on a failure.
//   framegenmoduletest measure    what generating costs at 2560x1440, GPU and CPU, against the system's swap chain (one minute)
#define G64_FRAMEGEN_EXTRA_FLAGS FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING
#include "g64framegen.cpp"

#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")

namespace
{
using Microsoft::WRL::ComPtr;

int g_failures = 0;
void Check(bool ok, const char* what)
{
    printf("%s %s\n", ok ? "  ok  " : "  FAIL", what);
    g_failures += !ok;
}
// For what the test itself needs; nothing can be said without it.
void Must(HRESULT hr, const char* what)
{
    if (SUCCEEDED(hr)) return;
    printf("  FAIL %s: 0x%08lX\n", what, static_cast<unsigned long>(hr));
    exit(1);
}

constexpr uint32_t Slots = 3;
constexpr D3D12_RESOURCE_STATES ShaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

double Milliseconds()
{
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return 1000.0 * now.QuadPart / frequency.QuadPart;
}

// The pattern: coloured patches of several sizes with fine detail, which a shift of some pixels changes nearly everywhere.
// `work` repeats it, to keep the card as busy as a game would.
constexpr char PatternShader[] = R"(
cbuffer Frame : register(b0) { float2 shift; uint work; };
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0, 1); }
float hash(float2 cell) { return frac(sin(dot(cell, float2(12.9898, 78.233))) * 43758.5453); }
float noise(float2 p)
{
    float2 cell = floor(p), t = frac(p);
    t = t * t * (3 - 2 * t);
    return lerp(lerp(hash(cell), hash(cell + float2(1, 0)), t.x), lerp(hash(cell + float2(0, 1)), hash(cell + 1), t.x), t.y);
}
float4 ps(float4 position : SV_Position) : SV_Target
{
    float2 p = position.xy - shift + 4096;
    float3 colour = float3(noise(p / 9) * 0.5 + noise(p / 61) * 0.5, noise(p / 17 + 50), noise(p / 33 + 90) * 0.7 + noise(p / 5) * 0.3);
    float extra = 0;
    for (uint i = 0; i < work; i++) extra += noise(p / 7 + i);
    return float4(colour + (extra < 0 ? 1 : 0), 1);
}
)";

// Direct3D objects of the test. One per run: the validation layer is chosen before the device is made.
struct Gpu
{
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter3> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12InfoQueue> messages;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0;
    std::array<ComPtr<ID3D12CommandAllocator>, Slots> allocators;
    std::array<uint64_t, Slots> slotFences{};
    uint32_t slot = 0;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3DBlob> vertexShader, pixelShader;
    std::map<DXGI_FORMAT, ComPtr<ID3D12PipelineState>> pipelines;

    explicit Gpu(bool validate)
    {
        if (validate)
        {
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
        }
        Must(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "DXGI factory");
        Must(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)), "graphics adapter");
        DXGI_ADAPTER_DESC1 desc{};
        ComPtr<IDXGIAdapter1> described;
        if (SUCCEEDED(adapter.As(&described))) described->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE || FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))))
        {
            printf("SKIPPED: no graphics card for Direct3D 12\n");
            exit(0);
        }
        printf("       %ls%s\n", desc.Description, validate ? ", with the validation layer" : "");
        if (validate && FAILED(device.As(&messages))) printf("       the validation layer is not installed: its messages are not compared\n");
        if (messages) messages->SetMessageCountLimit(~0ull);
        const D3D12_COMMAND_QUEUE_DESC queueDesc{ D3D12_COMMAND_LIST_TYPE_DIRECT };
        Must(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "queue");
        Must(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        for (auto& allocator : allocators) Must(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "allocator");
        Must(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list)), "list");
        Must(list->Close(), "list");

        D3D12_ROOT_PARAMETER constants{};
        constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        constants.Constants.Num32BitValues = 3;
        const D3D12_ROOT_SIGNATURE_DESC rootDesc{ 1, &constants };
        ComPtr<ID3DBlob> blob;
        Must(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr), "root signature");
        Must(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)), "root signature");
        Must(D3DCompile(PatternShader, sizeof PatternShader - 1, nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vertexShader, nullptr), "vertex shader");
        Must(D3DCompile(PatternShader, sizeof PatternShader - 1, nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &pixelShader, nullptr), "pixel shader");
    }

    ID3D12PipelineState* Pipeline(DXGI_FORMAT format)
    {
        ComPtr<ID3D12PipelineState>& pipeline = pipelines[format];
        if (pipeline) return pipeline.Get();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root.Get();
        desc.VS = { vertexShader->GetBufferPointer(), vertexShader->GetBufferSize() };
        desc.PS = { pixelShader->GetBufferPointer(), pixelShader->GetBufferSize() };
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = ~0u;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = format;
        desc.SampleDesc.Count = 1;
        Must(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)), "pipeline");
        return pipeline.Get();
    }

    ComPtr<ID3D12Resource> Texture(uint32_t width, uint32_t height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) const
    {
        const D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width; desc.Height = height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = flags;
        ComPtr<ID3D12Resource> texture;
        Must(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&texture)), "texture");
        return texture;
    }
    ComPtr<ID3D12Resource> Readback(uint64_t bytes) const
    {
        const D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> buffer;
        Must(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)), "readback buffer");
        return buffer;
    }
    ComPtr<ID3D12DescriptorHeap> Descriptors(D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t count) const
    {
        const D3D12_DESCRIPTOR_HEAP_DESC desc{ type, count };
        ComPtr<ID3D12DescriptorHeap> heap;
        Must(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), "descriptors");
        return heap;
    }

    void WaitFor(uint64_t value)
    {
        if (fence->GetCompletedValue() < value) Must(fence->SetEventOnCompletion(value, nullptr), "waiting for the card");
    }
    void Begin()
    {
        WaitFor(slotFences[slot]);
        Must(allocators[slot]->Reset(), "allocator");
        Must(list->Reset(allocators[slot].Get(), nullptr), "list");
    }
    void Execute()
    {
        Must(list->Close(), "the recorded list");
        ID3D12CommandList* const lists[] = { list.Get() };
        queue->ExecuteCommandLists(1, lists);
    }
    void EndFrame()
    {
        Must(queue->Signal(fence.Get(), ++fenceValue), "signal");
        slotFences[slot] = fenceValue;
        slot = (slot + 1) % Slots;
    }
    void Idle()
    {
        Must(queue->Signal(fence.Get(), ++fenceValue), "signal");
        WaitFor(fenceValue);
    }
    void Barrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) const
    {
        D3D12_RESOURCE_BARRIER barrier{ D3D12_RESOURCE_BARRIER_TYPE_TRANSITION };
        barrier.Transition = { resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after };
        list->ResourceBarrier(1, &barrier);
    }

    // Errors of the validation layer so far; each text is printed once.
    uint64_t ValidationErrors() const
    {
        if (!messages) return 0;
        uint64_t errors = 0;
        std::map<D3D12_MESSAGE_ID, uint32_t> seen;
        for (uint64_t i = 0; i < messages->GetNumStoredMessages(); i++)
        {
            size_t size = 0;
            messages->GetMessage(i, nullptr, &size);
            std::vector<char> buffer(size);
            auto* const message = reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
            if (FAILED(messages->GetMessage(i, message, &size)) || message->Severity > D3D12_MESSAGE_SEVERITY_WARNING) continue;
            const bool error = message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR;
            errors += error;
            if (!seen[message->ID]++) printf("       validation %s: %.400s\n", error ? "error" : "warning", message->pDescription);
        }
        return errors;
    }
    uint64_t VideoMemory() const
    {
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
        return info.CurrentUsage;
    }
};

// What the module tells its host: the generations of a frame, timed on the card.
struct Host
{
    Gpu& gpu;
    ComPtr<ID3D12QueryHeap> times;
    ComPtr<ID3D12Resource> read;
    std::array<bool, Slots> prepared{}, timed{};
    std::vector<double> prepareMs, generateMs;
    uint32_t generations = 0;

    explicit Host(Gpu& g) : gpu(g)
    {
        const D3D12_QUERY_HEAP_DESC desc{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Slots * 4 };
        Must(gpu.device->CreateQueryHeap(&desc, IID_PPV_ARGS(&times)), "timestamps");
        read = gpu.Readback(Slots * 4 * sizeof(uint64_t));
    }
    void Mark(ID3D12GraphicsCommandList* list, uint32_t pair, bool begins)
    {
        const uint32_t first = gpu.slot * 4 + pair * 2;
        list->EndQuery(times.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first + !begins);
        if (begins) return;
        list->ResolveQueryData(times.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, 2, read.Get(), first * sizeof(uint64_t));
        (pair ? timed : prepared)[gpu.slot] = true;
    }
    // At the start of a frame, once its slot is free.
    void Collect()
    {
        uint64_t frequency = 0;
        gpu.queue->GetTimestampFrequency(&frequency);
        const uint64_t* ticks = nullptr;
        Must(read->Map(0, nullptr, const_cast<void**>(reinterpret_cast<const void**>(&ticks))), "timestamps");
        const uint64_t* const mine = ticks + gpu.slot * 4;
        if (std::exchange(prepared[gpu.slot], false)) prepareMs.push_back(1000.0 * (mine[1] - mine[0]) / frequency);
        if (std::exchange(timed[gpu.slot], false)) generateMs.push_back(1000.0 * (mine[3] - mine[2]) / frequency);
        read->Unmap(0, nullptr);
    }
    static void Generating(void* owner, ID3D12GraphicsCommandList* list, bool begins)
    {
        Host& host = *static_cast<Host*>(owner);
        host.generations += begins;
        host.Mark(list, 1, begins);
    }
    static void Line(const char* line) { printf("       | %s\n", line); }
    G64FgHost Callbacks() { return { this, Generating, Line }; }
};

// The pictures of a frame, as the renderer has them at the scene's end.
struct Scene
{
    Gpu& gpu;
    uint32_t width, height;
    DXGI_FORMAT format;
    bool reversed;
    ComPtr<ID3D12Resource> hudless, depth, motion;
    ComPtr<ID3D12DescriptorHeap> targets, depthView;
    uint32_t targetSize;

    Scene(Gpu& g, uint32_t w, uint32_t h, DXGI_FORMAT f, bool reversedDepth) : gpu(g), width(w), height(h), format(f), reversed(reversedDepth)
    {
        hudless = gpu.Texture(w, h, f, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, ShaderRead);
        // the renderer's own two depth formats
        depth = gpu.Texture(w, h, reversed ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, ShaderRead);
        motion = gpu.Texture(w, h, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, ShaderRead);
        targets = gpu.Descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2 + Slots);
        depthView = gpu.Descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1);
        targetSize = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        View(0, hudless.Get());
        View(1, motion.Get());
        D3D12_DEPTH_STENCIL_VIEW_DESC view{};
        view.Format = reversed ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D24_UNORM_S8_UINT;
        view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        gpu.device->CreateDepthStencilView(depth.Get(), &view, depthView->GetCPUDescriptorHandleForHeapStart());
    }
    D3D12_CPU_DESCRIPTOR_HANDLE Target(uint32_t index) const { return { targets->GetCPUDescriptorHandleForHeapStart().ptr + size_t(index) * targetSize }; }
    void View(uint32_t index, ID3D12Resource* resource) const { gpu.device->CreateRenderTargetView(resource, nullptr, Target(index)); }

    // The pattern moved by (x, y) pixels from where it was made.
    void Draw(ID3D12Resource* picture, uint32_t target, float x, float y, uint32_t work = 0) const
    {
        const D3D12_VIEWPORT viewport{ 0, 0, float(width), float(height), 0, 1 };
        const D3D12_RECT all{ 0, 0, LONG(width), LONG(height) };
        const D3D12_CPU_DESCRIPTOR_HANDLE view = Target(target);
        struct { float x, y; uint32_t work; } const constants{ x, y, work };
        gpu.Barrier(picture, ShaderRead, D3D12_RESOURCE_STATE_RENDER_TARGET);
        gpu.list->SetGraphicsRootSignature(gpu.root.Get());
        gpu.list->SetPipelineState(gpu.Pipeline(format));
        gpu.list->SetGraphicsRoot32BitConstants(0, 3, &constants, 0);
        gpu.list->RSSetViewports(1, &viewport);
        gpu.list->RSSetScissorRects(1, &all);
        gpu.list->OMSetRenderTargets(1, &view, FALSE, nullptr);
        gpu.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        gpu.list->DrawInstanced(3, 1, 0, 0);
        gpu.Barrier(picture, D3D12_RESOURCE_STATE_RENDER_TARGET, ShaderRead);
    }
    // A wall across the view, and the motion of a camera that passes it at (x, y) pixels a frame.
    void DrawDepthAndMotion(float x, float y) const
    {
        gpu.Barrier(depth.Get(), ShaderRead, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        gpu.Barrier(motion.Get(), ShaderRead, D3D12_RESOURCE_STATE_RENDER_TARGET);
        gpu.list->ClearDepthStencilView(depthView->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, reversed ? 0.02f : 0.98f, 0, 0, nullptr);
        const float previousMinusNow[4] = { -x / width, -y / height };
        gpu.list->ClearRenderTargetView(Target(1), previousMinusNow, 0, nullptr);
        gpu.Barrier(depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, ShaderRead);
        gpu.Barrier(motion.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, ShaderRead);
    }
    // The finished frame into `output`, which is in PRESENT: the scene and an interface of bright, dark and thin parts.
    void Finish(ID3D12Resource* output, uint32_t target, bool interfaceDrawn) const
    {
        gpu.Barrier(output, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        gpu.Barrier(hudless.Get(), ShaderRead, D3D12_RESOURCE_STATE_COPY_SOURCE);
        gpu.list->CopyResource(output, hudless.Get());
        gpu.Barrier(hudless.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, ShaderRead);
        gpu.Barrier(output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (interfaceDrawn)
        {
            const float black[4] = { 0, 0, 0, 1 }, white[4] = { 1, 1, 1, 1 }, red[4] = { 0.8f, 0.1f, 0.05f, 1 };
            const D3D12_RECT panel = Panel(), bar{ 40, 40, 240, 52 };
            gpu.list->ClearRenderTargetView(Target(target), black, 1, &panel);
            // one by one: with all of them in a call the validation layer ends the process
            for (const D3D12_RECT& stroke : Text()) gpu.list->ClearRenderTargetView(Target(target), white, 1, &stroke);
            gpu.list->ClearRenderTargetView(Target(target), red, 1, &bar);
        }
        gpu.Barrier(output, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    }
    D3D12_RECT Panel() const { return { 40, LONG(height) - 160, 400, LONG(height) - 40 }; }
    // Strokes two pixels wide, in the panel and, without anything behind them, over the scene.
    std::vector<D3D12_RECT> Text() const
    {
        std::vector<D3D12_RECT> strokes;
        for (LONG i = 0; i < 40; i++)
        {
            strokes.push_back({ 60 + i * 8, LONG(height) - 120, 62 + i * 8, LONG(height) - 100 });
            strokes.push_back({ 500 + i * 8, 100, 502 + i * 8, 120 });
        }
        return strokes;
    }

    G64FgView View(float ms, bool reset) const
    {
        G64FgView view{};
        view.list = gpu.list.Get();
        view.depth = depth.Get(); view.motion = motion.Get();
        view.renderWidth = width; view.renderHeight = height;
        view.frameMs = ms;
        view.nearPlane = 7; view.farPlane = 28000;
        view.verticalFov = 1.0f;
        view.up[2] = view.right[1] = view.forward[0] = 1;
        view.reset = reset;
        return view;
    }
    G64FgFormat Format() const { return { width, height, format, reversed, format == DXGI_FORMAT_R10G10B10A2_UNORM }; }
};

// A picture of the card, as 8 or 10 bits a channel.
struct Picture
{
    uint32_t width, height;
    bool tenBits;
    std::vector<uint32_t> pixels;

    std::array<int, 3> At(uint32_t x, uint32_t y) const
    {
        const uint32_t p = pixels[size_t(y) * width + x];
        if (tenBits) return { int(p & 1023), int(p >> 10 & 1023), int(p >> 20 & 1023) };
        return { int(p & 255), int(p >> 8 & 255), int(p >> 16 & 255) };
    }
};

Picture Read(Gpu& gpu, ID3D12Resource* texture, D3D12_RESOURCE_STATES state)
{
    const D3D12_RESOURCE_DESC desc = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint64_t bytes = 0;
    gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    const ComPtr<ID3D12Resource> buffer = gpu.Readback(bytes);
    gpu.Begin();
    gpu.Barrier(texture, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from{ texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }, to{ buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
    to.PlacedFootprint = footprint;
    gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    gpu.Barrier(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    gpu.Execute();
    gpu.EndFrame();
    gpu.Idle();

    Picture picture{ uint32_t(desc.Width), desc.Height, desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM, {} };
    picture.pixels.resize(size_t(picture.width) * picture.height);
    const char* rows = nullptr;
    Must(buffer->Map(0, nullptr, const_cast<void**>(reinterpret_cast<const void**>(&rows))), "reading a picture");
    for (uint32_t y = 0; y < picture.height; y++)
        memcpy(&picture.pixels[size_t(y) * picture.width], rows + size_t(y) * footprint.Footprint.RowPitch, size_t(picture.width) * 4);
    buffer->Unmap(0, nullptr);
    return picture;
}

// The mean difference of two pictures per channel, in thousandths of full brightness, away from the edges and the interface.
double Difference(const Picture& a, const Picture& b, const Picture& finished, const Picture& hudless)
{
    constexpr uint32_t Edge = 48;
    uint64_t sum = 0, count = 0;
    for (uint32_t y = Edge; y < a.height - Edge; y++)
        for (uint32_t x = Edge; x < a.width - Edge; x++)
        {
            if (finished.At(x, y) != hudless.At(x, y)) continue;
            const auto first = a.At(x, y), second = b.At(x, y);
            for (size_t c = 0; c < 3; c++) sum += std::abs(first[c] - second[c]);
            count += 3;
        }
    return 1000.0 * sum / count / (a.tenBits ? 1023 : 255);
}

double PrivateMegabytes()
{
    PROCESS_MEMORY_COUNTERS_EX counters{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof counters);
    return counters.PrivateUsage / 1048576.0;
}

HWND HiddenWindow()
{
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = DefWindowProcW;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"framegenmoduletest";
    RegisterClassW(&windowClass);
    return CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, windowClass.lpszClassName, L"", WS_POPUP, 0, 0, 1280, 720, nullptr, nullptr, windowClass.hInstance, nullptr);
}

DXGI_SWAP_CHAIN_DESC1 ChainDesc(uint32_t width, uint32_t height, uint32_t buffers)
{
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width; desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = buffers;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    return desc;
}

// Generates into a texture of the test, by the callback that AMD's Present calls: every part but the showing.
void TestPicture(Gpu& gpu, Host& host, IDXGISwapChain4* chain, DXGI_FORMAT format, bool reversed, const char* name)
{
    constexpr uint32_t Width = 1280, Height = 720;
    constexpr float StepX = 12, StepY = -6;                 // even: the middle falls on whole pixels
    const bool hdr = format == DXGI_FORMAT_R10G10B10A2_UNORM;
    printf("-- pictures, %s\n", name);
    const Scene scene(gpu, Width, Height, format, reversed);
    const G64FgFormat made = scene.Format();
    if (!Module.makeContext(&made)) { Check(false, "the generator is made"); return; }
    const auto finished = gpu.Texture(Width, Height, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    const auto generated = gpu.Texture(Width, Height, format, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const auto expected = gpu.Texture(Width, Height, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, ShaderRead);
    scene.View(2, finished.Get());
    scene.View(3, expected.Get());

    uint64_t id = 100;
    const auto frame = [&](float position, bool motionKnown, bool reset)
    {
        host.Collect();
        gpu.Begin();
        scene.Draw(scene.hudless.Get(), 0, StepX * position, StepY * position);
        scene.DrawDepthAndMotion(motionKnown ? StepX : 0, motionKnown ? StepY : 0);
        const G64FgFrame settings{ ++id, G64FgMode::Generate, scene.hudless.Get(), reset };
        const G64FgView view = scene.View(14, reset);
        const bool taken = Module.configure(&settings) && Module.prepare(&view, id);
        scene.Draw(expected.Get(), 3, StepX * (position - 0.5f), StepY * (position - 0.5f));
        scene.Finish(finished.Get(), 2, true);
        ffxDispatchDescFrameGeneration params{};
        params.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
        params.commandList = gpu.list.Get();
        params.presentColor = ffxApiGetResourceDX12(finished.Get(), FFX_API_RESOURCE_STATE_PRESENT);
        params.outputs[0] = ffxApiGetResourceDX12(generated.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        params.numGeneratedFrames = 1;
        params.backbufferTransferFunction = hdr ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        params.minMaxLuminance[1] = hdr ? 1000.0f : 200.0f;
        params.frameID = id;
        const bool made = Generate(&params, nullptr) == FFX_API_RETURN_OK && params.numGeneratedFrames == 1;
        gpu.Execute();
        gpu.EndFrame();
        return taken && made;
    };
    const auto compare = [&](const char* what)
    {
        const Picture made = Read(gpu, generated.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS), real = Read(gpu, finished.Get(), D3D12_RESOURCE_STATE_PRESENT);
        const Picture plain = Read(gpu, scene.hudless.Get(), ShaderRead), middle = Read(gpu, expected.Get(), ShaderRead);
        const double toMiddle = Difference(made, middle, real, plain), toReal = Difference(made, real, real, plain), apart = Difference(middle, real, real, plain);
        uint32_t interfacePixels = 0, changed = 0;
        for (uint32_t y = 0; y < Height; y++)
            for (uint32_t x = 0; x < Width; x++)
                if (real.At(x, y) != plain.At(x, y)) { interfacePixels++; changed += made.At(x, y) != real.At(x, y); }
        printf("       %s: off the middle by %.1f, off the real picture by %.1f (those two are %.1f apart), in thousandths; "
               "%u of %u interface pixels differ from the real picture\n", what, toMiddle, toReal, apart, changed, interfacePixels);
        struct { double toMiddle, toReal, apart; uint32_t changed; } const result{ toMiddle, toReal, apart, changed };
        return result;
    };

    bool taken = frame(0, true, true);
    const auto first = compare("first frame");
    Check(taken && first.toReal == 0, "a reset repeats the real picture");
    for (int i = 1; i <= 20; i++) taken &= frame(float(i), true, false);
    const auto moving = compare("moving camera");
    Check(taken && moving.toMiddle < 0.1 * moving.apart, "a moving picture lands in the middle");
    Check(moving.changed == 0, "the interface is the real picture's");
    taken = frame(60, true, true);
    Check(taken && compare("cut").toReal == 0, "a cut repeats the real picture");
    for (int i = 61; i <= 90; i++) taken &= frame(float(i), false, false);
    compare("motion not known to the renderer (moving players)");
    Check(taken, "every frame was taken");

    const G64FgFrame last{ ++id, G64FgMode::Off };
    Check(Module.configure(&last), "switched off");
    Module.waitForPresents();
    gpu.Idle();
    Module.dropContext();
    chain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
}

// A renderer's frames on a swap chain, in the order of the interface's rules.
struct Presenter
{
    Gpu& gpu;
    Host& host;
    IDXGISwapChain4* chain;
    bool amd;                                   // the chain is AMD's and there is a generator
    std::unique_ptr<Scene> scene;
    std::vector<ComPtr<ID3D12Resource>> buffers;
    uint64_t id = 0;
    float position = 0;

    Presenter(Gpu& g, Host& h, IDXGISwapChain4* c, bool ofAmd) : gpu(g), host(h), chain(c), amd(ofAmd) { Remake(false); }

    void Remake(bool reversed)
    {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        Must(chain->GetDesc1(&desc), "the chain's size");
        scene = std::make_unique<Scene>(gpu, desc.Width, desc.Height, desc.Format, reversed);
        buffers.resize(desc.BufferCount);
        for (uint32_t i = 0; i < desc.BufferCount; i++)
        {
            Must(chain->GetBuffer(i, IID_PPV_ARGS(&buffers[i])), "the chain's buffers");
            scene->View(2 + i, buffers[i].Get());
        }
        const G64FgFormat format = scene->Format();
        if (amd) Check(Module.makeContext(&format), "the generator is made");
    }
    void Suspend()
    {
        if (amd)
        {
            const G64FgFrame off{ id + 1, G64FgMode::Off };
            Check(Module.configure(&off), "switched off");
        }
        gpu.Idle();
        if (amd)
        {
            Module.waitForPresents();
            Module.dropContext();
        }
        buffers.clear();
        scene.reset();
    }
    void Resize(uint32_t width, uint32_t height, DXGI_FORMAT format, bool reversed)
    {
        Suspend();
        Must(chain->ResizeBuffers(0, width, height, format, DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING), "ResizeBuffers");
        if (format == DXGI_FORMAT_R10G10B10A2_UNORM)
        {
            UINT support = 0;
            if (SUCCEEDED(chain->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &support)) && support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)
            {
                Must(chain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020), "the HDR colour space");
                DXGI_HDR_METADATA_HDR10 metadata{};
                metadata.MaxMasteringLuminance = 1000;
                metadata.MinMasteringLuminance = 100;
                Must(chain->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof metadata, &metadata), "the HDR metadata");
            }
            else printf("       the monitor is not in HDR: the 10-bit format in the ordinary colour space\n");
        }
        Remake(reversed);
    }
    // Returns whether the module took it.
    bool Frame(G64FgMode mode, bool reset, uint32_t work = 0)
    {
        host.Collect();
        gpu.Begin();
        id++;
        position += 1;
        const uint32_t buffer = chain->GetCurrentBackBufferIndex();
        scene->Draw(scene->hudless.Get(), 0, 8 * position, 0, work);
        bool taken = true;
        if (amd)
        {
            if (mode == G64FgMode::Generate) scene->DrawDepthAndMotion(8, 0);
            const G64FgFrame settings{ id, mode, mode == G64FgMode::Generate ? scene->hudless.Get() : nullptr, reset };
            taken = Module.configure(&settings);
            if (mode == G64FgMode::Generate && taken)
            {
                const G64FgView view = scene->View(14, reset);
                host.Mark(gpu.list.Get(), 0, true);
                taken = Module.prepare(&view, id);
                host.Mark(gpu.list.Get(), 0, false);
            }
        }
        scene->Finish(buffers[buffer].Get(), 2 + buffer, true);
        gpu.Execute();
        return taken;
    }
    void Show()
    {
        const HRESULT hr = chain->Present(0, DXGI_PRESENT_ALLOW_TEARING);
        if (FAILED(hr)) Must(hr, "Present");
        gpu.EndFrame();
    }
};

ffxReturnCode_t RefusedDispatch(ffxContext*, const ffxDispatchDescHeader*) { return FFX_API_RETURN_ERROR_RUNTIME_ERROR; }

ComPtr<IDXGISwapChain4> AmdChain(Gpu& gpu, HWND window, uint32_t width, uint32_t height)
{
    const DXGI_SWAP_CHAIN_DESC1 desc = ChainDesc(width, height, ChainBuffers);
    ComPtr<IDXGISwapChain4> chain;
    if (FAILED(Module.makeChain(gpu.factory.Get(), window, &desc, gpu.queue.Get(), &chain))) Check(false, "AMD's swap chain is made");
    return chain;
}

void TestChain(Gpu& gpu, Host& host, IDXGISwapChain4* chain)
{
    printf("-- 1,000 presents on a window that is never shown\n");
    Presenter game(gpu, host, chain, true);
    const auto shown = [chain] { Module.waitForPresents(); UINT count = 0; chain->GetLastPresentCount(&count); return count; };

    // what reaches the screen for each answer
    for (int i = 0; i < 20; i++) { game.Frame(G64FgMode::Generate, i == 0); game.Show(); }
    UINT before = shown();
    for (int i = 0; i < 10; i++) { game.Frame(G64FgMode::Generate, false); game.Show(); }
    const UINT generating = shown() - before;
    before += generating;
    const uint32_t generationsBefore = host.generations;
    for (int i = 0; i < 10; i++) { game.Frame(G64FgMode::Hold, false); game.Show(); }
    const UINT holding = shown() - before;
    before += holding;
    printf("       10 frames generating: %u pictures; 10 frames held: %u pictures\n", generating, holding);
    Check(generating == 20 && holding == 10, "a generated picture between the real ones, none in a held frame");
    Check(host.generations == generationsBefore, "a held frame costs no generation");

    // a generation that fails
    game.Frame(G64FgMode::Generate, true);
    game.Show();
    before = shown();
    game.Frame(G64FgMode::Generate, false);
    const PfnFfxDispatch dispatch = std::exchange(g_ffx.Dispatch, RefusedDispatch);
    game.Show();
    g_ffx.Dispatch = dispatch;
    const UINT afterFailure = shown() - before;
    const bool told = !game.Frame(G64FgMode::Generate, false);
    game.Show();
    const UINT afterTelling = shown() - before - afterFailure;
    Check(afterFailure == 1 && told && afterTelling == 1, "after a failure only the real picture is shown, and the next configure tells it");
    Check(game.Frame(G64FgMode::Generate, true), "then it goes on");
    game.Show();
    // a frame that was never prepared
    before = shown();
    const G64FgFrame unprepared{ ++game.id, G64FgMode::Generate, game.scene->hudless.Get() };
    gpu.Begin();
    Module.configure(&unprepared);
    gpu.Execute();
    game.Show();
    Check(shown() - before == 1, "a frame without depth and motion is shown alone");

    uint32_t wanted = 0;
    const uint32_t generationsAtStart = host.generations;
    bool taken = true;
    struct Usage { double graphics, process; DWORD handles; } before100{}, before700{};
    const auto usage = [&gpu]
    {
        gpu.Idle();
        Module.waitForPresents();
        Usage now{ gpu.VideoMemory() / 1048576.0, PrivateMegabytes(), 0 };
        GetProcessHandleCount(GetCurrentProcess(), &now.handles);
        return now;
    };
    for (int i = 0; i < 1000; i++)
    {
        if (i == 100) before100 = usage();
        if (i == 700) before700 = usage();
        if (i == 700) game.Resize(1600, 900, DXGI_FORMAT_B8G8R8A8_UNORM, true);
        if (i == 850) game.Resize(1600, 900, DXGI_FORMAT_R10G10B10A2_UNORM, true);
        if (i == 950) game.Resize(1280, 720, DXGI_FORMAT_B8G8R8A8_UNORM, false);
        G64FgMode mode = G64FgMode::Generate;
        if (i % 10 == 9) mode = G64FgMode::Hold;
        if (i % 100 >= 90) mode = G64FgMode::Off;
        wanted += mode == G64FgMode::Generate;
        taken &= game.Frame(mode, false);
        game.Show();
    }
    Check(taken, "every frame was taken, over two changes of size and one to 10 bits and back");
    Check(host.generations - generationsAtStart == wanted, "one generation per frame that asked for it");
    printf("       600 presents at one size: graphics memory %+.1f MB, memory of the process %+.1f MB, handles %+ld\n",
           before700.graphics - before100.graphics, before700.process - before100.process, long(before700.handles) - long(before100.handles));
    Check(before700.graphics < before100.graphics + 4 && before700.handles < before100.handles + 20, "neither the graphics memory nor the handles grow");
    game.Suspend();
}

double Percentile(std::vector<double> values, double share)
{
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    return values[std::min(values.size() - 1, size_t(share * values.size()))];
}

// The CPU time of every thread of this process so far, in cycles of its counter.
std::map<DWORD, uint64_t> ThreadCycles()
{
    std::map<DWORD, uint64_t> cycles;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{ sizeof entry };
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry))
    {
        if (entry.th32OwnerProcessID != GetCurrentProcessId()) continue;
        const HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
        if (!thread) continue;
        QueryThreadCycleTime(thread, &cycles[entry.th32ThreadID]);
        CloseHandle(thread);
    }
    CloseHandle(snapshot);
    return cycles;
}
std::wstring ThreadName(DWORD id)
{
    std::wstring name;
    const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
    PWSTR text = nullptr;
    if (thread && SUCCEEDED(GetThreadDescription(thread, &text))) name = text;
    LocalFree(text);
    if (thread) CloseHandle(thread);
    return name;
}
double CyclesPerMs()
{
    uint64_t before = 0, after = 0;
    QueryThreadCycleTime(GetCurrentThread(), &before);
    const double start = Milliseconds();
    while (Milliseconds() < start + 200) {}
    const double spent = Milliseconds() - start;
    QueryThreadCycleTime(GetCurrentThread(), &after);
    return (after - before) / spent;
}

// A game's steady pace: 2 / 144 Hz plus 2.5 %, kept as the engine keeps it, by sleeping until the time has come.
constexpr double PaceMs = 2000.0 / 144 * 1.025;
constexpr int MeasuredFrames = 800, WarmUpFrames = 60;
constexpr int Hitches = 4, FramesPerHitch = 80;
constexpr uint32_t GameWork = 90;               // some milliseconds of drawing at 2560x1440

void Measure(Gpu& gpu, Host& host, IDXGISwapChain4* chain, bool amd, G64FgMode mode, const char* name, double cyclesPerMs)
{
    Presenter game(gpu, host, chain, amd);
    const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    double next = Milliseconds();
    bool first = true;
    // One frame at the game's pace; returns how long Present took, and its CPU time.
    const auto frame = [&]
    {
        game.Frame(mode, std::exchange(first, false), GameWork);
        uint64_t cyclesBefore = 0, cyclesAfter = 0;
        QueryThreadCycleTime(GetCurrentThread(), &cyclesBefore);
        const double begin = Milliseconds();
        game.Show();
        const double end = Milliseconds();
        QueryThreadCycleTime(GetCurrentThread(), &cyclesAfter);
        next = std::max(next + PaceMs, end);
        LARGE_INTEGER wait;
        wait.QuadPart = -std::max<LONGLONG>(1, LONGLONG((next - end) * 10000));
        SetWaitableTimerEx(timer, &wait, 0, nullptr, nullptr, nullptr, 0);
        WaitForSingleObject(timer, INFINITE);
        return std::pair(end - begin, (cyclesAfter - cyclesBefore) / cyclesPerMs);
    };

    const std::map<DWORD, uint64_t> before = ThreadCycles();
    double megabytes = PrivateMegabytes();
    for (int i = 0; i < WarmUpFrames; i++) frame();
    host.prepareMs.clear();
    host.generateMs.clear();
    std::vector<double> presentMs, presentCpuMs;
    const double started = Milliseconds();
    for (int i = 0; i < MeasuredFrames; i++)
    {
        const auto [ms, cpuMs] = frame();
        presentMs.push_back(ms);
        presentCpuMs.push_back(cpuMs);
    }
    const double frameMs = (Milliseconds() - started) / MeasuredFrames;
    const std::map<DWORD, uint64_t> after = ThreadCycles();
    megabytes = PrivateMegabytes() - megabytes;
    // The render thread late by two frames, which it then presents at once: how long AMD's Present holds it up afterwards.
    int heldUp = 0;
    double longest = 0;
    for (int i = 0; i < Hitches * FramesPerHitch; i++)
    {
        if (i % FramesPerHitch == 0)
        {
            Sleep(40);
            next = Milliseconds() - 2 * PaceMs;
        }
        const double ms = frame().first;
        heldUp += ms > 1;
        longest = std::max(longest, ms);
    }
    CloseHandle(timer);

    double amdMs = 0, otherMs = 0, ownMs = 0;
    for (const auto& [id, cycles] : after)
    {
        const auto known = before.find(id);
        const double ms = (cycles - (known == before.end() ? 0 : known->second)) / cyclesPerMs / (WarmUpFrames + MeasuredFrames);
        if (id == GetCurrentThreadId()) ownMs = ms;
        else if (ThreadName(id).starts_with(L"AMD FSR"))
        {
            amdMs += ms;
            printf("       %ls: %.2f ms a frame\n", ThreadName(id).c_str(), ms);
        }
        else otherMs += ms;
    }
    printf("   %s: %.2f ms a frame, memory of the process %+.1f MB\n", name, frameMs, megabytes);
    printf("       Present: %.2f ms in the middle, %.2f ms at 95 %%, %.2f ms at 99 %%; of it CPU %.2f ms, %.2f ms, %.2f ms\n",
           Percentile(presentMs, 0.5), Percentile(presentMs, 0.95), Percentile(presentMs, 0.99),
           Percentile(presentCpuMs, 0.5), Percentile(presentCpuMs, 0.95), Percentile(presentCpuMs, 0.99));
    printf("       CPU a frame: presenting thread %.2f ms, AMD's threads %.2f ms, the driver's and Windows' %.2f ms\n", ownMs, amdMs, otherMs);
    printf("       after a hitch: %.0f presents of more than 1 ms, the longest %.1f ms\n", double(heldUp) / Hitches, longest);
    if (!host.generateMs.empty())
        printf("       GPU a frame: generating %.2f ms in the middle, %.2f ms at 5 %%, %.2f ms at 95 %%; depth and motion %.2f ms (%zu frames)\n",
               Percentile(host.generateMs, 0.5), Percentile(host.generateMs, 0.05), Percentile(host.generateMs, 0.95), Percentile(host.prepareMs, 0.5), host.generateMs.size());
    game.Suspend();
}

void SetPacing(const FfxApiSwapchainFramePacingTuning& pacing)
{
    FfxApiSwapchainFramePacingTuning copy = pacing;
    ffxConfigureDescFrameGenerationSwapChainKeyValueDX12 tuning{};
    tuning.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12;
    tuning.key = FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING;
    tuning.ptr = &copy;
    Check(g_ffx.Configure(&g_chain->context, &tuning.header) == FFX_API_RETURN_OK, "other pacing");
}

void MeasureAll(Gpu& gpu, Host& host, HWND window)
{
    constexpr uint32_t Width = 2560, Height = 1440;
    const double cyclesPerMs = CyclesPerMs();
    printf("-- %ux%u at %.1f real fps\n", Width, Height, 1000 / PaceMs);
    {
        const DXGI_SWAP_CHAIN_DESC1 desc = ChainDesc(Width, Height, Slots);
        ComPtr<IDXGISwapChain1> plain;
        ComPtr<IDXGISwapChain4> chain;
        Must(gpu.factory->CreateSwapChainForHwnd(gpu.queue.Get(), window, &desc, nullptr, nullptr, &plain), "the system's swap chain");
        Must(plain.As(&chain), "the system's swap chain");
        plain.Reset();
        Measure(gpu, host, chain.Get(), false, G64FgMode::Off, "the system's swap chain", cyclesPerMs);
    }
    gpu.Idle();
    ComPtr<IDXGISwapChain4> chain = AmdChain(gpu, window, Width, Height);
    if (!chain) return;
    Measure(gpu, host, chain.Get(), true, G64FgMode::Off, "AMD's swap chain, switched off", cyclesPerMs);
    Measure(gpu, host, chain.Get(), true, G64FgMode::Generate, "generating, the module's pacing", cyclesPerMs);
    SetPacing({ 0.1f, 0.1f, false, 2, false });
    Measure(gpu, host, chain.Get(), true, G64FgMode::Generate, "generating, AMD's default pacing", cyclesPerMs);
    Module.dropChain();
    Check(chain.Reset() == 0, "AMD's swap chain is gone with its last reference");
}

// The module as the renderer loads it.
void TestDll(const G64FgHost& callbacks, ID3D12Device* device)
{
    printf("-- g64framegen.dll\n");
    const HMODULE dll = LoadLibraryExW((ModuleFolder() + L"g64framegen.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    const auto entry = dll ? reinterpret_cast<G64FgModuleEntry>(reinterpret_cast<void*>(GetProcAddress(dll, "G64FrameGenerationModule"))) : nullptr;
    const G64FgModuleApi* const api = entry ? entry() : nullptr;
    Check(api && api->version == G64FgModuleVersion, "the export and its version");
    if (!api) return;
    Check(api->start(device, &callbacks), "starts on the device");
    api->stop();
}
}  // namespace

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);        // what was said before a crash is the trace to it
    const bool measure = argc > 1 && !strcmp(argv[1], "measure");
    for (const wchar_t* file : { LoaderFile, RuntimeFile })
        if (GetFileAttributesW((ModuleFolder() + file).c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            printf("SKIPPED: %ls is not beside the test\n", file);
            return 0;
        }
    Gpu gpu(!measure);
    Host host(gpu);
    const G64FgHost callbacks = host.Callbacks();
    if (!Module.start(gpu.device.Get(), &callbacks))
    {
        printf("SKIPPED: AMD's runtime does not run on this card\n");
        return 0;
    }
    const HWND window = HiddenWindow();
    for (const auto& [width, height] : { std::pair(1920u, 1080u), std::pair(2560u, 1440u), std::pair(3840u, 2160u) })
    {
        const G64FgFormat format{ width, height, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 0 };
        const uint64_t bytes = Module.memory(&format);
        printf("       graphics memory at %ux%u: %.0f MB\n", width, height, bytes / 1048576.0);
        if (!bytes) Check(false, "the memory is known");
    }

    if (measure) MeasureAll(gpu, host, window);
    else
    {
        TestDll(callbacks, gpu.device.Get());
        ComPtr<IDXGISwapChain4> chain = AmdChain(gpu, window, 1280, 720);
        if (chain)
        {
            TestPicture(gpu, host, chain.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, false, "8 bits, D24S8");
            TestPicture(gpu, host, chain.Get(), DXGI_FORMAT_R10G10B10A2_UNORM, true, "HDR10, D32S8 reversed");
            TestChain(gpu, host, chain.Get());
            printf("       versions: %s\n", Module.versions());
            Module.dropChain();
            Check(chain.Reset() == 0, "AMD's swap chain is gone with its last reference");
        }
        Check(gpu.ValidationErrors() == 0, "no error of the validation layer");
    }
    Check(gpu.device->GetDeviceRemovedReason() == S_OK, "the device was not lost");
    Module.stop();
    DestroyWindow(window);
    printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
