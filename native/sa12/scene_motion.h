// The motion of the scene: for each pixel, where its surface was in the last frame minus where it is, in texture coordinates.
// It is found from the pixel's depth and the scene's view-projection of both frames, so it is the camera's motion; what moves by
// itself has none of its own. DLAA and FSR take it (taa.h, aa_module.h) and so do generated frames (frame_generation.h), with or
// without an anti-aliasing method. TAA finds the last frame's place of a pixel with the same code in its own pass.
//
// Each user keeps the view its last frame had, since they look at different things: an anti-aliasing method at the latest view of the
// scene, generated frames at the main view. Where both ask for the same motion in a frame, it is made once.
//
// Included by taa.h.
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstring>
#include <string>
#include "dynamic.h"
#include "frame.h"
#include "fullscreen.h"
#include "mesh.h"

namespace sa12
{
using Microsoft::WRL::ComPtr;

// From a pixel of this frame to its place in the last one: the constants ReprojectionHlsl's code reads, in its cbuffer's layout.
struct Reprojection
{
    float reproject[4][4];      // the columns of inverse(view-projection now) * view-projection before
    float viewModelDepth;       // the end of the view model's depth range in the stock convention; 0: none
    float depthSign, depthBase; // stock depth = depthBase + depthSign * the value in the buffer

    // `before`: the view-projection of the last frame, null without one. False: nothing continues from there (none was given, or this
    // frame's view cannot be inverted), and every pixel stays where it is.
    bool Set(const M4& now, const M4* before, float viewModel, bool reversed)
    {
        viewModelDepth = viewModel;
        depthSign = reversed ? -1.0f : 1.0f; depthBase = reversed ? 1.0f : 0.0f;
        M4 inverse;
        const bool continues = before && Inverse(now, inverse);
        const M4 m = continues ? Mul(inverse, *before) : M4::Identity();
        for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) reproject[j][i] = m.m[i][j];
        return continues;
    }
};
static_assert(sizeof(Reprojection) == 19 * sizeof(float), "the cbuffer's first 19 values");

// The members of Reprojection for a cbuffer, and PreviousUv. The source that includes the function declares `depthTex` before it.
inline const char* ReprojectionConstantsHlsl()
{
    return R"hlsl(
    float4 reproject0, reproject1, reproject2, reproject3;
    float viewModelDepth;
    float depthSign;
    float depthBase;
)hlsl";
}
inline const char* ReprojectionHlsl()
{
    return R"hlsl(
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
)hlsl";
}

class SceneMotion
{
public:
    static constexpr DXGI_FORMAT Format = DXGI_FORMAT_R16G16_FLOAT;
    // The picture's state between frames, and the depth buffer's while it is made: its users read both from compute shaders too.
    static constexpr D3D12_RESOURCE_STATES ReadState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    uint64_t passes = 0;                // pictures made
    const std::string& Error() const { return fx.error; }
    ID3D12Resource* Picture() const { return picture.Get(); }

    // Whether Make can run in this frame: the pass is made, the depth buffer readable and the picture as large as the scene. False with
    // Error() empty: the pass or the depth buffer is still being made.
    bool Ready(Frame& f, Retire& retire)
    {
        if (!fx.error.empty() || !maker.Ready(f.dev.Get(), fx, MakePass) || !f.depthReadable) return false;
        if (picture && width == f.width && height == f.height) return true;
        ReleaseTargets(retire, f.Pending());
        return MakePicture(f);
    }

    // After Ready. The scene's depth buffer is in ReadState. Binds its own descriptor heap, root signature and target.
    void Make(Frame& f, const Reprojection& r)
    {
        if (madeIn == f.presents && !memcmp(&made, &r, sizeof r)) return;
        // every frame that reads the view finds the depth buffer it was written for: one is replaced only while the GPU is idle, or
        // when it was not readable before
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = f.DepthReadFormat(); sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
        f.dev->CreateShaderResourceView(f.depth.Get(), &sd, srvHeap->GetCPUDescriptorHandleForHeapStart());
        ID3D12GraphicsCommandList* l = f.List();
        Transition(l, { { picture.Get(), ReadState, D3D12_RESOURCE_STATE_RENDER_TARGET } });
        fx.Begin(l, srvHeap.Get(), width, height);
        const D3D12_GPU_DESCRIPTOR_HANDLE depth = srvHeap->GetGPUDescriptorHandleForHeapStart();
        fx.Draw(l, 0, rtvHeap->GetCPUDescriptorHandleForHeapStart(), depth, depth, &r);
        Transition(l, { { picture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, ReadState } });
        made = r; madeIn = f.presents;
        passes++;
    }

    // Nobody needs the motion any more, or the size changed: the picture goes once the frames in flight are done with it.
    void ReleaseTargets(Retire& retire, uint64_t fence)
    {
        retire.Add(std::move(picture), fence); retire.Add(std::move(srvHeap), fence);
        madeIn = NoFrame;
    }
    // Before the device's objects are released (the GPU is idle).
    void Release()
    {
        maker.Release(); fx.Release(); fx.error.clear();
        picture.Reset(); srvHeap.Reset(); rtvHeap.Reset();
        madeIn = NoFrame;
    }

private:
    static constexpr uint64_t NoFrame = ~0ull;

    FullscreenPasses fx;
    PassMaker maker;
    ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap;
    ComPtr<ID3D12Resource> picture;
    UINT width = 0, height = 0;
    Reprojection made{};                // what the picture holds, of the frame `madeIn` (Frame::presents)
    uint64_t madeIn = NoFrame;

    bool MakePicture(Frame& f)
    {
        ID3D12Device* dev = f.dev.Get();
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)))) return fx.Fail("descriptor heap not made");
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (!rtvHeap && FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) return fx.Fail("descriptor heap not made");
        const D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        const D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, f.width, f.height, 1, 1, Format, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, ReadState, nullptr, IID_PPV_ARGS(&picture)))) return fx.Fail("picture not made");
        dev->CreateRenderTargetView(picture.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
        width = f.width; height = f.height;
        return true;
    }

    static bool MakePass(ID3D12Device* dev, FullscreenPasses& fx)
    {
        const std::string source = std::string(FullscreenVertexShader()) + "\nTexture2D<float> depthTex : register(t0);\ncbuffer Motion : register(b0)\n{" +
                                   ReprojectionConstantsHlsl() + "};\n" + ReprojectionHlsl() + R"hlsl(
float2 psMotion(float4 pos : SV_Position) : SV_Target
{
    uint w, h;
    depthTex.GetDimensions(w, h);
    int2 size = int2(w, h), p = int2(pos.xy);
    bool valid;
    float2 uv = PreviousUv(p, float2(size), valid);
    return valid ? uv - (float2(p) + 0.5) / float2(size) : float2(0, 0);
}
)hlsl";
        return fx.Init(dev, source.c_str(), sizeof(Reprojection) / sizeof(float), "the motion of the scene") && fx.AddPass(dev, 0, "psMotion", Format, PassBlend::Replace);
    }
};
}  // namespace sa12
