// A filmic curve for the scene of HDR maps (gfx_hdr_tonemap). Included by draw.h.
//
// What Source does: with HDR on (the hardware config reports HDR_TYPE_INTEGER, mat_hdr_level 2 on a map
// with HDR lighting), the pixel shaders multiply the linear colour by the tone mapping scale the
// client computes from the picture's brightness (CMatRenderContext::SetToneMappingScaleLinear,
// viewpostprocess.cpp: DoPreBloomTonemapping) and write it through the gamma table into the
// 8-bit back buffer (common_ps_fxc.h: FinalOutput). Values past 1 are cut off there. The curve is a
// straight scale followed by a hard clip, and the clip happens inside each shader.
//
// What this does: the finished picture, still before the interface, goes through the fitted ACES
// curve of Narkowicz ("ACES Filmic Tone Mapping Curve", 2016) instead, normalised so that black stays
// black, white stays white and middle grey (0.18 in linear light) stays where it is: the shadows get
// a toe, the upper midtones a little more brightness and the highlights a soft shoulder in place of a
// flat top. It is a display curve on the clipped range. The part of the highlights the shaders have
// already cut cannot come back; that needs the scene written in floating point, which the translated
// shaders' gamma table lookup does not allow.
#pragma once
#include "fullscreen.h"
#include "frame.h"
#include "mesh.h"

namespace sa12
{
class Tonemapper
{
public:
    // The curve is ACES(Exposure * x) / ACES(Exposure) on linear light. The exposure is the one for
    // which middle grey is unchanged; it is the solution of ACES(0.18 e) / ACES(e) = 0.18.
    static constexpr float Exposure = 0.5135312f;
    // The back buffer's values are gamma-encoded; Source's gamma table is a 2.2 power (toneScale in
    // shaderapi12.cpp: LinearToGammaFullRange).
    static constexpr float Gamma = 2.2f;

    // The curve on one linear value, as the shader computes it.
    static float Curve(float x)
    {
        auto aces = [](float v) { return v * (2.51f * v + 0.03f) / (v * (2.43f * v + 0.59f) + 0.14f); };
        return aces(Exposure * x) / aces(Exposure);
    }

    uint64_t passes = 0;                // frames mapped
    const std::string& Error() const { return fx.error; }
    bool Made() const { return fx.Made(); }

    // Maps the current back buffer; it ends in the render target state with the mapped picture. Binds
    // its own descriptor heap, root signature and target, so the caller must set its own again. False with Error()
    // empty: the pass is still being made (PassMaker) and the frame goes without.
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
        fx.Draw(l, 0, f.Rtv(), srvHeap->GetGPUDescriptorHandleForHeapStart(), srvHeap->GetGPUDescriptorHandleForHeapStart(), nullptr);
        passes++;
        return true;
    }

    // The pass now, waiting for the worker (the tests' on-demand mapping).
    bool MakePassesNow(ID3D12Device* dev) { return maker.ReadyNow(dev, fx, MakePasses); }

    // Before the device's objects are released.
    void Release()
    {
        maker.Release(); fx.Release();
        srvHeap.Reset(); copy.Reset();
        width = height = 0;
    }

private:
    static constexpr DXGI_FORMAT BackFormat = DXGI_FORMAT_B8G8R8A8_UNORM;

    FullscreenPasses fx;
    PassMaker maker;
    ComPtr<ID3D12DescriptorHeap> srvHeap;
    ComPtr<ID3D12Resource> copy;        // the back buffer as it was, in the shader resource state between frames
    UINT width = 0, height = 0;

    static bool MakePasses(ID3D12Device* dev, FullscreenPasses& fx)
    {
        std::string source = FullscreenVertexShader();
        source += Source();
        return fx.Init(dev, source.c_str(), 0, "tone mapping") && fx.AddPass(dev, 0, "psTonemap", BackFormat, PassBlend::Replace);
    }
    bool MakeHeap(ID3D12Device* dev)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        return SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap))) || fx.Fail("descriptor heap not made");
    }

    // The old copy goes to the retire list: frames in flight may still read it.
    bool MakeCopy(Frame& f, Retire& retire)
    {
        retire.Add(std::move(copy), f.Pending());
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, f.width, f.height, 1, 1, BackFormat, { 1, 0 },
                                D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE };
        if (FAILED(f.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&copy))))
            return fx.Fail("picture not made");
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = BackFormat; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
        f.dev->CreateShaderResourceView(copy.Get(), &sd, srvHeap->GetCPUDescriptorHandleForHeapStart());
        width = f.width; height = f.height;
        return true;
    }

    static const char* Source()
    {
        return R"hlsl(
Texture2D<float4> picture : register(t0);

static const float Exposure = 0.5135312;
static const float Gamma = 2.2;

float3 Aces(float3 x) { return x * (2.51 * x + 0.03) / (x * (2.43 * x + 0.59) + 0.14); }

float4 psTonemap(float4 pos : SV_Position) : SV_Target
{
    float4 c = picture.Load(int3(pos.xy, 0));
    float3 linearColour = pow(c.rgb, Gamma);
    float3 mapped = Aces(linearColour * Exposure) / Aces(float3(Exposure, Exposure, Exposure));
    return float4(pow(saturate(mapped), 1.0 / Gamma), c.a);
}
)hlsl";
    }
};
}
