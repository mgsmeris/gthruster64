// Contrast-adaptive sharpening of the scene, written from AMD's published description of CAS (the
// sharpening half of FidelityFX Super Resolution 1). It runs where the edge smoothing does: on the
// finished scene in the back buffer, before the interface.
//
// Each pixel is mixed with its four direct neighbours by a negative weight (an unsharp mask). The
// weight follows the local contrast: where the neighbourhood already spans most of the range
// (a hard edge) it falls to zero, so strong edges do not ring, while soft detail is lifted. The
// result is normalised by the sum of the weights, so a flat area is left as it is.
//
// The upscaling half of FSR 1 is not offered. It needs the scene drawn at a lower resolution than
// the back buffer, and the game addresses the scene in back-buffer pixels everywhere: viewports,
// scissors, the copy rectangles of _rt_FullFrameFB, its size and GetBackBufferDimensions. Scaling
// all of them would change what Lua and the engine's post-processing see.
//
// Included by draw.h.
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

class Sharpener
{
public:
    static constexpr float DefaultSharpness = 0.5f;     // 0 to 1: from the weakest to the strongest of CAS's range
    uint64_t passes = 0;                                 // frames sharpened
    float sharpness = DefaultSharpness;
    const std::string& Error() const { return fx.error; }

    // Sharpens the current back buffer, which ends in the render target state. Binds its own descriptor heap,
    // root signature and targets, so the caller must set its own again. False with Error() empty: the pass is still
    // being made (PassMaker) and the frame goes without.
    bool Apply(Frame& f, Retire& retire)
    {
        if (!maker.Ready(f.dev.Get(), fx, MakePasses)) return false;
        if (!srvHeap && !MakeHeap(f.dev.Get())) return false;
        if (width != f.width || height != f.height)
            if (!MakeCopy(f, retire)) return false;
        ID3D12GraphicsCommandList* l = f.List();
        f.BackTo(D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(l, { { copy.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST } });
        l->CopyResource(copy.Get(), f.Back());
        Transition(l, { { copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } });
        f.BackTo(D3D12_RESOURCE_STATE_RENDER_TARGET);
        fx.Begin(l, srvHeap.Get(), width, height);
        // CAS's peak weight runs from -1/8 (soft) to -1/5 (strong)
        const float peak = -1.0f / (8.0f - 3.0f * (sharpness < 0 ? 0 : sharpness > 1 ? 1 : sharpness));
        const D3D12_GPU_DESCRIPTOR_HANDLE view = srvHeap->GetGPUDescriptorHandleForHeapStart();
        fx.Draw(l, Sharpen, f.Rtv(), view, view, &peak);
        passes++;
        return true;
    }

    void Release()
    {
        maker.Release(); fx.Release();
        srvHeap.Reset(); copy.Reset();
        width = height = 0;
    }

private:
    enum PassKind { Sharpen };
    static constexpr DXGI_FORMAT BackFormat = DXGI_FORMAT_B8G8R8A8_UNORM;

    FullscreenPasses fx;
    PassMaker maker;
    ComPtr<ID3D12DescriptorHeap> srvHeap;
    ComPtr<ID3D12Resource> copy;        // the back buffer's copy, in the shader resource state between frames
    UINT width = 0, height = 0;

    static bool MakePasses(ID3D12Device* dev, FullscreenPasses& fx)
    {
        std::string source = FullscreenVertexShader();
        source += R"hlsl(
Texture2D<float4> scene : register(t0);
cbuffer Sharpen : register(b0) { float peak; };

float3 At(int2 p, int2 size) { return scene.Load(int3(clamp(p, int2(0, 0), size - 1), 0)).rgb; }

float4 psSharpen(float4 pos : SV_Position) : SV_Target
{
    uint w, h;
    scene.GetDimensions(w, h);
    int2 size = int2(w, h), p = int2(pos.xy);
    float4 centre = scene.Load(int3(p, 0));
    float3 c = centre.rgb;
    float3 n = At(p + int2(0, -1), size), s = At(p + int2(0, 1), size), e = At(p + int2(1, 0), size), wv = At(p + int2(-1, 0), size);
    float3 mn = min(c, min(min(n, s), min(e, wv)));
    float3 mx = max(c, max(max(n, s), max(e, wv)));
    // how far the neighbourhood is from both ends of the range: 1 for soft detail, 0 at a full-range edge
    float3 amount = sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 1.0 / 65536.0)));
    float3 weight = amount * peak;
    float3 sharpened = ((n + s + e + wv) * weight + c) / (1.0 + 4.0 * weight);
    return float4(saturate(sharpened), centre.a);
}
)hlsl";
        return fx.Init(dev, source.c_str(), 1, "sharpening") && fx.AddPass(dev, Sharpen, "psSharpen", BackFormat, PassBlend::Replace);
    }
    bool MakeHeap(ID3D12Device* dev)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)))) return fx.Fail("descriptor heap not made");
        return true;
    }

    // The copy at the back buffer's size. Its view is written only here: the old copy goes to the retire list,
    // and the view is rewritten when the swap chain's resize has waited for the GPU.
    bool MakeCopy(Frame& f, Retire& retire)
    {
        retire.Add(std::move(copy), f.Pending());
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, f.width, f.height, 1, 1, BackFormat, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE };
        if (FAILED(f.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&copy))))
            return fx.Fail("copy not made");
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = BackFormat; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
        f.dev->CreateShaderResourceView(copy.Get(), &sd, srvHeap->GetCPUDescriptorHandleForHeapStart());
        width = f.width; height = f.height;
        return true;
    }
};
}  // namespace sa12
