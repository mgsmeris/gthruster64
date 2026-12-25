// Render scale (gfx_render_scale): the 3D scene is drawn at a lower resolution than the back buffer and upscaled to it before
// the interface is drawn, which therefore keeps its own pixels (docs/render-scale.md).
//
// From the first draw of the scene until its end (ShaderApi::TrackSceneBoundary) the frame's back buffer and depth buffer are
// stood in for by a smaller pair (Frame::scaled). The game goes on addressing the back buffer in its full size: the draw path
// scales viewports, scissors and clear rectangles, and everything that reads or copies the back buffer takes normalised
// coordinates. The passes over the scene (occlusion, tone curve, anti-aliasing) run at the small size, then:
//
//   upscale: each pixel of the back buffer is a weighted sum of the 4x4 scene pixels around it. The weights are a Catmull-Rom
//            kernel of the distance. Where the brightness of the neighbourhood changes along one direction (its structure
//            tensor), the kernel is stretched along the edge, so an edge is averaged along itself and stays sharp across. The
//            result is held within the range of the four nearest pixels, so it does not ring;
//   depth:   the scene's depth at full size, for what is drawn with it later (3D drawn by the interface, outlines). A flat
//            surface is linear in the depth buffer, so between pixels of one surface it is interpolated, and pushed back by the
//            rounding error, so that the same surface drawn again passes its depth test;
//   stencil: what the scene left in the stencil buffer, one pass per bit, only when the frame drew with stencil.
//
// The caller sharpens the upscaled picture afterwards (sharpen.h).
//
// The depth buffer is also shared with render targets of the back buffer's size. While the scene is drawn small, such a target
// is drawn with the full-size buffer, and the depth goes over to whichever of the two is drawn with next (ShareDepth).
//
// Included by draw.h.
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include "depth.h"
#include "frame.h"
#include "fullscreen.h"
#include "mesh.h"

namespace sa12
{
using Microsoft::WRL::ComPtr;

// Per cent of the back buffer's width and height.
constexpr int RenderScaleOff = 100, RenderScaleMin = 50;

// The passes over the scene take their size and depth buffer from the frame: while this exists those are the small scene's.
// Nothing when the scene is drawn at full size.
class SceneSize
{
public:
    explicit SceneSize(Frame& f) : frame(f), scaled(f.scaled) { Exchange(); }
    ~SceneSize() { Exchange(); }
    SceneSize(const SceneSize&) = delete;
    SceneSize& operator=(const SceneSize&) = delete;

private:
    Frame& frame;
    SceneTargets* scaled;
    void Exchange()
    {
        if (!scaled) return;
        std::swap(frame.width, scaled->width);
        std::swap(frame.height, scaled->height);
        std::swap(frame.depth, scaled->depth);
    }
};

class SceneScaler
{
public:
    // The tests' view: scenes drawn small, and the depth passes between the two depth buffers.
    uint64_t scenes = 0, depthPasses = 0;
    // A draw with stencil, or a stencil clear to another value than 0, went to the shared depth buffer since its stencil was
    // last cleared. Set by the threads of a parallel run too.
    std::atomic<bool> stencilUsed{ false };

    const std::string& Error() const { return fx.error; }
    bool Active() const { return active; }

    // The passes, and targets of `percent` of the back buffer's size. False with Error() empty: the passes are still being
    // made (PassMaker) and the frame is drawn at full size.
    bool Prepare(Frame& f, Retire& retire, int percent)
    {
        if (!maker.Ready(f.dev.Get(), fx, f.reversedDepth ? MakePassesReversed : MakePasses)) return false;
        const UINT w = Scaled(f.width, percent), h = Scaled(f.height, percent);
        if (scene.color && scene.width == w && scene.height == h) return true;
        ReleaseTargets(retire, f.Pending());
        return MakeTargets(f, w, h) || fx.Fail("targets not made");
    }

    // The scene's draws to the back buffer go to the small targets from here on. The caller has copied the back buffer's
    // colour into them (Targets()); the depth follows at the first use of the small depth buffer (ShareDepth).
    SceneTargets& Targets() { return scene; }
    // The small colour target, which the last frame's upscaling read, as a render target again.
    void TakeAsTarget(ID3D12GraphicsCommandList* l)
    {
        if (scene.state == D3D12_RESOURCE_STATE_RENDER_TARGET) return;
        Transition(l, { { scene.color.Get(), scene.state, D3D12_RESOURCE_STATE_RENDER_TARGET } });
        scene.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    void Begin(Frame& f)
    {
        f.StandIn(&scene);
        holder = Holder::Full;
        active = true;
        scenes++;
    }

    enum class Holder { Scene, Full };
    // Whether ShareDepth(user) has nothing to do.
    bool Holds(Holder user) const { return !active || holder == user; }
    // Before the depth buffer of `to` is drawn with, cleared or read: the depth and stencil written last, wherever they are.
    // Binds its own descriptor heap, root signature and targets when it returns true.
    bool ShareDepth(Frame& f, Holder to)
    {
        if (!active || holder == to) return false;
        holder = to;
        CopyDepth(f, to);
        return true;
    }

    // The end of the scene: the picture into the back buffer, which the frame's draws go to again, and the depth into the
    // full-size buffer. Binds its own descriptor heap, root signature and targets.
    void Finish(Frame& f)
    {
        if (!active) return;
        ShareDepth(f, Holder::Full);
        Show(f);
        active = false;
    }

    // The scene drawn so far into the back buffer, which the frame gives again until StandIn(&Targets()).
    void Show(Frame& f)
    {
        ID3D12GraphicsCommandList* l = f.List();
        f.BackTo(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        f.StandIn(nullptr);
        f.BackTo(D3D12_RESOURCE_STATE_RENDER_TARGET);
        const D3D12_GPU_DESCRIPTOR_HANDLE views[3] = { View(SceneColor), View(SceneColor), View(SceneColor) };
        Upscale(l, heap.Get(), views, scene.width, scene.height, f.Rtv(), f.width, f.height);
    }

    // A picture of the small scene (a view in `srvHeap`) upscaled into `target`. The passes were made: the picture was.
    void Upscale(ID3D12GraphicsCommandList* l, ID3D12DescriptorHeap* srvHeap, const D3D12_GPU_DESCRIPTOR_HANDLE (&views)[3], UINT fromWidth, UINT fromHeight,
                 D3D12_CPU_DESCRIPTOR_HANDLE target, UINT toWidth, UINT toHeight) const
    {
        fx.Begin(l, srvHeap, toWidth, toHeight);
        const Constants c{ { float(fromWidth) / float(toWidth), float(fromHeight) / float(toHeight) }, 0.0f, 0 };
        fx.Draw(l, UpscalePass, target, views, &c);
    }

    // The small scene is given up without being shown (another video mode, the device going).
    void Drop(Frame& f)
    {
        if (!active) return;
        f.StandIn(nullptr);
        active = false;
    }

    // Before the device's objects are released.
    void Release()
    {
        maker.Release(); fx.Release(); fx.error.clear();
        scene = {}; heap.Reset(); dsvHeap.Reset(); rtvHeap.Reset(); fullDepth.Reset();
        active = false;
    }

private:
    static constexpr UINT StencilBits = 8;
    enum Pass : UINT { UpscalePass, DepthPass, StencilPass, Passes = StencilPass + StencilBits };
    static_assert(Passes <= FullscreenPasses::MaxPasses, "a pipeline per pass");
    // Views in the heap: the scene's three, then pairs for the full-size depth buffer. The frame replaces that one while
    // frames are in flight (Frame::RemakeDepth), so each new buffer takes the next pair.
    enum ViewSlot : UINT { SceneColor, SceneDepth, SceneStencil, FullDepth };
    static constexpr UINT FullDepthPairs = Frame::Frames + 1, Views = FullDepth + 2 * FullDepthPairs;

    // The root constants (b0), as the shader's cbuffer lays them out.
    struct Constants
    {
        float ratio[2];         // source pixels per target pixel
        float reversed;         // 1: the depth buffers hold 1 at the near plane
        uint32_t stencilBit;
    };

    FullscreenPasses fx;
    PassMaker maker;
    SceneTargets scene;
    ComPtr<ID3D12DescriptorHeap> heap, rtvHeap, dsvHeap;
    ComPtr<ID3D12Resource> fullDepth;       // the full-size depth buffer the current pair of views is of
    UINT fullDepthPair = 0, viewStep = 0;
    Holder holder = Holder::Full;           // the depth buffer that was drawn with last
    bool active = false;

    static UINT Scaled(UINT size, int percent) { return (std::max)(UINT(std::lround(double(size) * percent / RenderScaleOff)), 1u); }

    D3D12_GPU_DESCRIPTOR_HANDLE View(UINT slot) const
    {
        D3D12_GPU_DESCRIPTOR_HANDLE h = heap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += UINT64(slot) * viewStep;
        return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE ViewCpu(UINT slot) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(slot) * viewStep;
        return h;
    }

    void CopyDepth(Frame& f, Holder to)
    {
        ID3D12GraphicsCommandList* l = f.List();
        const bool up = to == Holder::Full;
        if (!up) ViewFullDepth(f);
        ID3D12Resource* source = up ? scene.depth.Get() : f.depth.Get();
        const D3D12_CPU_DESCRIPTOR_HANDLE target = up ? f.FullDsv() : scene.dsv;
        const UINT fromWidth = up ? scene.width : f.width, fromHeight = up ? scene.height : f.height;
        const UINT toWidth = up ? f.width : scene.width, toHeight = up ? f.height : scene.height;
        const UINT depthView = up ? UINT(SceneDepth) : FullDepth + 2 * fullDepthPair;
        const D3D12_GPU_DESCRIPTOR_HANDLE views[3] = { View(SceneColor), View(depthView), View(depthView + 1) };
        Constants c{ { float(fromWidth) / float(toWidth), float(fromHeight) / float(toHeight) }, f.reversedDepth ? 1.0f : 0.0f, 0 };
        Transition(l, { { source, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } });
        fx.Begin(l, heap.Get(), toWidth, toHeight);
        fx.DrawDepth(l, DepthPass, target, views, &c);
        l->ClearDepthStencilView(target, D3D12_CLEAR_FLAG_STENCIL, 0.0f, 0, 0, nullptr);
        if (stencilUsed.load(std::memory_order_relaxed))
        {
            l->OMSetStencilRef(0xFF);       // each pass writes its one bit of it
            for (UINT bit = 0; bit < StencilBits; bit++)
            {
                c.stencilBit = 1u << bit;
                fx.DrawDepth(l, StencilPass + bit, target, views, &c);
            }
        }
        Transition(l, { { source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE } });
        depthPasses++;
    }

    void ViewFullDepth(const Frame& f)
    {
        if (fullDepth == f.depth) return;
        fullDepth = f.depth;
        fullDepthPair = (fullDepthPair + 1) % FullDepthPairs;
        MakeDepthViews(f, f.depth.Get(), FullDepth + 2 * fullDepthPair);
    }
    // The depth and the stencil plane of a readable depth buffer, in two slots.
    void MakeDepthViews(const Frame& f, ID3D12Resource* depth, UINT slot) const
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Format = f.DepthReadFormat();
        f.dev->CreateShaderResourceView(depth, &sd, ViewCpu(slot));
        sd.Format = f.reversedDepth ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_X24_TYPELESS_G8_UINT;
        sd.Texture2D.PlaneSlice = 1;
        f.dev->CreateShaderResourceView(depth, &sd, ViewCpu(slot + 1));
    }

    static bool MakePasses(ID3D12Device* dev, FullscreenPasses& fx) { return MakePassesFor(dev, fx, DXGI_FORMAT_D24_UNORM_S8_UINT); }
    static bool MakePassesReversed(ID3D12Device* dev, FullscreenPasses& fx) { return MakePassesFor(dev, fx, ReversedDepthFormat(DXGI_FORMAT_D24_UNORM_S8_UINT)); }
    static bool MakePassesFor(ID3D12Device* dev, FullscreenPasses& fx, DXGI_FORMAT depthFormat)
    {
        std::string source = FullscreenVertexShader();
        source += R"hlsl(
Texture2D<float4> scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<uint2> stencil : register(t2);
cbuffer Scale : register(b0) { float2 ratio; float reversed; uint stencilBit; };

// Catmull-Rom by distance
float Kernel(float r)
{
    if (r >= 2.0) return 0.0;
    return r < 1.0 ? (1.5 * r - 2.5) * r * r + 1.0 : ((-0.5 * r + 2.5) * r - 4.0) * r + 2.0;
}

float4 psUpscale(float4 pos : SV_Position) : SV_Target
{
    uint w, h;
    scene.GetDimensions(w, h);
    int2 last = int2(w, h) - 1;
    float2 at = pos.xy * ratio - 0.5;
    int2 base = int2(floor(at));
    float2 f = at - float2(base);

    float4 c[16];
    float luma[16];
    int i;
    [unroll] for (i = 0; i < 16; i++)
    {
        c[i] = scene.Load(int3(clamp(base + int2(i % 4, i / 4) - 1, int2(0, 0), last), 0));
        luma[i] = dot(c[i].rgb, float3(0.299, 0.587, 0.114));
    }

    // the structure tensor over the four nearest pixels: how the brightness changes, and along which direction
    float bilinear[4] = { (1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y };
    float xx = 0.0, xy = 0.0, yy = 0.0;
    float4 low = c[5], high = c[5];
    float alpha = 0.0;
    [unroll] for (i = 0; i < 4; i++)
    {
        int n = 5 + i % 2 + 4 * (i / 2);
        float2 g = 0.5 * float2(luma[n + 1] - luma[n - 1], luma[n + 4] - luma[n - 4]);
        xx += bilinear[i] * g.x * g.x;
        xy += bilinear[i] * g.x * g.y;
        yy += bilinear[i] * g.y * g.y;
        low = min(low, c[n]);
        high = max(high, c[n]);
        alpha += bilinear[i] * c[n].a;
    }
    float difference = xx - yy, spread = sqrt(difference * difference + 4.0 * xy * xy);
    static const float Noise = 1e-4;            // squared change of brightness that says nothing about a direction
    float coherence = spread / (xx + yy + Noise);
    float2 across = difference >= 0.0 ? float2(difference + spread, 2.0 * xy) : float2(2.0 * xy, spread - difference);
    float size = length(across);
    across = size > 1e-8 ? across / size : float2(1.0, 0.0);
    static const float Stretch = 0.5;           // the distance along a clear edge counts half
    float along = lerp(1.0, Stretch, coherence);

    float3 sum = 0.0;
    float weights = 0.0;
    [unroll] for (i = 0; i < 16; i++)
    {
        float2 d = float2(i % 4 - 1, i / 4 - 1) - f;
        float weight = Kernel(length(float2(dot(d, across), along * dot(d, float2(-across.y, across.x)))));
        sum += c[i].rgb * weight;
        weights += weight;
    }
    return float4(clamp(sum / max(weights, 0.25), low.rgb, high.rgb), alpha);
}

// Nearness grows towards the viewer in both conventions; 0 is the far plane.
float Nearness(int2 p, int2 last)
{
    float d = depth.Load(int3(clamp(p, int2(0, 0), last), 0));
    return reversed > 0.5 ? d : 1.0 - d;
}

float psDepth(float4 pos : SV_Position) : SV_Depth
{
    uint w, h;
    depth.GetDimensions(w, h);
    int2 last = int2(w, h) - 1;
    if (ratio.x >= 1.0) return depth.Load(int3(min(int2(pos.xy * ratio), last), 0));

    float2 at = pos.xy * ratio - 0.5;
    int2 base = int2(floor(at));
    float2 f = at - float2(base);
    float a = Nearness(base, last), b = Nearness(base + int2(1, 0), last), c = Nearness(base + int2(0, 1), last), d = Nearness(base + int2(1, 1), last);
    float nearest = max(max(a, b), max(c, d)), farthest = min(min(a, b), min(c, d));
    float range = nearest - farthest;
    static const float Rounding = 2.5 / 16777216.0;     // the steps of a 24-bit buffer that interpolation can be off by
    float n;
    if (abs(a + d - b - c) <= 0.05 * range + 2.0 * Rounding)
        n = lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y) - 0.02 * range;             // one plane
    else if (farthest > 0.95 * nearest)
        n = farthest;                                                               // a crease: behind both of its surfaces
    else
        n = f.y < 0.5 ? (f.x < 0.5 ? a : b) : (f.x < 0.5 ? c : d);                  // the outline of something nearer
    n = saturate(n - Rounding * (reversed > 0.5 ? n : 1.0));
    return reversed > 0.5 ? n : 1.0 - n;
}

void psStencil(float4 pos : SV_Position)
{
    uint w, h;
    stencil.GetDimensions(w, h);
    uint value = stencil.Load(int3(min(int2(pos.xy * ratio), int2(w, h) - 1), 0)).g;
    if (!(value & stencilBit)) discard;
}
)hlsl";
        if (!fx.Init(dev, source.c_str(), sizeof(Constants) / 4, "render scale", 3) || !fx.AddPass(dev, UpscalePass, "psUpscale", DXGI_FORMAT_B8G8R8A8_UNORM, PassBlend::Replace)
            || !fx.AddDepthPass(dev, DepthPass, "psDepth", depthFormat))
            return false;
        for (UINT bit = 0; bit < StencilBits; bit++)
            if (!fx.AddStencilPass(dev, StencilPass + bit, "psStencil", depthFormat, UINT8(1u << bit))) return false;
        return true;
    }

    // The colour target is typeless, so that it has an sRGB view as the swap chain's buffers do, and the depth buffer is
    // typeless, so that the passes read it.
    bool MakeTargets(const Frame& f, UINT w, UINT h)
    {
        ID3D12Device* dev = f.dev.Get();
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, Views, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return false;
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) return false;
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsvHeap)))) return false;
        viewStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        SceneTargets made;
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, DXGI_FORMAT_B8G8R8A8_TYPELESS, { 1, 0 },
                                D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
        made.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, made.state, nullptr, IID_PPV_ARGS(&made.color)))) return false;
        rd.Format = f.reversedDepth ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE cv{}; cv.Format = f.DepthFormat(); cv.DepthStencil.Depth = ToBufferDepth(StockFarDepth, f.reversedDepth);
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, IID_PPV_ARGS(&made.depth)))) return false;

        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        made.rtv = made.srgbRtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        made.srgbRtv.ptr += dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        rv.Format = DXGI_FORMAT_B8G8R8A8_UNORM; dev->CreateRenderTargetView(made.color.Get(), &rv, made.rtv);
        rv.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; dev->CreateRenderTargetView(made.color.Get(), &rv, made.srgbRtv);
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = f.DepthFormat(); dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        made.dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
        dev->CreateDepthStencilView(made.depth.Get(), &dv, made.dsv);

        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(made.color.Get(), &sd, ViewCpu(SceneColor));
        MakeDepthViews(f, made.depth.Get(), SceneDepth);
        made.width = w; made.height = h;
        scene = std::move(made);
        fullDepth.Reset();              // its views were in the old heap
        return true;
    }
    void ReleaseTargets(Retire& retire, uint64_t fence)
    {
        retire.Add(std::move(scene.color), fence); retire.Add(std::move(scene.depth), fence);
        retire.Add(std::move(heap), fence); retire.Add(std::move(rtvHeap), fence); retire.Add(std::move(dsvHeap), fence);
        scene = {};
    }
};
}  // namespace sa12
