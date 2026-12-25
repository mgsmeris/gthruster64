// Textures of the D3D12 shader API: Source image formats on DXGI formats, texture resources with
// shader, render target and depth views, uploads through the frame's upload memory, sampler
// state and the per-draw texture tables. Included by shaderapi12.cpp after draw.h.
#pragma once
#include <d3d12.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "depth.h"
#include "sa12_import.h"
#include "parallel.h"

namespace sa12
{
// ---------------------------------------------------------------- formats

struct DxFormat
{
    DXGI_FORMAT res = DXGI_FORMAT_UNKNOWN;    // the resource (typeless where sRGB views exist)
    DXGI_FORMAT srv = DXGI_FORMAT_UNKNOWN, srgb = DXGI_FORMAT_UNKNOWN, rtv = DXGI_FORMAT_UNKNOWN, dsv = DXGI_FORMAT_UNKNOWN;
    UINT swizzle = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    uint8_t block = 1;                        // 4 for block-compressed formats
    uint8_t bytes = 4;                        // per pixel, or per block
};

inline DxFormat FormatOf(ImageFormat f)
{
    DxFormat d;
    auto set = [&](DXGI_FORMAT res, DXGI_FORMAT srv, DXGI_FORMAT srgb, DXGI_FORMAT rtv, uint8_t bytes, uint8_t block = 1)
    {
        d.res = res; d.srv = srv; d.srgb = srgb; d.rtv = rtv; d.bytes = bytes; d.block = block;
    };
    switch (f)
    {
    case IMAGE_FORMAT_RGBA8888: set(DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM, 4); break;
    case IMAGE_FORMAT_BGRA8888: set(DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM, 4); break;
    case IMAGE_FORMAT_BGRX8888: set(DXGI_FORMAT_B8G8R8X8_TYPELESS, DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB, DXGI_FORMAT_UNKNOWN, 4); break;
    case IMAGE_FORMAT_DXT1: case IMAGE_FORMAT_DXT1_ONEBITALPHA:
        set(DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB, DXGI_FORMAT_UNKNOWN, 8, 4); break;
    case IMAGE_FORMAT_DXT3: set(DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM_SRGB, DXGI_FORMAT_UNKNOWN, 16, 4); break;
    case IMAGE_FORMAT_DXT5: set(DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM_SRGB, DXGI_FORMAT_UNKNOWN, 16, 4); break;
    case IMAGE_FORMAT_ATI2N: // reads (second block, first block, 1, 1)
        set(DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 16, 4);
        d.swizzle = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, 0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1); break;
    case IMAGE_FORMAT_ATI1N: set(DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 8, 4); break;   // reads (r, 0, 0, 1): BC4's own mapping
    case IMAGE_FORMAT_I8:    // D3D9 L8 reads (l, l, l, 1)
        set(DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R8_UNORM, 1);
        d.swizzle = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 0, 0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1); break;
    case IMAGE_FORMAT_IA88:  // A8L8 reads (l, l, l, a)
        set(DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 2);
        d.swizzle = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 0, 0, 1); break;
    case IMAGE_FORMAT_A8: set(DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_A8_UNORM, 1); break;
    case IMAGE_FORMAT_BGR565: set(DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 2); break;
    case IMAGE_FORMAT_BGRA5551: set(DXGI_FORMAT_B5G5R5A1_UNORM, DXGI_FORMAT_B5G5R5A1_UNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 2); break;
    case IMAGE_FORMAT_UV88: set(DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 2);   // reads (u, v, 1, 1)
        d.swizzle = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1); break;
    case IMAGE_FORMAT_UVWQ8888: set(DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 4); break;
    case IMAGE_FORMAT_RGBA16161616F: set(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R16G16B16A16_FLOAT, 8); break;
    case IMAGE_FORMAT_RGBA16161616: set(DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R16G16B16A16_UNORM, 8); break;
    case IMAGE_FORMAT_R32F: set(DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R32_FLOAT, 4);   // reads (r, 1, 1, 1)
        d.swizzle = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1); break;
    case IMAGE_FORMAT_RGBA32323232F: set(DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R32G32B32A32_FLOAT, 16); break;
    case IMAGE_FORMAT_NV_DST16: case IMAGE_FORMAT_ATI_DST16:
        set(DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 2); d.dsv = DXGI_FORMAT_D16_UNORM; break;
    case IMAGE_FORMAT_NV_DST24: case IMAGE_FORMAT_ATI_DST24: case IMAGE_FORMAT_NV_INTZ: case IMAGE_FORMAT_NV_RAWZ:
        set(DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, 4); d.dsv = DXGI_FORMAT_D24_UNORM_S8_UINT; break;
    default: break;
    }
    return d;
}

// The format a texture of format f is stored in (GetNearestSupportedFormat); the game converts
// its data to it through IShaderUtil::ConvertImageFormat.
inline ImageFormat NearestFormat(ImageFormat f, bool renderTarget)
{
    if (renderTarget)
    {
        switch (f)
        {
        case IMAGE_FORMAT_RGBA8888: case IMAGE_FORMAT_BGRA8888: case IMAGE_FORMAT_RGBA16161616F: case IMAGE_FORMAT_RGBA16161616:
        case IMAGE_FORMAT_R32F: case IMAGE_FORMAT_RGBA32323232F: case IMAGE_FORMAT_NV_NULL: case IMAGE_FORMAT_A8: case IMAGE_FORMAT_I8:
        case IMAGE_FORMAT_NV_DST16: case IMAGE_FORMAT_NV_DST24: case IMAGE_FORMAT_ATI_DST16: case IMAGE_FORMAT_ATI_DST24: case IMAGE_FORMAT_NV_INTZ: case IMAGE_FORMAT_NV_RAWZ:
            return f;
        case IMAGE_FORMAT_RGB323232F: return IMAGE_FORMAT_RGBA32323232F;
        default: return IMAGE_FORMAT_BGRA8888;
        }
    }
    switch (f)
    {
    case IMAGE_FORMAT_ABGR8888: case IMAGE_FORMAT_ARGB8888: case IMAGE_FORMAT_P8: return IMAGE_FORMAT_RGBA8888;
    case IMAGE_FORMAT_RGB888: case IMAGE_FORMAT_BGR888: case IMAGE_FORMAT_RGB888_BLUESCREEN: case IMAGE_FORMAT_BGR888_BLUESCREEN:
    case IMAGE_FORMAT_RGB565: case IMAGE_FORMAT_BGRX5551: return IMAGE_FORMAT_BGRX8888;
    case IMAGE_FORMAT_BGRA4444: return IMAGE_FORMAT_BGRA8888;
    // Direct3D 9 decodes these on an sRGB read and DXGI has no sRGB format for them: read as they
    // are, a greyscale base texture came out far too bright (128 as 128 instead of 55)
    case IMAGE_FORMAT_I8: case IMAGE_FORMAT_BGR565: return IMAGE_FORMAT_BGRX8888;
    case IMAGE_FORMAT_IA88: case IMAGE_FORMAT_BGRA5551: return IMAGE_FORMAT_BGRA8888;
    case IMAGE_FORMAT_UVLX8888: return IMAGE_FORMAT_UVWQ8888;
    case IMAGE_FORMAT_RGB323232F: return IMAGE_FORMAT_RGBA32323232F;
    default: return FormatOf(f).res != DXGI_FORMAT_UNKNOWN || f == IMAGE_FORMAT_NV_NULL ? f : IMAGE_FORMAT_RGBA8888;
    }
}

// ---------------------------------------------------------------- textures

struct SamplerState
{
    // the reference's defaults (shaderapidx8.cpp, CreateD3DTexture): clamp, linear; a mip filter
    // only for textures with mips that are not render targets (set in Textures::Create)
    uint8_t minFilter = SHADER_TEXFILTERMODE_LINEAR, magFilter = SHADER_TEXFILTERMODE_LINEAR;
    uint8_t wrap[3] = { SHADER_TEXWRAPMODE_CLAMP, SHADER_TEXWRAPMODE_CLAMP, SHADER_TEXWRAPMODE_CLAMP };
    uint8_t border = 0;     // GMod's SetSamplerBorderAddressing colour choice
};

// A picture of the scene while it is drawn small (render_scale.h), at that size: what a copy of the whole back buffer into a
// render target of its size left there. Draws of the small scene read it in the texture's place, pixel for pixel; before
// anything else uses the texture, the picture is upscaled into it (Textures::To, FillFromScenePicture).
struct ScenePicture
{
    ComPtr<ID3D12Resource> res;              // read by draws, but during the copy
    UINT srv = ~0u;                          // linear, + 1: sRGB
    UINT width = 0, height = 0;
    bool current = false;                    // the texture's content is here
};

struct Texture
{
    ComPtr<ID3D12Resource> res;
    uint64_t size = 0;                       // of its memory
    // in a shared heap (heaps.h), whose memory held something else: levels and faces not written yet,
    // by Sub(), and their number. They are set to zero before anything reads the texture.
    Place place;
    std::vector<bool> blank;
    UINT blanks = 0;
    ImageFormat format = IMAGE_FORMAT_UNKNOWN;
    DxFormat dx;
    int width = 0, height = 0, depth = 1, mips = 1, faces = 1, flags = 0;
    bool cube = false, volume = false, renderTarget = false, depthTarget = false, nullTarget = false;
    bool imported = false;                   // the resource is the texture library's: kept in COMMON, never transitioned here
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    UINT srv = ~0u, rtv = ~0u, dsv = ~0u;     // descriptors (srv and rtv: linear, + 1: sRGB)
    SamplerState sampler;
    uint32_t version = 0;                    // bumps when views or sampler state change
    // the sampler descriptor last used for this texture, and what it was made from (draw path)
    uint64_t smpKey = ~0ull;
    bool readPending = false;               // in Textures::written: left in a state draws cannot read it in
    D3D12_GPU_DESCRIPTOR_HANDLE smpGpu{};
    // TexLock gives the caller the level's current pixels, as Direct3D 9 does: the material system
    // locks whole lightmap pages and writes only the surfaces that changed (CMatLightmaps::
    // LockLightmap). kept: a copy of each level and face that was ever locked, by Sub().
    std::vector<std::vector<uint8_t>> kept;
    bool uploaded = false;                   // pixels were uploaded, so a first lock has to read them back
    int lockLevel = -1, lockFace = 0, lockX = 0, lockY = 0, lockW = 0, lockH = 0;
    std::string name;
    std::unique_ptr<ScenePicture> scenePicture;
    bool HoldsScenePicture() const { return scenePicture && scenePicture->current; }

    UINT Sub(int mip, int face) const { return UINT(mip + face * mips); }
    // shadow depth formats are sampled with a comparison; INTZ, RAWZ and the ATI formats return
    // raw depth with point filtering (shaderapidx8.cpp, the depth texture sampler defaults)
    bool ShadowCompare() const { return depthTarget && (format == IMAGE_FORMAT_NV_DST16 || format == IMAGE_FORMAT_NV_DST24); }
    void MipSize(int mip, int& w, int& h, int& d) const
    {
        w = (std::max)(width >> mip, 1); h = (std::max)(height >> mip, 1); d = volume ? (std::max)(depth >> mip, 1) : 1;
    }
};

// Descriptor slots in a CPU-only heap, or in a region of a shader-visible heap (texture views,
// which draws point at directly). Slots are reused when freed; with a fence, once the GPU is past it.
class DescriptorPool
{
public:
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT size = 0, base = 0;
    bool Init(ID3D12Device* dev, D3D12_DESCRIPTOR_HEAP_TYPE t, UINT n)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{ t, n, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return false;
        size = dev->GetDescriptorHandleIncrementSize(t);
        base = 0; capacity = n; next = 0; freed.clear(); freed2.clear(); pending.clear();
        return true;
    }
    bool InitShared(ID3D12DescriptorHeap* h, UINT increment, UINT first, UINT n)
    {
        if (!h) return false;
        heap = h; size = increment; base = first;
        capacity = n; next = 0; freed.clear(); freed2.clear(); pending.clear();
        return true;
    }
    // Slots given back with a fence become free once the GPU completed it.
    void Collect(uint64_t completed)
    {
        while (!pending.empty() && pending.front().fence <= completed)
        {
            (pending.front().count == 2 ? freed2 : freed).push_back(pending.front().i);
            pending.pop_front();
        }
    }
    void Give(UINT i, UINT count, uint64_t fence) { if (i != ~0u) pending.push_back({ i, count, fence }); }
    D3D12_GPU_DESCRIPTOR_HANDLE GpuAt(UINT i) const
    {
        D3D12_GPU_DESCRIPTOR_HANDLE h = heap->GetGPUDescriptorHandleForHeapStart(); h.ptr += UINT64(base + i) * size; return h;
    }
    UINT Take(UINT count = 1)
    {
        if (count == 1 && !freed.empty()) { UINT i = freed.back(); freed.pop_back(); return i; }
        if (count == 2 && !freed2.empty()) { UINT i = freed2.back(); freed2.pop_back(); return i; }
        if (next + count > capacity) return ~0u;
        UINT i = next; next += count; return i;
    }
    void Give(UINT i, UINT count = 1) { if (i == ~0u) return; (count == 2 ? freed2 : freed).push_back(i); }
    D3D12_CPU_DESCRIPTOR_HANDLE At(UINT i) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(base + i) * size; return h;
    }
private:
    struct Pending { UINT i, count; uint64_t fence; };
    UINT capacity = 0, next = 0;
    std::vector<UINT> freed, freed2;
    std::deque<Pending> pending;
};

class Textures
{
public:
    Renderer* r = nullptr;
    ID3D12Device* dev = nullptr;
    DescriptorPool srvs, rtvs, dsvs;
    std::vector<std::unique_ptr<Texture>> list;    // handle = index + 1
    std::vector<size_t> freeSlots;
    uint64_t bytes = 0, uploads = 0, uploadedBytes = 0, readBacks = 0;
    uint64_t transitions = 0;       // bumps on every texture state change, creation and deletion
    // Textures last put in a state no draw reads them in (render target, depth write, copy): a parallel run makes them readable
    // first (MakeReadable), since its workers cannot record transitions.
    std::vector<Texture*> written;

    bool Init(Renderer& rr)
    {
        r = &rr; dev = rr.dev;
        return srvs.InitShared(rr.srvHeap.Get(), rr.srvSize, Renderer::SrvPool, Renderer::SrvPoolSize) && rtvs.Init(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4096)
            && dsvs.Init(dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1024);
    }
    void Destroy() { list.clear(); freeSlots.clear(); bytes = 0; dev = nullptr; }

    Texture* Get(ShaderAPITextureHandle_t h) const
    {
        size_t i = size_t(h) - 1;
        return h > 0 && i < list.size() ? list[i].get() : nullptr;
    }

    ShaderAPITextureHandle_t Create(int w, int h, int d, ImageFormat fmt, int mips, int flags, const char* name)
    {
        if (InRun() && RunHazard("a texture made")) return 0;
        auto t = std::make_unique<Texture>();
        t->cube = (flags & TEXTURE_CREATE_CUBEMAP) != 0;
        t->volume = d > 1;
        t->renderTarget = (flags & TEXTURE_CREATE_RENDERTARGET) != 0;
        t->format = NearestFormat(fmt, t->renderTarget);
        t->dx = FormatOf(t->format);
        // depth formats made as render targets are depth-stencil surfaces, as the reference makes
        // them (texturedx8.cpp: NV_DST*, INTZ, RAWZ, ATI_DST* become D3DUSAGE_DEPTHSTENCIL)
        t->depthTarget = (flags & TEXTURE_CREATE_DEPTHBUFFER) != 0 || (t->renderTarget && t->dx.dsv != DXGI_FORMAT_UNKNOWN);
        t->width = (std::max)(w, 1); t->height = (std::max)(h, 1); t->depth = (std::max)(d, 1);
        t->faces = t->cube ? 6 : 1;
        int maxMips = 1;
        for (int s = (std::max)((std::max)(t->width, t->height), t->depth); s > 1; s >>= 1) maxMips++;
        t->mips = mips <= 0 ? maxMips : (std::min)(mips, maxMips);
        if (t->renderTarget) t->mips = 1;                 // the reference makes render targets with one level
        if (t->mips > 1) t->sampler.minFilter = SHADER_TEXFILTERMODE_LINEAR_MIPMAP_LINEAR;
        t->flags = flags;
        t->name = name ? name : "";
        if (t->format == IMAGE_FORMAT_NV_NULL) t->nullTarget = true;
        else if (!Make(*t)) return 0;
        return Insert(std::move(t));
    }
    ShaderAPITextureHandle_t CreateDepth(ImageFormat fmt, int w, int h, const char* name, bool sampled)
    {
        if (InRun() && RunHazard("a depth texture made")) return 0;
        auto t = std::make_unique<Texture>();
        t->depthTarget = true;
        t->format = sampled && FormatOf(fmt).dsv != DXGI_FORMAT_UNKNOWN ? fmt : IMAGE_FORMAT_NV_DST24;
        t->dx = FormatOf(t->format);
        t->width = (std::max)(w, 1); t->height = (std::max)(h, 1);
        t->name = name ? name : "";
        if (!Make(*t)) return 0;
        return Insert(std::move(t));
    }
    void Delete(ShaderAPITextureHandle_t h)
    {
        if (InRun() && RunHazard("a texture deleted")) return;
        Texture* t = Get(h);
        if (!t) return;
        if (t->readPending) written.erase(std::find(written.begin(), written.end(), t));
        bytes -= t->size;
        if (t->scenePicture) ReleaseScenePicture(*t);
        r->retire.Add(std::move(t->res), r->frame->Pending(), t->place);
        srvs.Give(t->srv, 2, r->frame->Pending()); rtvs.Give(t->rtv, 2); dsvs.Give(t->dsv);
        list[size_t(h) - 1].reset();
        freeSlots.push_back(size_t(h) - 1);
        transitions++;
    }

    static bool bw1(const Texture& t) { return t.dx.block == 1; }

    // The pixels of one level and face, tightly packed, read back from the GPU (waits for it).
    bool Read(Texture& t, int mip, int face, std::vector<uint8_t>& out)
    {
        int w, h, d; t.MipSize(mip, w, h, d);
        const size_t row = size_t(w) * t.dx.bytes;
        UINT pitch = UINT(Stream::Align(row, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
        ComPtr<ID3D12Resource> rb = r->Readback(uint64_t(pitch) * h);
        if (!rb) return false;
        // once per level and face; the reference's lightmap pages are locked before anything is uploaded
        if (readBacks++ < 10 && r->log) r->log("shaderapi12: texture %s (%dx%d, format %d) read back for its first lock", t.name.c_str(), t.width, t.height, int(t.format));
        auto* l = r->frame->List();
        To(l, t, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION to{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        to.PlacedFootprint.Footprint = { t.dx.res, UINT(w), UINT(h), 1, pitch };
        D3D12_TEXTURE_COPY_LOCATION from{ t.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        from.SubresourceIndex = t.volume ? UINT(mip) : t.Sub(mip, face);
        D3D12_BOX box{ 0, 0, 0, UINT(w), UINT(h), 1 };
        l->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
        r->frame->Flush(Frame::ForTextureLock);      // waits; the list reopens
        uint8_t* p = nullptr; D3D12_RANGE all{ 0, SIZE_T(pitch) * h };
        if (FAILED(rb->Map(0, &all, reinterpret_cast<void**>(&p)))) return false;
        for (int i = 0; i < h; i++) memcpy(out.data() + size_t(i) * row, p + size_t(i) * pitch, row);
        rb->Unmap(0, nullptr);
        return true;
    }

    // Whole-subresource or region upload of tightly packed rows (rowBytes apart).
    void Upload(Texture& t, int mip, int face, int x, int y, int z, int w, int h, const uint8_t* src, size_t rowBytes)
    {
        if (!t.res || !src || w <= 0 || h <= 0) return;
        t.uploaded = true;
        if (size_t sub = t.Sub(mip, face); bw1(t) && z == 0 && sub < t.kept.size() && !t.kept[sub].empty())
        {
            // the kept copy follows uploads that do not come from it
            std::vector<uint8_t>& k = t.kept[sub];
            int kw, kh, kd; t.MipSize(mip, kw, kh, kd);
            if ((src < k.data() || src >= k.data() + k.size()) && x >= 0 && y >= 0 && x + w <= kw && y + h <= kh)
                for (int i = 0; i < h; i++) memcpy(k.data() + (size_t(y + i) * kw + x) * t.dx.bytes, src + size_t(i) * rowBytes, size_t(w) * t.dx.bytes);
        }
        int bw = t.dx.block;
        int cols = (w + bw - 1) / bw, rows = (h + bw - 1) / bw;
        UINT pitch = UINT(Stream::Align(uint64_t(cols) * t.dx.bytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
        Alloc a = r->Bulk(uint64_t(pitch) * rows, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        size_t copy = (std::min)(rowBytes, size_t(cols) * t.dx.bytes);
        for (int i = 0; i < rows; i++) memcpy(a.cpu + size_t(i) * pitch, src + size_t(i) * rowBytes, copy);
        D3D12_TEXTURE_COPY_LOCATION dst{ t.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        dst.SubresourceIndex = t.volume ? UINT(mip) : t.Sub(mip, face);
        D3D12_TEXTURE_COPY_LOCATION from{ a.block, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        from.PlacedFootprint.Offset = a.offset;
        from.PlacedFootprint.Footprint = { t.dx.res, UINT(cols * bw), UINT(rows * bw), 1, pitch };
        int mw, mh, md; t.MipSize(mip, mw, mh, md);
        // a block-compressed mip smaller than a block takes the whole block
        // block-compressed: whole blocks, also for mips smaller than a block
        UINT physW = UINT((mw + bw - 1) / bw * bw), physH = UINT((mh + bw - 1) / bw * bw);
        D3D12_BOX box{ 0, 0, 0, (std::min)(UINT(cols * bw), physW - UINT(x)), (std::min)(UINT(rows * bw), physH - UINT(y)), 1 };
        auto* l = r->frame->List();
        if (t.blanks)
        {
            Claim(l, t);
            const size_t sub = t.Sub(mip, face);
            if (t.blank[sub] && (x || y || box.right < physW || box.bottom < physH)) Zero(l, t, mip, face);
            else if (t.blank[sub]) { t.blank[sub] = false; t.blanks--; }
        }
        else To(l, t, D3D12_RESOURCE_STATE_COPY_DEST);
        l->CopyTextureRegion(&dst, UINT(x), UINT(y), UINT(z), &from, &box);
        uploads++;
        uploadedBytes += uint64_t(pitch) * rows;
    }

    void To(ID3D12GraphicsCommandList* l, Texture& t, D3D12_RESOURCE_STATES s)
    {
        if (InRun())
        {
            if (!Readable(t, s)) RunHazard("a texture transition");
            return;
        }
        if (t.HoldsScenePicture() && (s & ~ReadState(t))) FillFromScenePicture(l, t);
        if (t.blanks)
        {
            Claim(l, t);
            for (int face = 0; face < t.faces; face++) for (int mip = 0; mip < t.mips; mip++) if (t.blank[t.Sub(mip, face)]) Zero(l, t, mip, face);
        }
        if (t.state == s || !t.res || (t.imported && !t.renderTarget && !t.depthTarget)) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t.res.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = t.state; b.Transition.StateAfter = s;
        l->ResourceBarrier(1, &b);
        t.state = s;
        transitions++;
        if (!(s & ShaderRead) && !t.readPending) { t.readPending = true; written.push_back(&t); }
    }

    // The whole small scene (Frame::scaled, in the render target state after this) kept as the content of `t`, a render target
    // of the back buffer's size and format. False: not such a texture, or no memory; the caller copies.
    bool KeepScenePicture(ID3D12GraphicsCommandList* l, Texture& t)
    {
        Frame& f = *r->frame;
        if (!t.renderTarget || t.cube || t.volume || t.mips > 1 || t.format != IMAGE_FORMAT_BGRA8888 || t.srv == ~0u || t.rtv == ~0u
            || UINT(t.width) != f.width || UINT(t.height) != f.height)
            return false;
        const SceneTargets& scene = *f.scaled;
        if (!t.scenePicture || t.scenePicture->width != scene.width || t.scenePicture->height != scene.height)
        {
            if (t.scenePicture) ReleaseScenePicture(t);
            if (!MakeScenePicture(t, scene.width, scene.height)) return false;
        }
        ScenePicture& picture = *t.scenePicture;
        f.BackTo(D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(l, { { picture.res.Get(), ShaderRead, D3D12_RESOURCE_STATE_COPY_DEST } });
        l->CopyResource(picture.res.Get(), scene.color.Get());
        Transition(l, { { picture.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, ShaderRead } });
        f.BackTo(D3D12_RESOURCE_STATE_RENDER_TARGET);
        picture.current = true;
        return true;
    }
    // The picture upscaled into the texture, which ends in the state draws read it in. Binds its own targets and pipeline.
    void FillFromScenePicture(ID3D12GraphicsCommandList* l, Texture& t)
    {
        ScenePicture& picture = *t.scenePicture;
        picture.current = false;
        To(l, t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const D3D12_GPU_DESCRIPTOR_HANDLE view = srvs.GpuAt(picture.srv);
        r->scaler.Upscale(l, r->srvHeap.Get(), { view, view, view }, picture.width, picture.height, rtvs.At(t.rtv), UINT(t.width), UINT(t.height));
        r->generation = ~0ull;
        To(l, t, ReadState(t));
    }
    static constexpr D3D12_RESOURCE_STATES ShaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // The state a draw reads a texture in (ShaderApi::PrepareTextures).
    static D3D12_RESOURCE_STATES ReadState(const Texture& t) { return t.depthTarget ? D3D12_RESOURCE_STATE_DEPTH_READ | ShaderRead : ShaderRead; }
    // To(t, s) would record nothing.
    static bool Readable(const Texture& t, D3D12_RESOURCE_STATES s)
    {
        return !t.blanks && (t.state == s || !t.res || (t.imported && !t.renderTarget && !t.depthTarget));
    }
    // Before a parallel run: every texture a draw could not read as it is, except those `isTarget` keeps (the run draws into them).
    template <class IsTarget>
    void MakeReadable(ID3D12GraphicsCommandList* l, IsTarget isTarget)
    {
        std::vector<Texture*> pending;
        pending.swap(written);
        for (Texture* t : pending)
        {
            t->readPending = false;
            if (isTarget(*t)) { t->readPending = true; written.push_back(t); continue; }
            To(l, *t, ReadState(*t));
        }
    }

    D3D12_SAMPLER_DESC Sampler(const Texture* t, bool comparison, int anisotropy) const
    {
        SamplerState s = t ? t->sampler : SamplerState{};
        D3D12_SAMPLER_DESC d{};
        bool minLinear = s.minFilter == SHADER_TEXFILTERMODE_LINEAR || s.minFilter == SHADER_TEXFILTERMODE_LINEAR_MIPMAP_NEAREST
            || s.minFilter == SHADER_TEXFILTERMODE_LINEAR_MIPMAP_LINEAR || s.minFilter == SHADER_TEXFILTERMODE_ANISOTROPIC;
        bool mipLinear = s.minFilter == SHADER_TEXFILTERMODE_NEAREST_MIPMAP_LINEAR || s.minFilter == SHADER_TEXFILTERMODE_LINEAR_MIPMAP_LINEAR
            || s.minFilter == SHADER_TEXFILTERMODE_ANISOTROPIC;
        bool noMips = s.minFilter == SHADER_TEXFILTERMODE_NEAREST || s.minFilter == SHADER_TEXFILTERMODE_LINEAR;
        bool magLinear = s.magFilter != SHADER_TEXFILTERMODE_NEAREST;
        if (s.minFilter == SHADER_TEXFILTERMODE_ANISOTROPIC && anisotropy > 1) { d.Filter = D3D12_FILTER_ANISOTROPIC; d.MaxAnisotropy = UINT(anisotropy); }
        else d.Filter = D3D12_ENCODE_BASIC_FILTER(minLinear ? 1 : 0, magLinear ? 1 : 0, mipLinear ? 1 : 0, 0);
        if (comparison) { d.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT; d.ComparisonFunc = ShadowCompare(r && r->frame->reversedDepth); }
        else d.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        if (!d.MaxAnisotropy) d.MaxAnisotropy = 1;
        static const D3D12_TEXTURE_ADDRESS_MODE wrap[] = { D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_BORDER };
        d.AddressU = wrap[s.wrap[0] < 3 ? s.wrap[0] : 1]; d.AddressV = wrap[s.wrap[1] < 3 ? s.wrap[1] : 1]; d.AddressW = wrap[s.wrap[2] < 3 ? s.wrap[2] : 1];
        if (s.border) d.BorderColor[0] = d.BorderColor[1] = d.BorderColor[2] = d.BorderColor[3] = 1.0f;
        d.MaxLOD = noMips ? 0.0f : D3D12_FLOAT32_MAX;
        if (t && !comparison && r && (r->quality.mipBias || r->quality.Scales()) && SharpensWithQuality(*t))
        {
            if (r->quality.mipBias) ApplyQuality(d);
            // a scene drawn small would pick coarser mips: the ones of the full size keep the detail for the upscaling
            if (r->quality.Scales()) d.MipLODBias += std::log2(float(r->quality.renderScale) / RenderScaleOff);
        }
        return d;
    }

private:
    bool MakeScenePicture(Texture& t, UINT w, UINT h)
    {
        auto picture = std::make_unique<ScenePicture>();
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, DXGI_FORMAT_B8G8R8A8_TYPELESS, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_NONE };
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, ShaderRead, nullptr, IID_PPV_ARGS(&picture->res)))) return false;
        srvs.Collect(r->frame->Completed());
        picture->srv = srvs.Take(2);
        if (picture->srv == ~0u) return false;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; dev->CreateShaderResourceView(picture->res.Get(), &sd, srvs.At(picture->srv));
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; dev->CreateShaderResourceView(picture->res.Get(), &sd, srvs.At(picture->srv + 1));
        picture->width = w; picture->height = h;
        t.scenePicture = std::move(picture);
        return true;
    }
    void ReleaseScenePicture(Texture& t)
    {
        r->retire.Add(std::move(t.scenePicture->res), r->frame->Pending());
        srvs.Give(t.scenePicture->srv, 2, r->frame->Pending());
        t.scenePicture.reset();
    }

    // A texture from a material that is looked at from a distance or at a slant: mips, trilinear or
    // anisotropic. Render targets, depth textures, volumes and cube maps, textures without mips
    // (interface, fonts) and point-filtered textures keep the filter the material asked for.
    static bool SharpensWithQuality(const Texture& t)
    {
        if (t.renderTarget || t.depthTarget || t.volume || t.cube || t.mips <= 1) return false;
        const bool mipFilter = t.sampler.minFilter == SHADER_TEXFILTERMODE_LINEAR_MIPMAP_LINEAR || t.sampler.minFilter == SHADER_TEXFILTERMODE_ANISOTROPIC;
        return mipFilter && t.sampler.magFilter != SHADER_TEXFILTERMODE_NEAREST;
    }
    // gfx_mip_bias on a sampler of such a texture; anisotropic filtering is the game's Filtering Mode (the material's filter).
    void ApplyQuality(D3D12_SAMPLER_DESC& d) const
    {
        d.MipLODBias = d.Filter == D3D12_FILTER_ANISOTROPIC ? MipBiasAnisotropic : MipBiasTrilinear;
    }

    // The first use of a texture in a shared heap: its memory was another texture's. It is in the
    // copy destination state until every level and face was written.
    static void Claim(ID3D12GraphicsCommandList* l, const Texture& t)
    {
        if (t.blanks != t.blank.size()) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        b.Aliasing.pResourceAfter = t.res.Get();
        l->ResourceBarrier(1, &b);
    }
    // Zeros in a whole level and face: what a texture with memory of its own starts with.
    void Zero(ID3D12GraphicsCommandList* l, Texture& t, int mip, int face)
    {
        int w, h, d; t.MipSize(mip, w, h, d);
        const int bw = t.dx.block, cols = (w + bw - 1) / bw, rows = (h + bw - 1) / bw;
        UINT pitch = UINT(Stream::Align(uint64_t(cols) * t.dx.bytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
        Alloc a = r->upload.Take(uint64_t(pitch) * rows, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);      // not Bulk: the list stays open
        memset(a.cpu, 0, size_t(pitch) * rows);
        D3D12_TEXTURE_COPY_LOCATION dst{ t.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        dst.SubresourceIndex = t.Sub(mip, face);
        D3D12_TEXTURE_COPY_LOCATION from{ a.block, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        from.PlacedFootprint.Offset = a.offset;
        from.PlacedFootprint.Footprint = { t.dx.res, UINT(cols * bw), UINT(rows * bw), 1, pitch };
        l->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
        t.blank[t.Sub(mip, face)] = false; t.blanks--;
    }
    // Whether the largest level takes at most 16 tiles of 4 KB, the condition for 4 KB placement
    // (the runtime is asked as well, but the validation layer reports a question it has to deny).
    static bool SmallEnough(const Texture& t)
    {
        static const int W[] = { 64, 64, 32, 32, 16 }, H[] = { 64, 32, 32, 16, 16 };      // a tile by bytes per element: 1, 2, 4, 8, 16
        int k = 0;
        while (k < 4 && (1 << k) < t.dx.bytes) k++;
        const int e = t.dx.block, w = (t.width + e - 1) / e, h = (t.height + e - 1) / e;
        return ((w + W[k] - 1) / W[k]) * ((h + H[k] - 1) / H[k]) <= 16;
    }
    // Makes the texture in a shared heap; false when it needs memory of its own.
    bool PlaceInHeap(Texture& t, D3D12_RESOURCE_DESC rd)
    {
        if (!r->textureHeaps || t.volume || rd.Flags != D3D12_RESOURCE_FLAG_NONE) return false;
        TextureHeaps::Pool pool = SmallEnough(t) ? TextureHeaps::Small : TextureHeaps::Large;
        if (pool == TextureHeaps::Small) rd.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
        D3D12_RESOURCE_ALLOCATION_INFO ai = dev->GetResourceAllocationInfo(0, 1, &rd);
        if (pool == TextureHeaps::Small && ai.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT)
        {
            pool = TextureHeaps::Large; rd.Alignment = 0;
            ai = dev->GetResourceAllocationInfo(0, 1, &rd);
        }
        if (ai.Alignment > TextureHeaps::Step[pool] || ai.SizeInBytes > TextureHeaps::MaxPlaced) return false;     // an invalid description has size ~0
        Place p;
        ID3D12Heap* heap = r->heaps.Take(pool, ai.SizeInBytes, p);
        if (!heap) return false;
        if (FAILED(dev->CreatePlacedResource(heap, p.offset, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&t.res)))) { r->heaps.Give(p); return false; }
        t.place = p; t.size = p.size;
        t.blanks = UINT(t.mips * t.faces); t.blank.assign(t.blanks, true);
        return true;
    }

    ShaderAPITextureHandle_t Insert(std::unique_ptr<Texture> t)
    {
        size_t i;
        if (!freeSlots.empty()) { i = freeSlots.back(); freeSlots.pop_back(); list[i] = std::move(t); }
        else { i = list.size(); list.push_back(std::move(t)); }
        return ShaderAPITextureHandle_t(i + 1);
    }

public:
    // A texture over a resource made elsewhere (sa12_import.h). The descriptors are taken here and filled by the caller.
    ShaderAPITextureHandle_t Import(ID3D12Resource* resource, const Sa12ImportInfo& info, Sa12ImportedViews& views)
    {
        auto t = std::make_unique<Texture>();
        t->imported = true;
        t->res = resource;
        t->state = D3D12_RESOURCE_STATE_COMMON;
        t->width = info.width; t->height = info.height; t->depth = info.depth; t->mips = info.mips;
        t->cube = info.cube; t->volume = info.volume; t->faces = info.cube ? 6 : 1;
        t->format = ImageFormat(info.imageFormat);
        const DxFormat own = FormatOf(t->format);       // the layout of its pixels, which the copies read (the views are the caller's)
        t->dx.res = own.res; t->dx.bytes = own.bytes; t->dx.block = own.block;
        SetImportedSampler(*t, info.sampler);
        views = {};
        if (info.target == Sa12NullColour)
        {
            // No resource and no views, like a null-format target made here: a draw into it writes only its depth buffer
            // and takes its viewport from the size given.
            t->renderTarget = true; t->nullTarget = true;
            transitions++;
            return Insert(std::move(t));
        }
        srvs.Collect(r->frame->Completed());
        t->srv = srvs.Take(2);
        if (t->srv == ~0u) return 0;
        views.linear = srvs.At(t->srv);
        views.srgb = srvs.At(t->srv + 1);
        t->dx.srv = DXGI_FORMAT(info.srvFormat);
        if (info.target == Sa12Colour)
        {
            t->rtv = rtvs.Take(2);
            if (t->rtv == ~0u) { srvs.Give(t->srv, 2, r->frame->Pending()); return 0; }
            t->renderTarget = true;
            t->dx.rtv = DXGI_FORMAT(info.rtvFormat); t->dx.srgb = DXGI_FORMAT(info.rtvSrgbFormat);
            views.rtvLinear = rtvs.At(t->rtv); views.rtvSrgb = rtvs.At(t->rtv + 1);
        }
        else if (info.target == Sa12Depth)
        {
            t->dsv = dsvs.Take();
            if (t->dsv == ~0u) { srvs.Give(t->srv, 2, r->frame->Pending()); return 0; }
            t->depthTarget = true;
            t->dx.dsv = DXGI_FORMAT(info.dsvFormat);
            views.dsv = dsvs.At(t->dsv);
        }
        transitions++;
        return Insert(std::move(t));
    }
    void Clear(ID3D12GraphicsCommandList* l, Texture& t, const float rgba[4])
    {
        To(l, t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        l->ClearRenderTargetView(rtvs.At(t.rtv), rgba, 0, nullptr);
    }
    static void SetImportedSampler(Texture& t, const Sa12ImportSampler& sampler)
    {
        t.sampler.minFilter = sampler.minFilter; t.sampler.magFilter = sampler.magFilter;
        for (int axis = 0; axis < 3; axis++) t.sampler.wrap[axis] = sampler.wrap[axis];
    }
    bool Retarget(ShaderAPITextureHandle_t h, ID3D12Resource* resource, Sa12ImportedViews& views)
    {
        Texture* t = Get(h);
        if (!t || !t->imported || t->nullTarget) return false;   // a null target has nothing to point anew: it is imported again
        srvs.Collect(r->frame->Completed());
        const UINT fresh = srvs.Take(2);
        if (fresh == ~0u) return false;
        srvs.Give(t->srv, 2, r->frame->Pending());
        t->srv = fresh;
        views = {};
        if (t->renderTarget)
        {
            const UINT freshRtv = rtvs.Take(2);
            if (freshRtv == ~0u) return false;
            rtvs.Give(t->rtv, 2);
            t->rtv = freshRtv;
            views.rtvLinear = rtvs.At(freshRtv); views.rtvSrgb = rtvs.At(freshRtv + 1);
        }
        else if (t->depthTarget)
        {
            const UINT freshDsv = dsvs.Take();
            if (freshDsv == ~0u) return false;
            dsvs.Give(t->dsv);
            t->dsv = freshDsv;
            views.dsv = dsvs.At(freshDsv);
        }
        if (resource != t->res.Get())
        {
            if (t->scenePicture) ReleaseScenePicture(*t);
            r->retire.Add(std::move(t->res), r->frame->Pending(), t->place);
            t->res = resource;
            t->state = D3D12_RESOURCE_STATE_COMMON;   // a new resource starts there
            // A render target recreated for a new back buffer has another size: the copies into it, the viewport of a draw
            // into it and the texture's reports all read the size from here.
            const D3D12_RESOURCE_DESC desc = resource->GetDesc();
            t->width = int(desc.Width); t->height = int(desc.Height); t->mips = int(desc.MipLevels);
            if (t->volume) t->depth = int(desc.DepthOrArraySize);
        }
        t->version++;
        views.linear = srvs.At(fresh); views.srgb = srvs.At(fresh + 1);
        transitions++;
        return true;
    }
private:

    // A depth texture in the reversed convention (depth.h): the float format of the same kind, whose depth plane reads as a float.
    static void ReverseDepthFormats(DxFormat& d)
    {
        d.dsv = ReversedDepthFormat(d.dsv);
        d.res = d.dsv == DXGI_FORMAT_D32_FLOAT ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R32G8X24_TYPELESS;
        d.srv = DepthReadFormat(d.dsv);
        d.bytes = d.dsv == DXGI_FORMAT_D32_FLOAT ? 4 : 8;
    }

    bool Make(Texture& t)
    {
        if (t.dx.res == DXGI_FORMAT_UNKNOWN) return false;
        const bool reversed = t.depthTarget && r->frame->reversedDepth && t.dx.dsv != DXGI_FORMAT_UNKNOWN;
        if (reversed) ReverseDepthFormats(t.dx);
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = t.volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        int bw = t.dx.block;
        t.width = (t.width + bw - 1) / bw * bw; t.height = (t.height + bw - 1) / bw * bw;   // block-compressed: whole blocks
        rd.Width = UINT64(t.width); rd.Height = UINT(t.height);
        rd.DepthOrArraySize = UINT16(t.volume ? t.depth : t.faces);
        rd.MipLevels = UINT16(t.mips);
        rd.Format = t.dx.res;
        rd.SampleDesc.Count = 1;
        D3D12_CLEAR_VALUE cv{}; D3D12_CLEAR_VALUE* pcv = nullptr;
        D3D12_RESOURCE_STATES init = D3D12_RESOURCE_STATE_COPY_DEST;
        if (t.depthTarget)
        {
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL; rd.MipLevels = 1; t.mips = 1;
            cv.Format = t.dx.dsv; cv.DepthStencil.Depth = ToBufferDepth(StockFarDepth, reversed); pcv = &cv; init = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        }
        else if (t.renderTarget && t.dx.rtv != DXGI_FORMAT_UNKNOWN)
        {
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            cv.Format = t.dx.rtv; pcv = &cv; init = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
        if (!PlaceInHeap(t, rd))
        {
            D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
            HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, init, pcv, IID_PPV_ARGS(&t.res));
            if (hr == E_OUTOFMEMORY || (FAILED(hr) && FAILED(dev->GetDeviceRemovedReason()))) DeviceLost("a texture", hr);
            if (FAILED(hr)) return false;
            t.size = dev->GetResourceAllocationInfo(0, 1, &rd).SizeInBytes;
        }
        t.state = init;
        transitions++;
        bytes += t.size;
        // views
        srvs.Collect(r->frame->Completed());
        t.srv = srvs.Take(2);
        if (t.srv != ~0u)
        {
            for (int k = 0; k < 2; k++)
            {
                DXGI_FORMAT f = k ? (t.dx.srgb != DXGI_FORMAT_UNKNOWN ? t.dx.srgb : t.dx.srv) : t.dx.srv;
                D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.Format = f; sd.Shader4ComponentMapping = t.dx.swizzle;
                if (t.volume) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; sd.Texture3D.MipLevels = UINT(t.mips); }
                else if (t.cube) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; sd.TextureCube.MipLevels = UINT(t.mips); }
                else { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = UINT(t.mips); }
                dev->CreateShaderResourceView(t.res.Get(), &sd, srvs.At(t.srv + UINT(k)));
            }
        }
        if (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
        {
            // a linear and an sRGB view (D3DRS_SRGBWRITEENABLE picks between them at the draw)
            t.rtv = rtvs.Take(2);
            for (int k = 0; k < 2 && t.rtv != ~0u; k++)
            {
                D3D12_RENDER_TARGET_VIEW_DESC v{};
                v.Format = k && t.dx.srgb != DXGI_FORMAT_UNKNOWN ? t.dx.srgb : t.dx.rtv;
                if (t.cube) { v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY; v.Texture2DArray.ArraySize = 1; }   // face 0
                else v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                dev->CreateRenderTargetView(t.res.Get(), &v, rtvs.At(t.rtv + UINT(k)));
            }
        }
        if (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
        {
            t.dsv = dsvs.Take();
            D3D12_DEPTH_STENCIL_VIEW_DESC v{}; v.Format = t.dx.dsv; v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            if (t.dsv != ~0u) dev->CreateDepthStencilView(t.res.Get(), &v, dsvs.At(t.dsv));
        }
        return true;
    }
};
}  // namespace sa12
