// Full-screen passes of the scene effects (ssao.h, tonemap.h): one triangle that covers the
// target, pixel shaders compiled from one HLSL source per effect, and a root signature of two
// single-view shader resource tables and a block of root constants. Included by those headers.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>

namespace sa12
{
using Microsoft::WRL::ComPtr;

struct ResourceTransition { ID3D12Resource* resource; D3D12_RESOURCE_STATES before, after; };

// One barrier call for up to four transitions of whole resources.
inline void Transition(ID3D12GraphicsCommandList* l, std::initializer_list<ResourceTransition> list)
{
    D3D12_RESOURCE_BARRIER b[4]{};
    UINT n = 0;
    for (const ResourceTransition& t : list)
    {
        b[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[n].Transition = { t.resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, t.before, t.after };
        n++;
    }
    l->ResourceBarrier(n, b);
}

// How a pass writes its target: over it, or multiplied into it (colour only, alpha kept).
enum class PassBlend { Replace, Multiply };

class FullscreenPasses
{
public:
    static constexpr UINT MaxPasses = 4;
    std::string error;                  // why the passes are not available; empty while they are

    bool Made() const { return root != nullptr; }

    // The vertex shader (entry "vs" in the source, FullscreenVertexShader()), the root signature and nothing else; `what` names
    // the effect in error messages. constantCount: 32-bit values of the root constants (b0).
    bool Init(ID3D12Device* dev, const char* hlsl, UINT constantCount, const char* what)
    {
        name = what; source = hlsl;
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
        compile = compiler ? reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
        auto serialize = d3d12 ? reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
        if (!compile || !serialize) return Fail("no shader compiler");

        D3D12_DESCRIPTOR_RANGE ranges[2]{ { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 }, { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0 } };
        D3D12_ROOT_PARAMETER rp[3]{};
        for (int i = 0; i < 2; i++)
        {
            rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp[i].DescriptorTable = { 1, &ranges[i] };
            rp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[2].Constants = { 0, 0, constantCount };
        rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rd{ constantCount ? 3u : 2u, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ComPtr<ID3DBlob> blob, errors;
        if (FAILED(serialize(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
            FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))))
            return Fail("root signature not made");
        constants = constantCount;
        return Compile("vs", "vs_5_0", vs);
    }

    // The pass `index`: the pixel shader `entry` of the source, one render target of `format`.
    bool AddPass(ID3D12Device* dev, UINT index, const char* entry, DXGI_FORMAT format, PassBlend blend)
    {
        ComPtr<ID3DBlob> ps;
        if (!Compile(entry, "ps_5_0", ps)) return false;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root.Get();
        pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        D3D12_RENDER_TARGET_BLEND_DESC& rt = pd.BlendState.RenderTarget[0];
        rt.RenderTargetWriteMask = blend == PassBlend::Multiply ? D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE
                                                                : D3D12_COLOR_WRITE_ENABLE_ALL;
        if (blend == PassBlend::Multiply)
        {
            rt.BlendEnable = TRUE;
            rt.SrcBlend = D3D12_BLEND_ZERO; rt.DestBlend = D3D12_BLEND_SRC_COLOR; rt.BlendOp = D3D12_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D12_BLEND_ZERO; rt.DestBlendAlpha = D3D12_BLEND_ONE; rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
        pd.SampleMask = ~0u;
        pd.RasterizerState = { D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE };
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1; pd.RTVFormats[0] = format; pd.SampleDesc.Count = 1;
        return SUCCEEDED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso[index]))) || Fail("pipeline not made");
    }

    // Sets the heap, the root signature, the viewport and the topology for the passes that follow.
    void Begin(ID3D12GraphicsCommandList* l, ID3D12DescriptorHeap* srvHeap, UINT width, UINT height) const
    {
        ID3D12DescriptorHeap* heaps[] = { srvHeap };
        l->SetDescriptorHeaps(1, heaps);
        l->SetGraphicsRootSignature(root.Get());
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        SetTargetSize(l, width, height);
    }

    // The size of the target of the passes that follow.
    static void SetTargetSize(ID3D12GraphicsCommandList* l, UINT width, UINT height)
    {
        D3D12_VIEWPORT vp{ 0, 0, float(width), float(height), 0, 1 };
        D3D12_RECT sc{ 0, 0, LONG(width), LONG(height) };
        l->RSSetViewports(1, &vp); l->RSSetScissorRects(1, &sc);
    }

    // One pass into `target`, reading t0 and t1 (both are bound; a pass reads what its code names).
    void Draw(ID3D12GraphicsCommandList* l, UINT pass, D3D12_CPU_DESCRIPTOR_HANDLE target,
              D3D12_GPU_DESCRIPTOR_HANDLE t0, D3D12_GPU_DESCRIPTOR_HANDLE t1, const void* values) const
    {
        l->SetPipelineState(pso[pass].Get());
        l->OMSetRenderTargets(1, &target, FALSE, nullptr);
        l->SetGraphicsRootDescriptorTable(0, t0);
        l->SetGraphicsRootDescriptorTable(1, t1);
        if (constants) l->SetGraphicsRoot32BitConstants(2, constants, values, 0);
        l->DrawInstanced(3, 1, 0, 0);
    }

    void Release()
    {
        for (auto& p : pso) p.Reset();
        root.Reset(); vs.Reset();
        constants = 0;
    }

    bool Fail(const char* why) { error = name + ": " + why; return false; }

private:
    bool Compile(const char* entry, const char* target, ComPtr<ID3DBlob>& out)
    {
        ComPtr<ID3DBlob> errors;
        if (SUCCEEDED(compile(source.data(), source.size(), name.c_str(), nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &errors)))
            return true;
        return Fail((std::string(entry) + ": " + (errors ? static_cast<const char*>(errors->GetBufferPointer()) : "not compiled")).c_str());
    }

    std::string name;
    std::string source;
    pD3DCompile compile = nullptr;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3DBlob> vs;
    ComPtr<ID3D12PipelineState> pso[MaxPasses];
    UINT constants = 0;
};

// The vertex shader every pass of the scene effects shares: the three vertices of a triangle that
// covers the screen, from the vertex number.
inline const char* FullscreenVertexShader()
{
    return R"hlsl(
void vs(uint id : SV_VertexID, out float4 p : SV_Position)
{
    float2 t = float2((id << 1) & 2, id & 2);
    p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
)hlsl";
}
}
