// Full-screen passes of the scene effects (ssao.h, tonemap.h, aa.h, msaa.h, taa.h, sharpen.h, render_scale.h): one
// triangle that covers the target, pixel shaders compiled from one HLSL source per effect, and a
// root signature of two or three single-view shader resource tables (t0, t1, t2), a block of root
// constants and a bilinear clamping sampler (s0), made on a worker thread (PassMaker). Included by
// those headers and hdr_output.h.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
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
    static constexpr UINT MaxPasses = 10, MaxTables = 3;
    std::string error;                  // why the passes are not available; empty while they are

    bool Made() const { return root != nullptr; }

    // The vertex shader (entry "vs" in the source, FullscreenVertexShader()), the root signature and nothing else; `what` names
    // the effect in error messages. constantCount: 32-bit values of the root constants (b0); tableCount: shader resource
    // tables (t0 .. t[tableCount - 1]), 2 or 3.
    bool Init(ID3D12Device* dev, const char* hlsl, UINT constantCount, const char* what, UINT tableCount = 2)
    {
        name = what; source = hlsl;
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
        compile = compiler ? reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
        auto serialize = d3d12 ? reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
        if (!compile || !serialize) return Fail("no shader compiler");

        tables = tableCount < MaxTables ? tableCount : MaxTables;
        D3D12_DESCRIPTOR_RANGE ranges[MaxTables]{};
        D3D12_ROOT_PARAMETER rp[MaxTables + 1]{};
        for (UINT i = 0; i < tables; i++)
        {
            ranges[i] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, i, 0, 0 };
            rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp[i].DescriptorTable = { 1, &ranges[i] };
            rp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        rp[tables].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[tables].Constants = { 0, 0, constantCount };
        rp[tables].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC bilinear{};
        bilinear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        bilinear.AddressU = bilinear.AddressV = bilinear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        bilinear.MaxLOD = D3D12_FLOAT32_MAX; bilinear.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rd{ constantCount ? tables + 1 : tables, rp, 1, &bilinear, D3D12_ROOT_SIGNATURE_FLAG_NONE };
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

    // The pass `index` writes depth only (SV_Depth of the pixel shader `entry`) into a buffer of
    // `depthFormat`, every pixel, whatever it held; stencil is left alone.
    bool AddDepthPass(ID3D12Device* dev, UINT index, const char* entry, DXGI_FORMAT depthFormat)
    {
        ComPtr<ID3DBlob> ps;
        if (!Compile(entry, "ps_5_0", ps)) return false;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root.Get();
        pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        pd.SampleMask = ~0u;
        pd.RasterizerState = { D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE };
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.DSVFormat = depthFormat; pd.SampleDesc.Count = 1;
        return SUCCEEDED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso[index]))) || Fail("pipeline not made");
    }

    // The pass `index` writes the bits `writeMask` of the stencil buffer (the reference value the list has) where the pixel shader
    // `entry` does not discard; depth is left alone. Drawn with DrawDepth.
    bool AddStencilPass(ID3D12Device* dev, UINT index, const char* entry, DXGI_FORMAT depthFormat, UINT8 writeMask)
    {
        ComPtr<ID3DBlob> ps;
        if (!Compile(entry, "ps_5_0", ps)) return false;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root.Get();
        pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        pd.SampleMask = ~0u;
        pd.RasterizerState = { D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE };
        pd.DepthStencilState.StencilEnable = TRUE;
        pd.DepthStencilState.StencilReadMask = 0xFF; pd.DepthStencilState.StencilWriteMask = writeMask;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        pd.DepthStencilState.FrontFace = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS };
        pd.DepthStencilState.BackFace = pd.DepthStencilState.FrontFace;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.DSVFormat = depthFormat; pd.SampleDesc.Count = 1;
        return SUCCEEDED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso[index]))) || Fail("pipeline not made");
    }

    // The pipelines made so far bound once on a list that is never run: a driver may finish compiling a pipeline only
    // when it is first bound, which takes tens of milliseconds. A caller that makes the passes off the thread that
    // records the frames calls this there, so the first frame that uses them does not wait.
    bool FinishPipelines(ID3D12Device* dev)
    {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))))
            return Fail("command list not made");
        list->SetGraphicsRootSignature(root.Get());
        for (const auto& p : pso)
            if (p) list->SetPipelineState(p.Get());
        list->Close();
        return true;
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
        const D3D12_GPU_DESCRIPTOR_HANDLE views[MaxTables] = { t0, t1, t1 };
        Draw(l, pass, target, views, values);
    }
    // One pass into `target`, reading one view per table of the root signature.
    void Draw(ID3D12GraphicsCommandList* l, UINT pass, D3D12_CPU_DESCRIPTOR_HANDLE target, const D3D12_GPU_DESCRIPTOR_HANDLE* views, const void* values) const
    {
        l->OMSetRenderTargets(1, &target, FALSE, nullptr);
        Record(l, pass, views, values);
    }
    // A pass of AddDepthPass or AddStencilPass into the depth buffer `depth`.
    void DrawDepth(ID3D12GraphicsCommandList* l, UINT pass, D3D12_CPU_DESCRIPTOR_HANDLE depth, const D3D12_GPU_DESCRIPTOR_HANDLE* views, const void* values) const
    {
        l->OMSetRenderTargets(0, nullptr, FALSE, &depth);
        Record(l, pass, views, values);
    }

    void Release()
    {
        for (auto& p : pso) p.Reset();
        root.Reset(); vs.Reset();
        constants = 0;
    }

    bool Fail(const char* why) { error = name + ": " + why; return false; }

private:
    void Record(ID3D12GraphicsCommandList* l, UINT pass, const D3D12_GPU_DESCRIPTOR_HANDLE* views, const void* values) const
    {
        l->SetPipelineState(pso[pass].Get());
        for (UINT i = 0; i < tables; i++) l->SetGraphicsRootDescriptorTable(i, views[i]);
        if (constants) l->SetGraphicsRoot32BitConstants(tables, constants, values, 0);
        l->DrawInstanced(3, 1, 0, 0);
    }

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
    UINT constants = 0, tables = 2;
};

// Full-screen passes made on a worker thread. Compiling the HLSL and making the pipelines takes tens of milliseconds,
// and a driver finishes a pipeline only when it is first bound (FinishPipelines, on the worker as well): on the thread
// that records the frames, the first frame of an effect would wait for all of it. Until the worker is done, the frames
// go on without the effect.
class PassMaker
{
public:
    // Fills `fx` (Init, AddPass); false with fx.error set when the passes cannot be made.
    using Make = bool (*)(ID3D12Device* dev, FullscreenPasses& fx);

    // True once `fx` holds the passes `make` describes. The first call starts the worker; until it is done the calls
    // return false with fx.error empty. False with fx.error set: they cannot be made.
    bool Ready(ID3D12Device* dev, FullscreenPasses& fx, Make make)
    {
        if (fx.Made()) return true;
        if (!fx.error.empty()) return false;
        if (!making.valid())
        {
            making = std::async(std::launch::async, [device = ComPtr<ID3D12Device>(dev), make]
            {
                FullscreenPasses made;
                if (make(device.Get(), made)) made.FinishPipelines(device.Get());
                return made;
            });
            return false;
        }
        if (making.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        Take(fx);
        return fx.Made();
    }
    // As Ready, waiting for the worker: for a caller that runs a pass on demand and cannot skip it (the tests).
    bool ReadyNow(ID3D12Device* dev, FullscreenPasses& fx, Make make)
    {
        if (Ready(dev, fx, make)) return true;
        if (!making.valid()) return false;
        making.wait();
        Take(fx);
        return fx.Made();
    }
    // Before the device's objects are released: a worker still making passes on it is waited for, its passes dropped.
    void Release()
    {
        if (making.valid()) making.wait();
        making = {};
    }

private:
    std::future<FullscreenPasses> making;

    void Take(FullscreenPasses& fx)
    {
        FullscreenPasses made = making.get();
        if (made.error.empty()) fx = std::move(made);
        else fx.error = made.error;
    }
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
