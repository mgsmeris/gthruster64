// Edge smoothing of the scene (gfx_aa): a morphological method in the family of MLAA and SMAA 1x,
// written from the published descriptions of that family. It runs on the finished back buffer,
// so it follows Source's own post-processing and sees the picture that is shown, and it runs
// before the interface is drawn, so text and panels stay sharp. Included by draw.h.
//
// Three full-screen passes over a copy of the back buffer:
//   1. edges:   a pixel has a left and a top edge where its luma differs from that neighbour's by
//               at least Threshold and by at least half the largest difference around it (local
//               contrast adaptation, so texture detail next to a strong edge is not smoothed);
//   2. weights: for each run of edge pixels the length to both ends is searched (16 pixels each
//               way) and the shape is read from the vertical edges at the ends (Z, L, U). The
//               line through the ends is intersected with each pixel, and the area it covers is
//               the share the pixel takes from its neighbour across the edge. The area is
//               computed here, so no lookup textures are needed;
//   3. blend:   each pixel mixes with its neighbours by the weights, along the stronger axis.
// The pixels of flat areas have no edge and are copied as they are.
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>
#include "frame.h"
#include "fullscreen.h"
#include "mesh.h"

namespace sa12
{
using Microsoft::WRL::ComPtr;

// What the projection of a draw says about it. The scene is drawn with a perspective projection;
// the interface (vgui, HUD, Lua's cam.Start2D) with an orthographic one that maps the screen's
// pixels. Full-screen passes of post-processing use the identity: they belong to the scene.
enum class DrawKind { Scene, Other, Interface };
// m: Direct3D layout (row vectors), as the transform stack holds it.
inline DrawKind ClassifyProjection(const float (*m)[4])
{
    if (m[2][3] != 0.0f) return DrawKind::Scene;
    const bool orthographic = m[3][3] == 1.0f && m[0][3] == 0.0f && m[1][3] == 0.0f;
    const bool identity = m[0][0] == 1.0f && m[1][1] == 1.0f && m[3][0] == 0.0f && m[3][1] == 0.0f;
    return orthographic && !identity ? DrawKind::Interface : DrawKind::Other;
}

class EdgeSmoother
{
public:
    uint64_t passes = 0;                 // frames smoothed
    const std::string& Error() const { return fx.error; }     // why the pass is not available
    bool Made() const { return fx.Made(); }

    // Smooths the current back buffer. The list is the frame's; the back buffer ends in the render
    // target state with its contents replaced by the smoothed picture. Binds its own descriptor
    // heap, root signature and targets, so the caller must set its own again. False with Error()
    // empty: the passes are still being made (PassMaker) and the frame goes without.
    bool Apply(Frame& f, Retire& retire)
    {
        if (!maker.Ready(f.dev.Get(), fx, MakePasses)) return false;
        if (!srvHeap && !MakeHeaps(f.dev.Get())) return false;
        if (width != f.width || height != f.height)
            if (!MakeTargets(f, retire)) return false;
        ID3D12GraphicsCommandList* l = f.List();
        f.BackTo(D3D12_RESOURCE_STATE_COPY_SOURCE);
        const D3D12_RESOURCE_STATES shaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, target = D3D12_RESOURCE_STATE_RENDER_TARGET;
        Transition(l, { { copy.Get(), shaderRead, D3D12_RESOURCE_STATE_COPY_DEST } });
        l->CopyResource(copy.Get(), f.Back());
        Transition(l, { { copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, shaderRead }, { edges.Get(), shaderRead, target } });
        fx.Begin(l, srvHeap.Get(), width, height);

        fx.Draw(l, Edges, edgesRtv, Table(Color), Table(Color), nullptr);
        Transition(l, { { edges.Get(), target, shaderRead }, { weights.Get(), shaderRead, target } });
        fx.Draw(l, Weights, weightsRtv, Table(EdgesView), Table(EdgesView), nullptr);
        Transition(l, { { weights.Get(), target, shaderRead } });
        f.BackTo(target);
        fx.Draw(l, Blend, f.Rtv(), Table(Color), Table(WeightsView), nullptr);
        passes++;
        return true;
    }

    // The passes now, waiting for the worker (the tests' on-demand smoothing).
    bool MakePassesNow(ID3D12Device* dev) { return maker.ReadyNow(dev, fx, MakePasses); }

    // Before the device's objects are released.
    void Release()
    {
        maker.Release(); fx.Release();
        srvHeap.Reset(); rtvHeap.Reset();
        copy.Reset(); edges.Reset(); weights.Reset();
        width = height = 0;
    }

private:
    enum PassKind { Edges, Weights, Blend, Passes };
    enum View { Color, EdgesView, WeightsView, Views };

    FullscreenPasses fx;
    PassMaker maker;
    ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap;
    // The back buffer's copy and the two intermediate pictures, all in the shader resource state
    // between frames. Their views are rewritten only when the size changes, which the swap
    // chain's resize has waited for.
    ComPtr<ID3D12Resource> copy, edges, weights;
    D3D12_CPU_DESCRIPTOR_HANDLE edgesRtv{}, weightsRtv{};
    D3D12_GPU_DESCRIPTOR_HANDLE srvStart{};
    UINT srvStep = 0;
    UINT width = 0, height = 0;

    static constexpr DXGI_FORMAT BackFormat = DXGI_FORMAT_B8G8R8A8_UNORM, EdgeFormat = DXGI_FORMAT_R8G8_UNORM, WeightFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

    D3D12_GPU_DESCRIPTOR_HANDLE Table(View v) const { D3D12_GPU_DESCRIPTOR_HANDLE h = srvStart; h.ptr += UINT64(v) * srvStep; return h; }
    // The shaders, root signature and pipelines (on the worker), asked for by the first frame that smooths.
    static bool MakePasses(ID3D12Device* dev, FullscreenPasses& fx)
    {
        std::string source = FullscreenVertexShader();
        source += Source();
        return fx.Init(dev, source.c_str(), 0, "edge smoothing") &&
               fx.AddPass(dev, Edges, "psEdges", EdgeFormat, PassBlend::Replace) &&
               fx.AddPass(dev, Weights, "psWeights", WeightFormat, PassBlend::Replace) &&
               fx.AddPass(dev, Blend, "psBlend", BackFormat, PassBlend::Replace);
    }
    bool MakeHeaps(ID3D12Device* dev)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, Views, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)))) return fx.Fail("descriptor heap not made");
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) return fx.Fail("descriptor heap not made");
        srvStart = srvHeap->GetGPUDescriptorHandleForHeapStart();
        srvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        edgesRtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        weightsRtv = edgesRtv; weightsRtv.ptr += dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        return true;
    }

    // The three pictures at the back buffer's size. The old ones go to the retire list: the frames
    // in flight may still read them.
    bool MakeTargets(Frame& f, Retire& retire)
    {
        ID3D12Device* dev = f.dev.Get();
        retire.Add(std::move(copy), f.Pending()); retire.Add(std::move(edges), f.Pending()); retire.Add(std::move(weights), f.Pending());
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        auto make = [&](DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& out)
        {
            D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, f.width, f.height, 1, 1, format, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags };
            return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                nullptr, IID_PPV_ARGS(&out)));
        };
        if (!make(BackFormat, D3D12_RESOURCE_FLAG_NONE, copy) || !make(EdgeFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, edges) ||
            !make(WeightFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, weights))
            return fx.Fail("pictures not made");
        ID3D12Resource* const pictures[Views] = { copy.Get(), edges.Get(), weights.Get() };
        const DXGI_FORMAT formats[Views] = { BackFormat, EdgeFormat, WeightFormat };
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = srvHeap->GetCPUDescriptorHandleForHeapStart();
        for (int v = 0; v < Views; v++)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = formats[v]; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
            dev->CreateShaderResourceView(pictures[v], &sd, cpu);
            cpu.ptr += srvStep;
        }
        dev->CreateRenderTargetView(edges.Get(), nullptr, edgesRtv);
        dev->CreateRenderTargetView(weights.Get(), nullptr, weightsRtv);
        width = f.width; height = f.height;
        return true;
    }

    static const char* Source()
    {
        return R"hlsl(
Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);

static const float Threshold = 0.1;
static const int MaxSearch = 16;

int2 Size() { uint w, h; t0.GetDimensions(w, h); return int2(w, h); }
float4 Load(Texture2D<float4> t, int2 p) { return t.Load(int3(clamp(p, int2(0, 0), Size() - 1), 0)); }
// outside the picture there are no edges
float4 LoadOrZero(Texture2D<float4> t, int2 p)
{
    int2 s = Size();
    return (any(p < 0) || any(p >= s)) ? float4(0, 0, 0, 0) : t.Load(int3(p, 0));
}
float Luma(int2 p) { return dot(Load(t0, p).rgb, float3(0.299, 0.587, 0.114)); }

// 1. edges between a pixel and its left and top neighbour
float2 psEdges(float4 pos : SV_Position) : SV_Target
{
    int2 p = int2(pos.xy);
    float c = Luma(p), left = Luma(p + int2(-1, 0)), top = Luma(p + int2(0, -1));
    float2 delta = abs(c - float2(left, top));
    float2 edge = step(Threshold, delta);
    if (!any(edge)) return float2(0, 0);
    float right = Luma(p + int2(1, 0)), bottom = Luma(p + int2(0, 1));
    float2 around = max(delta, abs(c - float2(right, bottom)));
    around = max(around, abs(float2(left, top) - float2(Luma(p + int2(-2, 0)), Luma(p + int2(0, -2)))));
    return edge * step(0.5 * max(around.x, around.y), delta);
}

// the area, positive (above the pixel row's top, or left of its left side) and negative, that the
// line between heights ha (at ta) and hb (at tb) covers over t0 .. t1
float2 SegmentArea(float ta, float tb, float ha, float hb, float from, float to)
{
    float slope = (hb - ha) / (tb - ta);
    float a = ha + slope * (from - ta), b = ha + slope * (to - ta), w = to - from;
    if (a * b >= 0)
    {
        float m = 0.5 * (a + b) * w;
        return m >= 0 ? float2(m, 0) : float2(0, -m);
    }
    float x = a / (a - b);
    float2 first = float2(0.5 * abs(a) * x * w, 0), second = float2(0, 0.5 * abs(b) * (1 - x) * w);
    return a > 0 ? float2(first.x, second.y) : float2(second.y, first.x);
}

// the coverage of pixel i of a run of length len whose ends turn by cl and cr: +1 toward the
// positive side (up, or left), -1 toward the other, 0 not at all
float2 Coverage(float i, float len, float cl, float cr)
{
    float hl = 0.5 * cl, hr = 0.5 * cr;
    float from = i, to = i + 1;
    if (cl * cr < 0) return SegmentArea(0, len, hl, hr, from, to);          // Z
    if (cl == 0 && cr == 0) return float2(0, 0);
    if (cl * cr == 0) return cl != 0 ? SegmentArea(0, len, hl, 0, from, to) : SegmentArea(0, len, 0, hr, from, to);   // L
    float mid = 0.5 * len;                                                  // U: down to the middle and up again
    float2 area = float2(0, 0);
    if (from < mid) area += SegmentArea(0, mid, hl, 0, from, min(to, mid));
    if (to > mid) area += SegmentArea(mid, len, 0, hr, max(from, mid), to);
    return area;
}

// 2. weights: r, g from the pixel's top edge (r: this pixel takes from the one above, g: the one
// above takes from this one); b, a the same for the left edge
float4 psWeights(float4 pos : SV_Position) : SV_Target
{
    int2 p = int2(pos.xy);
    float2 e = LoadOrZero(t0, p).rg;
    float4 w = float4(0, 0, 0, 0);
    if (e.y > 0.5)
    {
        int dl = 0, dr = 0;
        while (dl < MaxSearch && LoadOrZero(t0, p + int2(-dl - 1, 0)).g > 0.5) dl++;
        while (dr < MaxSearch && LoadOrZero(t0, p + int2(dr + 1, 0)).g > 0.5) dr++;
        float cl = 0, cr = 0;
        if (dl < MaxSearch) { int2 q = p + int2(-dl, 0); cl = LoadOrZero(t0, q + int2(0, -1)).r - LoadOrZero(t0, q).r; }
        if (dr < MaxSearch) { int2 q = p + int2(dr + 1, 0); cr = LoadOrZero(t0, q + int2(0, -1)).r - LoadOrZero(t0, q).r; }
        float2 area = Coverage(dl, dl + dr + 1, cl, cr);
        w.r = area.y; w.g = area.x;
    }
    if (e.x > 0.5)
    {
        int dt = 0, db = 0;
        while (dt < MaxSearch && LoadOrZero(t0, p + int2(0, -dt - 1)).r > 0.5) dt++;
        while (db < MaxSearch && LoadOrZero(t0, p + int2(0, db + 1)).r > 0.5) db++;
        float ct = 0, cb = 0;
        if (dt < MaxSearch) { int2 q = p + int2(0, -dt); ct = LoadOrZero(t0, q + int2(-1, 0)).g - LoadOrZero(t0, q).g; }
        if (db < MaxSearch) { int2 q = p + int2(0, db + 1); cb = LoadOrZero(t0, q + int2(-1, 0)).g - LoadOrZero(t0, q).g; }
        float2 area = Coverage(dt, dt + db + 1, ct, cb);
        w.b = area.y; w.a = area.x;
    }
    return w;
}

// 3. each pixel takes its share of the neighbours across its edges, along the stronger axis
float4 psBlend(float4 pos : SV_Position) : SV_Target
{
    int2 p = int2(pos.xy);
    float4 c = Load(t0, p);
    float4 own = t1.Load(int3(p, 0));
    float top = own.r, left = own.b;
    float bottom = LoadOrZero(t1, p + int2(0, 1)).g, right = LoadOrZero(t1, p + int2(1, 0)).a;
    if (max(max(top, bottom), max(left, right)) <= 0) discard;      // the target holds c already: t0 is its copy
    bool horizontal = max(left, right) > max(top, bottom);
    float wa = horizontal ? left : top, wb = horizontal ? right : bottom;
    float4 na = Load(t0, p + (horizontal ? int2(-1, 0) : int2(0, -1)));
    float4 nb = Load(t0, p + (horizontal ? int2(1, 0) : int2(0, 1)));
    float sum = wa + wb;
    float k = sum > 1 ? 1 / sum : 1;
    wa *= k; wb *= k;
    return float4(c.rgb * (1 - wa - wb) + na.rgb * wa + nb.rgb * wb, c.a);
}
)hlsl";
    }
};
}
