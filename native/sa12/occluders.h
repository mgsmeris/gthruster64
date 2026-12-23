// Occlusion culling of static props (shaderapi_occluded_props, docs/hiz-occlusion.md): the GPU half. At the first model draw
// of the main view (the material system marks it), one full-screen pass reduces the depth drawn so far (the world) to a grid of
// about 256 texels across, each the farthest and the nearest view distance of its block of pixels, and copies it to the frame
// slot's readback buffer. Once the GPU is past the frame, the grid goes to the game thread through a lock-free triple buffer;
// the game thread builds the coarser levels and tests the props (render/occluder_pyramid.h). Included by draw.h.
#pragma once
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#include "fullscreen.h"
#include "frame.h"
#include "ssao.h"
#include "../render/occluder_pyramid.h"

namespace sa12
{
class OccluderDepth
{
public:
    // The grid is at most this many texels across: a texel covers ceil(width / MaxTexels) pixels each way.
    static constexpr UINT MaxTexels = 256;
    // Captures recorded in one frame (the 3D skybox's view, then the main view's): each gets its own view of the depth buffer.
    static constexpr UINT MaxPerFrame = 4;

    uint64_t recorded = 0, fromSamples = 0;     // passes recorded, and those of them over a multisampled buffer (the tests' view)
    const std::string& Error() const { return fx.error; }
    bool MakePassesNow(ID3D12Device* dev) { return maker.ReadyNow(dev, fx, MakePasses); }

    // The depth buffer the scene draws into, in the depth write state: the frame's own, or the multisampled one (samples > 1).
    struct Source { ID3D12Resource* resource; DXGI_FORMAT format; UINT samples; };

    // Records the capture of `depth` into the frame's list, for scene view `sceneView` of game frame `gameFrame` drawn with `view`
    // and `projection` (the game's, Direct3D layout). False when it is not recorded: the pass is still being made, or it failed (Error()). Binds its
    // own heap, root signature and targets.
    bool Capture(Frame& f, Retire& retire, const Source& depth, const float view[16], const float projection[16], uint64_t gameFrame,
                 uint32_t sceneView)
    {
        const SceneProjection proj = SceneProjection::Of(reinterpret_cast<const float(*)[4]>(projection));
        if (!proj.Valid() || !maker.Ready(f.dev.Get(), fx, MakePasses)) return false;
        if (!srvHeap && !MakeHeaps(f.dev.Get())) return false;
        if (f.width != screenWidth || f.height != screenHeight || f.reversedDepth != reversed)
            if (!MakeTargets(f, retire)) return false;
        Slot& slot = slots[f.slot];
        if (slot.present != f.presents) { slot.present = f.presents; slot.capturesThisFrame = 0; }
        if (slot.capturesThisFrame == MaxPerFrame) return false;
        const UINT srv = f.slot * MaxPerFrame + slot.capturesThisFrame++;

        ID3D12Device* dev = f.dev.Get();
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = depth.format; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (depth.samples > 1) sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        else { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1; }
        dev->CreateShaderResourceView(depth.resource, &sd, SrvCpu(srv));

        const Constants values = ConstantsFor(proj);
        ID3D12GraphicsCommandList* l = f.List();
        if (stamps) l->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, f.slot * 2);
        Transition(l, { { depth.resource, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } });
        fx.Begin(l, srvHeap.Get(), width, height);
        const D3D12_GPU_DESCRIPTOR_HANDLE views[2] = { SrvGpu(srv), SrvGpu(srv) };
        fx.Draw(l, depth.samples > 1 ? FromSamples : FromPixels, rtv, views, &values);
        Transition(l, { { depth.resource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE },
                        { grid.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE } });
        D3D12_TEXTURE_COPY_LOCATION to{ slot.readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, from{ grid.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        to.PlacedFootprint.Footprint = { GridFormat, width, height, 1, rowPitch };
        l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        Transition(l, { { grid.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET } });
        if (stamps)
        {
            l->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, f.slot * 2 + 1);
            l->ResolveQueryData(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, f.slot * 2, 2, slot.readback.Get(), StampOffset());
        }
        slot.pending = true;
        slot.fence = f.Pending();
        slot.gameFrame = gameFrame;
        slot.sceneView = sceneView;
        // A depth step of 2^-24 and the float rounding of the conversion, together at most w * w / |depthB| * 2^-23. The reversed
        // buffer is no finer: it is the stock depth flipped by the viewport, rounded near 1 before the flip, and 1 - d adds a step.
        constexpr float StepsPerUnit = 8388608.0f;      // 2^23
        constexpr float ReversedSteps = 2.0f;
        slot.depthStepScale = (reversed ? ReversedSteps : 1.0f) / (StepsPerUnit * std::fabs(proj.zBias));
        memcpy(slot.view, view, sizeof slot.view);
        memcpy(slot.projection, projection, sizeof slot.projection);
        recorded++;
        if (depth.samples > 1) fromSamples++;
        return true;
    }

    // At the start of a frame: the newest capture the GPU has finished goes to the game thread; older finished ones are dropped.
    void Collect(uint64_t completed, uint64_t gpuFrequency)
    {
        Slot* newest = nullptr;
        for (Slot& s : slots)
        {
            if (!s.pending || s.fence > completed) continue;
            s.pending = false;
            if (!newest || s.fence > newest->fence) newest = &s;
        }
        if (newest) Publish(*newest, gpuFrequency);
    }

    // The game thread: the newest capture handed over (the same one again until a newer one is), or null before the first.
    // Its texels stay valid until the next call. Lock-free; may run while the render thread publishes.
    const occlusion::Capture* Take()
    {
        if (shared.load(std::memory_order_acquire) & Fresh) front = shared.exchange(front, std::memory_order_acq_rel) & Index;
        const Entry& e = entries[front];
        return e.capture.texels ? &e.capture : nullptr;
    }

    // A failure is forgotten, for the next capture to try again (the option switched on anew, a device made anew).
    void ClearError() { fx.error.clear(); }

    // Before the device's objects are released. The captures already handed over stay (their buffers are this object's).
    void Release()
    {
        maker.Release(); fx.Release(); ClearError();
        srvHeap.Reset(); rtvHeap.Reset(); grid.Reset(); stamps.Reset();
        for (Slot& s : slots) s = Slot{};
        screenWidth = screenHeight = width = height = 0;
    }

private:
    enum Pass { FromPixels, FromSamples };
    static constexpr DXGI_FORMAT GridFormat = DXGI_FORMAT_R32G32_FLOAT;
    static constexpr UINT TexelBytes = 8;

    // The root constants, as the shader's cbuffer reads them.
    struct Constants
    {
        uint32_t texelPixels;
        float keySign;          // a depth value times this grows with the distance (stock +1, reversed -1)
        float keyOffset;        // the distance of a key is depthB / (key + keyOffset)
        float depthB;
        float farKey;           // a key at or past this is the far plane or the sky
    };

    struct Slot
    {
        ComPtr<ID3D12Resource> readback;
        uint64_t fence = 0;                 // signalled once the GPU is past the capture
        uint64_t present = ~0ull;           // the frame (Frame::presents) capturesThisFrame counts in
        UINT capturesThisFrame = 0;
        bool pending = false;               // holds a capture not yet handed over
        uint64_t gameFrame = 0;
        uint32_t sceneView = 0;
        float view[16] = {}, projection[16] = {};
        float depthStepScale = 0.0f;
    };

    // The triple buffer between the render thread (back) and the game thread (front): each swaps its own entry with the shared one.
    struct Entry
    {
        occlusion::Capture capture;
        std::vector<float> texels;
    };
    static constexpr int Fresh = 4, Index = 3;
    Entry entries[3];
    int back = 0, front = 1;
    std::atomic<int> shared{ 2 };

    FullscreenPasses fx;
    PassMaker maker;
    ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap;
    ComPtr<ID3D12Resource> grid;            // the pass's target, in the render target state between captures
    ComPtr<ID3D12QueryHeap> stamps;         // two timestamps per frame slot; null when the device has no timestamps
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    UINT srvStep = 0;
    Slot slots[Frame::Frames];
    UINT screenWidth = 0, screenHeight = 0, width = 0, height = 0, texelPixels = 1, rowPitch = 0;
    bool reversed = false;

    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(UINT i) const { D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * srvStep; return h; }
    D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(UINT i) const { D3D12_GPU_DESCRIPTOR_HANDLE h = srvHeap->GetGPUDescriptorHandleForHeapStart(); h.ptr += UINT64(i) * srvStep; return h; }
    UINT64 StampOffset() const { return UINT64(rowPitch) * height; }

    Constants ConstantsFor(const SceneProjection& p) const
    {
        // a stock depth value d is depthA + depthB / w (ssao.h); the reversed buffer holds 1 - d
        const float depthA = p.zScale / p.wFromZ;
        Constants c;
        c.texelPixels = texelPixels;
        c.keySign = reversed ? -1.0f : 1.0f;
        c.keyOffset = (reversed ? 1.0f : 0.0f) - depthA;
        c.depthB = p.zBias;
        c.farKey = reversed ? 0.0f : 1.0f;
        return c;
    }

    // Copies the capture into the back entry of the triple buffer and makes it the shared one.
    void Publish(const Slot& s, uint64_t gpuFrequency)
    {
        const D3D12_RANGE range{ 0, SIZE_T(StampOffset()) + 16 };
        uint8_t* mapped = nullptr;
        if (FAILED(s.readback->Map(0, &range, reinterpret_cast<void**>(&mapped)))) return;
        Entry& e = entries[back];
        e.texels.resize(size_t(width) * height * 2);
        for (UINT y = 0; y < height; y++) memcpy(e.texels.data() + size_t(y) * width * 2, mapped + size_t(y) * rowPitch, size_t(width) * TexelBytes);
        uint64_t t[2] = {};
        if (stamps) memcpy(t, mapped + StampOffset(), sizeof t);
        const D3D12_RANGE none{ 0, 0 };
        s.readback->Unmap(0, &none);

        occlusion::Capture& c = e.capture;
        c.frame = s.gameFrame;
        c.sceneView = s.sceneView;
        memcpy(c.view, s.view, sizeof c.view);
        memcpy(c.projection, s.projection, sizeof c.projection);
        c.screenWidth = int(screenWidth); c.screenHeight = int(screenHeight);
        c.width = int(width); c.height = int(height); c.texelPixels = int(texelPixels);
        c.depthStepScale = s.depthStepScale;
        c.gpuMicroseconds = stamps && gpuFrequency && t[1] > t[0] ? float(double(t[1] - t[0]) * 1e6 / double(gpuFrequency)) : 0.0f;
        c.texels = e.texels.data();
        back = shared.exchange(back | Fresh, std::memory_order_acq_rel) & Index;
    }

    static bool MakePasses(ID3D12Device* dev, FullscreenPasses& fx)
    {
        std::string source = FullscreenVertexShader();
        source += ShaderSource();
        return fx.Init(dev, source.c_str(), sizeof(Constants) / 4, "occluder depth") &&
               fx.AddPass(dev, FromPixels, "psFromPixels", GridFormat, PassBlend::Replace) &&
               fx.AddPass(dev, FromSamples, "psFromSamples", GridFormat, PassBlend::Replace);
    }
    bool MakeHeaps(ID3D12Device* dev)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, Frame::Frames * MaxPerFrame, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)))) return fx.Fail("descriptor heap not made");
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) return fx.Fail("descriptor heap not made");
        srvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        return true;
    }

    // The grid and the readback buffers for the back buffer's size; the old ones go to the retire list (frames in flight copy
    // into them), and the captures they hold are dropped.
    bool MakeTargets(Frame& f, Retire& retire)
    {
        ID3D12Device* dev = f.dev.Get();
        retire.Add(std::move(grid), f.Pending());
        for (Slot& s : slots) { retire.Add(std::move(s.readback), f.Pending()); s.pending = false; }
        screenWidth = f.width; screenHeight = f.height; reversed = f.reversedDepth;
        texelPixels = (screenWidth + MaxTexels - 1) / MaxTexels;
        width = (screenWidth + texelPixels - 1) / texelPixels; height = (screenHeight + texelPixels - 1) / texelPixels;
        rowPitch = UINT((uint64_t(width) * TexelBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~uint64_t(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1));

        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, GridFormat, { 1, 0 },
                                D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&grid))))
            return fx.Fail("grid not made");
        dev->CreateRenderTargetView(grid.Get(), nullptr, rtv);
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, StampOffset() + 16, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                                D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
        for (Slot& s : slots)
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.readback))))
                return fx.Fail("readback buffer not made");
        if (!stamps && f.gpuFrequency)
        {
            D3D12_QUERY_HEAP_DESC qd{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Frame::Frames * 2, 0 };
            if (FAILED(dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&stamps)))) stamps.Reset();
        }
        return true;
    }

    static const char* ShaderSource()
    {
        return R"hlsl(
cbuffer Params : register(b0)
{
    uint texelPixels;
    float keySign, keyOffset, depthB, farKey;
};
Texture2D<float> depthPixels : register(t0);
Texture2DMS<float> depthSamples : register(t1);

static const float NoOccluder = 3.402823466e+38;

// the view distance of a key (a depth value made to grow with the distance); the far plane and the sky are no occluder
float Distance(float key)
{
    float w = depthB / (key + keyOffset);
    return key >= farKey || !(w > 0.0) ? NoOccluder : w;
}

// a block's texel; one that read no pixel (the depth buffer smaller than the screen while it is made anew) holds no occluder
float2 Block(float farthest, float nearest)
{
    if (farthest == -NoOccluder) return float2(NoOccluder, NoOccluder);
    return float2(Distance(farthest), Distance(nearest));
}

// each texel: the farthest and the nearest distance of its block of pixels (the last row and column may be cut by the screen)
float2 psFromPixels(float4 pos : SV_Position) : SV_Target
{
    uint w, h;
    depthPixels.GetDimensions(w, h);
    uint2 first = uint2(pos.xy) * texelPixels, last = min(first + texelPixels, uint2(w, h));
    float farthest = -NoOccluder, nearest = NoOccluder;
    for (uint y = first.y; y < last.y; y++)
        for (uint x = first.x; x < last.x; x++)
        {
            float key = keySign * depthPixels.Load(int3(x, y, 0));
            farthest = max(farthest, key);
            nearest = min(nearest, key);
        }
    return Block(farthest, nearest);
}

// the multisampled scene: every sample of every pixel
float2 psFromSamples(float4 pos : SV_Position) : SV_Target
{
    uint w, h, samples;
    depthSamples.GetDimensions(w, h, samples);
    uint2 first = uint2(pos.xy) * texelPixels, last = min(first + texelPixels, uint2(w, h));
    float farthest = -NoOccluder, nearest = NoOccluder;
    for (uint y = first.y; y < last.y; y++)
        for (uint x = first.x; x < last.x; x++)
            for (uint s = 0; s < samples; s++)
            {
                float key = keySign * depthSamples.Load(int2(x, y), s);
                farthest = max(farthest, key);
                nearest = min(nearest, key);
            }
    return Block(farthest, nearest);
}
)hlsl";
    }
};
}  // namespace sa12
