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
// Included by draw.h.
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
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
    const std::string& Error() const { return error.empty() ? fx.error : error; }
    bool Active() const { return active; }
    UINT Samples() const { return samples; }

    // At the start of a frame: the frame's back buffer draws go to targets of `count` samples (made when the
    // count or the back buffer's size changed). False, and the frame is drawn as without, when they cannot be made.
    bool Begin(Frame& f, Retire& retire, UINT count)
    {
        active = false;
        if (!error.empty()) return false;
        if (count != samples || f.width != width || f.height != height)
            if (!MakeTargets(f, retire, count)) return false;
        active = true;
        return true;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE Rtv() const { return rtvStart; }
    D3D12_CPU_DESCRIPTOR_HANDLE SrgbRtv() const { D3D12_CPU_DESCRIPTOR_HANDLE h = rtvStart; h.ptr += rtvStep; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE Dsv() const { return dsvHeap->GetCPUDescriptorHandleForHeapStart(); }

    // The scene drawn so far into the back buffer, which ends in the render target state; the targets stay active.
    void ResolveColor(Frame& f)
    {
        ID3D12GraphicsCommandList* l = f.List();
        Transition(l, { { color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE } });
        f.BackTo(D3D12_RESOURCE_STATE_RESOLVE_DEST);
        l->ResolveSubresource(f.Back(), 0, color.Get(), 0, DXGI_FORMAT_B8G8R8A8_UNORM);
        Transition(l, { { color.Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET } });
        f.BackTo(D3D12_RESOURCE_STATE_RENDER_TARGET);
        resolves++;
    }

    // The end of the scene: the colour into the back buffer and the depth into the frame's depth buffer. The
    // frame's back buffer draws go to the back buffer from here on. Binds its own descriptor heap, root
    // signature and targets, so the caller must set its own again. False: the depth was not resolved (Error()).
    bool Finish(Frame& f)
    {
        active = false;
        ResolveColor(f);
        if (!fx.error.empty()) return false;
        if (!fx.Made() && !Create(f)) return false;
        ID3D12GraphicsCommandList* l = f.List();
        Transition(l, { { depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } });
        fx.Begin(l, srvHeap.Get(), width, height);
        const float nearer = f.reversedDepth ? -1.0f : 1.0f;      // a nearer surface has the smaller value in the stock convention
        const D3D12_GPU_DESCRIPTOR_HANDLE views[2] = { srvHeap->GetGPUDescriptorHandleForHeapStart(), srvHeap->GetGPUDescriptorHandleForHeapStart() };
        fx.DrawDepth(l, ResolveDepth, f.Dsv(), views, &nearer);
        Transition(l, { { depth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE } });
        return true;
    }

    // Another method was chosen: the targets go once the frames in flight are done with them.
    void ReleaseTargets(Retire& retire, uint64_t fence)
    {
        retire.Add(std::move(color), fence); retire.Add(std::move(depth), fence); retire.Add(std::move(srvHeap), fence);
        width = height = 0; samples = 1; active = false;
    }

    // Before the device's objects are released.
    void Release()
    {
        fx.Release();
        color.Reset(); depth.Reset(); srvHeap.Reset(); rtvHeap.Reset(); dsvHeap.Reset();
        width = height = 0; samples = 1; active = false; error.clear();
    }

private:
    enum Pass { ResolveDepth };

    FullscreenPasses fx;
    std::string error;                  // the targets could not be made
    // Between frames the colour target is in the render target state and the depth buffer in the depth write state.
    ComPtr<ID3D12Resource> color, depth;
    ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap, dsvHeap;     // the depth buffer's samples; the colour target as UNORM and sRGB; its depth view
    D3D12_CPU_DESCRIPTOR_HANDLE rtvStart{};
    UINT rtvStep = 0;
    UINT width = 0, height = 0, samples = 1;
    bool active = false;

    bool Create(Frame& f)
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
        return fx.Init(f.dev.Get(), source.c_str(), 1, "multisample resolve") && fx.AddDepthPass(f.dev.Get(), ResolveDepth, "psResolveDepth", f.DepthFormat());
    }

    // The colour target (typeless, so that it has an sRGB view as the swap chain's buffers do) and the depth buffer
    // (typeless, so that the resolve reads its samples). The old ones and the view of the old depth go to the retire list.
    bool MakeTargets(Frame& f, Retire& retire, UINT count)
    {
        ID3D12Device* dev = f.dev.Get();
        ReleaseTargets(retire, f.Pending());
        if (!rtvHeap)
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
            if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) return Fail("descriptor heap not made");
            hd = { D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
            if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsvHeap)))) return Fail("descriptor heap not made");
            rtvStart = rtvHeap->GetCPUDescriptorHandleForHeapStart();
            rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)))) return Fail("descriptor heap not made");

        const DXGI_FORMAT depthFormat = f.DepthFormat();
        const DXGI_FORMAT depthTypeless = f.reversedDepth ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, f.width, f.height, 1, 1, DXGI_FORMAT_B8G8R8A8_TYPELESS, { count, 0 },
                                D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&color))))
            return Fail("colour target not made");
        rd.Format = depthTypeless; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE cv{}; cv.Format = depthFormat; cv.DepthStencil.Depth = ToBufferDepth(StockFarDepth, f.reversedDepth);
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, IID_PPV_ARGS(&depth))))
        {
            color.Reset();
            return Fail("depth buffer not made");
        }

        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        rv.Format = DXGI_FORMAT_B8G8R8A8_UNORM; dev->CreateRenderTargetView(color.Get(), &rv, Rtv());
        rv.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; dev->CreateRenderTargetView(color.Get(), &rv, SrgbRtv());
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = depthFormat; dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
        dev->CreateDepthStencilView(depth.Get(), &dv, Dsv());
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = f.DepthReadFormat(); sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS; sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        dev->CreateShaderResourceView(depth.Get(), &sv, srvHeap->GetCPUDescriptorHandleForHeapStart());
        width = f.width; height = f.height; samples = count;
        return true;
    }

    bool Fail(const char* why) { error = std::string("multisampling: ") + why; return false; }
};
}  // namespace sa12
