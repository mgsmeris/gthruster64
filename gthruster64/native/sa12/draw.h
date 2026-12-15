// Draws of the D3D12 shader API: root signature, descriptor rings, pipeline cache, uploads and
// the per-draw commit of snapshot, shaders, constants and vertex streams. Included by
// shaderapi12.cpp after shadow.h, frame.h, shaders.h, dynamic.h and mesh.h.
#pragma once
#include <d3d12.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace sa12
{
// Textures of a draw: 16 pixel samplers, then 4 vertex samplers. key changes whenever any
// binding or sampler state changes (the table of the last draw is reused while it does not).
struct TextureSet
{
    D3D12_CPU_DESCRIPTOR_HANDLE srv[20] = {};   // ptr 0: nothing bound
    uint8_t type[20] = {};                      // 2 = 2D, 3 = cube, 4 = volume
    D3D12_SAMPLER_DESC smp[20] = {};
    uint32_t depthMask = 0;                     // pixel samplers bound to depth textures (comparison)
    uint64_t key = 0;
};
// The render targets of a draw.
struct Targets
{
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{}, dsv{};
    DXGI_FORMAT rtvFormat = DXGI_FORMAT_B8G8R8A8_UNORM, dsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    UINT width = 0, height = 0;
    uint64_t key = 0;                           // changes when the targets change
};

// What the API knows at the time of a draw, besides the mesh.
struct DrawState
{
    const Snapshot* snap = nullptr;
    int vsIndex = 0, psIndex = 0;
    Constants* c = nullptr;
    float fixed[16 * 4] = {};        // D9Fixed: halfpixel, alpharef, fog, fogcolor, clip[6]
    D3D12_VIEWPORT viewport{};
    D3D12_RECT scissor{};
    bool scissorOn = false;
    bool cullCW = false;             // MATERIAL_CULLMODE_CW: mirrored rendering
    TextureSet* tex = nullptr;
    Targets* rt = nullptr;
};

class Renderer
{
public:
    Frame* frame = nullptr;
    ID3D12Device* dev = nullptr;
    Stream upload;
    Retire retire;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12Resource> zero;                 // zeros: missing vertex inputs, no flex mesh
    D3D12_GPU_VIRTUAL_ADDRESS zeroVa = 0;
    // shader-visible descriptor rings (per frame slot thirds)
    ComPtr<ID3D12DescriptorHeap> srvHeap, smpHeap, cpuHeap;
    UINT srvSize = 0, smpSize = 0;
    UINT srvCursor = 0, smpCursor = 0;
    static constexpr UINT SrvRing = 3 * 65536, SmpRing = 2048;
    D3D12_CPU_DESCRIPTOR_HANDLE nullSrv[5]{};    // by sampler type: 2 = 2D, 3 = cube, 4 = 3D
    // pipelines
    std::unordered_map<std::string, ComPtr<ID3D12PipelineState>> psos;
    uint64_t generation = ~0ull;                 // list generation the bindings were set for
    uint64_t targetKey = ~0ull, texKey = ~0ull;
    UINT texSlot = ~0u;
    D3D12_GPU_DESCRIPTOR_HANDLE texSrv{}, texSmp{};
    ID3D12PipelineState* lastPso = nullptr;
    // counters
    uint64_t draws = 0, prims = 0, psoMade = 0, skipped = 0;
    std::string lastError;

    const char* Init(Frame& f, PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize)
    {
        frame = &f; dev = f.dev.Get(); serializeRoot = serialize;
        upload.dev = dev;
        Mesh::s_dev = dev; Mesh::s_retire = &retire;
        D3D12_DESCRIPTOR_RANGE ranges[4] = {
            { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 16, 0, 0, 0 }, { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 16, 0, 0, 0 },
            { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0 }, { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 4, 0, 0, 0 } };
        D3D12_ROOT_PARAMETER rp[7]{};
        for (int i = 0; i < 3; i++) { rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[i].Descriptor.ShaderRegister = UINT(i); }
        rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX; rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        for (int i = 0; i < 4; i++)
        {
            rp[3 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp[3 + i].DescriptorTable = { 1, &ranges[i] };
            rp[3 + i].ShaderVisibility = i < 2 ? D3D12_SHADER_VISIBILITY_PIXEL : D3D12_SHADER_VISIBILITY_VERTEX;
        }
        D3D12_ROOT_SIGNATURE_DESC rd{ 7, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
        ComPtr<ID3DBlob> b, e;
        if (!serialize || FAILED(serialize(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e)) ||
            FAILED(dev->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&root))))
            return "root signature not made";
        // descriptor heaps
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, SrvRing, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)))) return "SRV heap not made";
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, SmpRing, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&smpHeap)))) return "sampler heap not made";
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cpuHeap)))) return "CPU heap not made";
        srvSize = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        smpSize = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        for (int t = 2; t <= 4; t++)
        {
            nullSrv[t] = cpuHeap->GetCPUDescriptorHandleForHeapStart();
            nullSrv[t].ptr += SIZE_T(t) * srvSize;
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (t == 2) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1; }
            else if (t == 3) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; sd.TextureCube.MipLevels = 1; }
            else { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; sd.Texture3D.MipLevels = 1; }
            dev->CreateShaderResourceView(nullptr, &sd, nullSrv[t]);
        }
        // the zero buffer
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 256; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&zero)))) return "zero buffer not made";
        void* p = nullptr; D3D12_RANGE none{ 0, 0 };
        zero->Map(0, &none, &p); memset(p, 0, 256); zero->Unmap(0, nullptr);
        zeroVa = zero->GetGPUVirtualAddress();
        BeginFrame();
        return nullptr;
    }

    void Destroy()
    {
        psos.clear(); retire.Clear(); upload.Release();
        root.Reset(); zero.Reset(); srvHeap.Reset(); smpHeap.Reset(); cpuHeap.Reset();
        blitRoot.Reset(); blitPsos.clear();
        dev = nullptr; lastPso = nullptr; generation = ~0ull;
    }

    // After a present: the slot the frame records into is free again.
    void BeginFrame()
    {
        upload.Begin(frame->slot);
        retire.Collect(frame->Completed());
        Mesh::s_frameFence = frame->Pending();
        srvCursor = (SrvRing / Frame::Frames) * frame->slot;
        smpCursor = (SmpRing / Frame::Frames) * frame->slot;
    }

    // Upload memory for this frame; large mid-frame uploads (map loads) are submitted early.
    Alloc Temp(const void* src, uint64_t bytes, uint64_t align)
    {
        if (upload.bytesThisFrame > (512ull << 20)) { frame->Flush(); upload.Begin(frame->slot); retire.Collect(frame->Completed()); }
        Alloc a = upload.Take(bytes, align);
        if (src) memcpy(a.cpu, src, size_t(bytes));
        return a;
    }

    void Copy(GpuBuffer& dst, uint64_t offset, const void* src, uint64_t bytes)
    {
        if (!dst.res || !bytes) return;
        Alloc a = Temp(src, bytes, 4);
        auto* l = frame->List();
        Transition(l, dst, D3D12_RESOURCE_STATE_COPY_DEST);
        l->CopyBufferRegion(dst.res.Get(), offset, a.block, a.offset, bytes);
        Transition(l, dst, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER);
    }
    static void Transition(ID3D12GraphicsCommandList* l, GpuBuffer& b, D3D12_RESOURCE_STATES s)
    {
        if (b.state == s) return;
        D3D12_RESOURCE_BARRIER r{};
        r.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        r.Transition.pResource = b.res.Get();
        r.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        r.Transition.StateBefore = b.state; r.Transition.StateAfter = s;
        l->ResourceBarrier(1, &r);
        b.state = s;
    }

    // One mesh draw for the current pass.
    void Draw(Mesh* mesh, const CPrimList* lists, int n, const DrawState& st, ShaderManager& shaders, const SnapshotTable& names)
    {
        const Snapshot& s = *st.snap;
        if (!s.UsesShaders()) { skipped++; return; }    // fixed-function materials: not yet
        D3D12_VERTEX_BUFFER_VIEW vb[4]{};
        D3D12_INDEX_BUFFER_VIEW ib{};
        if (!mesh->Views(vb[0], ib)) return;
        Mesh* vm = mesh->vertexOverride ? mesh->vertexOverride : mesh;
        // streams 1 (static lighting colours) and 2 (flex deltas); 3 feeds inputs the mesh lacks
        bool staticLit = false;
        if (vm->colorMesh && vm->colorMesh->Vertices(vb[1]))
        {
            vb[1].BufferLocation += UINT64(vm->colorOffset); vb[1].SizeInBytes -= (std::min<UINT>)(vb[1].SizeInBytes, UINT(vm->colorOffset));
            staticLit = true;
        }
        else vb[1] = { zeroVa, 256, 0 };
        if (vm->flexMesh && vm->flexMesh->Vertices(vb[2]))
        {
            vb[2].BufferLocation += UINT64(vm->flexOffset); vb[2].SizeInBytes -= (std::min<UINT>)(vb[2].SizeInBytes, UINT(vm->flexOffset));
        }
        else vb[2] = { zeroVa, 256, 0 };
        vb[3] = { zeroVa, 256, 0 };

        // shaders
        Element el[32];
        int ne = VertexSpec(vm->format, staticLit, el);
        sm3::Options vo{}, po{};
        const Compiled* vs = shaders.Get(names.NameOf(s.vs), s.vsStatic, st.vsIndex, false, vo);
        if (vs && !vs->code.empty())
        {
            for (auto& in : vs->info.inputs)
                for (int i = 0; i < ne; i++)
                    if (el[i].usage == in.usage && el[i].index == in.index)
                    {
                        if (el[i].type == T_UBYTE4) vo.uintInputs |= 1u << in.reg;
                        if (el[i].type == T_SHORT2 || el[i].type == T_SHORT4) vo.sintInputs |= 1u << in.reg;
                        break;
                    }
            if (vo.uintInputs || vo.sintInputs) vs = shaders.Get(names.NameOf(s.vs), s.vsStatic, st.vsIndex, false, vo);
        }
        if (s.alphaTest && s.alphaFunc != SHADER_ALPHAFUNC_ALWAYS) po.alphaFunc = uint32_t(s.alphaFunc) + 1;   // D3DCMPFUNC
        po.shadowMask = st.tex ? st.tex->depthMask : 0;
        const Compiled* ps = shaders.Get(names.NameOf(s.ps), s.psStatic, st.psIndex, true, po);
        if (!vs || vs->code.empty() || !ps || ps->code.empty()) { skipped++; return; }

        // input layout: each input of the vertex shader from its element, or zeros
        D3D12_INPUT_ELEMENT_DESC il[32];
        static const char* const usageName[] = { "POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE", "TEXCOORD",
            "TANGENT", "BINORMAL", "TESSFACTOR", "POSITIONT", "COLOR", "FOG", "DEPTH", "SAMPLE" };
        int nil = 0;
        std::string key;
        key.reserve(160);
        for (auto& in : vs->info.inputs)
        {
            if (nil >= 32) break;
            D3D12_INPUT_ELEMENT_DESC d{ usageName[in.usage < 14 ? in.usage : 5], UINT(in.index), DXGI_FORMAT_R32G32B32A32_FLOAT, 3, 0,
                D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
            bool uintIn = (vo.uintInputs >> in.reg) & 1, sintIn = (vo.sintInputs >> in.reg) & 1;
            for (int i = 0; i < ne; i++)
                if (el[i].usage == in.usage && el[i].index == in.index)
                {
                    d.Format = DeclFormat(el[i].type); d.InputSlot = el[i].stream; d.AlignedByteOffset = el[i].offset;
                    break;
                }
            if (d.InputSlot == 3) d.Format = uintIn ? DXGI_FORMAT_R32G32B32A32_UINT : sintIn ? DXGI_FORMAT_R32G32B32A32_SINT : DXGI_FORMAT_R32G32B32A32_FLOAT;
            il[nil++] = d;
            char b[24];
            snprintf(b, sizeof b, "%d.%d.%d.%d.%u|", int(d.InputSlot), int(d.Format), int(d.AlignedByteOffset), in.usage, d.SemanticIndex);
            key += b;
        }
        D3D12_PRIMITIVE_TOPOLOGY topo = Topology(mesh->type);
        D3D12_PRIMITIVE_TOPOLOGY_TYPE tt = topo == D3D_PRIMITIVE_TOPOLOGY_POINTLIST ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
            : (topo == D3D_PRIMITIVE_TOPOLOGY_LINELIST || topo == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP) ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
            : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        key.append(reinterpret_cast<const char*>(&s), sizeof s);
        char tail[64];
        DXGI_FORMAT rtf = st.rt ? st.rt->rtvFormat : DXGI_FORMAT_B8G8R8A8_UNORM, dsf = st.rt ? st.rt->dsvFormat : DXGI_FORMAT_D24_UNORM_S8_UINT;
        snprintf(tail, sizeof tail, "|%llx.%llx.%d.%d.%d.%d", (unsigned long long)vs->id, (unsigned long long)ps->id, int(tt), st.cullCW ? 1 : 0, int(rtf), int(dsf));
        key += tail;
        ID3D12PipelineState* pso = Pipeline(key, s, vs, ps, il, nil, tt, st.cullCW, rtf, dsf);
        if (!pso) { skipped++; return; }

        // bindings
        auto* l = frame->List();
        if (generation != frame->generation)
        {
            generation = frame->generation;
            l->SetGraphicsRootSignature(root.Get());
            ID3D12DescriptorHeap* h[2] = { srvHeap.Get(), smpHeap.Get() };
            l->SetDescriptorHeaps(2, h);
            lastPso = nullptr; targetKey = ~0ull; texKey = ~0ull;
        }
        if (st.rt && st.rt->key != targetKey)
        {
            targetKey = st.rt->key;
            l->OMSetRenderTargets(st.rt->rtv.ptr ? 1 : 0, st.rt->rtv.ptr ? &st.rt->rtv : nullptr, FALSE, st.rt->dsv.ptr ? &st.rt->dsv : nullptr);
        }
        if (pso != lastPso) { l->SetPipelineState(pso); lastPso = pso; }
        l->RSSetViewports(1, &st.viewport);
        UINT tw = st.rt && st.rt->width ? st.rt->width : frame->width, th = st.rt && st.rt->height ? st.rt->height : frame->height;
        D3D12_RECT sc = st.scissorOn ? st.scissor : D3D12_RECT{ 0, 0, LONG(tw), LONG(th) };
        l->RSSetScissorRects(1, &sc);
        if (s.stencil) l->OMSetStencilRef(s.stencilRef);
        // constants: c starts at byte 272; ci and cb come first
        Constants& c = *st.c;
        l->SetGraphicsRootConstantBufferView(0, ConstantBuffer(c.vsInt, c.vsBool, c.vs, vs->info.constF));
        l->SetGraphicsRootConstantBufferView(1, ConstantBuffer(c.psInt, c.psBool, c.ps, ps->info.constF));
        l->SetGraphicsRootConstantBufferView(2, Temp(st.fixed, sizeof st.fixed, 256).va);
        BindTextures(l, st.tex, ps->info, vs->info);
        l->IASetVertexBuffers(0, 4, vb);
        l->IASetPrimitiveTopology(topo);
        bool indexed = ib.SizeInBytes && mesh->type != MATERIAL_POINTS;
        if (indexed) l->IASetIndexBuffer(&ib);
        for (int i = 0; i < n; i++)
        {
            if (lists[i].m_NumIndices <= 0) continue;
            if (indexed) l->DrawIndexedInstanced(UINT(lists[i].m_NumIndices), 1, UINT(lists[i].m_FirstIndex), 0, 0);
            else l->DrawInstanced(UINT(lists[i].m_NumIndices), 1, UINT(lists[i].m_FirstIndex), 0);
            prims++;
        }
        draws++;
    }

    // A scaled or format-converting copy: one triangle sampling src's rect into dst's rect.
    // The caller puts src in a shader resource state and dst in the render target state.
    bool Blit(ID3D12Resource* src, DXGI_FORMAT srcFormat, UINT srcW, UINT srcH, const RECT& sr,
              D3D12_CPU_DESCRIPTOR_HANDLE dst, DXGI_FORMAT dstFormat, const RECT& dr, bool linear)
    {
        if (!blitRoot && !MakeBlit()) return false;
        ComPtr<ID3D12PipelineState>& pso = blitPsos[dstFormat];
        if (!pso)
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = blitRoot.Get();
            pd.VS = { blitVs.data(), blitVs.size() }; pd.PS = { blitPs.data(), blitPs.size() };
            pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
            pd.SampleMask = ~0u;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; pd.RasterizerState.DepthClipEnable = TRUE;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1; pd.RTVFormats[0] = dstFormat; pd.SampleDesc.Count = 1;
            if (FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)))) { lastError = "blit pipeline not made"; return false; }
        }
        UINT third = SrvRing / Frame::Frames;
        if (srvCursor + 1 > third * (frame->slot + 1)) srvCursor = third * frame->slot;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = srvHeap->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += SIZE_T(srvCursor) * srvSize;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = srvHeap->GetGPUDescriptorHandleForHeapStart(); gpu.ptr += UINT64(srvCursor) * srvSize;
        srvCursor++;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = srcFormat; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(src, &sd, cpu);
        float c[8] = { sr.left / float(srcW), sr.top / float(srcH), sr.right / float(srcW), sr.bottom / float(srcH), linear ? 1.0f : 0.0f, 0, 0, 0 };
        auto* l = frame->List();
        if (generation != frame->generation)
        {
            ID3D12DescriptorHeap* h[2] = { srvHeap.Get(), smpHeap.Get() };
            l->SetDescriptorHeaps(2, h);
        }
        l->SetGraphicsRootSignature(blitRoot.Get());
        l->SetPipelineState(pso.Get());
        l->SetGraphicsRoot32BitConstants(0, 8, c, 0);
        l->SetGraphicsRootDescriptorTable(1, gpu);
        l->OMSetRenderTargets(1, &dst, FALSE, nullptr);
        D3D12_VIEWPORT v{ float(dr.left), float(dr.top), float(dr.right - dr.left), float(dr.bottom - dr.top), 0, 1 };
        D3D12_RECT sc{ dr.left, dr.top, dr.right, dr.bottom };
        l->RSSetViewports(1, &v); l->RSSetScissorRects(1, &sc);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        l->DrawInstanced(3, 1, 0, 0);
        generation = ~0ull;     // the next draw sets its own root signature, heaps and targets again
        return true;
    }

private:
    ComPtr<ID3D12RootSignature> blitRoot;
    std::vector<uint8_t> blitVs, blitPs;
    std::unordered_map<int, ComPtr<ID3D12PipelineState>> blitPsos;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serializeRoot = nullptr;

    bool MakeBlit()
    {
        static const char* code =
            "Texture2D t : register(t0); SamplerState sp : register(s0); SamplerState sl : register(s1);\n"
            "cbuffer c : register(b0) { float4 r; float4 m; }\n"
            "void vs(uint id : SV_VertexID, out float4 p : SV_Position, out float2 uv : TEXCOORD0) { float2 t2 = float2((id << 1) & 2, id & 2); uv = lerp(r.xy, r.zw, t2); p = float4(t2 * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
            "float4 ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return m.x > 0.5 ? t.SampleLevel(sl, uv, 0) : t.SampleLevel(sp, uv, 0); }\n";
        HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = m ? reinterpret_cast<pD3DCompile>(GetProcAddress(m, "D3DCompile")) : nullptr;
        if (!compile || !serializeRoot) { lastError = "no compiler for the blit"; return false; }
        ID3DBlob *b = nullptr, *e = nullptr;
        if (FAILED(compile(code, strlen(code), "blit", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &b, &e))) return false;
        blitVs.assign(static_cast<uint8_t*>(b->GetBufferPointer()), static_cast<uint8_t*>(b->GetBufferPointer()) + b->GetBufferSize()); b->Release();
        if (FAILED(compile(code, strlen(code), "blit", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &b, &e))) return false;
        blitPs.assign(static_cast<uint8_t*>(b->GetBufferPointer()), static_cast<uint8_t*>(b->GetBufferPointer()) + b->GetBufferSize()); b->Release();
        D3D12_DESCRIPTOR_RANGE range{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        D3D12_ROOT_PARAMETER rp[2]{};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants = { 0, 0, 8 }; rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable = { 1, &range }; rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC st[2]{};
        for (int i = 0; i < 2; i++)
        {
            st[i].Filter = i ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
            st[i].AddressU = st[i].AddressV = st[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            st[i].MaxLOD = D3D12_FLOAT32_MAX; st[i].ShaderRegister = UINT(i); st[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        D3D12_ROOT_SIGNATURE_DESC rd{ 2, rp, 2, st, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ComPtr<ID3DBlob> sb, se;
        if (FAILED(serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sb, &se)) ||
            FAILED(dev->CreateRootSignature(0, sb->GetBufferPointer(), sb->GetBufferSize(), IID_PPV_ARGS(&blitRoot))))
        { lastError = "blit root signature not made"; return false; }
        return true;
    }

    D3D12_GPU_VIRTUAL_ADDRESS ConstantBuffer(const int (*ci)[4], uint32_t cb, const float (*cf)[4], int constF)
    {
        uint64_t bytes = 272 + 16ull * uint64_t(constF > 0 ? constF : 1);
        Alloc a = Temp(nullptr, Stream::Align(bytes, 256), 256);
        memcpy(a.cpu, ci, 256);
        memcpy(a.cpu + 256, &cb, 4);
        memset(a.cpu + 260, 0, 12);
        memcpy(a.cpu + 272, cf, size_t(16 * (constF > 0 ? constF : 1)));
        return a.va;
    }

    // The texture tables of a draw: views and samplers copied into this frame's ring, or the last
    // draw's tables when nothing changed.
    void BindTextures(ID3D12GraphicsCommandList* l, const TextureSet* t, const sm3::Info& psi, const sm3::Info& vsi)
    {
        uint64_t key = t ? t->key : 0;
        uint8_t types[20];
        for (int i = 0; i < 16; i++) types[i] = psi.samplerType[i];
        for (int i = 0; i < 4; i++) types[16 + i] = vsi.samplerType[i];
        uint64_t typeKey = 0;
        for (int i = 0; i < 20; i++) typeKey = typeKey * 5 + types[i];
        key = key * 0x9E3779B97F4A7C15ull ^ typeKey;
        if (key == texKey && texSlot == frame->slot)
        {
            l->SetGraphicsRootDescriptorTable(3, texSrv); l->SetGraphicsRootDescriptorTable(5, D3D12_GPU_DESCRIPTOR_HANDLE{ texSrv.ptr + UINT64(16) * srvSize });
            l->SetGraphicsRootDescriptorTable(4, texSmp); l->SetGraphicsRootDescriptorTable(6, D3D12_GPU_DESCRIPTOR_HANDLE{ texSmp.ptr + UINT64(16) * smpSize });
            return;
        }
        UINT third = SrvRing / Frame::Frames, sthird = SmpRing / Frame::Frames;
        if (srvCursor + 20 > third * (frame->slot + 1)) srvCursor = third * frame->slot;
        if (smpCursor + 20 > sthird * (frame->slot + 1)) smpCursor = sthird * frame->slot;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = srvHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = srvHeap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(srvCursor) * srvSize; gpu.ptr += UINT64(srvCursor) * srvSize;
        D3D12_CPU_DESCRIPTOR_HANDLE scpu = smpHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE sgpu = smpHeap->GetGPUDescriptorHandleForHeapStart();
        scpu.ptr += SIZE_T(smpCursor) * smpSize; sgpu.ptr += UINT64(smpCursor) * smpSize;
        for (int i = 0; i < 20; i++)
        {
            int want = types[i] >= 2 && types[i] <= 4 ? types[i] : 2;
            D3D12_CPU_DESCRIPTOR_HANDLE src = t && t->srv[i].ptr && t->type[i] == want ? t->srv[i] : nullSrv[want];
            dev->CopyDescriptorsSimple(1, D3D12_CPU_DESCRIPTOR_HANDLE{ cpu.ptr + SIZE_T(i) * srvSize }, src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_SAMPLER_DESC d{};
            if (t && t->srv[i].ptr) d = t->smp[i];
            else
            {
                d.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR; d.AddressU = d.AddressV = d.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
                d.MaxLOD = D3D12_FLOAT32_MAX; d.MaxAnisotropy = 1; d.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
                if (i < 16 && t && (t->depthMask >> i & 1)) { d.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT; d.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL; }
            }
            dev->CreateSampler(&d, D3D12_CPU_DESCRIPTOR_HANDLE{ scpu.ptr + SIZE_T(i) * smpSize });
        }
        srvCursor += 20; smpCursor += 20;
        texKey = key; texSlot = frame->slot; texSrv = gpu; texSmp = sgpu;
        l->SetGraphicsRootDescriptorTable(3, gpu); l->SetGraphicsRootDescriptorTable(5, D3D12_GPU_DESCRIPTOR_HANDLE{ gpu.ptr + UINT64(16) * srvSize });
        l->SetGraphicsRootDescriptorTable(4, sgpu); l->SetGraphicsRootDescriptorTable(6, D3D12_GPU_DESCRIPTOR_HANDLE{ sgpu.ptr + UINT64(16) * smpSize });
    }

    static D3D12_COMPARISON_FUNC Cmp(int f)      // ShaderDepthFunc_t / ShaderStencilFunc_t order
    {
        static const D3D12_COMPARISON_FUNC depth[] = { D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_EQUAL,
            D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_GREATER, D3D12_COMPARISON_FUNC_NOT_EQUAL,
            D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS };
        return depth[f & 7];
    }
    static D3D12_COMPARISON_FUNC StencilCmp(int f)
    {
        static const D3D12_COMPARISON_FUNC st[] = { D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_EQUAL,
            D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_GREATER, D3D12_COMPARISON_FUNC_NOT_EQUAL,
            D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS };
        return st[f & 7];
    }
    static D3D12_STENCIL_OP StencilOp(int o)
    {
        static const D3D12_STENCIL_OP op[] = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_ZERO, D3D12_STENCIL_OP_REPLACE, D3D12_STENCIL_OP_INCR_SAT,
            D3D12_STENCIL_OP_DECR_SAT, D3D12_STENCIL_OP_INVERT, D3D12_STENCIL_OP_INCR, D3D12_STENCIL_OP_DECR };
        return op[o & 7];
    }
    static D3D12_BLEND Blend(int f, bool alpha)
    {
        switch (f)
        {
        case SHADER_BLEND_ZERO: return D3D12_BLEND_ZERO;
        case SHADER_BLEND_ONE: return D3D12_BLEND_ONE;
        case SHADER_BLEND_DST_COLOR: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
        case SHADER_BLEND_ONE_MINUS_DST_COLOR: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
        case SHADER_BLEND_SRC_ALPHA: return D3D12_BLEND_SRC_ALPHA;
        case SHADER_BLEND_ONE_MINUS_SRC_ALPHA: return D3D12_BLEND_INV_SRC_ALPHA;
        case SHADER_BLEND_DST_ALPHA: return D3D12_BLEND_DEST_ALPHA;
        case SHADER_BLEND_ONE_MINUS_DST_ALPHA: return D3D12_BLEND_INV_DEST_ALPHA;
        case SHADER_BLEND_SRC_ALPHA_SATURATE: return D3D12_BLEND_SRC_ALPHA_SAT;
        case SHADER_BLEND_SRC_COLOR: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
        case SHADER_BLEND_ONE_MINUS_SRC_COLOR: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
        default: return D3D12_BLEND_ONE;
        }
    }
    static D3D12_BLEND_OP BlendOp(int o)
    {
        static const D3D12_BLEND_OP op[] = { D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_REV_SUBTRACT, D3D12_BLEND_OP_MIN, D3D12_BLEND_OP_MAX };
        return op[o < 5 ? o : 0];
    }

    ID3D12PipelineState* Pipeline(const std::string& key, const Snapshot& s, const Compiled* vs, const Compiled* ps,
        const D3D12_INPUT_ELEMENT_DESC* il, int nil, D3D12_PRIMITIVE_TOPOLOGY_TYPE tt, bool cullCW, DXGI_FORMAT rtf, DXGI_FORMAT dsf)
    {
        auto it = psos.find(key);
        if (it != psos.end()) return it->second.Get();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root.Get();
        d.VS = { vs->code.data(), vs->code.size() };
        d.PS = { ps->code.data(), ps->code.size() };
        auto& rt = d.BlendState.RenderTarget[0];
        rt.BlendEnable = s.blend ? TRUE : FALSE;
        rt.SrcBlend = Blend(s.src, false); rt.DestBlend = Blend(s.dst, false); rt.BlendOp = BlendOp(s.op);
        if (s.blendSeparate) { rt.SrcBlendAlpha = Blend(s.srcA, true); rt.DestBlendAlpha = Blend(s.dstA, true); rt.BlendOpAlpha = BlendOp(s.opA); }
        else { rt.SrcBlendAlpha = Blend(s.src, true); rt.DestBlendAlpha = Blend(s.dst, true); rt.BlendOpAlpha = BlendOp(s.op); }
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = UINT8((s.colorWrite ? 7 : 0) | (s.alphaWrite ? 8 : 0));
        d.BlendState.AlphaToCoverageEnable = s.alphaToCoverage ? TRUE : FALSE;
        d.SampleMask = ~0u;
        auto& r = d.RasterizerState;
        r.FillMode = s.fill == SHADER_POLYMODE_LINE || s.fill == SHADER_POLYMODE_POINT ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
        // D3D9 culled counter-clockwise triangles (front faces are clockwise); CW mode flips it
        r.CullMode = s.cull ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
        r.FrontCounterClockwise = cullCW ? TRUE : FALSE;
        r.DepthClipEnable = TRUE;
        // polygon offset, from the reference's config defaults: decals -2 slope and 1/-262144,
        // shadow maps 16 slope and 0.00008 (in 24-bit depth units, 2^24 per 1.0)
        if (s.polyOffset == 1) { r.SlopeScaledDepthBias = -2.0f; r.DepthBias = -64; }
        else if (s.polyOffset == 2) { r.SlopeScaledDepthBias = 16.0f; r.DepthBias = 1342; }
        auto& ds = d.DepthStencilState;
        ds.DepthEnable = s.zTest || s.zWrite ? TRUE : FALSE;
        ds.DepthWriteMask = s.zWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc = s.zTest ? Cmp(s.zFunc) : D3D12_COMPARISON_FUNC_ALWAYS;
        ds.StencilEnable = s.stencil ? TRUE : FALSE;
        ds.StencilReadMask = UINT8(s.stencilMask); ds.StencilWriteMask = UINT8(s.stencilWriteMask);
        ds.FrontFace = { StencilOp(s.stencilFail), StencilOp(s.stencilZFail), StencilOp(s.stencilPass), StencilCmp(s.stencilFunc) };
        ds.BackFace = ds.FrontFace;
        d.InputLayout = { il, UINT(nil) };
        d.PrimitiveTopologyType = tt;
        d.NumRenderTargets = rtf != DXGI_FORMAT_UNKNOWN ? 1 : 0;
        d.RTVFormats[0] = rtf;
        d.DSVFormat = dsf;
        if (dsf == DXGI_FORMAT_UNKNOWN) { ds.DepthEnable = FALSE; ds.StencilEnable = FALSE; }
        d.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> p;
        HRESULT hr = dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p));
        if (FAILED(hr))
        {
            char b[96];
            snprintf(b, sizeof b, "pipeline not made (0x%08x)", unsigned(hr));
            lastError = b;
        }
        else psoMade++;
        return (psos[key] = p).Get();
    }
};
}  // namespace sa12
