// Impostors of far static props (gfx_far_impostors, docs/impostors.md), the renderer's part.
//
// A picture is taken by recording a prop's draws a second time, with the bindings they already have, into a tile of an atlas: the
// same viewport at twice the scale, moved so that the prop's rectangle of the screen lands on the tile. No shader constant changes,
// so lighting, fog and tone mapping are the draw's own. The atlas keeps the depth as well: a quad writes the depth the prop had, and
// its coverage is where a depth was written.
//
// The quad stands in the world, in the plane through the prop's centre parallel to the picture's image plane. From the eye the
// picture was taken from every texel is on its own ray whichever way the camera turns; only a moved eye makes an error, which the
// material system bounds (matsys/far_impostors.h). Included by draw.h once DrawBindings is known.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <vector>
#include "../render/far_impostor.h"

namespace sa12
{
// The camera of a scene view as the shaders have it: the projection with the temporal jitter and the depth convention applied.
struct ImpostorCamera
{
    M4 view = M4::Identity(), projection = M4::Identity();
    float width = 0, height = 0;

    void Eye(float (&eye)[3]) const
    {
        const M4& v = view;
        for (int i = 0; i < 3; i++) eye[i] = -(v.m[3][0] * v.m[i][0] + v.m[3][1] * v.m[i][1] + v.m[3][2] * v.m[i][2]);
    }
    // Direct3D 9's pixel centres: the vertex shaders move every position by half a pixel (D9Fixed), so do the quads.
    float HalfPixelX() const { return 1.0f / width; }
    float HalfPixelY() const { return -1.0f / height; }
};

// Where a picture stands in the world, and how its depths read.
struct ImpostorPlane
{
    float corner[3], across[3], down[3];    // the top left corner of its rectangle, and its two sides
    float eye[3];                           // the eye it was taken from
    float distance;                         // the plane's view distance
    float depthOffset, depthScale;          // a depth d is the view distance depthScale / (d + depthOffset)

    static ImpostorPlane Of(const ImpostorCamera& camera, const impostor::Capture& c)
    {
        ImpostorPlane p;
        const M4 &v = camera.view, &proj = camera.projection;
        camera.Eye(p.eye);
        p.distance = c.distance;
        p.depthOffset = proj.m[2][2];
        p.depthScale = proj.m[3][2];
        constexpr float Shift = impostor::TexelShift / float(impostor::TexelsPerPixel);
        const float left = 2.0f * (float(c.left) - Shift) / camera.width - 1.0f - camera.HalfPixelX();
        const float top = 1.0f - 2.0f * (float(c.top) - Shift) / camera.height - camera.HalfPixelY();
        const float x = c.distance * (left + proj.m[2][0]) / proj.m[0][0], y = c.distance * (top + proj.m[2][1]) / proj.m[1][1];
        const float sideX = c.distance * 2.0f * float(c.width) / (camera.width * proj.m[0][0]);
        const float sideY = -c.distance * 2.0f * float(c.height) / (camera.height * proj.m[1][1]);
        for (int i = 0; i < 3; i++)     // the rows of the view's rotation hold the world axes in view space
        {
            p.corner[i] = p.eye[i] + x * v.m[i][0] + y * v.m[i][1] - c.distance * v.m[i][2];
            p.across[i] = sideX * v.m[i][0];
            p.down[i] = sideY * v.m[i][1];
        }
        return p;
    }
};

// The props' draws to be recorded again into the atlas, as one thread's draws left them (a parallel run's worker its own).
class ImpostorShots
{
public:
    struct Shot
    {
        DrawBindings bindings;                  // as drawn, with the pipeline for the atlas
        bool srgb;                              // drawn through the target's sRGB view
        float scaleX, scaleY;                   // of the small scene the bindings are for (render_scale.h); 1 at full size
        uint32_t firstPrim, primCount;
    };
    struct Picture
    {
        impostor::Capture capture;
        ImpostorPlane plane{};
        float toneScale = 1.0f;
        bool whole = false;                     // every draw of the prop could be taken
        bool alphaWritten = false;
        uint32_t firstShot = 0, shotCount = 0;
    };

    bool Open() const { return open; }
    void Begin(const impostor::Capture& capture)
    {
        open = true;
        passes = 0;
        Picture p;
        p.capture = capture;
        p.firstShot = uint32_t(shots.size());
        pictures.push_back(p);
    }
    // A pass of the prop starts drawing; one that does not reach Take leaves the picture incomplete.
    void ExpectPass() { passes++; }
    void Take(const DrawBindings& b, ID3D12PipelineState* pso, bool srgb, float scaleX, float scaleY, bool alphaWrite, const CPrimList* lists, int n)
    {
        Picture& p = pictures.back();
        p.alphaWritten = p.alphaWritten || alphaWrite;
        shots.push_back({ b, srgb, scaleX, scaleY, uint32_t(prims.size()), uint32_t(n) });
        shots.back().bindings.pso = pso;
        prims.insert(prims.end(), lists, lists + n);
        p.shotCount++;
    }
    // `meshDraws`: the meshes the prop was drawn with, each at least one pass.
    void End(const ImpostorCamera& camera, float toneScale, uint32_t meshDraws)
    {
        if (!open) return;
        open = false;
        Picture& p = pictures.back();
        p.whole = p.shotCount > 0 && p.shotCount == passes && passes >= meshDraws;
        p.plane = ImpostorPlane::Of(camera, p.capture);
        p.toneScale = toneScale;
    }
    // A kept run's pictures join the render thread's.
    void MoveInto(ImpostorShots& home)
    {
        const uint32_t shotBase = uint32_t(home.shots.size()), primBase = uint32_t(home.prims.size());
        for (Picture p : pictures) { p.firstShot += shotBase; home.pictures.push_back(p); }
        for (Shot s : shots) { s.firstPrim += primBase; home.shots.push_back(s); }
        home.prims.insert(home.prims.end(), prims.begin(), prims.end());
        Clear();
    }
    void Clear() { open = false; pictures.clear(); shots.clear(); prims.clear(); }

    std::vector<Picture> pictures;
    std::vector<Shot> shots;
    std::vector<CPrimList> prims;

private:
    bool open = false;
    uint32_t passes = 0;
};

class ImpostorAtlas
{
public:
    std::string error;                          // why there are no impostors; empty while there may be
    uint64_t taken = 0, failed = 0, drawn = 0, batches = 0;

    // Once a frame on the render thread while impostors are wanted: the atlas, the shaders and the pipelines for targets of
    // `samples` samples, made by a worker. `wait` (the offline tests): waits for it.
    void Prepare(Frame& f, UINT samples, bool wait)
    {
        if (made || !error.empty()) return;
        if (!making.valid())
            making = std::async(std::launch::async, [dev = ComPtr<ID3D12Device>(f.dev), format = f.DepthFormat(), samples] { return Make(dev.Get(), format, samples); });
        if (!wait && making.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        std::unique_ptr<Objects> result = making.get();
        if (!result->error.empty()) { error = result->error; return; }
        made = std::move(result);
        if (entries.empty())
        {
            entries.resize(impostor::CellCount);
            results = std::vector<std::atomic<uint32_t>>(impostor::CellCount);
        }
        ready.store(true, std::memory_order_release);
    }
    // Any thread: whether pictures can be taken.
    bool Ready() const { return ready.load(std::memory_order_acquire); }

    // With the device: its depth convention, and so the atlas's format, never changes while it lives.
    void Release()
    {
        ready.store(false, std::memory_order_release);
        if (making.valid()) making.wait();
        making = {};
        made.reset(); replaced.clear(); error.clear();
        for (auto& r : results) r.store(0, std::memory_order_release);
    }

    // Any thread, once Ready() was true: impostor::Picture's stamp of the last picture that went into the tile (FailedBit: it did not).
    uint32_t Result(uint32_t tile) const { return results[tile].load(std::memory_order_acquire); }
    void Fail(const ImpostorShots& shots)
    {
        for (const ImpostorShots::Picture& p : shots.pictures) SetFailed(p.capture);
    }
    void SetFailed(const impostor::Capture& c) { if (results.empty()) return; failed++; results[c.tile].store(c.stamp | impostor::FailedBit, std::memory_order_release); }

    // ---- taking pictures: the tile's depth cleared (its colour is read only where a depth was written), then the prop's draws
    void BeginPictures(ID3D12GraphicsCommandList* l)
    {
        Transition(l, { { made->colour.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET },
                        { made->depth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE } });
    }
    void EndPictures(ID3D12GraphicsCommandList* l)
    {
        Transition(l, { { made->colour.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE },
                        { made->depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } });
    }
    void ClearTile(ID3D12GraphicsCommandList* l, const impostor::Capture& c)
    {
        const D3D12_RECT r = Rect(c);
        l->ClearDepthStencilView(made->dsv, D3D12_CLEAR_FLAG_DEPTH, FarDepth(), 0, 1, &r);
    }
    // The bindings of a prop's draw turned to its tile. The capture's place is in pixels of the full size, whatever the scene is drawn at.
    void Aim(DrawBindings& b, const ImpostorShots::Shot& shot, const impostor::Capture& c) const
    {
        const bool srgb = shot.srgb;
        b.viewport.TopLeftX /= shot.scaleX; b.viewport.Width /= shot.scaleX;
        b.viewport.TopLeftY /= shot.scaleY; b.viewport.Height /= shot.scaleY;
        constexpr float Scale = float(impostor::TexelsPerPixel);
        const D3D12_RECT r = Rect(c);
        b.setsTargets = true;
        b.targetKey = (made->rtv[0].ptr ^ (made->dsv.ptr << 1)) & ~(1ull << 63) | (srgb ? 1ull << 63 : 0);
        b.rtvCount = 1; b.rtv[0] = made->rtv[srgb]; b.dsv = made->dsv;
        b.viewport.TopLeftX = float(r.left) + impostor::TexelShift + (b.viewport.TopLeftX - float(c.left)) * Scale;
        b.viewport.TopLeftY = float(r.top) + impostor::TexelShift + (b.viewport.TopLeftY - float(c.top)) * Scale;
        b.viewport.Width *= Scale; b.viewport.Height *= Scale;
        b.scissor = r;
    }
    void Store(const ImpostorShots::Picture& p)
    {
        Entry& e = entries[p.capture.tile];
        e.plane = p.plane; e.toneScale = p.toneScale; e.alphaWritten = p.alphaWritten;
        const D3D12_RECT r = Rect(p.capture);
        e.origin[0] = float(r.left); e.origin[1] = float(r.top);
        e.size[0] = float(r.right - r.left); e.size[1] = float(r.bottom - r.top);
        taken++;
        results[p.capture.tile].store(p.capture.stamp, std::memory_order_release);
    }

    // ---- drawing: every picture as an instance of one quad. Binds its own heap, root signature and targets. Returns the draws made.
    UINT Draw(Frame& f, Stream& upload, const Targets& targets, const ImpostorCamera& camera, float toneScale,
              const impostor::Picture* pictures, uint32_t count)
    {
        if (!Ready() || !UseSamples(f.dev.Get(), targets.samples)) return 0;
        auto* l = f.List();
        float eye[3];
        camera.Eye(eye);
        // the ones whose draws wrote no destination alpha leave it alone: a pipeline of their own
        UINT firstOf[2] = {}, countOf[2] = {};
        instances.clear();
        for (int alpha = 0; alpha < 2; alpha++)
        {
            firstOf[alpha] = UINT(instances.size());
            for (uint32_t i = 0; i < count; i++)
            {
                const Entry& e = entries[pictures[i].tile];
                if (e.alphaWritten != (alpha != 0) || Result(pictures[i].tile) != pictures[i].stamp) continue;
                instances.push_back(InstanceOf(e, eye, toneScale));
            }
            countOf[alpha] = UINT(instances.size()) - firstOf[alpha];
        }
        if (instances.empty()) return 0;
        const Alloc table = upload.Take(instances.size() * sizeof(Instance), 256);
        memcpy(table.cpu, instances.data(), instances.size() * sizeof(Instance));

        Constants c;
        M4 turn = camera.view;                  // the positions are relative to the eye
        turn.m[3][0] = turn.m[3][1] = turn.m[3][2] = 0.0f;
        c.viewProjection = Mul(turn, camera.projection);
        c.halfPixel[0] = camera.HalfPixelX(); c.halfPixel[1] = camera.HalfPixelY();
        c.farDepth = FarDepth();
        ID3D12DescriptorHeap* heap = made->srvHeap.Get();
        l->SetDescriptorHeaps(1, &heap);
        l->SetGraphicsRootSignature(made->root.Get());
        l->SetGraphicsRoot32BitConstants(RootConstants, sizeof c / 4, &c, 0);
        l->SetGraphicsRootDescriptorTable(RootAtlas, heap->GetGPUDescriptorHandleForHeapStart());
        l->OMSetRenderTargets(1, &targets.rtvSrgb, FALSE, &targets.dsv);
        const D3D12_VIEWPORT vp{ 0, 0, camera.width * targets.scaleX, camera.height * targets.scaleY, 0, 1 };
        const D3D12_RECT sc{ 0, 0, LONG(ceilf(vp.Width)), LONG(ceilf(vp.Height)) };
        l->RSSetViewports(1, &vp); l->RSSetScissorRects(1, &sc);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        UINT draws = 0;
        for (int alpha = 0; alpha < 2; alpha++)
        {
            if (!countOf[alpha]) continue;
            l->SetPipelineState(made->pso[alpha].Get());
            l->SetGraphicsRootShaderResourceView(RootInstances, table.va + firstOf[alpha] * sizeof(Instance));
            l->DrawInstanced(4, countOf[alpha], 0, 0);
            draws++;
        }
        drawn += instances.size();
        batches++;
        return draws;
    }

private:
    enum : UINT { RootConstants, RootInstances, RootAtlas, RootCount };
    static constexpr DXGI_FORMAT ColourFormat = DXGI_FORMAT_B8G8R8A8_UNORM, ColourSrgb = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;

    // As the shaders read them.
    struct Constants { M4 viewProjection; float halfPixel[2]; float farDepth; float unused = 0; };
    struct Instance
    {
        float corner[3], distance;
        float across[3], tone;
        float down[3], depthOffset;
        float eye[3], depthScale;
        float origin[2], size[2];
    };
    static_assert(sizeof(Instance) == 80, "the shaders read this layout");

    struct Entry
    {
        ImpostorPlane plane{};
        float toneScale = 1.0f, origin[2] = {}, size[2] = {};
        bool alphaWritten = false;
    };
    struct Objects
    {
        std::string error;
        DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;
        UINT samples = 1;                       // of the targets the pipelines draw to
        ComPtr<ID3D12Resource> colour, depth;   // pixel shader resources between captures
        ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap, srvHeap;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv[2]{}, dsv{};    // rtv[1]: the sRGB view
        ComPtr<ID3D12RootSignature> root;
        ComPtr<ID3DBlob> vs;
        ComPtr<ID3D12PipelineState> pso[2];     // [1] writes alpha too
    };

    std::unique_ptr<Objects> made;
    std::future<std::unique_ptr<Objects>> making;
    std::atomic<bool> ready{ false };
    std::vector<ComPtr<ID3D12PipelineState>> replaced;  // for another sample count: frames in flight may use them
    std::vector<Entry> entries;                         // by tile, made with the first atlas
    std::vector<std::atomic<uint32_t>> results;
    std::vector<Instance> instances;

    float FarDepth() const { return IsReversedDepth(made->depthFormat) ? ReversedFarDepth : StockFarDepth; }
    static D3D12_RECT Rect(const impostor::Capture& c)
    {
        const LONG x = LONG(c.tile % impostor::AtlasCells) * impostor::CellTexels, y = LONG(c.tile / impostor::AtlasCells) * impostor::CellTexels;
        return { x, y, x + c.width * impostor::TexelsPerPixel, y + c.height * impostor::TexelsPerPixel };
    }
    static Instance InstanceOf(const Entry& e, const float (&eye)[3], float toneScale)
    {
        Instance i;
        const ImpostorPlane& p = e.plane;
        for (int k = 0; k < 3; k++)
        {
            i.corner[k] = p.corner[k] - eye[k];
            i.across[k] = p.across[k];
            i.down[k] = p.down[k];
            i.eye[k] = p.eye[k] - eye[k];
        }
        i.distance = p.distance; i.depthOffset = p.depthOffset; i.depthScale = p.depthScale;
        i.tone = e.toneScale > 0.0f ? toneScale / e.toneScale : 1.0f;
        memcpy(i.origin, e.origin, sizeof i.origin);
        memcpy(i.size, e.size, sizeof i.size);
        return i;
    }
    // The pipelines follow the scene's sample count; a change is a new anti-aliasing method, so rare enough to make them here.
    bool UseSamples(ID3D12Device* dev, UINT samples)
    {
        if (made->samples == samples) return true;
        for (auto& p : made->pso) replaced.push_back(std::move(p));
        made->samples = samples;
        if (MakePipelines(dev, *made)) return true;
        error = made->error;
        ready.store(false, std::memory_order_release);
        return false;
    }

    static bool CompileStage(Objects& o, const char* entry, const char* target, ComPtr<ID3DBlob>& out)
    {
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
        if (!compile) { o.error = "impostors: no shader compiler"; return false; }
        const std::string samples = std::to_string(o.samples);
        const D3D_SHADER_MACRO defines[] = { { "SAMPLES", samples.c_str() }, {} };
        const char* source = ShaderSource();
        ComPtr<ID3DBlob> errors;
        if (SUCCEEDED(compile(source, strlen(source), "impostors", defines, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &errors))) return true;
        o.error = std::string("impostors: ") + entry + ": " + (errors ? static_cast<const char*>(errors->GetBufferPointer()) : "not compiled");
        return false;
    }

    static bool MakePipelines(ID3D12Device* dev, Objects& o)
    {
        ComPtr<ID3DBlob> ps;
        if (!CompileStage(o, "ps", "ps_5_0", ps)) return false;
        const bool reversed = IsReversedDepth(o.depthFormat);
        for (int alpha = 0; alpha < 2; alpha++)
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = o.root.Get();
            pd.VS = { o.vs->GetBufferPointer(), o.vs->GetBufferSize() };
            pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
            pd.BlendState.RenderTarget[0].RenderTargetWriteMask = alpha ? D3D12_COLOR_WRITE_ENABLE_ALL
                : D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
            pd.SampleMask = ~0u;
            pd.RasterizerState = { D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE };
            pd.RasterizerState.DepthClipEnable = TRUE;
            pd.DepthStencilState.DepthEnable = TRUE;
            pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            pd.DepthStencilState.DepthFunc = reversed ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_LESS_EQUAL;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1; pd.RTVFormats[0] = ColourSrgb; pd.DSVFormat = o.depthFormat;
            pd.SampleDesc.Count = o.samples;
            if (FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&o.pso[alpha])))) { o.error = "impostors: pipeline not made"; return false; }
        }
        return true;
    }

    static std::unique_ptr<Objects> Make(ID3D12Device* dev, DXGI_FORMAT depthFormat, UINT samples)
    {
        auto o = std::make_unique<Objects>();
        o->depthFormat = depthFormat;
        o->samples = samples;
        if (MakeShaders(dev, *o) && MakeTextures(dev, *o)) MakePipelines(dev, *o);
        return o;
    }

    static bool MakeShaders(ID3D12Device* dev, Objects& o)
    {
        if (!CompileStage(o, "vs", "vs_5_0", o.vs)) return false;
        HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
        auto serialize = d3d12 ? reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;

        D3D12_DESCRIPTOR_RANGE atlas{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 };
        D3D12_ROOT_PARAMETER rp[RootCount]{};
        rp[RootConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[RootConstants].Constants = { 0, 0, sizeof(Constants) / 4 };
        rp[RootInstances].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        rp[RootInstances].Descriptor.ShaderRegister = 2;
        rp[RootAtlas].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[RootAtlas].DescriptorTable = { 1, &atlas };
        rp[RootAtlas].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        const D3D12_ROOT_SIGNATURE_DESC rd{ RootCount, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ComPtr<ID3DBlob> blob, errors;
        if (serialize && SUCCEEDED(serialize(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) &&
            SUCCEEDED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&o.root))))
            return true;
        o.error = "impostors: root signature not made";
        return false;
    }

    static bool MakeTextures(ID3D12Device* dev, Objects& o)
    {
        const bool reversed = IsReversedDepth(o.depthFormat);
        const D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, impostor::AtlasTexels, impostor::AtlasTexels, 1, 1, DXGI_FORMAT_B8G8R8A8_TYPELESS, { 1, 0 },
                                D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
        D3D12_CLEAR_VALUE cleared{};
        cleared.Format = o.depthFormat;
        cleared.DepthStencil.Depth = reversed ? ReversedFarDepth : StockFarDepth;
        o.error = "impostors: atlas not made";
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&o.colour)))) return false;
        rd.Format = reversed ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cleared, IID_PPV_ARGS(&o.depth)))) return false;

        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&o.rtvHeap)))) return false;
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&o.dsvHeap)))) return false;
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&o.srvHeap)))) return false;
        for (int srgb = 0; srgb < 2; srgb++)
        {
            o.rtv[srgb] = o.rtvHeap->GetCPUDescriptorHandleForHeapStart();
            o.rtv[srgb].ptr += SIZE_T(srgb) * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            D3D12_RENDER_TARGET_VIEW_DESC view{};
            view.Format = srgb ? ColourSrgb : ColourFormat; view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            dev->CreateRenderTargetView(o.colour.Get(), &view, o.rtv[srgb]);
        }
        o.dsv = o.dsvHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = o.depthFormat; dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dev->CreateDepthStencilView(o.depth.Get(), &dv, o.dsv);
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sv.Texture2D.MipLevels = 1;
        sv.Format = ColourSrgb;
        D3D12_CPU_DESCRIPTOR_HANDLE at = o.srvHeap->GetCPUDescriptorHandleForHeapStart();
        dev->CreateShaderResourceView(o.colour.Get(), &sv, at);
        at.ptr += dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        sv.Format = DepthReadFormat(o.depthFormat);
        dev->CreateShaderResourceView(o.depth.Get(), &sv, at);
        o.error.clear();
        return true;
    }

    static const char* ShaderSource()
    {
        return R"hlsl(
struct Instance
{
    float3 corner; float distance;
    float3 across; float tone;
    float3 down; float depthOffset;
    float3 eye; float depthScale;
    float2 origin, size;
};
cbuffer View : register(b0)
{
    row_major float4x4 viewProjection;      // of positions relative to the eye
    float2 halfPixel;
    float farDepth;
};
Texture2D<float4> colours : register(t0);
Texture2D<float> depths : register(t1);
StructuredBuffer<Instance> instances : register(t2);

struct Corner
{
    float4 position : SV_Position;
    float3 at : AT;                         // on the picture's plane
    float2 texel : TEXEL;
    nointerpolation uint instance : INSTANCE;
};

Corner vs(uint id : SV_VertexID, uint number : SV_InstanceID)
{
    Instance i = instances[number];
    float2 c = float2(id & 1, id >> 1);
    Corner o;
    o.at = i.corner + c.x * i.across + c.y * i.down;
    o.position = mul(float4(o.at, 1), viewProjection);
    o.position.xy += halfPixel * o.position.w;
    o.texel = i.origin + c * i.size;
    o.instance = number;
    return o;
}

// How much of the prop's outline covers a point: the four texels around it, blended.
float Coverage(float2 at, Instance i)
{
    float2 corner = floor(at - 0.5), blend = at - 0.5 - corner;
    float covered = 0;
    for (uint k = 0; k < 4; k++)
    {
        float2 o = float2(k & 1, k >> 1), p = corner + o, near = lerp(1 - blend, blend, o);
        if (all(p >= i.origin) && all(p < i.origin + i.size) && depths.Load(int3(p, 0)) != farDepth) covered += near.x * near.y;
    }
    return covered;
}

float4 ps(Corner v
#if SAMPLES > 1
    , out uint samples : SV_Coverage
#endif
    , out float depth : SV_Depth) : SV_Target
{
    Instance i = instances[v.instance];
#if SAMPLES > 1
    samples = 0;
    for (uint s = 0; s < SAMPLES; s++)
        if (Coverage(EvaluateAttributeAtSample(v.texel, s), i) >= 0.5) samples |= 1u << s;
    if (!samples) discard;
#else
    if (Coverage(v.texel, i) < 0.5) discard;
#endif
    // The colour is that of the pixel's whole footprint, two texels wide: the picture's textures are a mip level finer than the screen's.
    float4 colour = 0;
    float distance = 0, weights = 0;
    float2 first = floor(v.texel - 0.5) - 1;
    for (uint k = 0; k < 16; k++)
    {
        float2 p = first + float2(k & 3, k >> 2);
        if (any(p < i.origin) || any(p >= i.origin + i.size)) continue;
        float d = depths.Load(int3(p, 0));
        if (d == farDepth) continue;
        float2 near = saturate(1 - 0.5 * abs(v.texel - 0.5 - p));
        float w = near.x * near.y;
        weights += w;
        colour += w * colours.Load(int3(p, 0));
        distance += w * i.depthScale / (d + i.depthOffset);
    }
    // where the prop's surface was, along the ray the picture saw it on
    float3 surface = i.eye + (v.at - i.eye) * (distance / (weights * i.distance));
    float4 clipSpace = mul(float4(surface, 1), viewProjection);
    depth = clipSpace.z / clipSpace.w;
    colour /= weights;
    return float4(saturate(colour.rgb * i.tone), colour.a);
}
)hlsl";
    }
};
}  // namespace sa12
