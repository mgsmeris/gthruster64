// Temporal anti-aliasing of the scene, written from the published descriptions of the method (Karis,
// "High Quality Temporal Supersampling", 2014; Salvi's variance clipping). Each frame the scene's
// perspective projections are offset by a different sub-pixel amount (a Halton sequence, Jitter below;
// dynamic.h: Transforms::SetJitter), and the frames are accumulated in a history picture:
//
//   1. resolve: each pixel's position in the last frame is found from its depth and the scene's
//               view-projection of both frames (reprojection), and the history is read there. The
//               history is clipped to the colour range of the pixel's 3x3 neighbourhood in this
//               frame (in YCoCg, a box of mean and deviation), so what was not there before (a
//               disocclusion, a moving object, a change of light) does not ghost, and is mixed with
//               the new frame. A pixel without history (off the picture, the first frame, a cut)
//               takes the new frame alone;
//   2. output:  the history into the back buffer, before the interface is drawn.
//
// The view model is drawn into the front of the depth range with its own projection; its pixels are
// taken to move with the camera (no motion). Pixels of other moving objects follow the camera's
// motion only and rely on the clipping.
//
// The same reprojection gives the motion of each pixel that DLAA and FSR take (aa_module.h), so those methods run
// from here too.
//
// Included by draw.h.
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstring>
#include <string>
#include "aa_module.h"
#include "dynamic.h"
#include "frame.h"
#include "fullscreen.h"
#include "mesh.h"

namespace sa12
{
using Microsoft::WRL::ComPtr;

// The point of the Halton sequence of `base` at `index` (1 and up), in [0, 1).
inline float Halton(uint32_t index, uint32_t base)
{
    float f = 1.0f, r = 0.0f;
    for (; index; index /= base)
    {
        f /= float(base);
        r += f * float(index % base);
    }
    return r;
}

// The sub-pixel offset of a frame's scene projection.
struct Jitter
{
    float pixelX = 0, pixelY = 0;       // in pixels, x right and y down, within half a pixel of 0
    float clipX = 0, clipY = 0;         // the same in clip space (Transforms::SetJitter)

    // The offsets before the sequence repeats. A picture accumulated from them is at best their mean: on sa12test's
    // edges 8 points are 0.065 off the exact coverage, 32 are 0.026. TAA remembers about ten frames. DLAA remembers
    // more and NVIDIA asks for 32 (DLSS programming guide, the integration checklist).
    static constexpr uint32_t TaaPhases = 8, ModulePhases = 32;
    static Jitter OfFrame(uint64_t frame, uint32_t phases, UINT width, UINT height)
    {
        const uint32_t index = uint32_t(frame % phases) + 1;
        Jitter j;
        j.pixelX = Halton(index, 2) - 0.5f;
        j.pixelY = Halton(index, 3) - 0.5f;
        j.clipX = 2.0f * j.pixelX / float(width ? width : 1);
        j.clipY = -2.0f * j.pixelY / float(height ? height : 1);
        return j;
    }
};

// What the temporal methods know of a frame's scene.
struct TemporalView
{
    M4 viewProjection = M4::Identity();     // the scene's view and projection, without the jitter (row vectors)
    bool valid = false;                      // the frame drew its scene with a perspective projection to the back buffer
    Jitter jitter;
    float viewModelDepth = 0.0f;             // the end of the view model's depth range in the stock convention; 0: none
    float nearPlane = 0.0f, farPlane = 0.0f, verticalFov = 0.0f;    // of the scene's projection (SceneProjection)
};

class TemporalAntiAliasing
{
public:
    // The share of the history in each new frame: about the last ten frames contribute.
    static constexpr float HistoryWeight = 0.9f;
    uint64_t passes = 0, resets = 0;         // frames resolved, and of those the ones that started over
    // The methods of other modules; TAA stands in until one's instance is made. `passes` counts both. The temporal passes they
    // share are reported by Error().
    AaModuleRuntime dlaa{ L"g64dlaa.dll", "DLAA" }, fsr{ L"g64fsr.dll", "FSR" };
    const std::string& Error() const { return error.empty() ? fx.error : error; }

    // The history starts over at the next frame (a cut, another method chosen meanwhile).
    void Reset() { historyValid = false; }

    // The scene in the back buffer accumulated into the history, and the result back into the back buffer,
    // which ends in the render target state. The depth buffer is read (it is in the depth write state and
    // made readable, Frame::wantReadableDepth). Binds its own descriptor heap, root signature and targets.
    bool Apply(Frame& f, Retire& retire, const TemporalView& view)
    {
        if (!Prepare(f, retire)) return false;
        Constants c{};
        const bool continues = Reproject(view, f.reversedDepth, c);
        c.historyWeight = continues ? HistoryWeight : 0.0f;
        if (!continues) resets++;
        ID3D12GraphicsCommandList* l = f.List();
        CopyScene(f, l);
        const D3D12_RESOURCE_STATES shaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, target = D3D12_RESOURCE_STATE_RENDER_TARGET;
        const UINT written = current ^ 1u;
        Transition(l, { { history[written].Get(), shaderRead, target }, { f.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, shaderRead } });
        fx.Begin(l, srvHeap.Get(), width, height);
        const D3D12_GPU_DESCRIPTOR_HANDLE resolveViews[3] = { Table(SceneView), Table(current == 0 ? History0 : History1), Table(DepthView) };
        fx.Draw(l, Resolve, Rtv(written == 0 ? HistoryRtv0 : HistoryRtv1), resolveViews, &c);
        Transition(l, { { history[written].Get(), target, shaderRead }, { f.depth.Get(), shaderRead, D3D12_RESOURCE_STATE_DEPTH_WRITE } });
        f.BackTo(target);
        const D3D12_GPU_DESCRIPTOR_HANDLE outputViews[3] = { Table(written == 0 ? History0 : History1), Table(SceneView), Table(DepthView) };
        fx.Draw(l, Output, f.Rtv(), outputViews, &c);
        current = written;
        Remember(view);
        passes++;
        return true;
    }

    // `module`, dlaa or fsr, on the scene in the back buffer, with the motion from the same reprojection. False: the
    // module could not run (its error says why); the back buffer is unchanged then.
    bool ApplyModule(AaModuleRuntime& module, Frame& f, Retire& retire, const TemporalView& view)
    {
        if (!module.Available()) { module.error = std::string(module.Name()) + ": the module is not available"; return false; }
        if (!Prepare(f, retire)) return false;
        if (!moduleOut && !MakeModuleTargets(f)) return false;
        // until the module has started and its instance is made (on a thread of its own), the frame gets TAA from the same inputs
        if (!module.Ready(width, height, f.reversedDepth ? 1u : 0u, f.Pending())) return module.Available() ? Apply(f, retire, view) : false;
        Constants c{};
        const bool continues = Reproject(view, f.reversedDepth, c);
        if (!continues) resets++;
        ID3D12GraphicsCommandList* l = f.List();
        CopyScene(f, l);
        const D3D12_RESOURCE_STATES shaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, target = D3D12_RESOURCE_STATE_RENDER_TARGET;
        // the module reads its inputs from compute shaders
        const D3D12_RESOURCE_STATES anyShaderRead = shaderRead | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        Transition(l, { { motion.Get(), shaderRead, target }, { f.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, anyShaderRead },
                        { moduleOut.Get(), shaderRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS } });
        fx.Begin(l, srvHeap.Get(), width, height);
        const D3D12_GPU_DESCRIPTOR_HANDLE motionViews[3] = { Table(SceneView), Table(SceneView), Table(DepthView) };
        fx.Draw(l, Motion, Rtv(MotionRtv), motionViews, &c);
        Transition(l, { { motion.Get(), target, anyShaderRead }, { copy.Get(), shaderRead, anyShaderRead } });
        const G64AaFrame frame{ l, copy.Get(), f.depth.Get(), motion.Get(), moduleOut.Get(), width, height, view.jitter.pixelX, view.jitter.pixelY,
                                continues ? 0u : 1u, f.reversedDepth ? 1u : 0u, view.nearPlane, view.farPlane, view.verticalFov };
        const bool ran = module.Evaluate(frame);
        Transition(l, { { moduleOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, shaderRead }, { f.depth.Get(), anyShaderRead, D3D12_RESOURCE_STATE_DEPTH_WRITE },
                        { motion.Get(), anyShaderRead, shaderRead }, { copy.Get(), anyShaderRead, shaderRead } });
        Remember(view);
        if (!ran) { module.error = std::string(module.Name()) + ": the module refused the frame"; return false; }
        f.BackTo(target);
        fx.Begin(l, srvHeap.Get(), width, height);
        const D3D12_GPU_DESCRIPTOR_HANDLE outputViews[3] = { Table(ModuleView), Table(SceneView), Table(DepthView) };
        fx.Draw(l, Output, f.Rtv(), outputViews, &c);
        passes++;
        return true;
    }

    // Another method was chosen: the pictures go once the frames in flight are done with them, and the next
    // frame of this method starts over.
    void ReleaseTargets(Retire& retire, uint64_t fence)
    {
        dlaa.Retire(fence); fsr.Retire(fence);
        retire.Add(std::move(copy), fence); retire.Add(std::move(motion), fence); retire.Add(std::move(moduleOut), fence);
        for (auto& h : history) retire.Add(std::move(h), fence);
        retire.Add(std::move(srvHeap), fence);
        width = height = 0;
        historyValid = previousValid = false;
    }

    // Before the device's objects are released (the GPU is idle).
    void Release()
    {
        maker.Release(); fx.Release(); dlaa.Release(); fsr.Release();
        copy.Reset(); motion.Reset(); moduleOut.Reset(); for (auto& h : history) h.Reset();
        srvHeap.Reset(); rtvHeap.Reset();
        width = height = 0;
        historyValid = previousValid = false;
        error.clear(); dlaa.error.clear(); fsr.error.clear();
    }

private:
    enum PassKind { Resolve, Output, Motion };
    enum View { SceneView, History0, History1, DepthView, MotionView, ModuleView, Views };
    enum RtvSlot { HistoryRtv0, HistoryRtv1, MotionRtv, Rtvs };
    static constexpr DXGI_FORMAT SceneFormat = DXGI_FORMAT_B8G8R8A8_UNORM, HistoryFormat = DXGI_FORMAT_R16G16B16A16_FLOAT,
                                 MotionFormat = DXGI_FORMAT_R16G16_FLOAT, ModuleFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

    // The root constants (b0), as the shader's cbuffer lays them out.
    struct Constants
    {
        float reproject[4][4];      // the columns of inverse(view-projection now) * view-projection before
        float viewModelDepth;
        float depthSign, depthBase; // stock depth = depthBase + depthSign * the value in the buffer
        float historyWeight;
    };
    static_assert(sizeof(Constants) == 20 * sizeof(float), "the cbuffer is 20 values");

    FullscreenPasses fx;
    PassMaker maker;
    std::string error;
    ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap;
    // The scene's copy, the two history pictures (read one, write the other) and, for a module, the motion and its
    // output: all in the shader resource state between frames.
    ComPtr<ID3D12Resource> copy, history[2], motion, moduleOut;
    D3D12_GPU_DESCRIPTOR_HANDLE srvStart{};
    UINT srvStep = 0, rtvStep = 0;
    UINT width = 0, height = 0;
    UINT current = 0;                       // the history picture the last frame wrote
    bool historyValid = false;
    M4 previousViewProjection = M4::Identity();
    bool previousValid = false;

    D3D12_GPU_DESCRIPTOR_HANDLE Table(View v) const { D3D12_GPU_DESCRIPTOR_HANDLE h = srvStart; h.ptr += UINT64(v) * srvStep; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE Rtv(RtvSlot s) const { D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(s) * rtvStep; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(View v) const { D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(v) * srvStep; return h; }

    bool Fail(const char* why) { error = std::string("temporal anti-aliasing: ") + why; return false; }

    // The passes, the pictures at the back buffer's size and this frame's view of the depth buffer. False with Error()
    // empty: the passes are still being made (PassMaker) or the depth buffer made readable (Frame::RemakeDepth), and the
    // frame goes without.
    bool Prepare(Frame& f, Retire& retire)
    {
        if (!error.empty() || !maker.Ready(f.dev.Get(), fx, MakePasses) || !f.depthReadable) return false;
        if (!rtvHeap && !MakeRtvHeap(f.dev.Get())) return false;
        if (width != f.width || height != f.height)
            if (!MakeTargets(f, retire)) return false;
        // the depth buffer changes only when it is made readable, while no frame in flight runs these passes, and on a
        // mode change, after the GPU was waited for: the view the frames in flight read is the one written here
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = f.DepthReadFormat(); sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
        f.dev->CreateShaderResourceView(f.depth.Get(), &sd, SrvCpu(DepthView));
        return true;
    }

    void CopyScene(Frame& f, ID3D12GraphicsCommandList* l)
    {
        f.BackTo(D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(l, { { copy.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST } });
        l->CopyResource(copy.Get(), f.Back());
        Transition(l, { { copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } });
    }

    // The constants of the reprojection from this frame's view to the last one's. False: the history does not
    // continue into this frame (no history, no scene view in either frame, a view that cannot be inverted).
    bool Reproject(const TemporalView& view, bool reversed, Constants& c) const
    {
        c.viewModelDepth = view.viewModelDepth;
        c.depthSign = reversed ? -1.0f : 1.0f; c.depthBase = reversed ? 1.0f : 0.0f;
        M4 inverse;
        if (!view.valid || !previousValid || !historyValid || !Inverse(view.viewProjection, inverse))
        {
            const M4 identity = M4::Identity();
            for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) c.reproject[j][i] = identity.m[i][j];
            return false;
        }
        const M4 m = Mul(inverse, previousViewProjection);
        for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) c.reproject[j][i] = m.m[i][j];
        return true;
    }

    void Remember(const TemporalView& view)
    {
        previousViewProjection = view.viewProjection;
        previousValid = view.valid;
        historyValid = true;
    }

    // The resolve, output and motion passes (on the worker): a module's motion is made with TAA's.
    static bool MakePasses(ID3D12Device* dev, FullscreenPasses& fx)
    {
        std::string source = FullscreenVertexShader();
        source += Source();
        return fx.Init(dev, source.c_str(), sizeof(Constants) / sizeof(float), "temporal anti-aliasing", 3) &&
               fx.AddPass(dev, Resolve, "psResolve", HistoryFormat, PassBlend::Replace) &&
               fx.AddPass(dev, Output, "psOutput", SceneFormat, PassBlend::Replace) &&
               fx.AddPass(dev, Motion, "psMotion", MotionFormat, PassBlend::Replace);
    }
    bool MakeRtvHeap(ID3D12Device* dev)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, Rtvs, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) return Fail("descriptor heap not made");
        srvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        return true;
    }

    // The pictures at the back buffer's size, with a descriptor heap of their own: the old pictures and heap go to the
    // retire list, since the frames in flight may still read them.
    bool MakeTargets(Frame& f, Retire& retire)
    {
        ID3D12Device* dev = f.dev.Get();
        ReleaseTargets(retire, f.Pending());
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, Views, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)))) return Fail("descriptor heap not made");
        srvStart = srvHeap->GetGPUDescriptorHandleForHeapStart();
        if (!MakePicture(f, SceneFormat, D3D12_RESOURCE_FLAG_NONE, copy, SceneView) ||
            !MakePicture(f, HistoryFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, history[0], History0) ||
            !MakePicture(f, HistoryFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, history[1], History1))
            return Fail("pictures not made");
        dev->CreateRenderTargetView(history[0].Get(), nullptr, Rtv(HistoryRtv0));
        dev->CreateRenderTargetView(history[1].Get(), nullptr, Rtv(HistoryRtv1));
        width = f.width; height = f.height;
        current = 0; historyValid = false;
        return true;
    }

    // A module's motion and output pictures, the first time one runs at this size.
    bool MakeModuleTargets(Frame& f)
    {
        if (!MakePicture(f, MotionFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, motion, MotionView) ||
            !MakePicture(f, ModuleFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, moduleOut, ModuleView))
            return Fail("pictures not made");
        f.dev->CreateRenderTargetView(motion.Get(), nullptr, Rtv(MotionRtv));
        return true;
    }

    bool MakePicture(Frame& f, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& out, View view)
    {
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, f.width, f.height, 1, 1, format, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags };
        if (FAILED(f.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&out))))
            return false;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = format; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
        f.dev->CreateShaderResourceView(out.Get(), &sd, SrvCpu(view));
        return true;
    }

    static const char* Source()
    {
        return R"hlsl(
Texture2D<float4> t0 : register(t0);        // resolve, motion: the scene; output: the picture to show
Texture2D<float4> t1 : register(t1);        // resolve: the history
Texture2D<float> depthTex : register(t2);
SamplerState bilinear : register(s0);
cbuffer Temporal : register(b0)
{
    float4 reproject0, reproject1, reproject2, reproject3;
    float viewModelDepth;
    float depthSign;
    float depthBase;
    float historyWeight;
};

static const float ClipGamma = 1.25;        // the neighbourhood's box: the mean and this many deviations to each side

int2 Size() { uint w, h; t0.GetDimensions(w, h); return int2(w, h); }

// where the pixel's surface was in the last frame, in texture coordinates; valid: it was in front of the camera. The
// pixel stands for the picture without the jitter (the history is that picture), so its own position is reprojected;
// the depth it has is the jittered frame's, which differs by less than a pixel's slope.
float2 PreviousUv(int2 p, float2 size, out bool valid)
{
    float2 uv = (float2(p) + 0.5) / size;
    valid = true;
    float d = depthBase + depthSign * depthTex.Load(int3(p, 0));
    if (d <= viewModelDepth) return uv;     // the view model moves with the camera
    float4 v = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);
    float4 prev = float4(dot(v, reproject0), dot(v, reproject1), dot(v, reproject2), dot(v, reproject3));
    if (prev.w <= 1e-6) { valid = false; return uv; }
    float2 ndc = prev.xy / prev.w;
    return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
}

// the history at uv through a Catmull-Rom filter, from nine bilinear reads (the weights of the middle two texels of each
// axis folded into one read between them): a bilinear read alone blurs the history a little more each frame the camera moves
float3 HistoryAt(float2 uv)
{
    uint w, h;
    t1.GetDimensions(w, h);
    float2 size = float2(w, h);
    float2 pos = uv * size;
    float2 centre = floor(pos - 0.5) + 0.5;
    float2 f = pos - centre;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 at0 = (centre - 1.0) / size, at12 = (centre + w2 / w12) / size, at3 = (centre + 2.0) / size;
    float3 sum = 0;
    sum += (t1.SampleLevel(bilinear, float2(at0.x, at0.y), 0).rgb * w0.x + t1.SampleLevel(bilinear, float2(at12.x, at0.y), 0).rgb * w12.x
            + t1.SampleLevel(bilinear, float2(at3.x, at0.y), 0).rgb * w3.x) * w0.y;
    sum += (t1.SampleLevel(bilinear, float2(at0.x, at12.y), 0).rgb * w0.x + t1.SampleLevel(bilinear, float2(at12.x, at12.y), 0).rgb * w12.x
            + t1.SampleLevel(bilinear, float2(at3.x, at12.y), 0).rgb * w3.x) * w12.y;
    sum += (t1.SampleLevel(bilinear, float2(at0.x, at3.y), 0).rgb * w0.x + t1.SampleLevel(bilinear, float2(at12.x, at3.y), 0).rgb * w12.x
            + t1.SampleLevel(bilinear, float2(at3.x, at3.y), 0).rgb * w3.x) * w3.y;
    return max(sum, 0.0);
}

float3 ToYCoCg(float3 c) { return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0.0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25))); }
float3 FromYCoCg(float3 c) { return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z); }

// the history moved toward the box's centre until it lies inside the box
float3 ClipToBox(float3 history, float3 centre, float3 extent)
{
    float3 offset = history - centre;
    float3 units = abs(offset / max(extent, 1e-5));
    float most = max(units.x, max(units.y, units.z));
    return most > 1.0 ? centre + offset / most : history;
}

float4 psResolve(float4 pos : SV_Position) : SV_Target
{
    int2 size = Size(), p = int2(pos.xy);
    float4 scene = t0.Load(int3(p, 0));
    float3 c = ToYCoCg(scene.rgb);
    if (historyWeight <= 0.0) return float4(scene.rgb, scene.a);
    float3 mean = 0, squares = 0, lo = c, hi = c;
    [unroll] for (int y = -1; y <= 1; y++)
    [unroll] for (int x = -1; x <= 1; x++)
    {
        float3 n = ToYCoCg(t0.Load(int3(clamp(p + int2(x, y), int2(0, 0), size - 1), 0)).rgb);
        mean += n; squares += n * n;
        lo = min(lo, n); hi = max(hi, n);
    }
    mean /= 9.0;
    float3 deviation = sqrt(max(squares / 9.0 - mean * mean, 0.0));
    float3 boxLo = max(lo, mean - ClipGamma * deviation), boxHi = min(hi, mean + ClipGamma * deviation);
    bool valid;
    float2 uv = PreviousUv(p, float2(size), valid);
    if (!valid || any(uv < 0.0) || any(uv > 1.0)) return float4(scene.rgb, scene.a);
    float3 history = ToYCoCg(HistoryAt(uv));
    history = ClipToBox(history, 0.5 * (boxLo + boxHi), 0.5 * (boxHi - boxLo));
    float3 result = lerp(c, history, historyWeight);
    return float4(saturate(FromYCoCg(result)), scene.a);
}

float4 psOutput(float4 pos : SV_Position) : SV_Target
{
    return t0.Load(int3(int2(pos.xy), 0));
}

// the motion the modules take: where the pixel was minus where it is, in texture coordinates
float2 psMotion(float4 pos : SV_Position) : SV_Target
{
    int2 size = Size(), p = int2(pos.xy);
    bool valid;
    float2 uv = PreviousUv(p, float2(size), valid);
    return valid ? uv - (float2(p) + 0.5) / float2(size) : float2(0, 0);
}
)hlsl";
    }
};
}  // namespace sa12
