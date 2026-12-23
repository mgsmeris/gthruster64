// Multisampled anti-aliasing of the scene (MSAA 2x, 4x, 8x). The swap chain's buffers stay single
// sampled (a flip-model swap chain cannot be multisampled); the frame's draws to the back buffer go
// to a multisampled colour target and depth buffer of the back buffer's size instead, from the start
// of the frame until the scene ends (the first interface draw after it, or Present for a frame
// without one). There both are resolved: the colour into the back buffer, the nearest sample's depth
// into the frame's own depth buffer, so the passes over the scene (ambient occlusion), the interface
// and the 3D drawn with it (cam.Start3D in a HUD hook) find the scene where they always did. A copy of
// the back buffer within the scene (_rt_FullFrameFB through CopyRenderTargetToTexture, ReadPixels)
// resolves the colour first and reads the result; the multisampled targets go on.
//
// Not carried over by the depth resolve: the stencil values the scene wrote (Source clears stencil
// before it uses it). Render targets other than the back buffer stay single sampled, as in the
// reference, and a full-size one drawn with the shared depth buffer gets the frame's own (single
// sampled) buffer, which holds the scene's depth only after the resolve.
//
// Everything a sample count needs (the targets, the depth resolve's pipeline on first use, and through
// the warm-up the scene's pipelines for the count) is made on worker threads: the driver finishes a
// pipeline only when it is first bound, which takes tens of milliseconds, and the frames drawn meanwhile
// go on without multisampling.
//
// Included by draw.h.
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <chrono>
#include <cstdint>
#include <future>
#include <string>
#include "depth.h"
#include "frame.h"
#include "fullscreen.h"
#include "mesh.h"

namespace sa12
{
using Microsoft::WRL::ComPtr;

// The sample counts a device can draw the scene with: bit n is set when 2^n samples per pixel work for
// the back buffer's format, its sRGB view and the depth format.
inline uint32_t SupportedSampleCounts(ID3D12Device* dev, DXGI_FORMAT depthFormat)
{
    uint32_t counts = 1;
    for (UINT n = 2; n <= 8; n *= 2)
    {
        bool all = true;
        for (DXGI_FORMAT f : { DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, depthFormat })
        {
            D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q{ f, n, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0 };
            all = all && SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof q)) && q.NumQualityLevels > 0;
        }
        if (all) counts |= n;
    }
    return counts;
}

class SceneMultisampling
{
public:
    uint64_t resolves = 0;              // colour resolves into the back buffer (the tests' view)
    const std::string& Error() const { return error; }
    bool Active() const { return active; }
    UINT Samples() const { return targets.samples; }

    // Whether the frames draw with targets of `count` samples already (Begin then needs nothing new).
    bool Ready(const Frame& f, UINT count) const { return error.empty() && fx.Made() && targets.Fits(f, count); }

    // At the start of a frame: true when the frame's back buffer draws go to targets of `count` samples. The
    // targets for another count or back buffer size are made on a worker; until they are, and until
    // pipelinesReady (the scene's pipelines for the count, made on the warm-up's workers), the frames are
    // drawn without multisampling (false, Error() empty). False with Error() set: they cannot be made.
    bool Begin(Frame& f, Retire& retire, UINT count, bool pipelinesReady)
    {
        active = false;
        if (!error.empty()) return false;
        if (fx.Made() && targets.Fits(f, count))
        {
            active = true;
            return true;
        }
        if (!preparing.valid())
        {
            Prepare(f, count);
            return false;
        }
        if (!pipelinesReady || preparing.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        Prepared made = preparing.get();
        if (!made.error.empty())
        {
            error = "multisampling: " + made.error;
            return false;
        }
        if (made.fx.Made()) fx = std::move(made.fx);
        if (!made.targets.Fits(f, count))
        {
            Prepare(f, count);          // the size or the count changed while the worker made them; they were never used
            return false;
        }
        ReleaseTargets(retire, f.Pending());
        targets = std::move(made.targets);
        active = true;
        return true;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE Rtv() const { return targets.rtvHeap->GetCPUDescriptorHandleForHeapStart(); }
    D3D12_CPU_DESCRIPTOR_HANDLE SrgbRtv() const { D3D12_CPU_DESCRIPTOR_HANDLE h = Rtv(); h.ptr += targets.rtvStep; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE Dsv() const { return targets.dsvHeap->GetCPUDescriptorHandleForHeapStart(); }
    // The multisampled depth buffer the scene draws into while Active(), in the depth write state.
    ID3D12Resource* Depth() const { return targets.depth.Get(); }

    // The scene drawn so far into the back buffer, which ends in the render target state; the targets stay active.
    void ResolveColor(Frame& f)
    {
        ID3D12GraphicsCommandList* l = f.List();
        ID3D12Resource* color = targets.color.Get();
        Transition(l, { { color, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE } });
        f.BackTo(D3D12_RESOURCE_STATE_RESOLVE_DEST);
        l->ResolveSubresource(f.Back(), 0, color, 0, DXGI_FORMAT_B8G8R8A8_UNORM);
        Transition(l, { { color, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET } });
        f.BackTo(D3D12_RESOURCE_STATE_RENDER_TARGET);
        resolves++;
    }

    // The end of the scene: the colour into the back buffer and the depth into the frame's depth buffer. The
    // frame's back buffer draws go to the back buffer from here on. Binds its own descriptor heap, root
    // signature and targets, so the caller must set its own again.
    void Finish(Frame& f)
    {
        active = false;
        ResolveColor(f);
        ID3D12GraphicsCommandList* l = f.List();
        ID3D12Resource* depth = targets.depth.Get();
        ID3D12DescriptorHeap* samplesHeap = targets.srvHeap.Get();
        Transition(l, { { depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } });
        fx.Begin(l, samplesHeap, targets.width, targets.height);
        const float nearer = f.reversedDepth ? -1.0f : 1.0f;      // a nearer surface has the smaller value in the stock convention
        const D3D12_GPU_DESCRIPTOR_HANDLE views[2] = { samplesHeap->GetGPUDescriptorHandleForHeapStart(), samplesHeap->GetGPUDescriptorHandleForHeapStart() };
        fx.DrawDepth(l, ResolveDepth, f.Dsv(), views, &nearer);
        Transition(l, { { depth, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE } });
    }

    // Another method was chosen: the targets go once the frames in flight are done with them. Targets a worker is
    // still making are taken (and dropped, if they no longer fit) by the next Begin.
    void ReleaseTargets(Retire& retire, uint64_t fence)
    {
        retire.Add(std::move(targets.color), fence); retire.Add(std::move(targets.depth), fence);
        retire.Add(std::move(targets.srvHeap), fence); retire.Add(std::move(targets.rtvHeap), fence); retire.Add(std::move(targets.dsvHeap), fence);
        targets = {};
        active = false;
    }

    // Before the device's objects are released: a worker still making targets on it is waited for.
    void Release()
    {
        if (preparing.valid()) preparing.wait();
        preparing = {};
        fx.Release();
        targets = {};
        active = false; error.clear();
    }

private:
    enum Pass { ResolveDepth };

    // The targets of one sample count and size, with descriptor heaps of their own. Between frames the colour target
    // is in the render target state and the depth buffer in the depth write state.
    struct Targets
    {
        ComPtr<ID3D12Resource> color, depth;
        ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap, dsvHeap;     // the depth buffer's samples; the colour target as UNORM and sRGB; its depth view
        UINT rtvStep = 0;
        UINT width = 0, height = 0, samples = 1;
        bool Fits(const Frame& f, UINT count) const { return color && samples == count && width == f.width && height == f.height; }
    };
    // What the worker hands back; fx only when the pass was not made yet.
    struct Prepared
    {
        FullscreenPasses fx;
        Targets targets;
        std::string error;
    };
    // What the worker needs of the frame, copied: the frame goes on drawing meanwhile.
    struct Request
    {
        ComPtr<ID3D12Device> dev;
        UINT width, height, samples;
        DXGI_FORMAT depthFormat, depthTypeless, depthReadFormat;
        float farDepth;
        bool makePass;
    };

    FullscreenPasses fx;
    Targets targets;
    std::future<Prepared> preparing;
    std::string error;                  // the targets or the pass could not be made
    bool active = false;

    void Prepare(const Frame& f, UINT count)
    {
        Request r{ f.dev, f.width, f.height, count, f.DepthFormat(),
                   f.reversedDepth ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS, f.DepthReadFormat(),
                   ToBufferDepth(StockFarDepth, f.reversedDepth), !fx.Made() };
        preparing = std::async(std::launch::async, [r = std::move(r)] { return Make(r); });
    }

    static Prepared Make(const Request& r)
    {
        Prepared p;
        if (r.makePass && !CreatePass(r, p.fx)) p.error = p.fx.error;
        else if (!MakeTargets(r, p.targets)) p.error = "targets not made";
        return p;
    }

    // The depth resolve's pipeline, bound once on a list that is never run so that the driver finishes it here.
    static bool CreatePass(const Request& r, FullscreenPasses& fx)
    {
        std::string source = FullscreenVertexShader();
        source += R"hlsl(
Texture2DMS<float> depthSamples : register(t0);
cbuffer Resolve : register(b0) { float nearer; };

// the nearest of the pixel's samples: a later draw tested against it is hidden wherever any sample hid it
float psResolveDepth(float4 pos : SV_Position) : SV_Depth
{
    uint w, h, n;
    depthSamples.GetDimensions(w, h, n);
    int2 p = int2(pos.xy);
    float d = depthSamples.Load(p, 0);
    for (uint s = 1; s < n; s++)
    {
        float v = depthSamples.Load(p, s);
        d = nearer > 0 ? min(d, v) : max(d, v);
    }
    return d;
}
)hlsl";
        return fx.Init(r.dev.Get(), source.c_str(), 1, "multisample resolve") && fx.AddDepthPass(r.dev.Get(), ResolveDepth, "psResolveDepth", r.depthFormat) &&
               fx.FinishPipelines(r.dev.Get());
    }

    // The colour target (typeless, so that it has an sRGB view as the swap chain's buffers do) and the depth buffer
    // (typeless, so that the resolve reads its samples), with their views.
    static bool MakeTargets(const Request& r, Targets& t)
    {
        ID3D12Device* dev = r.dev.Get();
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&t.rtvHeap)))) return false;
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&t.dsvHeap)))) return false;
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&t.srvHeap)))) return false;
        t.rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, r.width, r.height, 1, 1, DXGI_FORMAT_B8G8R8A8_TYPELESS, { r.samples, 0 },
                                D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&t.color))))
            return false;
        rd.Format = r.depthTypeless; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE cv{}; cv.Format = r.depthFormat; cv.DepthStencil.Depth = r.farDepth;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, IID_PPV_ARGS(&t.depth))))
            return false;

        D3D12_CPU_DESCRIPTOR_HANDLE rtv = t.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        rv.Format = DXGI_FORMAT_B8G8R8A8_UNORM; dev->CreateRenderTargetView(t.color.Get(), &rv, rtv);
        rtv.ptr += t.rtvStep;
        rv.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; dev->CreateRenderTargetView(t.color.Get(), &rv, rtv);
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = r.depthFormat; dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
        dev->CreateDepthStencilView(t.depth.Get(), &dv, t.dsvHeap->GetCPUDescriptorHandleForHeapStart());
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = r.depthReadFormat; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS; sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        dev->CreateShaderResourceView(t.depth.Get(), &sv, t.srvHeap->GetCPUDescriptorHandleForHeapStart());
        t.width = r.width; t.height = r.height; t.samples = r.samples;
        return true;
    }
};
}  // namespace sa12
