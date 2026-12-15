// A Direct3D 9 device on Direct3D 12 (stage 3 of the D3D12 backend, docs/d3d12-backend.md).
//
// Implements the Direct3D 9 API as shaderapidx9 uses it: the 55 device methods it calls (census
// in the design notes) and the methods of the objects they create. Everything else answers
// D3DERR_INVALIDCALL and is counted (d3d9stub.h), so a gap shows in the log instead of as a crash.
//
// How the pieces map:
//   - shaders: SM2/3 bytecode -> HLSL (sm3hlsl.h) -> SM5 with d3dcompiler_47, per variant
//     (alpha test, fog, clip planes, shadow samplers, integer vertex inputs);
//   - state: render, sampler and declaration state hashed into pipeline state objects;
//   - constants: per-draw allocations in an upload ring, only the registers the shader reads;
//   - textures: committed resources, typeless where sRGB views are needed, with a component
//     mapping for D3D9's missing channels (d12fmt.h); locks upload through the ring;
//   - dynamic buffers: upload-heap versions, renamed on DISCARD, reused once the GPU is done;
//   - frames: three in flight, one command list each, fence per frame.
//
// One device lock serialises every call (D3DCREATE_MULTITHREADED or not): the render thread
// makes nearly all of them, so it is uncontended.
#pragma once
#include <windows.h>
#include <d3d9.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <new>
#include <optional>
#include <thread>
#include <type_traits>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "d3d9stub.h"
#include "d12fmt.h"
#include "sm3hlsl.h"
#pragma comment(lib, "user32.lib")   // GetClientRect

namespace d12
{
using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------- reporting

inline std::atomic<uint32_t> g_unsupported[d3dl::M_Count];
inline void Unsupported(d3dl::Method m) { g_unsupported[m]++; }
inline void (*g_log)(const char*) = nullptr;
inline void Log(const char* fmt, ...)
{
    char b[1024];
    va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    if (g_log) g_log(b); else OutputDebugStringA(b);
}

struct Stats
{
    std::atomic<uint64_t> draws, drawsSkipped, psoCreated, shadersCompiled, shaderMs, psoMs, uploads, uploadBytes, flushes, waits;
    std::atomic<uint64_t> csChunks, csWaits, csWaitNs;   // threaded mode: chunks handed over, caller waits and their time
    std::atomic<uint64_t> lists, emitNs;                 // command lists executed; time the emitter threads spent building them
};
inline Stats g_stats;

// ---------------------------------------------------------------- small helpers

inline uint64_t Hash(const void* p, size_t n, uint64_t h = 1469598103934665603ull)
{
    auto b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
// Word-wise hash for keys hashed per draw (pipeline keys, sampler tables).
inline uint64_t FastHash(const void* p, size_t n)
{
    auto b = static_cast<const uint8_t*>(p);
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, b + i, 8); h = (h ^ w) * 0xFF51AFD7ED558CCDull; h ^= h >> 32; }
    uint64_t w = 0; memcpy(&w, b + i, n - i);
    h = (h ^ w) * 0xC4CEB9FE1A85EC53ull; h ^= h >> 29;
    return h;
}
inline uint64_t Align(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
inline CompileFn g_compile = nullptr;

// d3d12.dll and dxgi.dll are loaded when a device is made, not imported: the module carrying
// this file loads in every game process, most of which never make a device.
inline PFN_D3D12_CREATE_DEVICE g_createDevice = nullptr;
inline PFN_D3D12_SERIALIZE_ROOT_SIGNATURE g_serializeRoot = nullptr;
inline HRESULT(WINAPI* g_createFactory)(REFIID, void**) = nullptr;
// Test runs only (d12test --debug): the D3D12 debug layer, its messages logged once per frame.
inline bool g_debugLayer = false;
inline std::atomic<uint64_t> g_debugMessages{ 0 };

inline const char* LoadApis()
{
    if (!g_compile)
    {
        HMODULE c = LoadLibraryW(L"d3dcompiler_47.dll");
        g_compile = c ? reinterpret_cast<CompileFn>(GetProcAddress(c, "D3DCompile")) : nullptr;
        if (!g_compile) return "d3dcompiler_47.dll not found";
    }
    if (!g_createDevice)
    {
        HMODULE d = LoadLibraryW(L"d3d12.dll");
        HMODULE x = LoadLibraryW(L"dxgi.dll");
        if (!d || !x) return "d3d12.dll or dxgi.dll not found";
        g_serializeRoot = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(d, "D3D12SerializeRootSignature"));
        g_createFactory = reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(GetProcAddress(x, "CreateDXGIFactory1"));
        g_createDevice = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d, "D3D12CreateDevice"));
        if (!g_createDevice || !g_serializeRoot || !g_createFactory) { g_createDevice = nullptr; return "Direct3D 12 entry points missing"; }
    }
    return nullptr;
}

// CPU-only descriptor heap with a free list (SRV, RTV, DSV, sampler staging).
struct CpuHeap
{
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_CPU_DESCRIPTOR_HANDLE base{};
    UINT inc = 0, cap = 0, next = 0;
    std::vector<UINT> freeList;
    bool Init(ID3D12Device* d, D3D12_DESCRIPTOR_HEAP_TYPE t, UINT n)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{ t, n, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return false;
        base = heap->GetCPUDescriptorHandleForHeapStart();
        inc = d->GetDescriptorHandleIncrementSize(t);
        cap = n;
        return true;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE Alloc()
    {
        UINT i;
        if (!freeList.empty()) { i = freeList.back(); freeList.pop_back(); }
        else if (next < cap) i = next++;
        else return { 0 };
        return { base.ptr + SIZE_T(i) * inc };
    }
    void Free(D3D12_CPU_DESCRIPTOR_HANDLE h) { if (h.ptr) freeList.push_back(UINT((h.ptr - base.ptr) / inc)); }
};

// Upload memory for one frame: a persistently mapped buffer, plus overflow buffers when a frame
// needs more. Everything is recycled when the frame's fence completes.
struct UploadRing
{
    struct Block { ComPtr<ID3D12Resource> buf; uint8_t* cpu = nullptr; D3D12_GPU_VIRTUAL_ADDRESS gpu = 0; uint64_t size = 0, head = 0; };
    std::vector<Block> blocks;   // [0] persistent, the rest overflow
    ID3D12Device* dev = nullptr;
    uint64_t used = 0;

    bool NewBlock(uint64_t size)
    {
        Block b;
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&b.buf)))) return false;
        D3D12_RANGE none{ 0, 0 };
        b.buf->Map(0, &none, reinterpret_cast<void**>(&b.cpu));
        b.gpu = b.buf->GetGPUVirtualAddress();
        b.size = size;
        blocks.push_back(std::move(b));
        return true;
    }
    // Returns cpu pointer; gpu address, resource and offset through the out parameters.
    uint8_t* Alloc(uint64_t n, uint64_t align, D3D12_GPU_VIRTUAL_ADDRESS* gpu, ID3D12Resource** res = nullptr, uint64_t* offset = nullptr)
    {
        Block* b = &blocks.back();
        uint64_t at = Align(b->head, align);
        if (at + n > b->size)
        {
            if (!NewBlock((std::max)(Align(n, 65536), uint64_t(16) << 20))) return nullptr;
            b = &blocks.back();
            at = 0;
        }
        b->head = at + n;
        used += n;
        if (gpu) *gpu = b->gpu + at;
        if (res) *res = b->buf.Get();
        if (offset) *offset = at;
        return b->cpu + at;
    }
    void Reset()
    {
        if (blocks.size() > 1) blocks.resize(1);   // overflow blocks go back to the OS; the frame is done
        blocks[0].head = 0;
        used = 0;
    }
};

// Resource state tracking per subresource. Barriers are collected and flushed before the next
// draw, copy or clear.
struct Tracked
{
    ComPtr<ID3D12Resource> res;
    std::vector<D3D12_RESOURCE_STATES> states;
    void InitStates(UINT subs, D3D12_RESOURCE_STATES s) { states.assign(subs, s); }
};

class Device9;

// ---------------------------------------------------------------- objects

struct GuidLess { bool operator()(const GUID& a, const GUID& b) const { return memcmp(&a, &b, sizeof a) < 0; } };

// IUnknown and IDirect3DResource9 for every object. A child (texture level) forwards its
// reference count to its container, as in Direct3D 9.
template <class Base>
struct Obj : Base
{
    Device9* dev = nullptr;
    bool ownsDev = false;            // holds a device reference (children and the back buffer do not)
    std::atomic<ULONG> refs{ 1 };
    IUnknown* container = nullptr;
    DWORD priority = 0;
    std::map<GUID, std::vector<uint8_t>, GuidLess> priv;

    explicit Obj(Device9* d);
    virtual ~Obj();
    ULONG STDMETHODCALLTYPE AddRef() override { return container ? container->AddRef() : ++refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        if (container) return container->Release();
        ULONG r = --refs;
        if (!r) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** pp);
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, const void* data, DWORD size, DWORD flags)
    {
        if (flags & D3DSPD_IUNKNOWN) return D3DERR_INVALIDCALL;
        priv[g].assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, void* data, DWORD* size)
    {
        auto it = priv.find(g);
        if (it == priv.end()) return D3DERR_NOTFOUND;
        if (!data) { *size = DWORD(it->second.size()); return D3D_OK; }
        if (*size < it->second.size()) { *size = DWORD(it->second.size()); return D3DERR_MOREDATA; }
        memcpy(data, it->second.data(), it->second.size());
        *size = DWORD(it->second.size());
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID g) { return priv.erase(g) ? D3D_OK : D3DERR_NOTFOUND; }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD p) { DWORD o = priority; priority = p; return o; }
    DWORD STDMETHODCALLTYPE GetPriority() { return priority; }
    void STDMETHODCALLTYPE PreLoad() {}
};

// A GPU image: the D3D12 resource behind a texture, render target, depth surface or
// offscreen surface. SYSTEMMEM images have no GPU resource, only memory.
struct Image : Tracked
{
    Device9* owner = nullptr;   // GPU images: views and memory go back through it
    ~Image();
    uint64_t useSeq = 0;        // threaded: the last chunk that reads its system memory
    const Format* fmt = nullptr;
    D3DFORMAT d9fmt = D3DFMT_UNKNOWN;
    D3DRESOURCETYPE type = D3DRTYPE_TEXTURE;
    UINT w = 0, h = 0, d = 1, levels = 1, layers = 1, samples = 1;
    DWORD usage = 0;
    D3DPOOL pool = D3DPOOL_DEFAULT;
    D3D12_CPU_DESCRIPTOR_HANDLE srv{}, srvSrgb{};
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> rtv, rtvSrgb, dsv;   // per subresource, made on first use
    std::vector<std::vector<uint8_t>> mem;                        // SYSTEMMEM: each subresource in lock layout
    UINT Subs() const { return levels * layers; }
    UINT Sub(UINT level, UINT layer) const { return level + layer * levels; }
    UINT W(UINT l) const { return (std::max)(1u, w >> l); }
    UINT H(UINT l) const { return (std::max)(1u, h >> l); }
    UINT D(UINT l) const { return (std::max)(1u, d >> l); }
    bool Gpu() const { return res != nullptr; }
};

struct Surf9;
struct Vol9;

// Lock bookkeeping shared by surfaces and volumes.
struct LockData
{
    bool locked = false;
    DWORD flags = 0;
    D3D12_BOX box{};
    UINT pitch = 0, slice = 0;
    std::vector<uint8_t> data;   // the locked region in lock layout (GPU images)
};

struct Surf9 final : Obj<SDirect3DSurface9<>>
{
    std::shared_ptr<Image> img;
    UINT level = 0, layer = 0;
    LockData lk;
    Surf9(Device9* d, std::shared_ptr<Image> i, UINT l, UINT f, IUnknown* cont) : Obj(d), img(std::move(i)), level(l), layer(f) { container = cont; }
    UINT Sub() const { return img->Sub(level, layer); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DResource9) || riid == __uuidof(IDirect3DSurface9)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** pp) override { return Obj::GetDevice(pp); }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, const void* p, DWORD n, DWORD f) override { return Obj::SetPrivateData(g, p, n, f); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, void* p, DWORD* n) override { return Obj::GetPrivateData(g, p, n); }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID g) override { return Obj::FreePrivateData(g); }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD p) override { return Obj::SetPriority(p); }
    DWORD STDMETHODCALLTYPE GetPriority() override { return Obj::GetPriority(); }
    void STDMETHODCALLTYPE PreLoad() override {}
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_SURFACE; }
    HRESULT STDMETHODCALLTYPE GetContainer(REFIID riid, void** pp) override
    {
        if (container) return container->QueryInterface(riid, pp);
        return dev ? reinterpret_cast<IUnknown*>(dev)->QueryInterface(riid, pp) : E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC* d) override
    {
        d->Format = img->d9fmt; d->Type = D3DRTYPE_SURFACE; d->Usage = img->usage; d->Pool = img->pool;
        d->MultiSampleType = img->samples > 1 ? D3DMULTISAMPLE_TYPE(img->samples) : D3DMULTISAMPLE_NONE; d->MultiSampleQuality = 0;
        d->Width = img->W(level); d->Height = img->H(level);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE LockRect(D3DLOCKED_RECT* lr, const RECT* r, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockRect() override;
};

struct Vol9 final : Obj<SDirect3DVolume9<>>
{
    std::shared_ptr<Image> img;
    UINT level = 0;
    LockData lk;
    Vol9(Device9* d, std::shared_ptr<Image> i, UINT l, IUnknown* cont) : Obj(d), img(std::move(i)), level(l) { container = cont; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DVolume9)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** pp) override { return Obj::GetDevice(pp); }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, const void* p, DWORD n, DWORD f) override { return Obj::SetPrivateData(g, p, n, f); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, void* p, DWORD* n) override { return Obj::GetPrivateData(g, p, n); }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID g) override { return Obj::FreePrivateData(g); }
    HRESULT STDMETHODCALLTYPE GetContainer(REFIID riid, void** pp) override { return container ? container->QueryInterface(riid, pp) : E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE GetDesc(D3DVOLUME_DESC* d) override
    {
        d->Format = img->d9fmt; d->Type = D3DRTYPE_VOLUME; d->Usage = img->usage; d->Pool = img->pool;
        d->Width = img->W(level); d->Height = img->H(level); d->Depth = img->D(level);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE LockBox(D3DLOCKED_BOX* lb, const D3DBOX* b, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockBox() override;
};

// Textures: 2D, cube and volume share the base texture methods.
template <class Stub, D3DRESOURCETYPE Type>
struct TexBase : Obj<Stub>
{
    std::shared_ptr<Image> img;
    std::vector<Surf9*> surfs;   // level + face * levels
    std::vector<Vol9*> vols;
    DWORD lod = 0;
    D3DTEXTUREFILTERTYPE autoGen = D3DTEXF_LINEAR;
    explicit TexBase(Device9* d) : Obj<Stub>(d) {}
    ~TexBase() override
    {
        for (auto s : surfs) { s->container = nullptr; delete s; }
        for (auto v : vols) { v->container = nullptr; delete v; }
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** pp) override { return Obj<Stub>::GetDevice(pp); }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, const void* p, DWORD n, DWORD f) override { return Obj<Stub>::SetPrivateData(g, p, n, f); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, void* p, DWORD* n) override { return Obj<Stub>::GetPrivateData(g, p, n); }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID g) override { return Obj<Stub>::FreePrivateData(g); }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD p) override { return Obj<Stub>::SetPriority(p); }
    DWORD STDMETHODCALLTYPE GetPriority() override { return Obj<Stub>::GetPriority(); }
    void STDMETHODCALLTYPE PreLoad() override {}
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return Type; }
    DWORD STDMETHODCALLTYPE SetLOD(DWORD l) override { DWORD o = lod; lod = l; return o; }
    DWORD STDMETHODCALLTYPE GetLOD() override { return lod; }
    DWORD STDMETHODCALLTYPE GetLevelCount() override { return img->levels; }
    HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE f) override { autoGen = f; return D3D_OK; }
    D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override { return autoGen; }
    void STDMETHODCALLTYPE GenerateMipSubLevels() override {}
    HRESULT LevelDesc(UINT l, D3DSURFACE_DESC* d)
    {
        if (l >= img->levels) return D3DERR_INVALIDCALL;
        return surfs[l]->GetDesc(d);
    }
};

struct Tex9 final : TexBase<SDirect3DTexture9<>, D3DRTYPE_TEXTURE>
{
    explicit Tex9(Device9* d) : TexBase(d) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DResource9) || riid == __uuidof(IDirect3DBaseTexture9) || riid == __uuidof(IDirect3DTexture9)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT l, D3DSURFACE_DESC* d) override { return LevelDesc(l, d); }
    HRESULT STDMETHODCALLTYPE GetSurfaceLevel(UINT l, IDirect3DSurface9** pp) override
    {
        if (l >= img->levels || !pp) return D3DERR_INVALIDCALL;
        *pp = surfs[l]; AddRef(); return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE LockRect(UINT l, D3DLOCKED_RECT* lr, const RECT* r, DWORD f) override { return l < img->levels ? surfs[l]->LockRect(lr, r, f) : D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE UnlockRect(UINT l) override { return l < img->levels ? surfs[l]->UnlockRect() : D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE AddDirtyRect(const RECT*) override { return D3D_OK; }
};

struct Cube9 final : TexBase<SDirect3DCubeTexture9<>, D3DRTYPE_CUBETEXTURE>
{
    explicit Cube9(Device9* d) : TexBase(d) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DResource9) || riid == __uuidof(IDirect3DBaseTexture9) || riid == __uuidof(IDirect3DCubeTexture9)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT l, D3DSURFACE_DESC* d) override { return LevelDesc(l, d); }
    HRESULT STDMETHODCALLTYPE GetCubeMapSurface(D3DCUBEMAP_FACES f, UINT l, IDirect3DSurface9** pp) override
    {
        if (l >= img->levels || UINT(f) >= 6 || !pp) return D3DERR_INVALIDCALL;
        *pp = surfs[img->Sub(l, f)]; AddRef(); return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE LockRect(D3DCUBEMAP_FACES f, UINT l, D3DLOCKED_RECT* lr, const RECT* r, DWORD fl) override
    {
        return l < img->levels && UINT(f) < 6 ? surfs[img->Sub(l, f)]->LockRect(lr, r, fl) : D3DERR_INVALIDCALL;
    }
    HRESULT STDMETHODCALLTYPE UnlockRect(D3DCUBEMAP_FACES f, UINT l) override { return l < img->levels && UINT(f) < 6 ? surfs[img->Sub(l, f)]->UnlockRect() : D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE AddDirtyRect(D3DCUBEMAP_FACES, const RECT*) override { return D3D_OK; }
};

struct VolTex9 final : TexBase<SDirect3DVolumeTexture9<>, D3DRTYPE_VOLUMETEXTURE>
{
    explicit VolTex9(Device9* d) : TexBase(d) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DResource9) || riid == __uuidof(IDirect3DBaseTexture9) || riid == __uuidof(IDirect3DVolumeTexture9)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT l, D3DVOLUME_DESC* d) override { return l < img->levels ? vols[l]->GetDesc(d) : D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE GetVolumeLevel(UINT l, IDirect3DVolume9** pp) override
    {
        if (l >= img->levels || !pp) return D3DERR_INVALIDCALL;
        *pp = vols[l]; AddRef(); return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE LockBox(UINT l, D3DLOCKED_BOX* lb, const D3DBOX* b, DWORD f) override { return l < img->levels ? vols[l]->LockBox(lb, b, f) : D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE UnlockBox(UINT l) override { return l < img->levels ? vols[l]->UnlockBox() : D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE AddDirtyBox(const D3DBOX*) override { return D3D_OK; }
};

// The image behind any base texture pointer the application hands back.
inline Image* ImageOf(IDirect3DBaseTexture9* t)
{
    if (!t) return nullptr;
    switch (t->GetType())
    {
    case D3DRTYPE_TEXTURE: return static_cast<Tex9*>(static_cast<IDirect3DTexture9*>(t))->img.get();
    case D3DRTYPE_CUBETEXTURE: return static_cast<Cube9*>(static_cast<IDirect3DCubeTexture9*>(t))->img.get();
    case D3DRTYPE_VOLUMETEXTURE: return static_cast<VolTex9*>(static_cast<IDirect3DVolumeTexture9*>(t))->img.get();
    default: return nullptr;
    }
}

// Vertex and index buffers. Static buffers live in a default heap and upload on unlock.
// Dynamic ones are upload-heap versions: DISCARD moves to a version the GPU is done with.
struct BufData : Tracked
{
    Device9* owner = nullptr;
    ~BufData();
    UINT size = 0;
    DWORD usage = 0;
    D3DPOOL pool = D3DPOOL_DEFAULT;
    D3DFORMAT fmt = D3DFMT_UNKNOWN;   // index format, or FVF stays in fvf
    DWORD fvf = 0;
    bool dynamic = false;
    struct Version
    {
        ComPtr<ID3D12Resource> res; uint8_t* cpu = nullptr; D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
        std::atomic<uint64_t> fence{ 0 };   // last submission that read it (set where draws are recorded)
        uint64_t retireSeq = 0;             // threaded: the command chunk that last may use it
    };
    std::vector<std::unique_ptr<Version>> versions;   // owned by the calling thread
    Version* fcur = nullptr;                          // the version locks write (calling thread)
    Version* curVer = nullptr;                        // the version draws read (recording thread)
    uint64_t lastUse = 0;             // fence value of the last submission that read it
    std::vector<uint8_t> shadow;      // index buffers: CPU copy, for triangle fans
    // lock
    int locks = 0;
    UINT lockOff = 0, lockSize = 0;
    std::vector<uint8_t> staging;     // static buffers: the locked range
    D3D12_GPU_VIRTUAL_ADDRESS Gpu() const { return dynamic ? (curVer ? curVer->gpu : 0) : (res ? res->GetGPUVirtualAddress() : 0); }
};

template <class Stub, D3DRESOURCETYPE Type, class DescT>
struct BufBase : Obj<Stub>
{
    BufData b;
    explicit BufBase(Device9* d) : Obj<Stub>(d) {}
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** pp) override { return Obj<Stub>::GetDevice(pp); }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, const void* p, DWORD n, DWORD f) override { return Obj<Stub>::SetPrivateData(g, p, n, f); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, void* p, DWORD* n) override { return Obj<Stub>::GetPrivateData(g, p, n); }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID g) override { return Obj<Stub>::FreePrivateData(g); }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD p) override { return Obj<Stub>::SetPriority(p); }
    DWORD STDMETHODCALLTYPE GetPriority() override { return Obj<Stub>::GetPriority(); }
    void STDMETHODCALLTYPE PreLoad() override {}
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return Type; }
    HRESULT STDMETHODCALLTYPE Lock(UINT off, UINT size, void** pp, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE Unlock() override;
};

struct Vb9 final : BufBase<SDirect3DVertexBuffer9<>, D3DRTYPE_VERTEXBUFFER, D3DVERTEXBUFFER_DESC>
{
    explicit Vb9(Device9* d) : BufBase(d) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DResource9) || riid == __uuidof(IDirect3DVertexBuffer9)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(D3DVERTEXBUFFER_DESC* d) override
    {
        d->Format = D3DFMT_VERTEXDATA; d->Type = D3DRTYPE_VERTEXBUFFER; d->Usage = b.usage; d->Pool = b.pool; d->Size = b.size; d->FVF = b.fvf;
        return D3D_OK;
    }
};

struct Ib9 final : BufBase<SDirect3DIndexBuffer9<>, D3DRTYPE_INDEXBUFFER, D3DINDEXBUFFER_DESC>
{
    explicit Ib9(Device9* d) : BufBase(d) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DResource9) || riid == __uuidof(IDirect3DIndexBuffer9)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(D3DINDEXBUFFER_DESC* d) override
    {
        d->Format = b.fmt; d->Type = D3DRTYPE_INDEXBUFFER; d->Usage = b.usage; d->Pool = b.pool; d->Size = b.size;
        return D3D_OK;
    }
};

struct Decl9 final : Obj<SDirect3DVertexDeclaration9<>>
{
    std::vector<D3DVERTEXELEMENT9> el;   // without the end marker
    uint64_t id = 0;
    explicit Decl9(Device9* d) : Obj(d) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DVertexDeclaration9)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** pp) override { return Obj::GetDevice(pp); }
    HRESULT STDMETHODCALLTYPE GetDeclaration(D3DVERTEXELEMENT9* out, UINT* n) override
    {
        if (!n) return D3DERR_INVALIDCALL;
        if (out) { memcpy(out, el.data(), el.size() * sizeof el[0]); out[el.size()] = D3DDECL_END(); }
        *n = UINT(el.size() + 1);
        return D3D_OK;
    }
};

// A compiled variant of a shader.
inline std::atomic<uint64_t> g_variantIds{ 0 };
struct Variant
{
    uint64_t id = ++g_variantIds;   // unique for the session (addresses are reused)
    uint64_t key = 0;
    std::vector<uint8_t> code;   // SM5 bytecode; empty when the translation failed
    sm3::Info info;
};

template <class Stub, bool Pixel>
struct Shader9 : Obj<Stub>
{
    std::vector<uint32_t> code;
    uint64_t hash = 0;
    sm3::Info info;              // from a first translation, for bindings
    std::vector<std::unique_ptr<Variant>> variants;
    explicit Shader9(Device9* d) : Obj<Stub>(d) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown) || riid == (Pixel ? __uuidof(IDirect3DPixelShader9) : __uuidof(IDirect3DVertexShader9))) { *pp = this; this->AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** pp) override { return Obj<Stub>::GetDevice(pp); }
    HRESULT STDMETHODCALLTYPE GetFunction(void* out, UINT* size) override
    {
        if (!size) return D3DERR_INVALIDCALL;
        if (out) memcpy(out, code.data(), code.size() * 4);
        *size = UINT(code.size() * 4);
        return D3D_OK;
    }
    const Variant* Get(uint64_t key, const sm3::Options& o)
    {
        for (auto& v : variants) if (v->key == key) return v.get();
        auto v = std::make_unique<Variant>();
        v->key = key;
        std::string hlsl, err;
        LARGE_INTEGER t0, t1, f; QueryPerformanceCounter(&t0);
        if (!sm3::Translate(code.data(), code.size(), o, hlsl, v->info, err)) Log("d3d12: shader %016llx: translation failed: %s", hash, err.c_str());
        else if (g_compile)
        {
            ID3DBlob *b = nullptr, *m = nullptr;
            if (SUCCEEDED(g_compile(hlsl.data(), hlsl.size(), "d9", nullptr, nullptr, "main", Pixel ? "ps_5_0" : "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, &m)))
                v->code.assign(static_cast<uint8_t*>(b->GetBufferPointer()), static_cast<uint8_t*>(b->GetBufferPointer()) + b->GetBufferSize());
            else Log("d3d12: shader %016llx: compile failed: %.300s", hash, m ? static_cast<char*>(m->GetBufferPointer()) : "?");
            if (b) b->Release();
            if (m) m->Release();
        }
        QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
        g_stats.shadersCompiled++;
        g_stats.shaderMs += uint64_t((t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart);
        variants.push_back(std::move(v));
        return variants.back().get();
    }
};
using Vs9 = Shader9<SDirect3DVertexShader9<>, false>;
using Ps9 = Shader9<SDirect3DPixelShader9<>, true>;

struct Query9 final : Obj<SDirect3DQuery9<>>
{
    D3DQUERYTYPE type = D3DQUERYTYPE_EVENT;
    UINT slot = 0;               // occlusion: index in the query heap
    uint64_t fence = 0;          // submission that ends it; 0 = never issued
    bool begun = false;
    uint64_t issueSeq = 0;       // threaded: the chunk holding the last Issue
    bool flushAsked = false;
    explicit Query9(Device9* d) : Obj(d) {}
    ~Query9() override;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DQuery9)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** pp) override { return Obj::GetDevice(pp); }
    D3DQUERYTYPE STDMETHODCALLTYPE GetType() override { return type; }
    DWORD STDMETHODCALLTYPE GetDataSize() override { return type == D3DQUERYTYPE_EVENT ? sizeof(BOOL) : sizeof(DWORD); }
    HRESULT STDMETHODCALLTYPE Issue(DWORD flags) override;
    HRESULT STDMETHODCALLTYPE GetData(void* data, DWORD size, DWORD flags) override;
};

// ---------------------------------------------------------------- pipeline state key

#pragma pack(push, 1)
struct PsoKey
{
    uint64_t vsHash, vsKey, psHash, psKey;   // bytecode and variant: a shader made again gets its old pipeline states
    uint64_t layout;              // declaration id
    uint32_t blend;               // enable 1, src 5, dst 5, op 3, srcA 5, dstA 5, opA 3, separate 1
    uint16_t writeMask;           // 4 bits per render target
    uint8_t zEnable, zWrite, zFunc, stencil, twoSided, sFunc, sFail, sZFail, sPass, cFunc, cFail, cZFail, cPass, sRead, sWrite;
    uint8_t fill, cull, multisample, aaLine, alphaToCoverage, topo, samples, numRt;
    int32_t depthBias; float slopeBias;
    DXGI_FORMAT rtv[4]; DXGI_FORMAT dsv;
};
#pragma pack(pop)

struct PsoKeyHash { size_t operator()(const PsoKey& k) const { return size_t(FastHash(&k, sizeof k)); } };
struct PsoKeyEq { bool operator()(const PsoKey& a, const PsoKey& b) const { return memcmp(&a, &b, sizeof a) == 0; } };

// ---------------------------------------------------------------- command stream

// Threaded mode (g_threaded): the calling thread records the device calls into chunks of
// packets, and one worker thread replays them on this device, building the D3D12 command
// lists. The caller then pays for a copy of each call's arguments, not for the D3D12 work.
//  - A packet is a callable placed in a chunk; it runs on the worker in order.
//  - Objects a chunk names get one reference per chunk, dropped after the chunk ran.
//  - Calls that answer from device state (Get*, readbacks, Reset) wait for the worker first;
//    render targets are mirrored so GetRenderTarget does not.
//  - Dynamic buffers are renamed by the caller; a version is reused only after the worker has
//    passed the chunk that retired it and the GPU has passed its fence.
//  - The caller stays at most one frame ahead of the worker.
inline bool g_threaded = false;
inline thread_local bool t_onWorker = false;
inline thread_local const void* t_held = nullptr;   // the device whose lock this thread holds for a whole chunk

class Device9;
struct DevLock
{
    Device9* d;
    explicit DevLock(Device9* x);
    ~DevLock();
    DevLock(const DevLock&) = delete;
    DevLock& operator=(const DevLock&) = delete;
};

class Cs
{
public:
    struct Pkt { void (*fn)(uint8_t* p, bool run); uint32_t size, pad; };
    struct Chunk { std::unique_ptr<uint8_t[]> mem; size_t cap = 0, used = 0; std::vector<IUnknown*> refs; uint64_t seq = 0; };
    static constexpr size_t ChunkBytes = 64 * 1024;

    SRWLOCK rec = SRWLOCK_INIT;            // recording: any calling thread, one at a time
    Chunk* cur = nullptr;
    IUnknown* refCache[256]{};
    uint64_t submitted = 0;                // under rec
    std::atomic<uint64_t> executed{ 0 };   // written under qm
    std::atomic<uint64_t> framesQueued{ 0 }, framesDone{ 0 };
    std::mutex qm;
    std::condition_variable qcv, dcv;
    std::deque<Chunk*> queue;
    std::vector<Chunk*> pool;
    bool stop = false;
    std::atomic<int> waiters{ 0 };         // calling threads waiting for the device lock
    std::atomic<bool> deleteDev{ false };  // the last device reference went on the worker
    std::thread thread;
    std::atomic<uint64_t> chunks{ 0 }, waits{ 0 }, waitNs{ 0 };   // statistics: chunks, caller waits and their time

    ~Cs()
    {
        auto drop = [](Chunk* k)
        {
            for (uint8_t *p = k->mem.get(), *e = p + k->used; p < e;) { auto* h = reinterpret_cast<Pkt*>(p); uint32_t n = h->size; h->fn(p, false); p += n; }
            for (auto* o : k->refs) o->Release();
            delete k;
        };
        if (cur) drop(cur);
        for (auto* k : queue) drop(k);
        for (auto* k : pool) delete k;
    }

    template <class T> static constexpr size_t Head() { return (sizeof(Pkt) + sizeof(T) + 15) & ~size_t(15); }
    template <class T> static void Thunk(uint8_t* p, bool run)
    {
        T* o = std::launder(reinterpret_cast<T*>(p + sizeof(Pkt)));
        if (run)
        {
            if constexpr (std::is_invocable_v<T&, const uint8_t*>) (*o)(p + Head<T>());
            else (*o)();
        }
        o->~T();
    }
    // Callers hold rec. The packet is placed before its references are taken, so both land in
    // the same chunk.
    template <class F> void Put(std::initializer_list<IUnknown*> refs, F&& f, const void* extra = nullptr, size_t n = 0)
    {
        using T = std::decay_t<F>;
        static_assert(alignof(T) <= 16);
        size_t need = Head<T>() + ((n + 15) & ~size_t(15));
        if (!cur || cur->used + need > cur->cap) { Submit(); cur = NewChunk(need); }
        uint8_t* p = cur->mem.get() + cur->used;
        new (p) Pkt{ &Thunk<T>, uint32_t(need), 0 };
        new (p + sizeof(Pkt)) T(std::forward<F>(f));
        if (n) memcpy(p + Head<T>(), extra, n);
        cur->used += need;
        for (IUnknown* o : refs)
        {
            if (!o) continue;
            size_t i = (reinterpret_cast<uintptr_t>(o) >> 4) & 255;
            if (refCache[i] == o) continue;
            o->AddRef(); cur->refs.push_back(o); refCache[i] = o;
        }
    }
    Chunk* NewChunk(size_t need)
    {
        memset(refCache, 0, sizeof refCache);
        {
            std::lock_guard<std::mutex> l(qm);
            for (size_t i = pool.size(); i-- > 0;)
                if (pool[i]->cap >= need) { Chunk* k = pool[i]; pool.erase(pool.begin() + ptrdiff_t(i)); return k; }
        }
        auto* k = new Chunk;
        k->cap = (std::max)(ChunkBytes, (need + 4095) & ~size_t(4095));
        k->mem.reset(new uint8_t[k->cap]);
        return k;
    }
    void Submit()   // under rec
    {
        if (!cur || !cur->used) return;
        cur->seq = ++submitted;
        { std::lock_guard<std::mutex> l(qm); queue.push_back(cur); }
        cur = nullptr;
        memset(refCache, 0, sizeof refCache);
        qcv.notify_one();
        chunks++; g_stats.csChunks++;
    }
    void Flush() { AcquireSRWLockExclusive(&rec); Submit(); ReleaseSRWLockExclusive(&rec); }
    void Kick() { if (TryAcquireSRWLockExclusive(&rec)) { Submit(); ReleaseSRWLockExclusive(&rec); } }
    uint64_t Next() const { return submitted + 1; }   // under rec: the chunk being recorded
    // Wait until the worker has run chunk seq (everything recorded so far for UINT64_MAX).
    // Never called with the device lock or rec held.
    void WaitFor(uint64_t seq)
    {
        AcquireSRWLockExclusive(&rec);
        if (seq > submitted) { Submit(); seq = (std::min)(seq, submitted); }
        ReleaseSRWLockExclusive(&rec);
        if (executed.load(std::memory_order_acquire) >= seq) return;
        waits++; g_stats.csWaits++;
        auto t0 = std::chrono::steady_clock::now();
        std::unique_lock<std::mutex> l(qm);
        dcv.wait(l, [&] { return executed.load(std::memory_order_acquire) >= seq; });
        uint64_t ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        waitNs += ns; g_stats.csWaitNs += ns;
    }
    void Drain() { WaitFor(UINT64_MAX); }
    void WaitFrames(uint64_t n)
    {
        if (framesDone.load(std::memory_order_acquire) >= n) return;
        auto t0 = std::chrono::steady_clock::now();
        std::unique_lock<std::mutex> l(qm);
        dcv.wait(l, [&] { return framesDone.load(std::memory_order_acquire) >= n; });
        uint64_t ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        waitNs += ns; g_stats.csWaitNs += ns;
    }
    Chunk* Pop()
    {
        std::unique_lock<std::mutex> l(qm);
        qcv.wait(l, [&] { return stop || !queue.empty(); });
        if (queue.empty()) return nullptr;
        Chunk* k = queue.front(); queue.pop_front();
        return k;
    }
    static void Run(Chunk* k)
    {
        for (uint8_t *p = k->mem.get(), *e = p + k->used; p < e;) { auto* h = reinterpret_cast<Pkt*>(p); uint32_t n = h->size; h->fn(p, true); p += n; }
    }
    void Done(Chunk* k)
    {
        for (auto* o : k->refs) o->Release();
        k->refs.clear();
        k->used = 0;
        { std::lock_guard<std::mutex> l(qm); executed.store(k->seq, std::memory_order_release); pool.push_back(k); }
        dcv.notify_all();
    }
    void Stop()
    {
        Drain();
        { std::lock_guard<std::mutex> l(qm); stop = true; }
        qcv.notify_all();
        if (thread.joinable()) thread.join();
    }
};
struct RecGuard
{
    Cs* c;
    explicit RecGuard(Cs* x) : c(x) { AcquireSRWLockExclusive(&c->rec); }
    ~RecGuard() { ReleaseSRWLockExclusive(&c->rec); }
    RecGuard(const RecGuard&) = delete;
    RecGuard& operator=(const RecGuard&) = delete;
};

// ---------------------------------------------------------------- parallel command lists

// With g_listThreads > 0 the thread that runs the device (the worker, or the caller in
// immediate mode) does not call D3D12 list methods itself. It records them as data into
// segments of a few hundred draws; emitter threads replay each segment into a command list of
// its own, and Submit executes the lists in order. The recording thread keeps everything that
// depends on order (state, transitions, descriptor and upload allocation); the emitters only
// pay the driver's cost of building the lists.
inline int g_listThreads = 0;

class CmdRec
{
public:
    ID3D12GraphicsCommandList* direct = nullptr;   // set: calls go straight to this list
    uint32_t draws = 0;
    void Clear() { used = 0; draws = 0; }
    bool Empty() const { return used == 0; }

    void SetPipelineState(ID3D12PipelineState* p) { if (direct) return direct->SetPipelineState(p); Put<PPtr>(kPso)->p = p; }
    void SetGraphicsRootSignature(ID3D12RootSignature* r) { if (direct) return direct->SetGraphicsRootSignature(r); Put<PPtr>(kRoot)->p = r; }
    void IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY t) { if (direct) return direct->IASetPrimitiveTopology(t); Put<PU>(kTopo)->a = UINT(t); }
    void IASetVertexBuffers(UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v)
    {
        if (direct) return direct->IASetVertexBuffers(start, n, v);
        auto* o = Put<PUU>(kVb, n * sizeof *v); o->a = start; o->b = n; memcpy(Extra(o), v, n * sizeof *v);
    }
    void IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW* v) { if (direct) return direct->IASetIndexBuffer(v); Put<D3D12_INDEX_BUFFER_VIEW>(kIb)[0] = *v; }
    void RSSetViewports(UINT n, const D3D12_VIEWPORT* v) { if (direct) return direct->RSSetViewports(n, v); auto* o = Put<PU>(kVp, n * sizeof *v); o->a = n; memcpy(Extra(o), v, n * sizeof *v); }
    void RSSetScissorRects(UINT n, const D3D12_RECT* r) { if (direct) return direct->RSSetScissorRects(n, r); auto* o = Put<PU>(kSc, n * sizeof *r); o->a = n; memcpy(Extra(o), r, n * sizeof *r); }
    void OMSetRenderTargets(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* h, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* ds)
    {
        if (direct) return direct->OMSetRenderTargets(n, h, single, ds);
        UINT m = single ? (n ? 1 : 0) : n;
        auto* o = Put<PRt>(kRt, m * sizeof *h); o->n = n; o->single = single; o->ds = ds ? *ds : D3D12_CPU_DESCRIPTOR_HANDLE{}; o->hasDs = ds != nullptr;
        if (m) memcpy(Extra(o), h, m * sizeof *h);
    }
    void OMSetStencilRef(UINT r) { if (direct) return direct->OMSetStencilRef(r); Put<PU>(kStRef)->a = r; }
    void OMSetBlendFactor(const FLOAT f[4]) { if (direct) return direct->OMSetBlendFactor(f); memcpy(Put<PF4>(kBlendF)->f, f, 16); }
    void SetGraphicsRootConstantBufferView(UINT p, D3D12_GPU_VIRTUAL_ADDRESS a) { if (direct) return direct->SetGraphicsRootConstantBufferView(p, a); auto* o = Put<PU64>(kCbv); o->a = p; o->v = a; }
    void SetGraphicsRootDescriptorTable(UINT p, D3D12_GPU_DESCRIPTOR_HANDLE h) { if (direct) return direct->SetGraphicsRootDescriptorTable(p, h); auto* o = Put<PU64>(kTable); o->a = p; o->v = h.ptr; }
    void SetGraphicsRoot32BitConstants(UINT p, UINT n, const void* d, UINT off)
    {
        if (direct) return direct->SetGraphicsRoot32BitConstants(p, n, d, off);
        auto* o = Put<PUUU>(kRoot32, n * 4); o->a = p; o->b = n; o->c = off; memcpy(Extra(o), d, n * 4);
    }
    void DrawInstanced(UINT v, UINT i, UINT sv, UINT si)
    {
        draws++;
        if (direct) return direct->DrawInstanced(v, i, sv, si);
        auto* o = Put<PDraw>(kDraw); o->a = v; o->b = i; o->c = sv; o->d = 0; o->e = si;
    }
    void DrawIndexedInstanced(UINT n, UINT i, UINT si, INT base, UINT sinst)
    {
        draws++;
        if (direct) return direct->DrawIndexedInstanced(n, i, si, base, sinst);
        auto* o = Put<PDraw>(kDrawIdx); o->a = n; o->b = i; o->c = si; o->d = base; o->e = sinst;
    }
    void ResourceBarrier(UINT n, const D3D12_RESOURCE_BARRIER* b) { if (direct) return direct->ResourceBarrier(n, b); auto* o = Put<PU>(kBarrier, n * sizeof *b); o->a = n; memcpy(Extra(o), b, n * sizeof *b); }
    void ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT c[4], UINT n, const D3D12_RECT* r)
    {
        if (direct) return direct->ClearRenderTargetView(h, c, n, r);
        auto* o = Put<PClear>(kClearRt, n * sizeof *r); o->h = h; memcpy(o->c, c, 16); o->n = n; if (n) memcpy(Extra(o), r, n * sizeof *r);
    }
    void ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT z, UINT8 s, UINT n, const D3D12_RECT* r)
    {
        if (direct) return direct->ClearDepthStencilView(h, f, z, s, n, r);
        auto* o = Put<PClear>(kClearDs, n * sizeof *r); o->h = h; o->c[0] = z; o->flags = UINT(f); o->stencil = s; o->n = n; if (n) memcpy(Extra(o), r, n * sizeof *r);
    }
    void CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box)
    {
        if (direct) return direct->CopyTextureRegion(dst, x, y, z, src, box);
        auto* o = Put<PCopyTex>(kCopyTex); o->dst = *dst; o->src = *src; o->x = x; o->y = y; o->z = z; o->hasBox = box != nullptr; if (box) o->box = *box;
    }
    void CopyBufferRegion(ID3D12Resource* d, UINT64 dOff, ID3D12Resource* s, UINT64 sOff, UINT64 n)
    {
        if (direct) return direct->CopyBufferRegion(d, dOff, s, sOff, n);
        auto* o = Put<PCopyBuf>(kCopyBuf); o->d = d; o->s = s; o->dOff = dOff; o->sOff = sOff; o->n = n;
    }
    void CopyResource(ID3D12Resource* d, ID3D12Resource* s) { if (direct) return direct->CopyResource(d, s); auto* o = Put<PCopyBuf>(kCopyRes); o->d = d; o->s = s; }
    void ResolveSubresource(ID3D12Resource* d, UINT ds, ID3D12Resource* s, UINT ss, DXGI_FORMAT f)
    {
        if (direct) return direct->ResolveSubresource(d, ds, s, ss, f);
        auto* o = Put<PCopyBuf>(kResolve); o->d = d; o->s = s; o->dOff = ds; o->sOff = ss; o->n = UINT64(f);
    }
    void BeginQuery(ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i) { if (direct) return direct->BeginQuery(h, t, i); auto* o = Put<PQuery>(kBeginQ); o->h = h; o->t = t; o->i = i; }
    void EndQuery(ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i) { if (direct) return direct->EndQuery(h, t, i); auto* o = Put<PQuery>(kEndQ); o->h = h; o->t = t; o->i = i; }
    void ResolveQueryData(ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i, UINT n, ID3D12Resource* d, UINT64 off)
    {
        if (direct) return direct->ResolveQueryData(h, t, i, n, d, off);
        auto* o = Put<PQuery>(kResolveQ); o->h = h; o->t = t; o->i = i; o->n = n; o->d = d; o->off = off;
    }

    // Issues the recorded commands on l (any thread; the recorder is not touched meanwhile).
    void Replay(ID3D12GraphicsCommandList* l) const
    {
        for (const uint8_t *p = mem.get(), *e = p + used; p < e;)
        {
            const Hdr& h = *reinterpret_cast<const Hdr*>(p);
            const uint8_t* b = p + sizeof(Hdr);
            p += h.size;
            switch (h.op)
            {
            case kPso: l->SetPipelineState(static_cast<ID3D12PipelineState*>(As<PPtr>(b)->p)); break;
            case kRoot: l->SetGraphicsRootSignature(static_cast<ID3D12RootSignature*>(As<PPtr>(b)->p)); break;
            case kTopo: l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY(As<PU>(b)->a)); break;
            case kVb: { auto* o = As<PUU>(b); l->IASetVertexBuffers(o->a, o->b, reinterpret_cast<const D3D12_VERTEX_BUFFER_VIEW*>(Extra(o))); break; }
            case kIb: l->IASetIndexBuffer(As<D3D12_INDEX_BUFFER_VIEW>(b)); break;
            case kVp: { auto* o = As<PU>(b); l->RSSetViewports(o->a, reinterpret_cast<const D3D12_VIEWPORT*>(Extra(o))); break; }
            case kSc: { auto* o = As<PU>(b); l->RSSetScissorRects(o->a, reinterpret_cast<const D3D12_RECT*>(Extra(o))); break; }
            case kRt:
            {
                auto* o = As<PRt>(b);
                l->OMSetRenderTargets(o->n, o->n ? reinterpret_cast<const D3D12_CPU_DESCRIPTOR_HANDLE*>(Extra(o)) : nullptr, o->single, o->hasDs ? &o->ds : nullptr);
                break;
            }
            case kStRef: l->OMSetStencilRef(As<PU>(b)->a); break;
            case kBlendF: l->OMSetBlendFactor(As<PF4>(b)->f); break;
            case kCbv: { auto* o = As<PU64>(b); l->SetGraphicsRootConstantBufferView(o->a, o->v); break; }
            case kTable: { auto* o = As<PU64>(b); l->SetGraphicsRootDescriptorTable(o->a, { o->v }); break; }
            case kRoot32: { auto* o = As<PUUU>(b); l->SetGraphicsRoot32BitConstants(o->a, o->b, Extra(o), o->c); break; }
            case kDraw: { auto* o = As<PDraw>(b); l->DrawInstanced(o->a, o->b, o->c, o->e); break; }
            case kDrawIdx: { auto* o = As<PDraw>(b); l->DrawIndexedInstanced(o->a, o->b, o->c, o->d, o->e); break; }
            case kBarrier: { auto* o = As<PU>(b); l->ResourceBarrier(o->a, reinterpret_cast<const D3D12_RESOURCE_BARRIER*>(Extra(o))); break; }
            case kClearRt: { auto* o = As<PClear>(b); l->ClearRenderTargetView(o->h, o->c, o->n, o->n ? reinterpret_cast<const D3D12_RECT*>(Extra(o)) : nullptr); break; }
            case kClearDs:
            {
                auto* o = As<PClear>(b);
                l->ClearDepthStencilView(o->h, D3D12_CLEAR_FLAGS(o->flags), o->c[0], o->stencil, o->n, o->n ? reinterpret_cast<const D3D12_RECT*>(Extra(o)) : nullptr);
                break;
            }
            case kCopyTex: { auto* o = As<PCopyTex>(b); l->CopyTextureRegion(&o->dst, o->x, o->y, o->z, &o->src, o->hasBox ? &o->box : nullptr); break; }
            case kCopyBuf: { auto* o = As<PCopyBuf>(b); l->CopyBufferRegion(o->d, o->dOff, o->s, o->sOff, o->n); break; }
            case kCopyRes: { auto* o = As<PCopyBuf>(b); l->CopyResource(o->d, o->s); break; }
            case kResolve: { auto* o = As<PCopyBuf>(b); l->ResolveSubresource(o->d, UINT(o->dOff), o->s, UINT(o->sOff), DXGI_FORMAT(o->n)); break; }
            case kBeginQ: { auto* o = As<PQuery>(b); l->BeginQuery(o->h, o->t, o->i); break; }
            case kEndQ: { auto* o = As<PQuery>(b); l->EndQuery(o->h, o->t, o->i); break; }
            case kResolveQ: { auto* o = As<PQuery>(b); l->ResolveQueryData(o->h, o->t, o->i, o->n, o->d, o->off); break; }
            }
        }
    }

private:
    enum Op : uint16_t { kPso, kRoot, kTopo, kVb, kIb, kVp, kSc, kRt, kStRef, kBlendF, kCbv, kTable, kRoot32, kDraw, kDrawIdx, kBarrier,
                         kClearRt, kClearDs, kCopyTex, kCopyBuf, kCopyRes, kResolve, kBeginQ, kEndQ, kResolveQ };
    struct Hdr { uint16_t op, pad; uint32_t size; };
    struct PPtr { void* p; };
    struct PU { UINT a; };
    struct PUU { UINT a, b; };
    struct PUUU { UINT a, b, c; };
    struct PU64 { UINT a; UINT64 v; };
    struct PF4 { FLOAT f[4]; };
    struct PDraw { UINT a, b, c; INT d; UINT e; };
    struct PRt { UINT n; BOOL single; D3D12_CPU_DESCRIPTOR_HANDLE ds; bool hasDs; };
    struct PClear { D3D12_CPU_DESCRIPTOR_HANDLE h; FLOAT c[4]; UINT flags, n; UINT8 stencil; };
    struct PCopyTex { D3D12_TEXTURE_COPY_LOCATION dst, src; UINT x, y, z; bool hasBox; D3D12_BOX box; };
    struct PCopyBuf { ID3D12Resource *d, *s; UINT64 dOff, sOff, n; };
    struct PQuery { ID3D12QueryHeap* h; D3D12_QUERY_TYPE t; UINT i, n; ID3D12Resource* d; UINT64 off; };

    std::unique_ptr<uint8_t[]> mem;
    size_t cap = 0, used = 0;

    template <class T> static constexpr size_t Body() { return (sizeof(T) + 7) & ~size_t(7); }
    template <class T> static uint8_t* Extra(T* o) { return reinterpret_cast<uint8_t*>(o) + Body<T>(); }
    template <class T> static const uint8_t* Extra(const T* o) { return reinterpret_cast<const uint8_t*>(o) + Body<T>(); }
    template <class T> static const T* As(const uint8_t* b) { return reinterpret_cast<const T*>(b); }
    template <class T> T* Put(Op op, size_t extra = 0)
    {
        static_assert(std::is_trivially_copyable_v<T> && alignof(T) <= 8);
        size_t need = sizeof(Hdr) + Body<T>() + ((extra + 7) & ~size_t(7));
        if (used + need > cap) Grow(used + need);
        uint8_t* p = mem.get() + used;
        used += need;
        *reinterpret_cast<Hdr*>(p) = { uint16_t(op), 0, uint32_t(need) };
        return reinterpret_cast<T*>(p + sizeof(Hdr));
    }
    void Grow(size_t need)
    {
        size_t n = (std::max)(need, (std::max)(cap * 2, size_t(256 * 1024)));
        std::unique_ptr<uint8_t[]> m(new uint8_t[n]);
        if (used) memcpy(m.get(), mem.get(), used);
        mem = std::move(m); cap = n;
    }
};

// A segment: recorded commands and the list they become.
struct Seg
{
    CmdRec cmds;
    ComPtr<ID3D12GraphicsCommandList> list;
    UINT frame = 0;
};

// Emitter threads: each takes the next segment, replays it into its list with the allocator
// it owns for the segment's frame slot, and closes the list.
class Emitters
{
public:
    static constexpr UINT MaxThreads = 8;
    ID3D12Device* dev = nullptr;
    ID3D12RootSignature* root = nullptr;
    ID3D12DescriptorHeap* heaps[2]{};
    ComPtr<ID3D12CommandAllocator> alloc[3][MaxThreads];   // [frame slot][thread]

    bool Start(UINT n)
    {
        n = (std::min)(n, MaxThreads);
        for (auto& f : alloc)
            for (UINT i = 0; i < n; i++)
                if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f[i])))) return false;
        for (UINT i = 0; i < n; i++) th.emplace_back([this, i] { Loop(i); });
        count = n;
        return true;
    }
    void Stop()
    {
        { std::lock_guard<std::mutex> l(m); stop = true; }
        cv.notify_all();
        for (auto& t : th) t.join();
        th.clear();
    }
    void Push(Seg* s)
    {
        { std::lock_guard<std::mutex> l(m); q.push_back(s); pending++; }
        cv.notify_one();
    }
    void WaitAll()
    {
        for (int spin = 0; spin < 2000 && pending.load(std::memory_order_acquire); spin++) YieldProcessor();
        if (!pending.load(std::memory_order_acquire)) return;
        std::unique_lock<std::mutex> l(m);
        done.wait(l, [&] { return pending.load(std::memory_order_acquire) == 0; });
    }
    void ResetFrame(UINT f) { for (UINT i = 0; i < count; i++) alloc[f][i]->Reset(); }
    UINT Count() const { return count; }

private:
    std::vector<std::thread> th;
    UINT count = 0;
    std::mutex m;
    std::condition_variable cv, done;
    std::deque<Seg*> q;
    std::atomic<int> pending{ 0 };
    bool stop = false;

    void Loop(UINT i)
    {
        for (;;)
        {
            Seg* s;
            {
                std::unique_lock<std::mutex> l(m);
                cv.wait(l, [&] { return stop || !q.empty(); });
                if (q.empty()) return;
                s = q.front(); q.pop_front();
            }
            auto t0 = std::chrono::steady_clock::now();
            ID3D12GraphicsCommandList* l = s->list.Get();
            l->Reset(alloc[s->frame][i].Get(), nullptr);
            l->SetDescriptorHeaps(2, heaps);
            l->SetGraphicsRootSignature(root);
            s->cmds.Replay(l);
            l->Close();
            g_stats.emitNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
            bool last;
            { std::lock_guard<std::mutex> g(m); last = --pending == 0; }
            if (last) done.notify_all();
        }
    }
};

// ---------------------------------------------------------------- the device

constexpr UINT Frames = 3;
constexpr UINT SrvPerFrame = 65536;
constexpr UINT SamplerTables = 2048 / 16;
constexpr UINT MaxQueries = 8192;
constexpr UINT VsSamplerBase = 16;   // D3DVERTEXTEXTURESAMPLER0..3 stored at 16..19

class Device9 final : public SDirect3DDevice9<IDirect3DDevice9>
{
public:
    std::atomic<ULONG> refs{ 1 };
    std::recursive_mutex mu;
    Cs* cs = nullptr;              // threaded mode
    ComPtr<Surf9> frontRt[4], frontDs;   // threaded: the targets as the caller last set them
    bool Front() const { return cs && !t_onWorker; }   // a call to record, not to run
    void Sync() { if (Front()) cs->Drain(); }
    void StartCs();
    IDirect3D9* d3d = nullptr;     // the IDirect3D9 that created us (ours), referenced
    IDirect3D9* sys = nullptr;     // the system one, for caps and modes
    UINT adapter = 0;
    D3DDEVTYPE devType = D3DDEVTYPE_HAL;
    D3DDEVICE_CREATION_PARAMETERS cp{};
    D3DPRESENT_PARAMETERS pres{};
    HWND wnd = nullptr;

    // D3D12
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> dxgiAdapter;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12InfoQueue> info;   // debug layer only
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> swap;
    UINT swapCount = 3;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceSignaled = 0;    // last value signalled on the queue
    HANDLE fenceEvent = nullptr;
    struct Frame
    {
        ComPtr<ID3D12CommandAllocator> alloc;
        UploadRing ring;
        uint64_t fence = 0;
        std::vector<ComPtr<IUnknown>> garbage;
        std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> freeSrv, freeRtv, freeDsv;
    } frames[Frames];
    UINT fi = 0;
    ComPtr<ID3D12GraphicsCommandList> cl;
    bool listOpen = false;
    CmdRec cmds;                                   // direct mode: forwards to cl
    CmdRec* rec = &cmds;                           // what List() records into
    Emitters* emit = nullptr;                      // parallel command lists (g_listThreads)
    Seg* seg = nullptr;                            // the segment being recorded
    std::vector<Seg*> segsOpen, segPool;           // pushed and not yet executed; free
    ComPtr<ID3D12CommandAllocator> segInit;        // new segment lists are created on it, then closed
    static constexpr uint32_t SegDraws = 256;      // draws per segment
    CpuHeap cpuSrv, cpuRtv, cpuDsv;
    ComPtr<ID3D12DescriptorHeap> gpuSrv, gpuSmp;
    D3D12_CPU_DESCRIPTOR_HANDLE gpuSrvCpu{}, gpuSmpCpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpuSrvGpu{}, gpuSmpGpu{};
    UINT srvInc = 0, smpInc = 0, srvHead = 0;
    std::unordered_map<uint64_t, UINT> smpTables;    // hash of 16 sampler descs -> table index
    UINT smpNext = 0;
    ComPtr<ID3D12RootSignature> root;
    D3D12_CPU_DESCRIPTOR_HANDLE nullSrv[5]{};          // by sm3 sampler type: [2] 2D, [3] cube, [4] 3D
    ComPtr<ID3D12QueryHeap> occHeap;
    ComPtr<ID3D12Resource> occReadback;
    uint64_t* occData = nullptr;
    std::vector<UINT> occFree;
    ComPtr<ID3D12Resource> zeroVb;                     // (0, 0, 0, 1) for shader inputs the declaration lacks
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    std::unordered_map<PsoKey, ComPtr<ID3D12PipelineState>, PsoKeyHash, PsoKeyEq> psos;
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> blitPsos;
    ComPtr<ID3D12RootSignature> blitRoot;
    std::vector<uint8_t> blitVs, blitPs;

    // back buffer
    ComPtr<Surf9> backBuffer, autoDepth;

    // Direct3D 9 state
    DWORD rs[256]{};
    DWORD ss[20][14]{};
    IDirect3DBaseTexture9* tex[20]{};
    ComPtr<Surf9> rt[4], ds;
    D3DVIEWPORT9 vp{};
    RECT scissor{};
    float vsF[256][4]{}, psF[224][4]{};
    int vsI[16][4]{}, psI[16][4]{};
    BOOL vsB[16]{}, psB[16]{};
    float clipPlane[6][4]{};
    ComPtr<Decl9> decl;
    ComPtr<Vs9> vs;
    ComPtr<Ps9> ps;
    struct Stream { ComPtr<Vb9> vb; UINT off = 0, stride = 0; } streams[16];
    ComPtr<Ib9> ib;
    DWORD fvf = 0;
    D3DMATRIX transforms[512]{};
    BOOL cursorShown = TRUE;
    bool inScene = false;

    // dirty flags
    bool dRt = true, dVp = true, dVb = true, dIb = true, dVsC = true, dPsC = true, dFixed = true, dTex = true, dRoot = true;
    ID3D12PipelineState* curPso = nullptr;
    D3D_PRIMITIVE_TOPOLOGY curTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D12_GPU_VIRTUAL_ADDRESS cbVs = 0, cbPs = 0, cbFixed = 0;
    uint64_t curVsv = 0, curPsv = 0;   // Variant::id of the last draw
    uint8_t stencilRef = 0;
    std::unordered_map<DWORD, ComPtr<Decl9>> fvfDecls;   // SetFVF: one declaration per FVF code
    bool dSmp = true;                                  // sampler tables (dTex: shader resource views)
    bool vsTablesSet = false;                          // vertex-stage tables set in this list
    uint32_t depthMask = 0;                            // pixel samplers holding depth textures (compare)
    uint64_t voShader = 0, voDecl = ~0ull;             // what voUint/voSint were derived from
    uint32_t voUint = 0, voSint = 0;
    PsoKey lastKey{};                                  // the last draw's pipeline state
    ID3D12PipelineState* lastPso = nullptr;
    bool dPso = true;                                  // a render state in the pipeline key changed
    uint64_t lastVsv = 0, lastPsv = 0, lastDecl = ~0ull;   // Variant::id and declaration id the key was built from
    uint8_t lastTopoType = 0;
    uint64_t srvEpoch = 0, srvEpochBound = ~0ull;      // bumped by any transition away from shader reads
    std::shared_ptr<Image> resolveTmp;                 // StretchRect: multisampled source resolved before scaling

    // ------------------------------------------------------------ setup
    HRESULT Init(IDirect3D9* ours, IDirect3D9* system, UINT ad, D3DDEVTYPE type, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS* p);
    void DefaultState();
    HRESULT MakeBackBuffer();
    ~Device9();

    // ------------------------------------------------------------ frame and submission
    void Open();
    uint64_t Submit();                  // executes the open list; returns its fence value
    void WaitFence(uint64_t v);
    void WaitIdle() { WaitFence(Submit()); }
    void NextFrame();
    void DrainDebug();
    void Retire(IUnknown* p) { if (p) frames[fi].garbage.emplace_back(p); }
    uint64_t PendingFence() const { return fenceSignaled + 1; }   // value the open list will signal
    CmdRec* List() { if (!listOpen) Open(); return rec; }
    void StartLists(UINT threads);
    Seg* NewSeg();
    void EndSeg();

    // ------------------------------------------------------------ resources
    void Transition(Tracked& t, UINT sub, D3D12_RESOURCE_STATES s);   // sub = ~0u: all
    void TransitionTo(Tracked& t, UINT sub, D3D12_RESOURCE_STATES s);
    void FlushBarriers() { if (!barriers.empty()) { List()->ResourceBarrier(UINT(barriers.size()), barriers.data()); barriers.clear(); } }
    HRESULT NewImage(std::shared_ptr<Image>& out, D3DRESOURCETYPE type, UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool, UINT samples);
    D3D12_CPU_DESCRIPTOR_HANDLE Rtv(Image& i, UINT sub, bool srgb);
    D3D12_CPU_DESCRIPTOR_HANDLE Dsv(Image& i, UINT sub);
    void FreeImageViews(Image& i);
    void Upload(Image& i, UINT sub, const D3D12_BOX& box, const uint8_t* src, UINT pitch, UINT slice);
    void Readback(Image& i, UINT sub, std::vector<uint8_t>& out, UINT& pitch);
    template <class T> HRESULT MakeTexture(T** out, D3DRESOURCETYPE type, UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool);
    HRESULT MakeSurface(IDirect3DSurface9** out, UINT w, UINT h, D3DFORMAT f, D3DPOOL pool, DWORD usage, UINT samples);
    template <class T> HRESULT MakeBuffer(T** out, UINT size, DWORD usage, D3DPOOL pool, D3DFORMAT fmt, DWORD fvf);
    HRESULT LockBuffer(BufData& b, IUnknown* obj, UINT off, UINT size, void** pp, DWORD flags);
    HRESULT UnlockBuffer(BufData& b, IUnknown* obj);
    void UploadBuffer(BufData& b, UINT off, const uint8_t* src, UINT size);
    HRESULT LockImage(Image& i, UINT level, UINT layer, LockData& lk, const D3D12_BOX& box, DWORD flags, void** bits);
    HRESULT UnlockImage(const std::shared_ptr<Image>& ip, UINT level, UINT layer, LockData& lk);
    UINT QuerySlot() { if (occFree.empty()) return ~0u; UINT s = occFree.back(); occFree.pop_back(); return s; }

    // ------------------------------------------------------------ drawing
    bool PrepareDraw(D3DPRIMITIVETYPE type);
    ID3D12PipelineState* Pso(const PsoKey& k, const Variant* vsv, const Variant* psv, Decl9* d);
    void BindRoot();
    void BindTargets();
    void BindTextures(const sm3::Info& vsi, const sm3::Info& psi);
    void UploadConstants(const Variant* vsv, const Variant* psv);
    DXGI_FORMAT RtFormat(UINT i) const;
    void ClearRect(UINT n, const D3DRECT* rects, std::vector<D3D12_RECT>& out) const;
    HRESULT Blit(Image& src, UINT srcSub, const RECT& sr, Image& dst, UINT dstSub, const RECT& dr, bool linear);
    Image* Resolved(Image& src, UINT sub);

    // ------------------------------------------------------------ IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DDevice9)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = --refs;
        if (!r)
        {
            if (cs && t_onWorker) cs->deleteDev = true;   // the worker deletes us after its chunk
            else delete this;
        }
        else if (Front()) cs->Kick();   // chunk references may hold the rest: let them go
        return r;
    }

    // ------------------------------------------------------------ IDirect3DDevice9
    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override { return D3D_OK; }
    UINT STDMETHODCALLTYPE GetAvailableTextureMem() override;
    HRESULT STDMETHODCALLTYPE EvictManagedResources() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9** pp) override { if (!pp) return D3DERR_INVALIDCALL; *pp = d3d; d3d->AddRef(); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9* c) override;
    HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT, D3DDISPLAYMODE* m) override { return sys->GetAdapterDisplayMode(adapter, m); }
    HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS* p) override { *p = cp; return D3D_OK; }
    BOOL STDMETHODCALLTYPE ShowCursor(BOOL show) override { BOOL o = cursorShown; cursorShown = show; return o; }
    HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS* p) override;
    HRESULT ResetNow(D3DPRESENT_PARAMETERS* p);
    HRESULT STDMETHODCALLTYPE Present(const RECT*, const RECT*, HWND, const RGNDATA*) override;
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT, UINT i, D3DBACKBUFFER_TYPE, IDirect3DSurface9** pp) override
    {
        if (i || !pp) return D3DERR_INVALIDCALL;
        *pp = backBuffer.Get(); backBuffer->AddRef(); return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT, D3DRASTER_STATUS* s) override { s->InVBlank = FALSE; s->ScanLine = 0; return D3D_OK; }
    void STDMETHODCALLTYPE SetGammaRamp(UINT, DWORD, const D3DGAMMARAMP*) override {}
    HRESULT STDMETHODCALLTYPE CreateTexture(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DTexture9** pp, HANDLE*) override;
    HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DVolumeTexture9** pp, HANDLE*) override;
    HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT e, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DCubeTexture9** pp, HANDLE*) override;
    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT size, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9** pp, HANDLE*) override;
    HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT size, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DIndexBuffer9** pp, HANDLE*) override;
    HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD, BOOL, IDirect3DSurface9** pp, HANDLE*) override;
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD, BOOL, IDirect3DSurface9** pp, HANDLE*) override;
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT f, D3DPOOL pool, IDirect3DSurface9** pp, HANDLE*) override;
    HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst, const POINT* dp) override;
    HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9* src, IDirect3DBaseTexture9* dst) override;
    HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9* rt, IDirect3DSurface9* dst) override;
    HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst, const RECT* dr, D3DTEXTUREFILTERTYPE f) override;
    HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9* s, const RECT* r, D3DCOLOR c) override;
    HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD i, IDirect3DSurface9* s) override;
    HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD i, IDirect3DSurface9** pp) override;
    HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9* s) override;
    HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9** pp) override;
    HRESULT STDMETHODCALLTYPE BeginScene() override { inScene = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE EndScene() override { inScene = false; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE Clear(DWORD n, const D3DRECT* rects, DWORD flags, D3DCOLOR c, float z, DWORD s) override;
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE t, const D3DMATRIX* m) override { if (UINT(t) >= 512 || !m) return D3D_OK; if (Front()) { RecGuard rg_(cs); D3DMATRIX x = *m; cs->Put({}, [this, t, x] { SetTransform(t, &x); }); return D3D_OK; } transforms[t] = *m; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE t, D3DMATRIX* m) override { if (UINT(t) >= 512 || !m) return D3DERR_INVALIDCALL; Sync(); *m = transforms[t]; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9* v) override { if (!v) return D3DERR_INVALIDCALL; if (Front()) { RecGuard rg_(cs); D3DVIEWPORT9 x = *v; cs->Put({}, [this, x] { SetViewport(&x); }); return D3D_OK; } vp = *v; dVp = true; dFixed = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9* v) override { if (!v) return D3DERR_INVALIDCALL; Sync(); *v = vp; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9*) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetLight(DWORD, const D3DLIGHT9*) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE LightEnable(DWORD, BOOL) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD i, const float* p) override { if (i >= 6 || !p) return D3DERR_INVALIDCALL; if (Front()) { RecGuard rg_(cs); cs->Put({}, [this, i](const uint8_t* x) { SetClipPlane(i, reinterpret_cast<const float*>(x)); }, p, 16); return D3D_OK; } memcpy(clipPlane[i], p, 16); dFixed = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD i, float* p) override { if (i >= 6 || !p) return D3DERR_INVALIDCALL; Sync(); memcpy(p, clipPlane[i], 16); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE s, DWORD v) override;
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE s, DWORD* v) override { if (UINT(s) >= 256 || !v) return D3DERR_INVALIDCALL; Sync(); *v = rs[s]; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD i, IDirect3DBaseTexture9** pp) override;
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD i, IDirect3DBaseTexture9* t) override;
    HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD, D3DTEXTURESTAGESTATETYPE, DWORD* v) override { if (v) *v = 0; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD, D3DTEXTURESTAGESTATETYPE, DWORD) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD i, D3DSAMPLERSTATETYPE t, DWORD* v) override;
    HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD i, D3DSAMPLERSTATETYPE t, DWORD v) override;
    HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD* passes) override { if (passes) *passes = 1; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT* r) override { if (!r) return D3DERR_INVALIDCALL; if (Front()) { RecGuard rg_(cs); RECT x = *r; cs->Put({}, [this, x] { SetScissorRect(&x); }); return D3D_OK; } scissor = *r; dVp = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetScissorRect(RECT* r) override { if (!r) return D3DERR_INVALIDCALL; Sync(); *r = scissor; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(BOOL) override { return D3D_OK; }
    BOOL STDMETHODCALLTYPE GetSoftwareVertexProcessing() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE t, UINT start, UINT count) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE t, INT base, UINT minIdx, UINT numV, UINT start, UINT count) override;
    HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9* e, IDirect3DVertexDeclaration9** pp) override;
    HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9* d) override { if (Front()) { RecGuard rg_(cs); cs->Put({ d }, [this, d] { SetVertexDeclaration(d); }); return D3D_OK; } DevLock g(this); decl = static_cast<Decl9*>(d); fvf = 0; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9** pp) override { if (!pp) return D3DERR_INVALIDCALL; Sync(); *pp = decl.Get(); if (*pp) (*pp)->AddRef(); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetFVF(DWORD f) override;
    HRESULT STDMETHODCALLTYPE GetFVF(DWORD* f) override { if (!f) return D3DERR_INVALIDCALL; Sync(); *f = fvf; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD* code, IDirect3DVertexShader9** pp) override;
    HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9* s) override { if (Front()) { RecGuard rg_(cs); cs->Put({ s }, [this, s] { SetVertexShader(s); }); return D3D_OK; } DevLock g(this); vs = static_cast<Vs9*>(s); dVsC = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9** pp) override { if (!pp) return D3DERR_INVALIDCALL; Sync(); *pp = vs.Get(); if (*pp) (*pp)->AddRef(); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT r, const float* d, UINT n) override { if (r + n > 256) return D3DERR_INVALIDCALL; if (Front()) { RecGuard rg_(cs); cs->Put({}, [this, r, n](const uint8_t* x) { SetVertexShaderConstantF(r, reinterpret_cast<const float*>(x), n); }, d, n * 16); return D3D_OK; } memcpy(vsF[r], d, n * 16); dVsC = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(UINT r, float* d, UINT n) override { if (r + n > 256) return D3DERR_INVALIDCALL; Sync(); memcpy(d, vsF[r], n * 16); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT r, const int* d, UINT n) override { if (r + n > 16) return D3DERR_INVALIDCALL; if (Front()) { RecGuard rg_(cs); cs->Put({}, [this, r, n](const uint8_t* x) { SetVertexShaderConstantI(r, reinterpret_cast<const int*>(x), n); }, d, n * 16); return D3D_OK; } memcpy(vsI[r], d, n * 16); dVsC = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(UINT r, int* d, UINT n) override { if (r + n > 16) return D3DERR_INVALIDCALL; Sync(); memcpy(d, vsI[r], n * 16); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT r, const BOOL* d, UINT n) override { if (r + n > 16) return D3DERR_INVALIDCALL; if (Front()) { RecGuard rg_(cs); cs->Put({}, [this, r, n](const uint8_t* x) { SetVertexShaderConstantB(r, reinterpret_cast<const BOOL*>(x), n); }, d, n * 4); return D3D_OK; } memcpy(&vsB[r], d, n * 4); dVsC = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(UINT r, BOOL* d, UINT n) override { if (r + n > 16) return D3DERR_INVALIDCALL; Sync(); memcpy(d, &vsB[r], n * 4); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetStreamSource(UINT i, IDirect3DVertexBuffer9* b, UINT off, UINT stride) override;
    HRESULT STDMETHODCALLTYPE GetStreamSource(UINT i, IDirect3DVertexBuffer9** pp, UINT* off, UINT* stride) override;
    HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9* b) override { if (Front()) { RecGuard rg_(cs); cs->Put({ b }, [this, b] { SetIndices(b); }); return D3D_OK; } DevLock g(this); ib = static_cast<Ib9*>(b); dIb = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9** pp) override { if (!pp) return D3DERR_INVALIDCALL; Sync(); *pp = ib.Get(); if (*pp) (*pp)->AddRef(); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD* code, IDirect3DPixelShader9** pp) override;
    HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9* s) override { if (Front()) { RecGuard rg_(cs); cs->Put({ s }, [this, s] { SetPixelShader(s); }); return D3D_OK; } DevLock g(this); ps = static_cast<Ps9*>(s); dPsC = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9** pp) override { if (!pp) return D3DERR_INVALIDCALL; Sync(); *pp = ps.Get(); if (*pp) (*pp)->AddRef(); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT r, const float* d, UINT n) override { if (r + n > 224) return D3DERR_INVALIDCALL; if (Front()) { RecGuard rg_(cs); cs->Put({}, [this, r, n](const uint8_t* x) { SetPixelShaderConstantF(r, reinterpret_cast<const float*>(x), n); }, d, n * 16); return D3D_OK; } memcpy(psF[r], d, n * 16); dPsC = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(UINT r, float* d, UINT n) override { if (r + n > 224) return D3DERR_INVALIDCALL; Sync(); memcpy(d, psF[r], n * 16); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT r, const int* d, UINT n) override { if (r + n > 16) return D3DERR_INVALIDCALL; if (Front()) { RecGuard rg_(cs); cs->Put({}, [this, r, n](const uint8_t* x) { SetPixelShaderConstantI(r, reinterpret_cast<const int*>(x), n); }, d, n * 16); return D3D_OK; } memcpy(psI[r], d, n * 16); dPsC = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(UINT r, int* d, UINT n) override { if (r + n > 16) return D3DERR_INVALIDCALL; Sync(); memcpy(d, psI[r], n * 16); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT r, const BOOL* d, UINT n) override { if (r + n > 16) return D3DERR_INVALIDCALL; if (Front()) { RecGuard rg_(cs); cs->Put({}, [this, r, n](const uint8_t* x) { SetPixelShaderConstantB(r, reinterpret_cast<const BOOL*>(x), n); }, d, n * 4); return D3D_OK; } memcpy(&psB[r], d, n * 4); dPsC = true; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(UINT r, BOOL* d, UINT n) override { if (r + n > 16) return D3DERR_INVALIDCALL; Sync(); memcpy(d, &psB[r], n * 4); return D3D_OK; }
    HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE t, IDirect3DQuery9** pp) override;
};

// The IDirect3D9 handed to shaderapidx9: everything from the system object, except that
// CreateDevice makes a D3D12 device (falling back to the system device if that fails) and
// format checks answer for the formats the D3D12 device has.
struct Direct3D9 final : IDirect3D9
{
    std::atomic<ULONG> refs{ 1 };
    IDirect3D9* sys;
    explicit Direct3D9(IDirect3D9* s) : sys(s) {}
    ~Direct3D9() { sys->Release(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3D9)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --refs; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE RegisterSoftwareDevice(void* p) override { return sys->RegisterSoftwareDevice(p); }
    UINT STDMETHODCALLTYPE GetAdapterCount() override { return sys->GetAdapterCount(); }
    HRESULT STDMETHODCALLTYPE GetAdapterIdentifier(UINT a, DWORD f, D3DADAPTER_IDENTIFIER9* id) override { return sys->GetAdapterIdentifier(a, f, id); }
    UINT STDMETHODCALLTYPE GetAdapterModeCount(UINT a, D3DFORMAT f) override { return sys->GetAdapterModeCount(a, f); }
    HRESULT STDMETHODCALLTYPE EnumAdapterModes(UINT a, D3DFORMAT f, UINT m, D3DDISPLAYMODE* d) override { return sys->EnumAdapterModes(a, f, m, d); }
    HRESULT STDMETHODCALLTYPE GetAdapterDisplayMode(UINT a, D3DDISPLAYMODE* d) override { return sys->GetAdapterDisplayMode(a, d); }
    HRESULT STDMETHODCALLTYPE CheckDeviceType(UINT a, D3DDEVTYPE t, D3DFORMAT df, D3DFORMAT bf, BOOL w) override { return sys->CheckDeviceType(a, t, df, bf, w); }
    HRESULT STDMETHODCALLTYPE CheckDeviceFormat(UINT a, D3DDEVTYPE t, D3DFORMAT af, DWORD usage, D3DRESOURCETYPE rt, D3DFORMAT f) override
    {
        if (rt == D3DRTYPE_VERTEXBUFFER || rt == D3DRTYPE_INDEXBUFFER) return sys->CheckDeviceFormat(a, t, af, usage, rt, f);
        const Format* x = Find(f);
        if (!x) return D3DERR_NOTAVAILABLE;
        if ((usage & D3DUSAGE_RENDERTARGET) && (x->depth || x->block)) return D3DERR_NOTAVAILABLE;
        if ((usage & D3DUSAGE_DEPTHSTENCIL) && !x->depth) return D3DERR_NOTAVAILABLE;
        if (f == Fmt_NULL) return (usage & D3DUSAGE_RENDERTARGET) && rt == D3DRTYPE_SURFACE ? D3D_OK : D3DERR_NOTAVAILABLE;
        if (f == Fmt_RAWZ || f == Fmt_DF16 || f == Fmt_DF24) return D3DERR_NOTAVAILABLE;   // vendor paths: report the NVIDIA set (INTZ, D24S8 shadows)
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE CheckDeviceMultiSampleType(UINT a, D3DDEVTYPE t, D3DFORMAT f, BOOL w, D3DMULTISAMPLE_TYPE m, DWORD* q) override { return sys->CheckDeviceMultiSampleType(a, t, f, w, m, q); }
    HRESULT STDMETHODCALLTYPE CheckDepthStencilMatch(UINT a, D3DDEVTYPE t, D3DFORMAT af, D3DFORMAT rf, D3DFORMAT df) override { (void)a; (void)t; (void)af; (void)rf; return Find(df) && Find(df)->depth ? D3D_OK : D3DERR_NOTAVAILABLE; }
    HRESULT STDMETHODCALLTYPE CheckDeviceFormatConversion(UINT a, D3DDEVTYPE t, D3DFORMAT s, D3DFORMAT d) override { return sys->CheckDeviceFormatConversion(a, t, s, d); }
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(UINT a, D3DDEVTYPE t, D3DCAPS9* c) override { return sys->GetDeviceCaps(a, t, c); }
    HMONITOR STDMETHODCALLTYPE GetAdapterMonitor(UINT a) override { return sys->GetAdapterMonitor(a); }
    HRESULT STDMETHODCALLTYPE CreateDevice(UINT a, D3DDEVTYPE t, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS* p, IDirect3DDevice9** pp) override;
};

inline std::atomic<int> g_fallbacks{ 0 }, g_devices{ 0 };

// ---------------------------------------------------------------- object plumbing

template <class B> Obj<B>::Obj(Device9* d) : dev(d), ownsDev(d != nullptr) { if (dev) dev->AddRef(); }
template <class B> Obj<B>::~Obj() { if (dev && ownsDev) dev->Release(); }

inline DevLock::DevLock(Device9* x) : d(x)
{
    if (t_held == x) { d = nullptr; return; }   // the worker, inside a chunk: already locked
    Cs* c = x->cs;
    if (c && !t_onWorker) { c->waiters++; x->mu.lock(); c->waiters--; }   // the worker lets waiting callers in between chunks
    else x->mu.lock();
}
inline DevLock::~DevLock() { if (d) d->mu.unlock(); }

inline void CsWorker(Device9* d)
{
    t_onWorker = true;
    Cs& c = *d->cs;
    for (;;)
    {
        Cs::Chunk* k = c.Pop();
        if (!k) return;
        while (c.waiters.load(std::memory_order_relaxed)) SwitchToThread();
        {
            std::lock_guard<std::recursive_mutex> l(d->mu);
            t_held = d;
            Cs::Run(k);
            t_held = nullptr;
        }
        c.Done(k);
        if (c.deleteDev) { c.thread.detach(); delete d; return; }
    }
}

inline void Device9::StartLists(UINT threads)
{
    DevLock g(this);
    if (listOpen) Submit();
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&segInit)))) return;
    auto* e = new Emitters;
    e->dev = dev.Get(); e->root = root.Get(); e->heaps[0] = gpuSrv.Get(); e->heaps[1] = gpuSmp.Get();
    if (!e->Start(threads)) { e->Stop(); delete e; Log("d3d12: parallel command lists not started"); return; }
    emit = e;
    Log("d3d12: parallel command lists, %u emitter threads", emit->Count());
}

inline Seg* Device9::NewSeg()
{
    Seg* s;
    if (!segPool.empty()) { s = segPool.back(); segPool.pop_back(); }
    else
    {
        s = new Seg;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, segInit.Get(), nullptr, IID_PPV_ARGS(&s->list)))) { delete s; return nullptr; }
        s->list->Close();
    }
    s->cmds.Clear();
    return s;
}

// Hands the segment being recorded to the emitters (empty ones go back to the pool).
inline void Device9::EndSeg()
{
    if (!seg) return;
    if (seg->cmds.Empty()) segPool.push_back(seg);
    else { seg->frame = fi; segsOpen.push_back(seg); emit->Push(seg); }
    seg = nullptr;
    rec = &cmds;
}

inline void Device9::StartCs()
{
    cs = new Cs();
    for (UINT i = 0; i < 4; i++) frontRt[i] = rt[i];
    frontDs = ds;
    cs->thread = std::thread(CsWorker, this);
    Log("d3d12: command stream thread started");
}

// GPU memory is released only after the frames that may still read it are done.
inline Image::~Image() { if (owner && res) { DevLock g(owner); owner->FreeImageViews(*this); } }
inline BufData::~BufData()
{
    if (!owner) return;
    DevLock g(owner);
    owner->Retire(res.Get());
    for (auto& v : versions) owner->Retire(v->res.Get());
}
template <class B> HRESULT STDMETHODCALLTYPE Obj<B>::GetDevice(IDirect3DDevice9** pp)
{
    if (!pp) return D3DERR_INVALIDCALL;
    *pp = dev; dev->AddRef(); return D3D_OK;
}

// ---------------------------------------------------------------- setup

inline HRESULT Device9::Init(IDirect3D9* ours, IDirect3D9* system, UINT ad, D3DDEVTYPE type, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS* p)
{
    d3d = ours; d3d->AddRef();
    sys = system;
    adapter = ad; devType = type;
    cp = { ad, type, focus, flags };
    pres = *p;
    wnd = pres.hDeviceWindow ? pres.hDeviceWindow : focus;
    if (!wnd) return D3DERR_INVALIDCALL;
    if (const char* why = LoadApis()) { Log("d3d12: %s", why); return D3DERR_NOTAVAILABLE; }
    if (FAILED(g_createFactory(IID_PPV_ARGS(&factory)))) { Log("d3d12: no DXGI factory"); return D3DERR_NOTAVAILABLE; }
    // the adapter Direct3D 9 calls `ad`: match it by monitor
    HMONITOR mon = sys->GetAdapterMonitor(ad);
    for (UINT i = 0; !dxgiAdapter; i++)
    {
        ComPtr<IDXGIAdapter1> a;
        if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT o = 0;; o++)
        {
            ComPtr<IDXGIOutput> out;
            if (a->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC od;
            if (SUCCEEDED(out->GetDesc(&od)) && od.Monitor == mon) { dxgiAdapter = a; break; }
        }
    }
    if (!dxgiAdapter) factory->EnumAdapters1(0, &dxgiAdapter);
    if (g_debugLayer)
    {
        using GetDebugFn = HRESULT(WINAPI*)(REFIID, void**);
        auto get = reinterpret_cast<GetDebugFn>(GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12GetDebugInterface"));
        ComPtr<ID3D12Debug> dbg;
        if (get && SUCCEEDED(get(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
        else Log("d3d12: debug layer not available");
    }
    if (FAILED(g_createDevice(dxgiAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) { Log("d3d12: D3D12CreateDevice failed"); return D3DERR_NOTAVAILABLE; }
    if (g_debugLayer && SUCCEEDED(dev.As(&info)))
    {
        // D3D9 gives no clear value at creation: clears of any colour are expected
        D3D12_MESSAGE_ID deny[] = { D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE, D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE };
        D3D12_INFO_QUEUE_FILTER f{};
        f.DenyList.NumIDs = _countof(deny); f.DenyList.pIDList = deny;
        info->AddStorageFilterEntries(&f);
    }
    D3D12_COMMAND_QUEUE_DESC qd{ D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0 };
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return D3DERR_NOTAVAILABLE;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (auto& f : frames)
    {
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.alloc)))) return D3DERR_OUTOFVIDEOMEMORY;
        f.ring.dev = dev.Get();
        if (!f.ring.NewBlock(32ull << 20)) return D3DERR_OUTOFVIDEOMEMORY;
    }
    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames[0].alloc.Get(), nullptr, IID_PPV_ARGS(&cl)))) return D3DERR_NOTAVAILABLE;
    cl->Close();
    if (!cpuSrv.Init(dev.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1 << 18) || !cpuRtv.Init(dev.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1 << 14) || !cpuDsv.Init(dev.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1 << 12))
        return D3DERR_OUTOFVIDEOMEMORY;
    D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, SrvPerFrame * Frames, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&gpuSrv)))) return D3DERR_OUTOFVIDEOMEMORY;
    hd = { D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2048, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&gpuSmp)))) return D3DERR_OUTOFVIDEOMEMORY;
    gpuSrvCpu = gpuSrv->GetCPUDescriptorHandleForHeapStart(); gpuSrvGpu = gpuSrv->GetGPUDescriptorHandleForHeapStart();
    gpuSmpCpu = gpuSmp->GetCPUDescriptorHandleForHeapStart(); gpuSmpGpu = gpuSmp->GetGPUDescriptorHandleForHeapStart();
    srvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    smpInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    // null shader views per texture kind
    for (int t = 2; t <= 4; t++)
    {
        nullSrv[t] = cpuSrv.Alloc();
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (t == 2) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1; }
        else if (t == 3) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; sd.TextureCube.MipLevels = 1; }
        else { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; sd.Texture3D.MipLevels = 1; }
        dev->CreateShaderResourceView(nullptr, &sd, nullSrv[t]);
    }
    // root signature
    {
        D3D12_DESCRIPTOR_RANGE ranges[4] = {
            { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 16, 0, 0, 0 }, { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 16, 0, 0, 0 },
            { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0 }, { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 4, 0, 0, 0 } };
        D3D12_ROOT_PARAMETER rp[7]{};
        for (int i = 0; i < 3; i++) { rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[i].Descriptor.ShaderRegister = i; }
        rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX; rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL; rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        for (int i = 0; i < 4; i++)
        {
            rp[3 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp[3 + i].DescriptorTable = { 1, &ranges[i] };
            rp[3 + i].ShaderVisibility = i < 2 ? D3D12_SHADER_VISIBILITY_PIXEL : D3D12_SHADER_VISIBILITY_VERTEX;
        }
        D3D12_ROOT_SIGNATURE_DESC rd{ 7, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
        ComPtr<ID3DBlob> b, e;
        if (FAILED(g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e)) ||
            FAILED(dev->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&root))))
        { Log("d3d12: root signature failed"); return D3DERR_NOTAVAILABLE; }
    }
    // occlusion queries
    {
        D3D12_QUERY_HEAP_DESC qh{ D3D12_QUERY_HEAP_TYPE_OCCLUSION, MaxQueries, 0 };
        dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&occHeap));
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, MaxQueries * 8, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&occReadback));
        D3D12_RANGE all{ 0, MaxQueries * 8 };
        occReadback->Map(0, &all, reinterpret_cast<void**>(&occData));
        for (UINT i = MaxQueries; i-- > 0;) occFree.push_back(i);
    }
    // missing vertex inputs read (0, 0, 0, 1)
    {
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&zeroVb));
        float* f; zeroVb->Map(0, nullptr, reinterpret_cast<void**>(&f));
        memset(f, 0, 256); f[3] = 1.0f;
        zeroVb->Unmap(0, nullptr);
    }
    // swap chain: flip model, the window's client size unless the parameters give one
    {
        RECT cr; GetClientRect(wnd, &cr);
        if (!pres.BackBufferWidth) pres.BackBufferWidth = (std::max)(1L, cr.right);
        if (!pres.BackBufferHeight) pres.BackBufferHeight = (std::max)(1L, cr.bottom);
        if (pres.BackBufferFormat == D3DFMT_UNKNOWN) pres.BackBufferFormat = D3DFMT_X8R8G8B8;
        if (!pres.BackBufferCount) pres.BackBufferCount = 1;
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = pres.BackBufferWidth; sd.Height = pres.BackBufferHeight; sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc = { 1, 0 }; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = swapCount;
        sd.Scaling = DXGI_SCALING_STRETCH; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        ComPtr<IDXGIFactory5> f5;
        BOOL tearing = FALSE;
        if (SUCCEEDED(factory.As(&f5))) f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof tearing);
        if (!tearing) sd.Flags = 0;
        ComPtr<IDXGISwapChain1> s1;
        if (FAILED(factory->CreateSwapChainForHwnd(queue.Get(), wnd, &sd, nullptr, nullptr, &s1)) || FAILED(s1.As(&swap)))
        { Log("d3d12: swap chain failed"); return D3DERR_NOTAVAILABLE; }
        factory->MakeWindowAssociation(wnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    }
    HRESULT hr = MakeBackBuffer();
    if (FAILED(hr)) return hr;
    DefaultState();
    Log("d3d12: device created, %ux%u, %s", pres.BackBufferWidth, pres.BackBufferHeight, pres.Windowed ? "windowed" : "fullscreen (as a window)");
    return D3D_OK;
}

inline HRESULT Device9::MakeBackBuffer()
{
    IDirect3DSurface9* s = nullptr;
    UINT samples = pres.MultiSampleType >= D3DMULTISAMPLE_2_SAMPLES ? UINT(pres.MultiSampleType) : 1;
    HRESULT hr = MakeSurface(&s, pres.BackBufferWidth, pres.BackBufferHeight, pres.BackBufferFormat, D3DPOOL_DEFAULT, D3DUSAGE_RENDERTARGET, samples);
    if (FAILED(hr)) return hr;
    backBuffer.Attach(static_cast<Surf9*>(s));
    backBuffer->dev->Release(); backBuffer->ownsDev = false;   // owned by the device: no reference back
    autoDepth.Reset();
    if (pres.EnableAutoDepthStencil)
    {
        hr = MakeSurface(&s, pres.BackBufferWidth, pres.BackBufferHeight, pres.AutoDepthStencilFormat, D3DPOOL_DEFAULT, D3DUSAGE_DEPTHSTENCIL, samples);
        if (FAILED(hr)) return hr;
        autoDepth.Attach(static_cast<Surf9*>(s));
        autoDepth->dev->Release(); autoDepth->ownsDev = false;
    }
    rt[0] = backBuffer; for (int i = 1; i < 4; i++) rt[i].Reset();
    ds = autoDepth;
    vp = { 0, 0, pres.BackBufferWidth, pres.BackBufferHeight, 0.0f, 1.0f };
    scissor = { 0, 0, LONG(pres.BackBufferWidth), LONG(pres.BackBufferHeight) };
    dRt = dVp = true;
    return D3D_OK;
}

inline void Device9::DefaultState()
{
    auto f = [](float x) { DWORD d; memcpy(&d, &x, 4); return d; };
    memset(rs, 0, sizeof rs);
    dPso = true;
    rs[D3DRS_ZENABLE] = pres.EnableAutoDepthStencil ? D3DZB_TRUE : D3DZB_FALSE;
    rs[D3DRS_FILLMODE] = D3DFILL_SOLID; rs[D3DRS_SHADEMODE] = D3DSHADE_GOURAUD;
    rs[D3DRS_ZWRITEENABLE] = TRUE; rs[D3DRS_LASTPIXEL] = TRUE;
    rs[D3DRS_SRCBLEND] = D3DBLEND_ONE; rs[D3DRS_DESTBLEND] = D3DBLEND_ZERO; rs[D3DRS_CULLMODE] = D3DCULL_CCW;
    rs[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL; rs[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS; rs[D3DRS_DITHERENABLE] = FALSE;
    rs[D3DRS_FOGTABLEMODE] = D3DFOG_NONE; rs[D3DRS_FOGVERTEXMODE] = D3DFOG_NONE; rs[D3DRS_FOGEND] = f(1.0f); rs[D3DRS_FOGDENSITY] = f(1.0f);
    rs[D3DRS_STENCILFAIL] = rs[D3DRS_STENCILZFAIL] = rs[D3DRS_STENCILPASS] = D3DSTENCILOP_KEEP; rs[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_STENCILMASK] = rs[D3DRS_STENCILWRITEMASK] = 0xFFFFFFFF; rs[D3DRS_TEXTUREFACTOR] = 0xFFFFFFFF;
    rs[D3DRS_CLIPPING] = TRUE; rs[D3DRS_LIGHTING] = TRUE; rs[D3DRS_COLORVERTEX] = TRUE; rs[D3DRS_LOCALVIEWER] = TRUE;
    rs[D3DRS_DIFFUSEMATERIALSOURCE] = D3DMCS_COLOR1; rs[D3DRS_SPECULARMATERIALSOURCE] = D3DMCS_COLOR2;
    rs[D3DRS_POINTSIZE] = f(1.0f); rs[D3DRS_POINTSIZE_MAX] = f(64.0f); rs[D3DRS_POINTSCALE_A] = f(1.0f);
    rs[D3DRS_MULTISAMPLEANTIALIAS] = TRUE; rs[D3DRS_MULTISAMPLEMASK] = 0xFFFFFFFF;
    rs[D3DRS_COLORWRITEENABLE] = rs[D3DRS_COLORWRITEENABLE1] = rs[D3DRS_COLORWRITEENABLE2] = rs[D3DRS_COLORWRITEENABLE3] = 0xF;
    rs[D3DRS_BLENDOP] = rs[D3DRS_BLENDOPALPHA] = D3DBLENDOP_ADD;
    rs[D3DRS_CCW_STENCILFAIL] = rs[D3DRS_CCW_STENCILZFAIL] = rs[D3DRS_CCW_STENCILPASS] = D3DSTENCILOP_KEEP; rs[D3DRS_CCW_STENCILFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_BLENDFACTOR] = 0xFFFFFFFF; rs[D3DRS_SRCBLENDALPHA] = D3DBLEND_ONE; rs[D3DRS_DESTBLENDALPHA] = D3DBLEND_ZERO;
    rs[D3DRS_MINTESSELLATIONLEVEL] = f(1.0f); rs[D3DRS_MAXTESSELLATIONLEVEL] = f(1.0f);
    for (auto& s : ss)
    {
        memset(s, 0, sizeof s);
        s[D3DSAMP_ADDRESSU] = s[D3DSAMP_ADDRESSV] = s[D3DSAMP_ADDRESSW] = D3DTADDRESS_WRAP;
        s[D3DSAMP_MAGFILTER] = s[D3DSAMP_MINFILTER] = D3DTEXF_POINT; s[D3DSAMP_MIPFILTER] = D3DTEXF_NONE;
        s[D3DSAMP_MAXANISOTROPY] = 1;
    }
    for (auto& t : tex) { if (t) t->Release(); t = nullptr; }
    for (auto& s : streams) s = {};
    ib.Reset(); decl.Reset(); vs.Reset(); ps.Reset();
    dRt = dVp = dVb = dIb = dVsC = dPsC = dFixed = dTex = dSmp = true;
    depthMask = 0;
}

inline Device9::~Device9()
{
    if (cs)
    {
        if (!t_onWorker) cs->Stop();   // on the worker it has already let go of its thread
        delete cs;
        cs = nullptr;
    }
    for (auto& r : frontRt) r.Reset();
    frontDs.Reset();
    if (queue && fence) WaitIdle();
    for (auto& t : tex) if (t) t->Release();
    rt[0].Reset(); rt[1].Reset(); rt[2].Reset(); rt[3].Reset(); ds.Reset();
    backBuffer.Reset(); autoDepth.Reset();
    for (auto& s : streams) s.vb.Reset();
    ib.Reset(); decl.Reset(); vs.Reset(); ps.Reset();
    WaitIdle();
    if (emit) { emit->Stop(); delete emit; emit = nullptr; }
    for (Seg* x : segPool) delete x;
    for (Seg* x : segsOpen) delete x;
    delete seg;
    for (auto& f : frames) f.garbage.clear();
    if (fenceEvent) CloseHandle(fenceEvent);
    if (d3d) d3d->Release();
}

// ---------------------------------------------------------------- frames

inline void Device9::Open()
{
    if (emit) { seg = NewSeg(); rec = &seg->cmds; }   // the emitter sets heaps and root signature
    else
    {
        Frame& f = frames[fi];
        cl->Reset(f.alloc.Get(), nullptr);
        ID3D12DescriptorHeap* heaps[2] = { gpuSrv.Get(), gpuSmp.Get() };
        cl->SetDescriptorHeaps(2, heaps);
        cl->SetGraphicsRootSignature(root.Get());
        cmds.direct = cl.Get(); cmds.draws = 0; rec = &cmds;
    }
    listOpen = true;
    curPso = nullptr; curTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    dRt = dVp = dVb = dIb = dVsC = dPsC = dFixed = dTex = dRoot = dSmp = dPso = true;   // a new list starts with no state
    vsTablesSet = false;
}

inline uint64_t Device9::Submit()
{
    if (listOpen)
    {
        FlushBarriers();
        if (emit)
        {
            EndSeg();
            emit->WaitAll();
            ID3D12CommandList* ls[64];
            for (size_t i = 0; i < segsOpen.size(); i += 64)
            {
                UINT n = UINT((std::min)(segsOpen.size() - i, size_t(64)));
                for (UINT j = 0; j < n; j++) ls[j] = segsOpen[i + j]->list.Get();
                queue->ExecuteCommandLists(n, ls);
            }
            g_stats.lists += segsOpen.size();
            for (Seg* x : segsOpen) segPool.push_back(x);
            segsOpen.clear();
        }
        else
        {
            cl->Close();
            ID3D12CommandList* l = cl.Get();
            queue->ExecuteCommandLists(1, &l);
            g_stats.lists++;
        }
        listOpen = false;
        g_stats.flushes++;
    }
    queue->Signal(fence.Get(), ++fenceSignaled);
    frames[fi].fence = fenceSignaled;
    return fenceSignaled;
}

inline void Device9::WaitFence(uint64_t v)
{
    if (fence->GetCompletedValue() >= v) return;
    g_stats.waits++;
    fence->SetEventOnCompletion(v, fenceEvent);
    WaitForSingleObject(fenceEvent, INFINITE);
}

// Ends the frame: the next frame's slot is reused once its fence has passed.
inline void Device9::DrainDebug()
{
    if (!info) return;
    UINT64 n = info->GetNumStoredMessages();
    for (UINT64 i = 0; i < n; i++)
    {
        SIZE_T len = 0;
        info->GetMessage(i, nullptr, &len);
        std::vector<uint8_t> m(len);
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(m.data());
        if (SUCCEEDED(info->GetMessage(i, msg, &len)) && msg->Severity <= D3D12_MESSAGE_SEVERITY_WARNING)
        {
            g_debugMessages++;
            if (g_debugMessages <= 40) Log("d3d12 debug: %s", msg->pDescription);
        }
    }
    info->ClearStoredMessages();
}

inline void Device9::NextFrame()
{
    DrainDebug();
    Submit();
    fi = (fi + 1) % Frames;
    Frame& f = frames[fi];
    WaitFence(f.fence);
    f.alloc->Reset();
    if (emit) emit->ResetFrame(fi);
    f.ring.Reset();
    f.garbage.clear();
    for (auto h : f.freeSrv) cpuSrv.Free(h);
    for (auto h : f.freeRtv) cpuRtv.Free(h);
    for (auto h : f.freeDsv) cpuDsv.Free(h);
    f.freeSrv.clear(); f.freeRtv.clear(); f.freeDsv.clear();
    srvHead = 0;
}

inline void Device9::Transition(Tracked& t, UINT sub, D3D12_RESOURCE_STATES s)
{
    size_t before = barriers.size();
    TransitionTo(t, sub, s);
    // a texture that left the shader-read state may still be bound: bindings are redone
    if (barriers.size() != before && !(s & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)) srvEpoch++;
}

inline void Device9::TransitionTo(Tracked& t, UINT sub, D3D12_RESOURCE_STATES s)
{
    if (!t.res) return;
    auto one = [&](UINT i)
    {
        if (t.states[i] == s) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = { t.res.Get(), i, t.states[i], s };
        barriers.push_back(b);
        t.states[i] = s;
    };
    if (sub != ~0u) { one(sub); return; }
    bool same = true;
    for (auto st : t.states) if (st != t.states[0]) same = false;
    if (same && t.states[0] != s)
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = { t.res.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, t.states[0], s };
        barriers.push_back(b);
        for (auto& st : t.states) st = s;
        return;
    }
    for (UINT i = 0; i < t.states.size(); i++) one(i);
}

// ---------------------------------------------------------------- images

inline HRESULT Device9::NewImage(std::shared_ptr<Image>& out, D3DRESOURCETYPE type, UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool, UINT samples)
{
    const Format* x = Find(f);
    if (!x) { Log("d3d12: format %08X not supported", unsigned(f)); return D3DERR_INVALIDCALL; }
    auto i = std::make_shared<Image>();
    i->owner = this;
    i->fmt = x; i->d9fmt = f; i->type = type; i->w = w; i->h = h; i->d = d; i->usage = usage; i->pool = pool; i->samples = samples;
    UINT maxLevels = 1;
    for (UINT m = (std::max)((std::max)(w, h), d); m > 1; m >>= 1) maxLevels++;
    i->levels = levels ? (std::min)(levels, maxLevels) : ((usage & D3DUSAGE_AUTOGENMIPMAP) ? 1 : maxLevels);
    i->layers = type == D3DRTYPE_CUBETEXTURE ? 6 : 1;
    if (f == Fmt_NULL) { out = i; return D3D_OK; }   // no memory at all
    if (pool == D3DPOOL_SYSTEMMEM || pool == D3DPOOL_SCRATCH)
    {
        i->mem.resize(i->Subs());
        for (UINT s = 0; s < i->Subs(); s++)
        {
            UINT l = s % i->levels, pitch, rows;
            LockLayout(*x, i->W(l), i->H(l), pitch, rows);
            i->mem[s].assign(size_t(pitch) * rows * i->D(l), 0);
        }
        out = i;
        return D3D_OK;
    }
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = type == D3DRTYPE_VOLUMETEXTURE ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = x->block ? Align(w, 4) : w; rd.Height = x->block ? UINT(Align(h, 4)) : h;
    rd.DepthOrArraySize = UINT16(type == D3DRTYPE_VOLUMETEXTURE ? d : i->layers);
    rd.MipLevels = UINT16(i->levels);
    rd.Format = x->res;
    rd.SampleDesc = { samples, 0 };
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    D3D12_CLEAR_VALUE cv{}, *pcv = nullptr;
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
    if (x->depth) { rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL; cv.Format = x->dsv; cv.DepthStencil = { 1.0f, 0 }; pcv = &cv; st = D3D12_RESOURCE_STATE_DEPTH_WRITE; }
    else if (usage & D3DUSAGE_RENDERTARGET) { rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; st = D3D12_RESOURCE_STATE_RENDER_TARGET; }
    D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, pcv, IID_PPV_ARGS(&i->res));
    if (FAILED(hr)) { Log("d3d12: texture %ux%ux%u fmt %08X failed (%08X)", w, h, d, unsigned(f), unsigned(hr)); return D3DERR_OUTOFVIDEOMEMORY; }
    i->InitStates(i->Subs(), st);
    if (samples == 1 && (!x->depth || type != D3DRTYPE_SURFACE || (usage & D3DUSAGE_DEPTHSTENCIL) == 0 || true))
    {
        for (int srgb = 0; srgb < 2; srgb++)
        {
            DXGI_FORMAT vf = srgb ? x->srvSrgb : x->srv;
            if (srgb && vf == x->srv) { i->srvSrgb = i->srv; break; }
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = vf; sd.Shader4ComponentMapping = x->mapping;
            if (type == D3DRTYPE_VOLUMETEXTURE) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; sd.Texture3D.MipLevels = i->levels; }
            else if (type == D3DRTYPE_CUBETEXTURE) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; sd.TextureCube.MipLevels = i->levels; }
            else { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = i->levels; }
            auto& h2 = srgb ? i->srvSrgb : i->srv;
            h2 = cpuSrv.Alloc();
            dev->CreateShaderResourceView(i->res.Get(), &sd, h2);
        }
    }
    i->rtv.assign(i->Subs(), { 0 }); i->rtvSrgb.assign(i->Subs(), { 0 }); i->dsv.assign(i->Subs(), { 0 });
    out = i;
    return D3D_OK;
}

inline D3D12_CPU_DESCRIPTOR_HANDLE Device9::Rtv(Image& i, UINT sub, bool srgb)
{
    auto& h = srgb ? i.rtvSrgb[sub] : i.rtv[sub];
    if (h.ptr) return h;
    h = cpuRtv.Alloc();
    D3D12_RENDER_TARGET_VIEW_DESC d{};
    d.Format = srgb ? i.fmt->rtvSrgb : i.fmt->rtv;
    UINT level = sub % i.levels, layer = sub / i.levels;
    if (i.samples > 1) d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
    else if (i.layers > 1) { d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY; d.Texture2DArray = { level, layer, 1, 0 }; }
    else { d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D; d.Texture2D.MipSlice = level; }
    dev->CreateRenderTargetView(i.res.Get(), &d, h);
    return h;
}

inline D3D12_CPU_DESCRIPTOR_HANDLE Device9::Dsv(Image& i, UINT sub)
{
    auto& h = i.dsv[sub];
    if (h.ptr) return h;
    h = cpuDsv.Alloc();
    D3D12_DEPTH_STENCIL_VIEW_DESC d{};
    d.Format = i.fmt->dsv;
    if (i.samples > 1) d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
    else { d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D; d.Texture2D.MipSlice = sub % i.levels; }
    dev->CreateDepthStencilView(i.res.Get(), &d, h);
    return h;
}

// Views go back to their heaps once the frame that last used them is done.
inline void Device9::FreeImageViews(Image& i)
{
    Frame& f = frames[fi];
    if (i.srv.ptr) f.freeSrv.push_back(i.srv);
    if (i.srvSrgb.ptr && i.srvSrgb.ptr != i.srv.ptr) f.freeSrv.push_back(i.srvSrgb);
    for (auto h : i.rtv) if (h.ptr) f.freeRtv.push_back(h);
    for (auto h : i.rtvSrgb) if (h.ptr) f.freeRtv.push_back(h);
    for (auto h : i.dsv) if (h.ptr) f.freeDsv.push_back(h);
    i.srv = i.srvSrgb = {};
    Retire(i.res.Get());
}

// Copies a box of application data (lock layout) into a subresource through the upload ring.
inline void Device9::Upload(Image& i, UINT sub, const D3D12_BOX& box, const uint8_t* src, UINT pitch, UINT slice)
{
    const Format& f = *i.fmt;
    UINT bw = box.right - box.left, bh = box.bottom - box.top, bd = box.back - box.front;
    UINT units = f.block ? (bw + 3) / 4 : bw, rows = f.block ? (bh + 3) / 4 : bh;
    UINT dstPitch = UINT(Align(uint64_t(units) * f.bytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
    uint64_t size = uint64_t(dstPitch) * rows * bd;
    ID3D12Resource* buf; uint64_t off;
    uint8_t* p = frames[fi].ring.Alloc(size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, nullptr, &buf, &off);
    if (!p) return;
    for (UINT z = 0; z < bd; z++)
        for (UINT y = 0; y < rows; y++)
            ConvertRow(f, src + size_t(z) * slice + size_t(y) * pitch, p + (uint64_t(z) * rows + y) * dstPitch, units);
    D3D12_TEXTURE_COPY_LOCATION dst{ i.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }; dst.SubresourceIndex = sub;
    D3D12_TEXTURE_COPY_LOCATION s{ buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
    UINT fw = f.block ? UINT(Align(bw, 4)) : bw, fh = f.block ? UINT(Align(bh, 4)) : bh;
    s.PlacedFootprint = { off, { f.res, fw, fh, bd, dstPitch } };
    // the footprint format must be a concrete one for typeless resources
    if (f.res == DXGI_FORMAT_B8G8R8A8_TYPELESS) s.PlacedFootprint.Footprint.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    else if (f.res == DXGI_FORMAT_R8G8B8A8_TYPELESS) s.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (f.res == DXGI_FORMAT_BC1_TYPELESS) s.PlacedFootprint.Footprint.Format = DXGI_FORMAT_BC1_UNORM;
    else if (f.res == DXGI_FORMAT_BC2_TYPELESS) s.PlacedFootprint.Footprint.Format = DXGI_FORMAT_BC2_UNORM;
    else if (f.res == DXGI_FORMAT_BC3_TYPELESS) s.PlacedFootprint.Footprint.Format = DXGI_FORMAT_BC3_UNORM;
    else if (f.depth) { Log("d3d12: upload into a depth texture is not supported"); return; }
    Transition(i, sub, D3D12_RESOURCE_STATE_COPY_DEST);
    FlushBarriers();
    D3D12_BOX full{ 0, 0, 0, fw, fh, bd };
    List()->CopyTextureRegion(&dst, f.block ? box.left & ~3u : box.left, f.block ? box.top & ~3u : box.top, box.front, &s, &full);
    g_stats.uploads++; g_stats.uploadBytes += size;
}

// Reads a whole subresource back (waits for the GPU). Output in lock layout.
inline void Device9::Readback(Image& i, UINT sub, std::vector<uint8_t>& out, UINT& pitch)
{
    UINT level = sub % i.levels;
    D3D12_RESOURCE_DESC rd = i.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; UINT rows; UINT64 rowBytes, total;
    dev->GetCopyableFootprints(&rd, sub, 1, 0, &fp, &rows, &rowBytes, &total);
    ComPtr<ID3D12Resource> rb;
    D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC bd{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)))) return;
    Transition(i, sub, D3D12_RESOURCE_STATE_COPY_SOURCE);
    FlushBarriers();
    D3D12_TEXTURE_COPY_LOCATION src{ i.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }; src.SubresourceIndex = sub;
    D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }; dst.PlacedFootprint = fp;
    List()->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    WaitIdle();
    UINT lockPitch, lockRows;
    LockLayout(*i.fmt, i.W(level), i.H(level), lockPitch, lockRows);
    pitch = lockPitch;
    out.assign(size_t(lockPitch) * lockRows * i.D(level), 0);
    uint8_t* p; D3D12_RANGE r{ 0, SIZE_T(total) };
    rb->Map(0, &r, reinterpret_cast<void**>(&p));
    UINT copy = (std::min)(lockPitch, UINT(rowBytes));
    for (UINT z = 0; z < i.D(level); z++)
        for (UINT y = 0; y < lockRows; y++)
            memcpy(out.data() + (size_t(z) * lockRows + y) * lockPitch, p + fp.Offset + (uint64_t(z) * rows + y) * fp.Footprint.RowPitch, copy);
    D3D12_RANGE none{ 0, 0 };
    rb->Unmap(0, &none);
}

template <class T>
HRESULT Device9::MakeTexture(T** out, D3DRESOURCETYPE type, UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool)
{
    if (!out || !w || !h) return D3DERR_INVALIDCALL;
    DevLock g(this);
    std::shared_ptr<Image> img;
    HRESULT hr = NewImage(img, type, w, h, d, levels, usage, f, pool, 1);
    if (FAILED(hr)) return hr;
    T* t = new T(this);
    t->img = img;
    if (type == D3DRTYPE_VOLUMETEXTURE)
        for (UINT l = 0; l < img->levels; l++) t->vols.push_back(new Vol9(nullptr, img, l, t));
    else
        for (UINT s = 0; s < img->Subs(); s++) t->surfs.push_back(new Surf9(nullptr, img, s % img->levels, s / img->levels, t));
    for (auto s : t->surfs) s->dev = this;   // children point at the device without a reference (ownsDev false)
    for (auto v : t->vols) v->dev = this;
    *out = t;
    return D3D_OK;
}

inline HRESULT Device9::MakeSurface(IDirect3DSurface9** out, UINT w, UINT h, D3DFORMAT f, D3DPOOL pool, DWORD usage, UINT samples)
{
    if (!out || !w || !h) return D3DERR_INVALIDCALL;
    DevLock g(this);
    std::shared_ptr<Image> img;
    HRESULT hr = NewImage(img, D3DRTYPE_SURFACE, w, h, 1, 1, usage, f, pool, samples);
    if (FAILED(hr)) return hr;
    *out = new Surf9(this, img, 0, 0, nullptr);
    if (img->res && img->fmt->depth)
    {
        Transition(*img, ~0u, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    }
    return D3D_OK;
}

// ---------------------------------------------------------------- image locks

inline HRESULT Device9::LockImage(Image& i, UINT level, UINT layer, LockData& lk, const D3D12_BOX& box, DWORD flags, void** bits)
{
    if (lk.locked || i.d9fmt == Fmt_NULL) return D3DERR_INVALIDCALL;
    const Format& f = *i.fmt;
    bool reads = !(flags & D3DLOCK_DISCARD) && (flags & D3DLOCK_READONLY || i.usage & D3DUSAGE_RENDERTARGET) && i.res && !f.depth;
    bool front = Front();
    if (front)
    {
        if (!i.mem.empty()) cs->WaitFor(i.useSeq);   // copies recorded from this memory have run
        else if (reads) cs->Drain();                  // the GPU image as the calls so far left it
    }
    std::optional<DevLock> g;
    if (!front || reads) g.emplace(this);
    UINT sub = i.Sub(level, layer);
    UINT pitch, rows;
    LockLayout(f, i.W(level), i.H(level), pitch, rows);
    lk.box = box; lk.flags = flags; lk.locked = true;
    if (!i.mem.empty())
    {
        // system memory: the bytes themselves
        lk.pitch = pitch; lk.slice = pitch * rows;
        UINT bx = f.block ? box.left / 4 : box.left, by = f.block ? box.top / 4 : box.top;
        *bits = i.mem[sub].data() + size_t(box.front) * lk.slice + size_t(by) * pitch + size_t(bx) * f.lockBytes;
        return D3D_OK;
    }
    UINT bw = box.right - box.left, bh = box.bottom - box.top, bd = box.back - box.front;
    UINT units = f.block ? (bw + 3) / 4 : bw, r = f.block ? (bh + 3) / 4 : bh;
    lk.pitch = units * f.lockBytes; lk.slice = lk.pitch * r;
    if (reads)
    {
        // the application reads: fetch the subresource first (rare: waits for the GPU)
        std::vector<uint8_t> all; UINT ap;
        Readback(i, sub, all, ap);
        lk.data.assign(size_t(lk.slice) * bd, 0);
        UINT bx = f.block ? box.left / 4 : box.left, by = f.block ? box.top / 4 : box.top;
        for (UINT z = 0; z < bd; z++)
            for (UINT y = 0; y < r; y++)
                memcpy(lk.data.data() + size_t(z) * lk.slice + size_t(y) * lk.pitch, all.data() + (size_t(z + box.front) * rows + by + y) * ap + size_t(bx) * f.lockBytes, lk.pitch);
    }
    else lk.data.assign(size_t(lk.slice) * bd, 0);
    *bits = lk.data.data();
    return D3D_OK;
}

inline HRESULT Device9::UnlockImage(const std::shared_ptr<Image>& ip, UINT level, UINT layer, LockData& lk)
{
    Image& i = *ip;
    bool front = Front();
    std::optional<DevLock> g;
    if (!front) g.emplace(this);
    if (!lk.locked) return D3DERR_INVALIDCALL;
    lk.locked = false;
    if (i.mem.empty() && i.res && !(lk.flags & D3DLOCK_READONLY))
    {
        if (front)
        {
            RecGuard rg_(cs);
            cs->Put({}, [this, ip, sub = i.Sub(level, layer), box = lk.box, pitch = lk.pitch, slice = lk.slice, data = std::move(lk.data)]
                    { DevLock l(this); Upload(*ip, sub, box, data.data(), pitch, slice); });
        }
        else Upload(i, i.Sub(level, layer), lk.box, lk.data.data(), lk.pitch, lk.slice);
    }
    std::vector<uint8_t>().swap(lk.data);
    return D3D_OK;
}

inline HRESULT STDMETHODCALLTYPE Surf9::LockRect(D3DLOCKED_RECT* lr, const RECT* r, DWORD flags)
{
    if (!lr) return D3DERR_INVALIDCALL;
    D3D12_BOX b{ 0, 0, 0, img->W(level), img->H(level), 1 };
    if (r) { b.left = UINT(r->left); b.top = UINT(r->top); b.right = UINT(r->right); b.bottom = UINT(r->bottom); }
    void* bits = nullptr;
    HRESULT hr = dev->LockImage(*img, level, layer, lk, b, flags, &bits);
    if (FAILED(hr)) return hr;
    lr->pBits = bits; lr->Pitch = INT(lk.pitch);
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Surf9::UnlockRect() { return dev->UnlockImage(img, level, layer, lk); }

inline HRESULT STDMETHODCALLTYPE Vol9::LockBox(D3DLOCKED_BOX* lb, const D3DBOX* bx, DWORD flags)
{
    if (!lb) return D3DERR_INVALIDCALL;
    D3D12_BOX b{ 0, 0, 0, img->W(level), img->H(level), img->D(level) };
    if (bx) b = { bx->Left, bx->Top, bx->Front, bx->Right, bx->Bottom, bx->Back };
    void* bits = nullptr;
    HRESULT hr = dev->LockImage(*img, level, 0, lk, b, flags, &bits);
    if (FAILED(hr)) return hr;
    lb->pBits = bits; lb->RowPitch = INT(lk.pitch); lb->SlicePitch = INT(lk.slice);
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Vol9::UnlockBox() { return dev->UnlockImage(img, level, 0, lk); }

// ---------------------------------------------------------------- buffers

template <class T>
HRESULT Device9::MakeBuffer(T** out, UINT size, DWORD usage, D3DPOOL pool, D3DFORMAT fmt, DWORD fv)
{
    if (!out || !size) return D3DERR_INVALIDCALL;
    DevLock g(this);
    T* t = new T(this);
    BufData& b = t->b;
    b.owner = this; b.size = size; b.usage = usage; b.pool = pool; b.fmt = fmt; b.fvf = fv;
    b.dynamic = (usage & D3DUSAGE_DYNAMIC) != 0;
    if (fmt == D3DFMT_INDEX16 || fmt == D3DFMT_INDEX32) b.shadow.assign(size, 0);
    if (!b.dynamic)
    {
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, Align(size, 256), 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b.res))))
        { delete t; return D3DERR_OUTOFVIDEOMEMORY; }
        b.InitStates(1, D3D12_RESOURCE_STATE_COMMON);   // buffers always start in COMMON
    }
    *out = t;
    return D3D_OK;
}

inline HRESULT Device9::LockBuffer(BufData& b, IUnknown* obj, UINT off, UINT size, void** pp, DWORD flags)
{
    if (!pp) return D3DERR_INVALIDCALL;
    bool front = Front();
    std::optional<DevLock> g;
    if (!front) g.emplace(this);   // threaded: the lock state and the versions belong to the caller
    if (off > b.size) return D3DERR_INVALIDCALL;
    if (!size || off + size > b.size) size = b.size - off;
    if (b.dynamic)
    {
        uint64_t done = fence->GetCompletedValue();
        uint64_t passed = front ? cs->executed.load(std::memory_order_acquire) : UINT64_MAX;
        auto idle = [&](const BufData::Version& v) { return v.fence.load(std::memory_order_acquire) <= done && v.retireSeq <= passed; };
        BufData::Version* cur = b.fcur;
        // threaded: draws recorded but not yet run may read the current version, so a plain lock renames
        bool busy = !cur || front || !idle(*cur);
        if (!cur || (flags & D3DLOCK_DISCARD) || (!(flags & D3DLOCK_NOOVERWRITE) && busy))
        {
            // rename: a version the GPU is done with, or a new one
            BufData::Version* pick = nullptr;
            for (auto& v : b.versions) if (v.get() != cur && idle(*v)) { pick = v.get(); break; }
            if (!pick)
            {
                auto v = std::make_unique<BufData::Version>();
                D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
                D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, Align(b.size, 256), 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
                if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&v->res)))) return D3DERR_OUTOFVIDEOMEMORY;
                D3D12_RANGE none{ 0, 0 };
                v->res->Map(0, &none, reinterpret_cast<void**>(&v->cpu));
                v->gpu = v->res->GetGPUVirtualAddress();
                pick = v.get();
                b.versions.push_back(std::move(v));
            }
            // without DISCARD the old contents carry over
            if (!(flags & D3DLOCK_DISCARD) && cur) memcpy(pick->cpu, cur->cpu, b.size);
            b.fcur = pick;
            if (front)
            {
                RecGuard rg_(cs);
                if (cur) cur->retireSeq = cs->Next();
                cs->Put({ obj }, [this, bp = &b, pick] { DevLock l(this); bp->curVer = pick; dVb = dIb = true; });
            }
            else { b.curVer = pick; dVb = dIb = true; }
        }
        *pp = b.fcur->cpu + off;
        if (!b.shadow.empty()) { b.lockOff = off; b.lockSize = size; }
        b.locks++;
        return D3D_OK;
    }
    b.lockOff = off; b.lockSize = size;
    if (!b.shadow.empty()) *pp = b.shadow.data() + off;
    else { b.staging.assign(size, 0); *pp = b.staging.data(); }
    b.locks++;
    return D3D_OK;
}

inline HRESULT Device9::UnlockBuffer(BufData& b, IUnknown* obj)
{
    bool front = Front();
    std::optional<DevLock> g;
    if (!front) g.emplace(this);
    if (!b.locks) return D3DERR_INVALIDCALL;
    b.locks--;
    if (b.dynamic)
    {
        if (!b.shadow.empty() && b.fcur) memcpy(b.shadow.data() + b.lockOff, b.fcur->cpu + b.lockOff, b.lockSize);
        return D3D_OK;
    }
    const uint8_t* src = b.shadow.empty() ? b.staging.data() : b.shadow.data() + b.lockOff;
    if (front)
    {
        // the bytes travel with the packet: the caller may lock again before the worker gets here
        RecGuard rg_(cs);
        UINT off = b.lockOff, n = b.lockSize;
        cs->Put({ obj }, [this, bp = &b, off, n](const uint8_t* x) { DevLock l(this); UploadBuffer(*bp, off, x, n); }, src, n);
    }
    else UploadBuffer(b, b.lockOff, src, b.lockSize);
    std::vector<uint8_t>().swap(b.staging);
    return D3D_OK;
}

inline void Device9::UploadBuffer(BufData& b, UINT off, const uint8_t* src, UINT size)
{
    D3D12_GPU_VIRTUAL_ADDRESS gpu; ID3D12Resource* buf; uint64_t at;
    uint8_t* p = frames[fi].ring.Alloc(size, 16, &gpu, &buf, &at);
    if (!p) return;
    memcpy(p, src, size);
    Transition(b, 0, D3D12_RESOURCE_STATE_COPY_DEST);
    FlushBarriers();
    List()->CopyBufferRegion(b.res.Get(), off, buf, at, size);
    Transition(b, 0, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER);
    g_stats.uploads++; g_stats.uploadBytes += size;
}

template <class S, D3DRESOURCETYPE T, class D>
HRESULT STDMETHODCALLTYPE BufBase<S, T, D>::Lock(UINT off, UINT size, void** pp, DWORD flags) { return this->dev->LockBuffer(b, this, off, size, pp, flags); }
template <class S, D3DRESOURCETYPE T, class D>
HRESULT STDMETHODCALLTYPE BufBase<S, T, D>::Unlock() { return this->dev->UnlockBuffer(b, this); }

// ---------------------------------------------------------------- creation

inline HRESULT STDMETHODCALLTYPE Device9::CreateTexture(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DTexture9** pp, HANDLE*)
{
    Tex9* t = nullptr;
    HRESULT hr = MakeTexture(&t, D3DRTYPE_TEXTURE, w, h, 1, levels, usage, f, pool);
    if (SUCCEEDED(hr)) *pp = t;
    return hr;
}
inline HRESULT STDMETHODCALLTYPE Device9::CreateVolumeTexture(UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DVolumeTexture9** pp, HANDLE*)
{
    VolTex9* t = nullptr;
    HRESULT hr = MakeTexture(&t, D3DRTYPE_VOLUMETEXTURE, w, h, d, levels, usage, f, pool);
    if (SUCCEEDED(hr)) *pp = t;
    return hr;
}
inline HRESULT STDMETHODCALLTYPE Device9::CreateCubeTexture(UINT e, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DCubeTexture9** pp, HANDLE*)
{
    Cube9* t = nullptr;
    HRESULT hr = MakeTexture(&t, D3DRTYPE_CUBETEXTURE, e, e, 1, levels, usage, f, pool);
    if (SUCCEEDED(hr)) *pp = t;
    return hr;
}
inline HRESULT STDMETHODCALLTYPE Device9::CreateVertexBuffer(UINT size, DWORD usage, DWORD fv, D3DPOOL pool, IDirect3DVertexBuffer9** pp, HANDLE*)
{
    Vb9* b = nullptr;
    HRESULT hr = MakeBuffer(&b, size, usage, pool, D3DFMT_VERTEXDATA, fv);
    if (SUCCEEDED(hr)) *pp = b;
    return hr;
}
inline HRESULT STDMETHODCALLTYPE Device9::CreateIndexBuffer(UINT size, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DIndexBuffer9** pp, HANDLE*)
{
    Ib9* b = nullptr;
    HRESULT hr = MakeBuffer(&b, size, usage, pool, f, 0);
    if (SUCCEEDED(hr)) *pp = b;
    return hr;
}
inline HRESULT STDMETHODCALLTYPE Device9::CreateRenderTarget(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD, BOOL, IDirect3DSurface9** pp, HANDLE*)
{
    return MakeSurface(pp, w, h, f, D3DPOOL_DEFAULT, D3DUSAGE_RENDERTARGET, ms >= D3DMULTISAMPLE_2_SAMPLES ? UINT(ms) : 1);
}
inline HRESULT STDMETHODCALLTYPE Device9::CreateDepthStencilSurface(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD, BOOL, IDirect3DSurface9** pp, HANDLE*)
{
    return MakeSurface(pp, w, h, f, D3DPOOL_DEFAULT, D3DUSAGE_DEPTHSTENCIL, ms >= D3DMULTISAMPLE_2_SAMPLES ? UINT(ms) : 1);
}
inline HRESULT STDMETHODCALLTYPE Device9::CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT f, D3DPOOL pool, IDirect3DSurface9** pp, HANDLE*)
{
    return MakeSurface(pp, w, h, f, pool, 0, 1);
}
inline HRESULT STDMETHODCALLTYPE Device9::CreateVertexDeclaration(const D3DVERTEXELEMENT9* e, IDirect3DVertexDeclaration9** pp)
{
    if (!e || !pp) return D3DERR_INVALIDCALL;
    auto d = new Decl9(this);
    for (; e->Stream != 0xFF; e++) d->el.push_back(*e);
    d->id = Hash(d->el.data(), d->el.size() * sizeof(D3DVERTEXELEMENT9));
    *pp = d;
    return D3D_OK;
}
inline UINT ShaderLength(const DWORD* code)
{
    UINT n = 1;
    while (code[n] != 0x0000FFFF)
    {
        DWORD t = code[n];
        n += 1 + ((t & 0xFFFF) == 0xFFFE ? (t >> 16) & 0x7FFF : (t >> 24) & 0xF);
        if (n > 1 << 20) return 0;
    }
    return n + 1;
}
inline HRESULT STDMETHODCALLTYPE Device9::CreateVertexShader(const DWORD* code, IDirect3DVertexShader9** pp)
{
    UINT n = code ? ShaderLength(code) : 0;
    if (!n || !pp) return D3DERR_INVALIDCALL;
    auto s = new Vs9(this);
    s->code.assign(code, code + n);
    s->hash = Hash(code, n * 4);
    std::string h, e;
    sm3::Translate(s->code.data(), s->code.size(), sm3::Options{}, h, s->info, e);   // bindings only; variants compile on first draw
    *pp = s;
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Device9::CreatePixelShader(const DWORD* code, IDirect3DPixelShader9** pp)
{
    UINT n = code ? ShaderLength(code) : 0;
    if (!n || !pp) return D3DERR_INVALIDCALL;
    auto s = new Ps9(this);
    s->code.assign(code, code + n);
    s->hash = Hash(code, n * 4);
    std::string h, e;
    sm3::Translate(s->code.data(), s->code.size(), sm3::Options{}, h, s->info, e);   // bindings only; variants compile on first draw
    *pp = s;
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Device9::CreateQuery(D3DQUERYTYPE t, IDirect3DQuery9** pp)
{
    if (t != D3DQUERYTYPE_EVENT && t != D3DQUERYTYPE_OCCLUSION) return D3DERR_NOTAVAILABLE;
    if (!pp) return D3D_OK;   // support check
    DevLock g(this);
    auto q = new Query9(this);
    q->type = t;
    if (t == D3DQUERYTYPE_OCCLUSION && (q->slot = QuerySlot()) == ~0u) { delete q; return D3DERR_OUTOFVIDEOMEMORY; }
    *pp = q;
    return D3D_OK;
}

// ---------------------------------------------------------------- queries

inline Query9::~Query9() { if (type == D3DQUERYTYPE_OCCLUSION && dev && slot != ~0u) { DevLock g(dev); dev->occFree.push_back(slot); } }

inline HRESULT STDMETHODCALLTYPE Query9::Issue(DWORD flags)
{
    if (dev->Front())
    {
        RecGuard rg_(dev->cs);
        issueSeq = dev->cs->Next(); flushAsked = false;
        dev->cs->Put({ this }, [this, flags] { Issue(flags); });
        return D3D_OK;
    }
    DevLock g(dev);
    if (type == D3DQUERYTYPE_OCCLUSION)
    {
        if (flags & D3DISSUE_BEGIN)
        {
            if (begun) dev->List()->EndQuery(dev->occHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot);
            dev->List()->BeginQuery(dev->occHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot);
            begun = true; fence = 0;
        }
        if (flags & D3DISSUE_END)
        {
            if (!begun) dev->List()->BeginQuery(dev->occHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot);
            dev->List()->EndQuery(dev->occHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot);
            dev->List()->ResolveQueryData(dev->occHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot, 1, dev->occReadback.Get(), uint64_t(slot) * 8);
            begun = false;
            fence = dev->PendingFence();
        }
        return D3D_OK;
    }
    if (flags & D3DISSUE_END) fence = dev->PendingFence();
    return D3D_OK;
}

inline HRESULT STDMETHODCALLTYPE Query9::GetData(void* data, DWORD size, DWORD flags)
{
    if (dev->Front())
    {
        // answered without waiting: S_FALSE until the worker has run the Issue and the GPU its list
        Cs* c = dev->cs;
        if (issueSeq > c->executed.load(std::memory_order_acquire)) { if (flags & D3DGETDATA_FLUSH) c->Flush(); return S_FALSE; }
        if (!fence) return type == D3DQUERYTYPE_EVENT ? S_OK : S_FALSE;
        if (dev->fence->GetCompletedValue() < fence)
        {
            if ((flags & D3DGETDATA_FLUSH) && !flushAsked)
            {
                flushAsked = true;
                RecGuard rg_(c);
                c->Put({}, [d = dev, f = fence] { DevLock l(d); if (f == d->PendingFence()) d->Submit(); });
                c->Submit();
            }
            return S_FALSE;
        }
        if (!data || !size) return S_OK;
        if (type == D3DQUERYTYPE_EVENT) { BOOL t = TRUE; memcpy(data, &t, (std::min)(DWORD(sizeof t), size)); }
        else { DWORD n = DWORD((std::min)(dev->occData[slot], uint64_t(0xFFFFFFFF))); memcpy(data, &n, (std::min)(DWORD(sizeof n), size)); }
        return S_OK;
    }
    DevLock g(dev);
    if (!fence) return type == D3DQUERYTYPE_EVENT ? S_OK : S_FALSE;
    if (dev->fence->GetCompletedValue() < fence)
    {
        if ((flags & D3DGETDATA_FLUSH) && fence == dev->PendingFence()) dev->Submit();
        if (dev->fence->GetCompletedValue() < fence) return S_FALSE;
    }
    if (!data || !size) return S_OK;
    if (type == D3DQUERYTYPE_EVENT) { BOOL t = TRUE; memcpy(data, &t, (std::min)(DWORD(sizeof t), size)); }
    else { DWORD n = DWORD((std::min)(dev->occData[slot], uint64_t(0xFFFFFFFF))); memcpy(data, &n, (std::min)(DWORD(sizeof n), size)); }
    return S_OK;
}

// ---------------------------------------------------------------- state

inline HRESULT STDMETHODCALLTYPE Device9::SetRenderState(D3DRENDERSTATETYPE s, DWORD v)
{
    if (UINT(s) >= 256) return D3DERR_INVALIDCALL;
    if (Front()) { RecGuard rg_(cs); cs->Put({}, [this, s, v] { SetRenderState(s, v); }); return D3D_OK; }
    if (rs[s] == v) return D3D_OK;
    rs[s] = v;
    switch (s)
    {
    case D3DRS_ALPHAREF: case D3DRS_FOGCOLOR: case D3DRS_FOGSTART: case D3DRS_FOGEND: case D3DRS_FOGDENSITY: dFixed = true; break;
    case D3DRS_CLIPPLANEENABLE: dFixed = dPso = true; break;
    case D3DRS_SCISSORTESTENABLE: dVp = true; break;
    case D3DRS_SRGBWRITEENABLE: dRt = true; break;
    case D3DRS_BLENDFACTOR: dRoot = true; break;
    case D3DRS_STENCILREF: case D3DRS_LIGHTING: case D3DRS_TEXTUREFACTOR: case D3DRS_AMBIENT: break;
    default: dPso = true; break;
    }
    return D3D_OK;
}

inline UINT SamplerIndex(DWORD i) { return i >= D3DVERTEXTEXTURESAMPLER0 && i <= D3DVERTEXTEXTURESAMPLER3 ? VsSamplerBase + (i - D3DVERTEXTEXTURESAMPLER0) : (i < 16 ? i : ~0u); }

inline HRESULT STDMETHODCALLTYPE Device9::SetSamplerState(DWORD i, D3DSAMPLERSTATETYPE t, DWORD v)
{
    UINT s = SamplerIndex(i);
    if (s == ~0u || UINT(t) >= 14) return D3DERR_INVALIDCALL;
    if (Front()) { RecGuard rg_(cs); cs->Put({}, [this, i, t, v] { SetSamplerState(i, t, v); }); return D3D_OK; }
    if (ss[s][t] != v) { ss[s][t] = v; if (t == D3DSAMP_SRGBTEXTURE) dTex = true; else dSmp = true; }
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Device9::GetSamplerState(DWORD i, D3DSAMPLERSTATETYPE t, DWORD* v)
{
    UINT s = SamplerIndex(i);
    if (s == ~0u || UINT(t) >= 14 || !v) return D3DERR_INVALIDCALL;
    Sync();
    *v = ss[s][t];
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Device9::SetTexture(DWORD i, IDirect3DBaseTexture9* t)
{
    UINT s = SamplerIndex(i);
    if (s == ~0u) return D3DERR_INVALIDCALL;
    if (Front()) { RecGuard rg_(cs); cs->Put({ t }, [this, i, t] { SetTexture(i, t); }); return D3D_OK; }
    if (tex[s] == t) return D3D_OK;
    if (t) t->AddRef();
    if (tex[s]) tex[s]->Release();
    tex[s] = t;
    dTex = true;
    if (s < 16)
    {
        // depth textures sample with a comparison: the sampler and the pixel shader variant change
        Image* m = ImageOf(t);
        uint32_t bit = (m && m->fmt->depth && m->d9fmt != Fmt_INTZ && m->d9fmt != Fmt_RAWZ) ? 1u << s : 0;
        if ((depthMask & (1u << s)) != bit) { depthMask = (depthMask & ~(1u << s)) | bit; dSmp = true; }
    }
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Device9::GetTexture(DWORD i, IDirect3DBaseTexture9** pp)
{
    UINT s = SamplerIndex(i);
    if (s == ~0u || !pp) return D3DERR_INVALIDCALL;
    Sync();
    *pp = tex[s];
    if (*pp) (*pp)->AddRef();
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Device9::SetStreamSource(UINT i, IDirect3DVertexBuffer9* b, UINT off, UINT stride)
{
    if (i >= 16) return D3DERR_INVALIDCALL;
    if (Front()) { RecGuard rg_(cs); cs->Put({ b }, [this, i, b, off, stride] { SetStreamSource(i, b, off, stride); }); return D3D_OK; }
    DevLock g(this);
    streams[i].vb = static_cast<Vb9*>(b); streams[i].off = off; streams[i].stride = stride;
    dVb = true;
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Device9::GetStreamSource(UINT i, IDirect3DVertexBuffer9** pp, UINT* off, UINT* stride)
{
    if (i >= 16 || !pp || !off || !stride) return D3DERR_INVALIDCALL;
    Sync();
    *pp = streams[i].vb.Get(); if (*pp) (*pp)->AddRef();
    *off = streams[i].off; *stride = streams[i].stride;
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Device9::SetRenderTarget(DWORD i, IDirect3DSurface9* s)
{
    if (i >= 4 || (i == 0 && !s)) return D3DERR_INVALIDCALL;
    if (Front()) { RecGuard rg_(cs); frontRt[i] = static_cast<Surf9*>(s); cs->Put({ s }, [this, i, s] { SetRenderTarget(i, s); }); return D3D_OK; }
    DevLock g(this);
    rt[i] = static_cast<Surf9*>(s);
    if (i == 0)
    {
        // Direct3D 9 resets the viewport and the scissor rectangle to the new target
        Surf9* r = rt[0].Get();
        UINT w = r->img->W(r->level), h = r->img->H(r->level);
        vp = { 0, 0, w, h, 0.0f, 1.0f };
        scissor = { 0, 0, LONG(w), LONG(h) };
        dVp = true; dFixed = true;
    }
    dRt = true;
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Device9::GetRenderTarget(DWORD i, IDirect3DSurface9** pp)
{
    if (i >= 4 || !pp) return D3DERR_INVALIDCALL;
    if (Front()) { RecGuard rg_(cs); *pp = frontRt[i].Get(); }
    else *pp = rt[i].Get();
    if (!*pp) return D3DERR_NOTFOUND;
    (*pp)->AddRef();
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Device9::SetDepthStencilSurface(IDirect3DSurface9* s)
{
    if (Front()) { RecGuard rg_(cs); frontDs = static_cast<Surf9*>(s); cs->Put({ s }, [this, s] { SetDepthStencilSurface(s); }); return D3D_OK; }
    DevLock g(this);
    ds = static_cast<Surf9*>(s);
    dRt = true;
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Device9::GetDepthStencilSurface(IDirect3DSurface9** pp)
{
    if (!pp) return D3DERR_INVALIDCALL;
    if (Front()) { RecGuard rg_(cs); *pp = frontDs.Get(); }
    else *pp = ds.Get();
    if (!*pp) return D3DERR_NOTFOUND;
    (*pp)->AddRef();
    return D3D_OK;
}
inline HRESULT STDMETHODCALLTYPE Device9::GetDeviceCaps(D3DCAPS9* c)
{
    HRESULT hr = sys->GetDeviceCaps(adapter, devType, c);
    if (SUCCEEDED(hr)) { c->VertexShaderVersion = D3DVS_VERSION(3, 0); c->PixelShaderVersion = D3DPS_VERSION(3, 0); }
    return hr;
}
inline UINT STDMETHODCALLTYPE Device9::GetAvailableTextureMem()
{
    ComPtr<IDXGIAdapter3> a3;
    DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
    if (SUCCEEDED(dxgiAdapter.As(&a3)) && SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi)))
        return UINT((std::min)(mi.Budget > mi.CurrentUsage ? mi.Budget - mi.CurrentUsage : 0, uint64_t(0xFFF00000)));
    return 0x7FF00000;
}

// ---------------------------------------------------------------- drawing

inline DXGI_FORMAT Device9::RtFormat(UINT i) const
{
    Surf9* r = rt[i].Get();
    if (!r || r->img->d9fmt == Fmt_NULL) return DXGI_FORMAT_UNKNOWN;
    return rs[D3DRS_SRGBWRITEENABLE] ? r->img->fmt->rtvSrgb : r->img->fmt->rtv;
}

inline void Device9::BindTargets()
{
    D3D12_CPU_DESCRIPTOR_HANDLE h[4]; UINT n = 0;
    bool srgb = rs[D3DRS_SRGBWRITEENABLE] != 0;
    for (UINT i = 0; i < 4; i++)
    {
        Surf9* r = rt[i].Get();
        if (!r) break;
        if (r->img->d9fmt == Fmt_NULL) { n = i; break; }
        Transition(*r->img, r->Sub(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        h[n++] = Rtv(*r->img, r->Sub(), srgb);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE dsh{};
    if (ds && ds->img->res)
    {
        Transition(*ds->img, ds->Sub(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
        dsh = Dsv(*ds->img, ds->Sub());
    }
    List()->OMSetRenderTargets(n, n ? h : nullptr, FALSE, dsh.ptr ? &dsh : nullptr);
}

inline D3D12_BLEND Blend(DWORD b, bool alpha)
{
    switch (b)
    {
    case D3DBLEND_ZERO: return D3D12_BLEND_ZERO;
    case D3DBLEND_ONE: return D3D12_BLEND_ONE;
    case D3DBLEND_SRCCOLOR: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
    case D3DBLEND_INVSRCCOLOR: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
    case D3DBLEND_SRCALPHA: return D3D12_BLEND_SRC_ALPHA;
    case D3DBLEND_INVSRCALPHA: return D3D12_BLEND_INV_SRC_ALPHA;
    case D3DBLEND_DESTALPHA: return D3D12_BLEND_DEST_ALPHA;
    case D3DBLEND_INVDESTALPHA: return D3D12_BLEND_INV_DEST_ALPHA;
    case D3DBLEND_DESTCOLOR: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
    case D3DBLEND_INVDESTCOLOR: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
    case D3DBLEND_SRCALPHASAT: return D3D12_BLEND_SRC_ALPHA_SAT;
    case D3DBLEND_BLENDFACTOR: return D3D12_BLEND_BLEND_FACTOR;
    case D3DBLEND_INVBLENDFACTOR: return D3D12_BLEND_INV_BLEND_FACTOR;
    default: return D3D12_BLEND_ONE;
    }
}
inline D3D12_BLEND_OP BlendOp(DWORD o) { return o >= 1 && o <= 5 ? D3D12_BLEND_OP(o) : D3D12_BLEND_OP_ADD; }
inline D3D12_COMPARISON_FUNC Cmp(DWORD c) { return c >= 1 && c <= 8 ? D3D12_COMPARISON_FUNC(c) : D3D12_COMPARISON_FUNC_ALWAYS; }
inline D3D12_STENCIL_OP StencilOp(DWORD o) { return o >= 1 && o <= 8 ? D3D12_STENCIL_OP(o) : D3D12_STENCIL_OP_KEEP; }

inline DXGI_FORMAT DeclFormat(BYTE t)
{
    switch (t)
    {
    case D3DDECLTYPE_FLOAT1: return DXGI_FORMAT_R32_FLOAT;
    case D3DDECLTYPE_FLOAT2: return DXGI_FORMAT_R32G32_FLOAT;
    case D3DDECLTYPE_FLOAT3: return DXGI_FORMAT_R32G32B32_FLOAT;
    case D3DDECLTYPE_FLOAT4: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case D3DDECLTYPE_D3DCOLOR: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case D3DDECLTYPE_UBYTE4: return DXGI_FORMAT_R8G8B8A8_UINT;
    case D3DDECLTYPE_SHORT2: return DXGI_FORMAT_R16G16_SINT;
    case D3DDECLTYPE_SHORT4: return DXGI_FORMAT_R16G16B16A16_SINT;
    case D3DDECLTYPE_UBYTE4N: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case D3DDECLTYPE_SHORT2N: return DXGI_FORMAT_R16G16_SNORM;
    case D3DDECLTYPE_SHORT4N: return DXGI_FORMAT_R16G16B16A16_SNORM;
    case D3DDECLTYPE_USHORT2N: return DXGI_FORMAT_R16G16_UNORM;
    case D3DDECLTYPE_USHORT4N: return DXGI_FORMAT_R16G16B16A16_UNORM;
    case D3DDECLTYPE_UDEC3: return DXGI_FORMAT_R10G10B10A2_UINT;
    case D3DDECLTYPE_FLOAT16_2: return DXGI_FORMAT_R16G16_FLOAT;
    case D3DDECLTYPE_FLOAT16_4: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

inline ID3D12PipelineState* Device9::Pso(const PsoKey& k, const Variant* vsv, const Variant* psv, Decl9* d)
{
    auto it = psos.find(k);
    if (it != psos.end()) return it->second.Get();
    LARGE_INTEGER t0, t1, f; QueryPerformanceCounter(&t0);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.VS = { vsv->code.data(), vsv->code.size() };
    pd.PS = { psv->code.data(), psv->code.size() };
    // blend
    pd.BlendState.AlphaToCoverageEnable = k.alphaToCoverage;
    pd.BlendState.IndependentBlendEnable = TRUE;
    for (UINT i = 0; i < 4; i++)
    {
        auto& b = pd.BlendState.RenderTarget[i];
        b.BlendEnable = k.blend & 1;
        b.SrcBlend = Blend(k.blend >> 1 & 31, false); b.DestBlend = Blend(k.blend >> 6 & 31, false); b.BlendOp = BlendOp(k.blend >> 11 & 7);
        if (k.blend >> 27 & 1) { b.SrcBlendAlpha = Blend(k.blend >> 14 & 31, true); b.DestBlendAlpha = Blend(k.blend >> 19 & 31, true); b.BlendOpAlpha = BlendOp(k.blend >> 24 & 7); }
        else { b.SrcBlendAlpha = Blend(k.blend >> 1 & 31, true); b.DestBlendAlpha = Blend(k.blend >> 6 & 31, true); b.BlendOpAlpha = b.BlendOp; }
        b.LogicOp = D3D12_LOGIC_OP_NOOP;
        b.RenderTargetWriteMask = UINT8(k.writeMask >> (i * 4) & 15);
    }
    pd.SampleMask = 0xFFFFFFFF;
    // raster
    pd.RasterizerState.FillMode = k.fill == D3DFILL_WIREFRAME ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = k.cull == D3DCULL_CW ? D3D12_CULL_MODE_FRONT : k.cull == D3DCULL_CCW ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    pd.RasterizerState.FrontCounterClockwise = FALSE;
    pd.RasterizerState.DepthBias = k.depthBias;
    pd.RasterizerState.SlopeScaledDepthBias = k.slopeBias;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.RasterizerState.MultisampleEnable = k.multisample;
    pd.RasterizerState.AntialiasedLineEnable = k.aaLine;
    // depth and stencil
    auto& z = pd.DepthStencilState;
    z.DepthEnable = k.zEnable; z.DepthWriteMask = k.zWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO; z.DepthFunc = Cmp(k.zFunc);
    z.StencilEnable = k.stencil; z.StencilReadMask = k.sRead; z.StencilWriteMask = k.sWrite;
    z.FrontFace = { StencilOp(k.sFail), StencilOp(k.sZFail), StencilOp(k.sPass), Cmp(k.sFunc) };
    z.BackFace = k.twoSided ? D3D12_DEPTH_STENCILOP_DESC{ StencilOp(k.cFail), StencilOp(k.cZFail), StencilOp(k.cPass), Cmp(k.cFunc) } : z.FrontFace;
    // input layout: the shader's inputs, from the declaration or the constant (0, 0, 0, 1) slot
    std::vector<D3D12_INPUT_ELEMENT_DESC> il;
    for (auto& in : vsv->info.inputs)
    {
        D3D12_INPUT_ELEMENT_DESC e{ sm3::detail::Usage[in.usage < 14 ? in.usage : 5], UINT(in.index), DXGI_FORMAT_R32G32B32A32_FLOAT, 15, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
        if (d)
            for (auto& de : d->el)
                if (de.Usage == in.usage && de.UsageIndex == in.index) { e.Format = DeclFormat(de.Type); e.InputSlot = de.Stream; e.AlignedByteOffset = de.Offset; break; }
        if (e.InputSlot == 15) e.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, e.InstanceDataStepRate = 0;
        il.push_back(e);
    }
    pd.InputLayout = { il.data(), UINT(il.size()) };
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE(k.topo);
    pd.NumRenderTargets = k.numRt;
    for (UINT i = 0; i < 4; i++) pd.RTVFormats[i] = k.rtv[i];
    pd.DSVFormat = k.dsv;
    pd.SampleDesc = { k.samples, 0 };
    ComPtr<ID3D12PipelineState> p;
    HRESULT hr = dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&p));
    if (FAILED(hr)) Log("d3d12: pipeline state failed (%08X) vs %016llx ps %016llx", unsigned(hr), vs ? vs->hash : 0, ps ? ps->hash : 0);
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
    g_stats.psoCreated++;
    g_stats.psoMs += uint64_t((t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart);
    psos[k] = p;
    return p.Get();
}

inline void Device9::UploadConstants(const Variant* vsv, const Variant* psv)
{
    auto& ring = frames[fi].ring;
    // layout: ci[16] at 0, the bool bits at 256, c[] at 272; ci and cb are written only for
    // shaders that read them (the upload memory is write-combined: bytes cost)
    auto put = [&](const sm3::Info& info, const int (*ci)[4], const BOOL* b, const float (*c)[4], D3D12_GPU_VIRTUAL_ADDRESS& out)
    {
        int n = info.constF;
        uint8_t* p = ring.Alloc(272 + uint64_t(n) * 16, 256, &out);
        if (!p) return;
        if (info.constIB)
        {
            memcpy(p, ci, 256);
            uint32_t bits = 0;
            for (int i = 0; i < 16; i++) if (b[i]) bits |= 1u << i;
            memcpy(p + 256, &bits, 4); memset(p + 260, 0, 12);
        }
        memcpy(p + 272, c, size_t(n) * 16);
    };
    if (dVsC || vsv->id != curVsv) { put(vsv->info, vsI, vsB, vsF, cbVs); dVsC = false; List()->SetGraphicsRootConstantBufferView(0, cbVs); }
    if (dPsC || psv->id != curPsv) { put(psv->info, psI, psB, psF, cbPs); dPsC = false; List()->SetGraphicsRootConstantBufferView(1, cbPs); }
    if (dFixed)
    {
        float* p = reinterpret_cast<float*>(ring.Alloc(160, 256, &cbFixed));
        if (!p) return;
        memset(p, 0, 160);
        p[0] = vp.Width ? 1.0f / vp.Width : 0.0f; p[1] = vp.Height ? -1.0f / vp.Height : 0.0f;
        p[4] = float(rs[D3DRS_ALPHAREF] & 0xFF) / 255.0f;
        memcpy(&p[8], &rs[D3DRS_FOGSTART], 4); memcpy(&p[9], &rs[D3DRS_FOGEND], 4); memcpy(&p[10], &rs[D3DRS_FOGDENSITY], 4);
        DWORD fc = rs[D3DRS_FOGCOLOR];
        p[12] = float(fc >> 16 & 255) / 255.0f; p[13] = float(fc >> 8 & 255) / 255.0f; p[14] = float(fc & 255) / 255.0f; p[15] = 1.0f;
        memcpy(&p[16], clipPlane, sizeof clipPlane);
        List()->SetGraphicsRootConstantBufferView(2, cbFixed);
        dFixed = false;
    }
}

inline D3D12_TEXTURE_ADDRESS_MODE Address(DWORD a)
{
    switch (a)
    {
    case D3DTADDRESS_MIRROR: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    case D3DTADDRESS_CLAMP: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    case D3DTADDRESS_BORDER: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    case D3DTADDRESS_MIRRORONCE: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    default: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    }
}

inline D3D12_SAMPLER_DESC SamplerDesc(const DWORD* s, bool shadow)
{
    D3D12_SAMPLER_DESC d{};
    bool aniso = s[D3DSAMP_MINFILTER] == D3DTEXF_ANISOTROPIC || s[D3DSAMP_MAGFILTER] == D3DTEXF_ANISOTROPIC;
    bool minL = s[D3DSAMP_MINFILTER] >= D3DTEXF_LINEAR, magL = s[D3DSAMP_MAGFILTER] >= D3DTEXF_LINEAR, mipL = s[D3DSAMP_MIPFILTER] >= D3DTEXF_LINEAR;
    if (aniso && s[D3DSAMP_MAXANISOTROPY] > 1) d.Filter = D3D12_FILTER_ANISOTROPIC;
    else d.Filter = D3D12_ENCODE_BASIC_FILTER(minL ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, magL ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                              mipL ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    if (shadow) d.Filter = D3D12_FILTER(d.Filter | 0x80), d.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    else d.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    d.AddressU = Address(s[D3DSAMP_ADDRESSU]); d.AddressV = Address(s[D3DSAMP_ADDRESSV]); d.AddressW = Address(s[D3DSAMP_ADDRESSW]);
    float bias; memcpy(&bias, &s[D3DSAMP_MIPMAPLODBIAS], 4);
    d.MipLODBias = (bias > -16.0f && bias < 15.99f) ? bias : 0.0f;   // vendor FOURCC values (Fetch4) are not biases
    d.MaxAnisotropy = (std::min)((std::max)(s[D3DSAMP_MAXANISOTROPY], DWORD(1)), DWORD(16));
    DWORD bc = s[D3DSAMP_BORDERCOLOR];
    d.BorderColor[0] = float(bc >> 16 & 255) / 255.0f; d.BorderColor[1] = float(bc >> 8 & 255) / 255.0f; d.BorderColor[2] = float(bc & 255) / 255.0f; d.BorderColor[3] = float(bc >> 24) / 255.0f;
    d.MinLOD = float(s[D3DSAMP_MAXMIPLEVEL]);
    d.MaxLOD = s[D3DSAMP_MIPFILTER] == D3DTEXF_NONE ? d.MinLOD : D3D12_FLOAT32_MAX;
    return d;
}

// Shader resource views are copied into this frame's segment of the shader-visible heap when
// textures, targets or texture states changed (dTex); sampler tables are found again by content
// when sampler states changed (dSmp). The vertex stage's tables are set once per list while its
// shaders sample nothing.
inline void Device9::BindTextures(const sm3::Info& vsi, const sm3::Info& psi)
{
    UINT psCount = 0, vsCount = 0;
    for (UINT i = 0; i < 16; i++) if (psi.samplers >> i & 1) psCount = i + 1;
    for (UINT i = 0; i < 4; i++) if (vsi.samplers >> i & 1) vsCount = i + 1;
    bool vsNeeded = vsCount || !vsTablesSet;
    auto srvTable = [&](UINT first, UINT count, const sm3::Info& info, UINT param)
    {
        if (srvHead + count > SrvPerFrame) { WaitIdle(); srvHead = 0; Open(); }
        UINT base = fi * SrvPerFrame + srvHead;
        srvHead += count;
        for (UINT i = 0; i < count; i++)
        {
            UINT s = first + i;
            Image* img = (info.samplers >> i & 1) ? ImageOf(tex[s]) : nullptr;
            D3D12_CPU_DESCRIPTOR_HANDLE src{};
            int want = info.samplerType[i] ? info.samplerType[i] : 2;
            bool bound = false;
            for (UINT r = 0; r < 4 && img; r++) if (rt[r] && rt[r]->img.get() == img) bound = true;
            if (img && ds && ds->img.get() == img && rs[D3DRS_ZWRITEENABLE]) bound = true;
            if (img && img->res && !bound && img->srv.ptr)
            {
                int have = img->type == D3DRTYPE_CUBETEXTURE ? 3 : img->type == D3DRTYPE_VOLUMETEXTURE ? 4 : 2;
                if (have == want)
                {
                    src = ss[s][D3DSAMP_SRGBTEXTURE] ? img->srvSrgb : img->srv;
                    Transition(*img, ~0u, img->fmt->depth ? D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                                          : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
            }
            if (!src.ptr) src = nullSrv[want];
            dev->CopyDescriptorsSimple(1, { gpuSrvCpu.ptr + SIZE_T(base + i) * srvInc }, src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        List()->SetGraphicsRootDescriptorTable(param, { gpuSrvGpu.ptr + UINT64(base) * srvInc });
    };
    auto smpTable = [&](UINT first, UINT count, uint32_t shadowMask, UINT param)
    {
        D3D12_SAMPLER_DESC sd[16];
        for (UINT i = 0; i < count; i++) sd[i] = SamplerDesc(ss[first + i], shadowMask >> i & 1);
        uint64_t h = FastHash(sd, sizeof(D3D12_SAMPLER_DESC) * count);
        auto it = smpTables.find(h);
        UINT t;
        if (it != smpTables.end()) t = it->second;
        else
        {
            if (smpNext + 1 > SamplerTables) { WaitIdle(); smpTables.clear(); smpNext = 0; Open(); }
            t = smpNext++;
            for (UINT i = 0; i < count; i++) dev->CreateSampler(&sd[i], { gpuSmpCpu.ptr + SIZE_T(t * 16 + i) * smpInc });
            smpTables[h] = t;
        }
        List()->SetGraphicsRootDescriptorTable(param, { gpuSmpGpu.ptr + UINT64(t) * 16 * smpInc });
    };
    if (dTex)
    {
        dTex = false;
        srvTable(0, (std::max)(psCount, 1u), psi, 3);
        if (vsNeeded) srvTable(VsSamplerBase, (std::max)(vsCount, 1u), vsi, 5);
    }
    if (dSmp)
    {
        dSmp = false;
        UINT n = (std::max)(psCount, 1u);
        smpTable(0, n, depthMask & ((1u << n) - 1), 4);
        if (vsNeeded) smpTable(VsSamplerBase, (std::max)(vsCount, 1u), 0, 6);
    }
    vsTablesSet = true;
}

inline bool Device9::PrepareDraw(D3DPRIMITIVETYPE type)
{
    if (!vs || !ps) { g_stats.drawsSkipped++; return false; }
    if (emit && listOpen && rec->draws >= SegDraws) { FlushBarriers(); EndSeg(); Open(); }   // next segment: bindings start over   // fixed function: not drawn (counted)
    // shader variants
    sm3::Options vo, po;
    vo.clipMask = rs[D3DRS_CLIPPLANEENABLE] & 63;
    uint64_t declId = decl ? decl->id : 0;
    if (vs->hash != voShader || declId != voDecl)
    {
        // integer inputs: from the declaration's types for the shader's inputs
        voShader = vs->hash; voDecl = declId; voUint = voSint = 0;
        if (decl)
            for (auto& e : decl->el)
                for (auto& in : vs->info.inputs)
                    if (e.Usage == in.usage && e.UsageIndex == in.index)
                    {
                        if (e.Type == D3DDECLTYPE_UBYTE4) voUint |= 1u << in.reg;
                        else if (e.Type == D3DDECLTYPE_SHORT2 || e.Type == D3DDECLTYPE_SHORT4) voSint |= 1u << in.reg;
                    }
    }
    vo.uintInputs = voUint; vo.sintInputs = voSint;
    if (rs[D3DRS_ALPHATESTENABLE] && rs[D3DRS_ALPHAFUNC] != D3DCMP_ALWAYS) po.alphaFunc = rs[D3DRS_ALPHAFUNC];
    if (rs[D3DRS_FOGENABLE])
    {
        DWORD tm = rs[D3DRS_FOGTABLEMODE];
        po.fog = tm == D3DFOG_LINEAR ? sm3::Fog_Linear : tm == D3DFOG_EXP ? sm3::Fog_Exp : tm == D3DFOG_EXP2 ? sm3::Fog_Exp2 : sm3::Fog_Vertex;
    }
    po.shadowMask = depthMask;
    const Variant* vsv = vs->Get(uint64_t(vo.clipMask) | uint64_t(vo.uintInputs) << 8 | uint64_t(vo.sintInputs) << 24 | 1ull << 63, vo);
    const Variant* psv = ps->Get(uint64_t(po.alphaFunc) | uint64_t(po.fog) << 4 | uint64_t(po.shadowMask) << 8 | 1ull << 63, po);
    if (vsv->code.empty() || psv->code.empty()) { g_stats.drawsSkipped++; return false; }
    if (vsv->id != curVsv || psv->id != curPsv) dTex = dSmp = true;   // sampler counts and types follow the shaders
    if (dRt) dTex = true;   // targets change below: a texture bound as one gets the null view

    // pipeline state: the key is built again only when something in it may have changed
    uint8_t topoType = uint8_t(type == D3DPT_POINTLIST ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT : type <= D3DPT_LINESTRIP ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    ID3D12PipelineState* pso = lastPso;
    if (!pso || dPso || dRt || vsv->id != lastVsv || psv->id != lastPsv || declId != lastDecl || topoType != lastTopoType)
    {
        PsoKey k{};
        k.vsHash = vs->hash; k.vsKey = vsv->key; k.psHash = ps->hash; k.psKey = psv->key;
        k.layout = declId;
        DWORD sep = rs[D3DRS_SEPARATEALPHABLENDENABLE] ? 1 : 0;
        k.blend = (rs[D3DRS_ALPHABLENDENABLE] ? 1u : 0u) | (rs[D3DRS_SRCBLEND] & 31) << 1 | (rs[D3DRS_DESTBLEND] & 31) << 6 | (rs[D3DRS_BLENDOP] & 7) << 11 |
                  (rs[D3DRS_SRCBLENDALPHA] & 31) << 14 | (rs[D3DRS_DESTBLENDALPHA] & 31) << 19 | (rs[D3DRS_BLENDOPALPHA] & 7) << 24 | sep << 27;
        if (!rs[D3DRS_ALPHABLENDENABLE]) k.blend = 0;
        k.writeMask = uint16_t((rs[D3DRS_COLORWRITEENABLE] & 15) | (rs[D3DRS_COLORWRITEENABLE1] & 15) << 4 | (rs[D3DRS_COLORWRITEENABLE2] & 15) << 8 | (rs[D3DRS_COLORWRITEENABLE3] & 15) << 12);
        bool hasDs = ds && ds->img->res;
        k.zEnable = hasDs && rs[D3DRS_ZENABLE] != D3DZB_FALSE; k.zWrite = k.zEnable && rs[D3DRS_ZWRITEENABLE]; k.zFunc = uint8_t(rs[D3DRS_ZFUNC]);
        k.stencil = hasDs && ds->img->fmt->stencil && rs[D3DRS_STENCILENABLE];
        if (k.stencil)
        {
            k.twoSided = rs[D3DRS_TWOSIDEDSTENCILMODE] != 0;
            k.sFunc = uint8_t(rs[D3DRS_STENCILFUNC]); k.sFail = uint8_t(rs[D3DRS_STENCILFAIL]); k.sZFail = uint8_t(rs[D3DRS_STENCILZFAIL]); k.sPass = uint8_t(rs[D3DRS_STENCILPASS]);
            if (k.twoSided) { k.cFunc = uint8_t(rs[D3DRS_CCW_STENCILFUNC]); k.cFail = uint8_t(rs[D3DRS_CCW_STENCILFAIL]); k.cZFail = uint8_t(rs[D3DRS_CCW_STENCILZFAIL]); k.cPass = uint8_t(rs[D3DRS_CCW_STENCILPASS]); }
            k.sRead = uint8_t(rs[D3DRS_STENCILMASK]); k.sWrite = uint8_t(rs[D3DRS_STENCILWRITEMASK]);
        }
        k.fill = uint8_t(rs[D3DRS_FILLMODE]); k.cull = uint8_t(rs[D3DRS_CULLMODE]);
        k.multisample = rs[D3DRS_MULTISAMPLEANTIALIAS] != 0; k.aaLine = rs[D3DRS_ANTIALIASEDLINEENABLE] != 0;
        k.alphaToCoverage = rs[D3DRS_ADAPTIVETESS_Y] == DWORD(FourCC('A', 'T', 'O', 'C')) && rs[D3DRS_ALPHATESTENABLE];
        k.topo = topoType;
        UINT samples = rt[0] ? rt[0]->img->samples : 1;
        k.samples = uint8_t(samples);
        for (UINT i = 0; i < 4; i++) { k.rtv[i] = RtFormat(i); if (k.rtv[i] != DXGI_FORMAT_UNKNOWN) k.numRt = uint8_t(i + 1); }
        k.dsv = hasDs ? ds->img->fmt->dsv : DXGI_FORMAT_UNKNOWN;
        if (hasDs)
        {
            float bias, slope; memcpy(&bias, &rs[D3DRS_DEPTHBIAS], 4); memcpy(&slope, &rs[D3DRS_SLOPESCALEDEPTHBIAS], 4);
            float scale = ds->img->fmt->dsv == DXGI_FORMAT_D16_UNORM ? 65535.0f : ds->img->fmt->dsv == DXGI_FORMAT_D32_FLOAT ? 8388608.0f : 16777215.0f;
            k.depthBias = int32_t(bias * scale); k.slopeBias = slope;
        }
        if (!lastPso || memcmp(&k, &lastKey, sizeof k)) { pso = Pso(k, vsv, psv, decl.Get()); lastKey = k; lastPso = pso; }
        dPso = false; lastVsv = vsv->id; lastPsv = psv->id; lastDecl = declId; lastTopoType = topoType;
    }
    if (!pso) { g_stats.drawsSkipped++; return false; }
    CmdRec* l = List();
    if (pso != curPso) { l->SetPipelineState(pso); curPso = pso; }
    D3D_PRIMITIVE_TOPOLOGY topo = type == D3DPT_POINTLIST ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST : type == D3DPT_LINELIST ? D3D_PRIMITIVE_TOPOLOGY_LINELIST :
                                  type == D3DPT_LINESTRIP ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP : type == D3DPT_TRIANGLESTRIP ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    if (topo != curTopo) { l->IASetPrimitiveTopology(topo); curTopo = topo; }
    if (dRt) { BindTargets(); dRt = false; }
    if (dVp)
    {
        D3D12_VIEWPORT v{ float(vp.X), float(vp.Y), float(vp.Width), float(vp.Height), vp.MinZ, vp.MaxZ };
        l->RSSetViewports(1, &v);
        D3D12_RECT sc = rs[D3DRS_SCISSORTESTENABLE] ? D3D12_RECT{ scissor.left, scissor.top, scissor.right, scissor.bottom } : D3D12_RECT{ 0, 0, 16384, 16384 };
        l->RSSetScissorRects(1, &sc);
        dVp = false;
    }
    if (rs[D3DRS_STENCILREF] != stencilRef || dRoot) { stencilRef = uint8_t(rs[D3DRS_STENCILREF]); l->OMSetStencilRef(stencilRef); }
    if (dRoot)
    {
        DWORD bf = rs[D3DRS_BLENDFACTOR];
        float f[4] = { float(bf >> 16 & 255) / 255.0f, float(bf >> 8 & 255) / 255.0f, float(bf & 255) / 255.0f, float(bf >> 24) / 255.0f };
        l->OMSetBlendFactor(f);
        dRoot = false;
    }
    // vertex buffers: the shader's slots, plus the constant slot 15
    if (dVb)
    {
        D3D12_VERTEX_BUFFER_VIEW v[16]{};
        for (UINT i = 0; i < 15; i++)
        {
            auto& s = streams[i];
            if (!s.vb) continue;
            BufData& b = s.vb->b;
            if (b.dynamic) { if (b.curVer) b.curVer->fence.store(PendingFence(), std::memory_order_release); }
            else Transition(b, 0, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER);
            D3D12_GPU_VIRTUAL_ADDRESS a = b.Gpu();
            if (!a) continue;
            v[i] = { a + s.off, s.off < b.size ? b.size - s.off : 0, s.stride };
        }
        v[15] = { zeroVb->GetGPUVirtualAddress(), 16, 0 };
        l->IASetVertexBuffers(0, 16, v);
        dVb = false;
    }
    UploadConstants(vsv, psv);
    if (srvEpoch != srvEpochBound) dTex = true;
    BindTextures(vsv->info, psv->info);
    srvEpochBound = srvEpoch;
    curVsv = vsv->id; curPsv = psv->id;
    FlushBarriers();
    g_stats.draws++;
    return true;
}

inline UINT VertexCount(D3DPRIMITIVETYPE t, UINT prims)
{
    switch (t)
    {
    case D3DPT_POINTLIST: return prims;
    case D3DPT_LINELIST: return prims * 2;
    case D3DPT_LINESTRIP: return prims + 1;
    case D3DPT_TRIANGLELIST: return prims * 3;
    case D3DPT_TRIANGLESTRIP: case D3DPT_TRIANGLEFAN: return prims + 2;
    default: return 0;
    }
}

inline HRESULT STDMETHODCALLTYPE Device9::DrawPrimitive(D3DPRIMITIVETYPE t, UINT start, UINT count)
{
    if (Front()) { RecGuard rg_(cs); cs->Put({}, [this, t, start, count] { DrawPrimitive(t, start, count); }); return D3D_OK; }
    DevLock g(this);
    if (!count) return D3D_OK;
    if (!PrepareDraw(t)) return D3D_OK;
    if (t == D3DPT_TRIANGLEFAN)
    {
        // no fans in D3D12: an index list (0, i, i + 1)
        D3D12_GPU_VIRTUAL_ADDRESS gpu;
        uint32_t* p = reinterpret_cast<uint32_t*>(frames[fi].ring.Alloc(uint64_t(count) * 12, 16, &gpu));
        if (!p) return D3DERR_OUTOFVIDEOMEMORY;
        for (UINT i = 0; i < count; i++) { p[i * 3] = start; p[i * 3 + 1] = start + i + 1; p[i * 3 + 2] = start + i + 2; }
        D3D12_INDEX_BUFFER_VIEW iv{ gpu, count * 12, DXGI_FORMAT_R32_UINT };
        List()->IASetIndexBuffer(&iv);
        List()->DrawIndexedInstanced(count * 3, 1, 0, 0, 0);
        dIb = true;
        return D3D_OK;
    }
    List()->DrawInstanced(VertexCount(t, count), 1, start, 0);
    return D3D_OK;
}

inline HRESULT STDMETHODCALLTYPE Device9::DrawIndexedPrimitive(D3DPRIMITIVETYPE t, INT base, UINT, UINT, UINT start, UINT count)
{
    if (Front()) { RecGuard rg_(cs); cs->Put({}, [this, t, base, start, count] { DrawIndexedPrimitive(t, base, 0, 0, start, count); }); return D3D_OK; }
    DevLock g(this);
    if (!count || !ib) return D3D_OK;
    if (!PrepareDraw(t)) return D3D_OK;
    BufData& b = ib->b;
    bool i32 = b.fmt == D3DFMT_INDEX32;
    if (t == D3DPT_TRIANGLEFAN)
    {
        D3D12_GPU_VIRTUAL_ADDRESS gpu;
        uint32_t* p = reinterpret_cast<uint32_t*>(frames[fi].ring.Alloc(uint64_t(count) * 12, 16, &gpu));
        if (!p) return D3DERR_OUTOFVIDEOMEMORY;
        auto idx = [&](UINT i) -> uint32_t { return i32 ? reinterpret_cast<const uint32_t*>(b.shadow.data())[start + i] : reinterpret_cast<const uint16_t*>(b.shadow.data())[start + i]; };
        for (UINT i = 0; i < count; i++) { p[i * 3] = idx(0); p[i * 3 + 1] = idx(i + 1); p[i * 3 + 2] = idx(i + 2); }
        D3D12_INDEX_BUFFER_VIEW iv{ gpu, count * 12, DXGI_FORMAT_R32_UINT };
        List()->IASetIndexBuffer(&iv);
        List()->DrawIndexedInstanced(count * 3, 1, 0, base, 0);
        dIb = true;
        return D3D_OK;
    }
    if (dIb)
    {
        if (b.dynamic) { if (b.curVer) b.curVer->fence.store(PendingFence(), std::memory_order_release); }
        else Transition(b, 0, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER);
        FlushBarriers();
        D3D12_INDEX_BUFFER_VIEW iv{ b.Gpu(), b.size, i32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT };
        List()->IASetIndexBuffer(&iv);
        dIb = false;
    }
    List()->DrawIndexedInstanced(VertexCount(t, count), 1, start, base, 0);
    return D3D_OK;
}

// ---------------------------------------------------------------- FVF codes

// The declaration Direct3D 9 builds for an FVF code (position, blend weights, normal, point
// size, colours, texture coordinates, in that order).
inline std::vector<D3DVERTEXELEMENT9> FvfElements(DWORD fvf)
{
    std::vector<D3DVERTEXELEMENT9> e;
    WORD off = 0;
    auto add = [&](int type, int usage, int index, int size) { e.push_back({ 0, off, BYTE(type), D3DDECLMETHOD_DEFAULT, BYTE(usage), BYTE(index) }); off = WORD(off + size); };
    DWORD pos = fvf & D3DFVF_POSITION_MASK;
    if (pos == D3DFVF_XYZ) add(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0, 12);
    else if (pos == D3DFVF_XYZRHW) add(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITIONT, 0, 16);
    else if (pos == D3DFVF_XYZW) add(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITION, 0, 16);
    else if (pos >= D3DFVF_XYZB1 && pos <= D3DFVF_XYZB5)
    {
        add(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0, 12);
        int betas = int(pos - D3DFVF_XYZB1) / 2 + 1;
        bool last = (fvf & (D3DFVF_LASTBETA_UBYTE4 | D3DFVF_LASTBETA_D3DCOLOR)) != 0;
        int weights = last ? betas - 1 : betas;
        if (weights > 0) add(BYTE(D3DDECLTYPE_FLOAT1 + weights - 1), D3DDECLUSAGE_BLENDWEIGHT, 0, WORD(4 * weights));
        if (last) add((fvf & D3DFVF_LASTBETA_UBYTE4) ? D3DDECLTYPE_UBYTE4 : D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_BLENDINDICES, 0, 4);
    }
    if (fvf & D3DFVF_NORMAL) add(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_NORMAL, 0, 12);
    if (fvf & D3DFVF_PSIZE) add(D3DDECLTYPE_FLOAT1, D3DDECLUSAGE_PSIZE, 0, 4);
    if (fvf & D3DFVF_DIFFUSE) add(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 0, 4);
    if (fvf & D3DFVF_SPECULAR) add(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 1, 4);
    UINT n = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
    for (UINT i = 0; i < n && i < 8; i++)
    {
        DWORD f = (fvf >> (16 + i * 2)) & 3;   // 0: 2 floats, 1: 3, 2: 4, 3: 1
        static const BYTE type[4] = { D3DDECLTYPE_FLOAT2, D3DDECLTYPE_FLOAT3, D3DDECLTYPE_FLOAT4, D3DDECLTYPE_FLOAT1 };
        static const WORD size[4] = { 8, 12, 16, 4 };
        add(type[f], D3DDECLUSAGE_TEXCOORD, BYTE(i), size[f]);
    }
    return e;
}

inline HRESULT STDMETHODCALLTYPE Device9::SetFVF(DWORD f)
{
    if (Front()) { RecGuard rg_(cs); cs->Put({}, [this, f] { SetFVF(f); }); return D3D_OK; }
    DevLock g(this);
    fvf = f;
    if (!f) return D3D_OK;
    auto& d = fvfDecls[f];
    if (!d)
    {
        auto e = FvfElements(f);
        e.push_back(D3DDECL_END());
        IDirect3DVertexDeclaration9* p = nullptr;
        if (FAILED(CreateVertexDeclaration(e.data(), &p))) return D3DERR_INVALIDCALL;
        d.Attach(static_cast<Decl9*>(p));
        d->dev->Release(); d->ownsDev = false;   // owned by the device: no reference back
    }
    decl = d;
    return D3D_OK;
}

// ---------------------------------------------------------------- clears and copies

inline void Device9::ClearRect(UINT n, const D3DRECT* rects, std::vector<D3D12_RECT>& out) const
{
    // Direct3D 9 clears inside the viewport, and inside the scissor rectangle when it is on
    D3D12_RECT v{ LONG(vp.X), LONG(vp.Y), LONG(vp.X + vp.Width), LONG(vp.Y + vp.Height) };
    if (rs[D3DRS_SCISSORTESTENABLE]) { v.left = (std::max)(v.left, scissor.left); v.top = (std::max)(v.top, scissor.top); v.right = (std::min)(v.right, scissor.right); v.bottom = (std::min)(v.bottom, scissor.bottom); }
    if (!n || !rects) { if (v.right > v.left && v.bottom > v.top) out.push_back(v); return; }
    for (UINT i = 0; i < n; i++)
    {
        D3D12_RECT r{ (std::max)(LONG(rects[i].x1), v.left), (std::max)(LONG(rects[i].y1), v.top), (std::min)(LONG(rects[i].x2), v.right), (std::min)(LONG(rects[i].y2), v.bottom) };
        if (r.right > r.left && r.bottom > r.top) out.push_back(r);
    }
}

inline HRESULT STDMETHODCALLTYPE Device9::Clear(DWORD n, const D3DRECT* rects, DWORD flags, D3DCOLOR c, float z, DWORD s)
{
    if (Front())
    {
        RecGuard rg_(cs);
        DWORD m = rects ? n : 0;
        cs->Put({}, [this, m, flags, c, z, s](const uint8_t* x) { Clear(m, m ? reinterpret_cast<const D3DRECT*>(x) : nullptr, flags, c, z, s); }, rects, size_t(m) * sizeof(D3DRECT));
        return D3D_OK;
    }
    DevLock g(this);
    std::vector<D3D12_RECT> r;
    ClearRect(n, rects, r);
    if (r.empty()) return D3D_OK;
    CmdRec* l = List();
    if (flags & D3DCLEAR_TARGET)
    {
        float col[4] = { float(c >> 16 & 255) / 255.0f, float(c >> 8 & 255) / 255.0f, float(c & 255) / 255.0f, float(c >> 24) / 255.0f };
        for (UINT i = 0; i < 4; i++)
        {
            Surf9* t = rt[i].Get();
            if (!t || !t->img->res) continue;
            Transition(*t->img, t->Sub(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            FlushBarriers();
            l->ClearRenderTargetView(Rtv(*t->img, t->Sub(), rs[D3DRS_SRGBWRITEENABLE] != 0), col, UINT(r.size()), r.data());
        }
    }
    if ((flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) && ds && ds->img->res)
    {
        D3D12_CLEAR_FLAGS cf = D3D12_CLEAR_FLAGS(((flags & D3DCLEAR_ZBUFFER) ? D3D12_CLEAR_FLAG_DEPTH : 0) | ((flags & D3DCLEAR_STENCIL) && ds->img->fmt->stencil ? D3D12_CLEAR_FLAG_STENCIL : 0));
        if (cf)
        {
            Transition(*ds->img, ds->Sub(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
            FlushBarriers();
            l->ClearDepthStencilView(Dsv(*ds->img, ds->Sub()), cf, z, UINT8(s), UINT(r.size()), r.data());
        }
    }
    dRt = true;
    return D3D_OK;
}

inline HRESULT STDMETHODCALLTYPE Device9::ColorFill(IDirect3DSurface9* s, const RECT* rc, D3DCOLOR c)
{
    if (Front())
    {
        if (!s) return D3DERR_INVALIDCALL;
        RecGuard rg_(cs);
        bool h = rc != nullptr; RECT x = rc ? *rc : RECT{};
        cs->Put({ s }, [this, s, h, x, c] { ColorFill(s, h ? &x : nullptr, c); });
        return D3D_OK;
    }
    DevLock g(this);
    auto* t = static_cast<Surf9*>(s);
    if (!t || !t->img->res || t->img->fmt->rtv == DXGI_FORMAT_UNKNOWN) return D3DERR_INVALIDCALL;
    D3D12_RECT r = rc ? D3D12_RECT{ rc->left, rc->top, rc->right, rc->bottom } : D3D12_RECT{ 0, 0, LONG(t->img->W(t->level)), LONG(t->img->H(t->level)) };
    float col[4] = { float(c >> 16 & 255) / 255.0f, float(c >> 8 & 255) / 255.0f, float(c & 255) / 255.0f, float(c >> 24) / 255.0f };
    Transition(*t->img, t->Sub(), D3D12_RESOURCE_STATE_RENDER_TARGET);
    FlushBarriers();
    List()->ClearRenderTargetView(Rtv(*t->img, t->Sub(), false), col, 1, &r);
    dRt = true;
    return D3D_OK;
}

inline HRESULT STDMETHODCALLTYPE Device9::UpdateSurface(IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst, const POINT* dp)
{
    if (Front())
    {
        if (!src || !dst) return D3DERR_INVALIDCALL;
        RecGuard rg_(cs);
        static_cast<Surf9*>(src)->img->useSeq = cs->Next();   // its memory is read when the worker gets here
        bool hs = sr != nullptr, hp = dp != nullptr; RECT a = sr ? *sr : RECT{}; POINT b = dp ? *dp : POINT{};
        cs->Put({ src, dst }, [this, src, dst, hs, hp, a, b] { UpdateSurface(src, hs ? &a : nullptr, dst, hp ? &b : nullptr); });
        return D3D_OK;
    }
    DevLock g(this);
    auto* s = static_cast<Surf9*>(src); auto* d = static_cast<Surf9*>(dst);
    if (!s || !d || s->img->mem.empty() || !d->img->res) return D3DERR_INVALIDCALL;
    const Format& f = *s->img->fmt;
    RECT r = sr ? *sr : RECT{ 0, 0, LONG(s->img->W(s->level)), LONG(s->img->H(s->level)) };
    POINT p = dp ? *dp : POINT{ 0, 0 };
    UINT pitch, rows;
    LockLayout(f, s->img->W(s->level), s->img->H(s->level), pitch, rows);
    UINT bx = f.block ? r.left / 4 : r.left, by = f.block ? r.top / 4 : r.top;
    const uint8_t* base = s->img->mem[s->Sub()].data() + size_t(by) * pitch + size_t(bx) * f.lockBytes;
    D3D12_BOX b{ UINT(p.x), UINT(p.y), 0, UINT(p.x + r.right - r.left), UINT(p.y + r.bottom - r.top), 1 };
    Upload(*d->img, d->Sub(), b, base, pitch, pitch * rows);
    return D3D_OK;
}

inline HRESULT STDMETHODCALLTYPE Device9::UpdateTexture(IDirect3DBaseTexture9* src, IDirect3DBaseTexture9* dst)
{
    if (Front())
    {
        Image* si = ImageOf(src);
        if (!si || !dst) return D3DERR_INVALIDCALL;
        RecGuard rg_(cs);
        si->useSeq = cs->Next();
        cs->Put({ src, dst }, [this, src, dst] { UpdateTexture(src, dst); });
        return D3D_OK;
    }
    DevLock g(this);
    Image* s = ImageOf(src); Image* d = ImageOf(dst);
    if (!s || !d || s->mem.empty() || !d->res || s->type != d->type || s->levels < d->levels) return D3DERR_INVALIDCALL;
    UINT skip = s->levels - d->levels;
    for (UINT layer = 0; layer < d->layers; layer++)
        for (UINT l = 0; l < d->levels; l++)
        {
            UINT pitch, rows;
            LockLayout(*s->fmt, s->W(l + skip), s->H(l + skip), pitch, rows);
            D3D12_BOX b{ 0, 0, 0, d->W(l), d->H(l), d->D(l) };
            Upload(*d, d->Sub(l, layer), b, s->mem[s->Sub(l + skip, layer)].data(), pitch, pitch * rows);
        }
    return D3D_OK;
}

inline HRESULT STDMETHODCALLTYPE Device9::GetRenderTargetData(IDirect3DSurface9* rtS, IDirect3DSurface9* dst)
{
    Sync();
    DevLock g(this);
    auto* s = static_cast<Surf9*>(rtS); auto* d = static_cast<Surf9*>(dst);
    if (!s || !d || !s->img->res || d->img->mem.empty()) return D3DERR_INVALIDCALL;
    std::vector<uint8_t> data; UINT pitch;
    Readback(*s->img, s->Sub(), data, pitch);
    auto& m = d->img->mem[d->Sub()];
    memcpy(m.data(), data.data(), (std::min)(m.size(), data.size()));
    return D3D_OK;
}

inline HRESULT STDMETHODCALLTYPE Device9::StretchRect(IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst, const RECT* dr, D3DTEXTUREFILTERTYPE f)
{
    if (Front())
    {
        if (!src || !dst) return D3DERR_INVALIDCALL;
        RecGuard rg_(cs);
        bool ha = sr != nullptr, hb = dr != nullptr; RECT a = sr ? *sr : RECT{}, b = dr ? *dr : RECT{};
        cs->Put({ src, dst }, [this, src, dst, ha, hb, a, b, f] { StretchRect(src, ha ? &a : nullptr, dst, hb ? &b : nullptr, f); });
        return D3D_OK;
    }
    DevLock g(this);
    auto* s = static_cast<Surf9*>(src); auto* d = static_cast<Surf9*>(dst);
    if (!s || !d || !s->img->res || !d->img->res) return D3DERR_INVALIDCALL;
    RECT a = sr ? *sr : RECT{ 0, 0, LONG(s->img->W(s->level)), LONG(s->img->H(s->level)) };
    RECT b = dr ? *dr : RECT{ 0, 0, LONG(d->img->W(d->level)), LONG(d->img->H(d->level)) };
    bool sameSize = a.right - a.left == b.right - b.left && a.bottom - a.top == b.bottom - b.top;
    Image* sp = s->img.get(); Image& di = *d->img;
    UINT sSub = s->Sub();
    if (sp->samples > 1 && di.samples == 1)
    {
        // a whole-surface resolve goes straight into the target; anything else (a part of it,
        // an offset, a scale) resolves the whole surface into a temporary and goes on from there
        bool whole = sameSize && a.left == 0 && a.top == 0 && b.left == 0 && b.top == 0 && UINT(a.right) == sp->W(0) && UINT(a.bottom) == sp->H(0) &&
                     di.W(d->level) == sp->W(0) && di.H(d->level) == sp->H(0) && sp->fmt->res == di.fmt->res;
        if (whole)
        {
            Transition(*sp, sSub, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
            Transition(di, d->Sub(), D3D12_RESOURCE_STATE_RESOLVE_DEST);
            FlushBarriers();
            List()->ResolveSubresource(di.res.Get(), d->Sub(), sp->res.Get(), sSub, sp->fmt->rtv != DXGI_FORMAT_UNKNOWN ? sp->fmt->rtv : sp->fmt->srv);
            dRt = true;
            return D3D_OK;
        }
        sp = Resolved(*sp, sSub);
        if (!sp) return D3DERR_INVALIDCALL;
        sSub = 0;
    }
    Image& si = *sp;
    if (sameSize && si.fmt->res == di.fmt->res && si.samples == di.samples)
    {
        Transition(si, sSub, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(di, d->Sub(), D3D12_RESOURCE_STATE_COPY_DEST);
        FlushBarriers();
        D3D12_TEXTURE_COPY_LOCATION sl{ si.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }; sl.SubresourceIndex = sSub;
        D3D12_TEXTURE_COPY_LOCATION dl{ di.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }; dl.SubresourceIndex = d->Sub();
        if (si.fmt->depth)
            List()->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);   // depth copies are whole-subresource only
        else
        {
            D3D12_BOX box{ UINT(a.left), UINT(a.top), 0, UINT(a.right), UINT(a.bottom), 1 };
            List()->CopyTextureRegion(&dl, UINT(b.left), UINT(b.top), 0, &sl, &box);
        }
        dRt = true;
        return D3D_OK;
    }
    return Blit(si, sSub, a, di, d->Sub(), b, f != D3DTEXF_POINT && f != D3DTEXF_NONE);
}

// A multisampled surface resolved into a single-sampled texture of the device's (kept for reuse).
inline Image* Device9::Resolved(Image& src, UINT sub)
{
    if (src.fmt->rtv == DXGI_FORMAT_UNKNOWN) { Log("d3d12: StretchRect from a multisampled depth surface is not supported"); return nullptr; }
    UINT w = src.W(0), h = src.H(0);
    if (!resolveTmp || resolveTmp->w != w || resolveTmp->h != h || resolveTmp->d9fmt != src.d9fmt)
    {
        resolveTmp.reset();
        if (FAILED(NewImage(resolveTmp, D3DRTYPE_TEXTURE, w, h, 1, 1, D3DUSAGE_RENDERTARGET, src.d9fmt, D3DPOOL_DEFAULT, 1))) return nullptr;
    }
    Transition(src, sub, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    Transition(*resolveTmp, 0, D3D12_RESOURCE_STATE_RESOLVE_DEST);
    FlushBarriers();
    List()->ResolveSubresource(resolveTmp->res.Get(), 0, src.res.Get(), sub, src.fmt->rtv);
    return resolveTmp.get();
}

// A scaled or format-converting copy: one triangle that samples the source.
inline HRESULT Device9::Blit(Image& src, UINT srcSub, const RECT& sr, Image& dst, UINT dstSub, const RECT& dr, bool linear)
{
    if (!src.srv.ptr || dst.fmt->rtv == DXGI_FORMAT_UNKNOWN || src.samples > 1) { Log("d3d12: StretchRect case not supported"); return D3DERR_INVALIDCALL; }
    if (!blitRoot)
    {
        static const char* code =
            "Texture2D t : register(t0); SamplerState sp : register(s0); SamplerState sl : register(s1);\n"
            "cbuffer c : register(b0) { float4 r; float4 m; }\n"
            "void vs(uint id : SV_VertexID, out float4 p : SV_Position, out float2 uv : TEXCOORD0) { float2 t2 = float2((id << 1) & 2, id & 2); uv = lerp(r.xy, r.zw, t2); p = float4(t2 * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
            "float4 ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return m.x > 0.5 ? t.SampleLevel(sl, uv, m.y) : t.SampleLevel(sp, uv, m.y); }\n";
        ID3DBlob *b = nullptr, *e = nullptr;
        if (FAILED(g_compile(code, strlen(code), "blit", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &b, &e))) return D3DERR_INVALIDCALL;
        blitVs.assign(static_cast<uint8_t*>(b->GetBufferPointer()), static_cast<uint8_t*>(b->GetBufferPointer()) + b->GetBufferSize()); b->Release();
        if (FAILED(g_compile(code, strlen(code), "blit", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &b, &e))) return D3DERR_INVALIDCALL;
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
            st[i].MaxLOD = D3D12_FLOAT32_MAX; st[i].ShaderRegister = i; st[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        D3D12_ROOT_SIGNATURE_DESC rd{ 2, rp, 2, st, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ComPtr<ID3DBlob> sb, se;
        if (FAILED(g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sb, &se)) || FAILED(dev->CreateRootSignature(0, sb->GetBufferPointer(), sb->GetBufferSize(), IID_PPV_ARGS(&blitRoot))))
            return D3DERR_INVALIDCALL;
    }
    DXGI_FORMAT rf = dst.fmt->rtv;
    ComPtr<ID3D12PipelineState>& pso = blitPsos[rf];
    if (!pso)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = blitRoot.Get();
        pd.VS = { blitVs.data(), blitVs.size() }; pd.PS = { blitPs.data(), blitPs.size() };
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
        pd.SampleMask = 0xFFFFFFFF;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1; pd.RTVFormats[0] = rf; pd.SampleDesc = { dst.samples, 0 };
        if (FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)))) return D3DERR_INVALIDCALL;
    }
    // the source level alone: a view of that mip
    UINT level = srcSub % src.levels;
    float sw = float(src.W(level)), sh = float(src.H(level));
    float c[8] = { sr.left / sw, sr.top / sh, sr.right / sw, sr.bottom / sh, linear ? 1.0f : 0.0f, float(level), 0, 0 };
    if (srvHead + 1 > SrvPerFrame) { WaitIdle(); srvHead = 0; Open(); }
    UINT slot = fi * SrvPerFrame + srvHead++;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = src.fmt->srv; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray = { 0, src.levels, srcSub / src.levels, 1, 0, 0.0f };
    dev->CreateShaderResourceView(src.res.Get(), &sd, { gpuSrvCpu.ptr + SIZE_T(slot) * srvInc });
    // a 2D array view needs a 2D array texture in the shader; the cube/2D case is a single slice of it
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D = { 0, src.levels, 0, 0.0f };
    if (src.layers == 1) dev->CreateShaderResourceView(src.res.Get(), &sd, { gpuSrvCpu.ptr + SIZE_T(slot) * srvInc });
    Transition(src, srcSub, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(dst, dstSub, D3D12_RESOURCE_STATE_RENDER_TARGET);
    FlushBarriers();
    CmdRec* l = List();
    l->SetGraphicsRootSignature(blitRoot.Get());
    l->SetPipelineState(pso.Get());
    l->SetGraphicsRoot32BitConstants(0, 8, c, 0);
    l->SetGraphicsRootDescriptorTable(1, { gpuSrvGpu.ptr + UINT64(slot) * srvInc });
    D3D12_CPU_DESCRIPTOR_HANDLE h = Rtv(dst, dstSub, false);
    l->OMSetRenderTargets(1, &h, FALSE, nullptr);
    D3D12_VIEWPORT v{ float(dr.left), float(dr.top), float(dr.right - dr.left), float(dr.bottom - dr.top), 0, 1 };
    D3D12_RECT sc{ dr.left, dr.top, dr.right, dr.bottom };
    l->RSSetViewports(1, &v); l->RSSetScissorRects(1, &sc);
    l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    l->DrawInstanced(3, 1, 0, 0);
    // back to the device's own bindings
    l->SetGraphicsRootSignature(root.Get());
    curPso = nullptr; curTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    dRt = dVp = dVsC = dPsC = dFixed = dTex = dVb = dIb = dRoot = dSmp = true;
    vsTablesSet = false;
    return D3D_OK;
}

// ---------------------------------------------------------------- present and reset

inline HRESULT STDMETHODCALLTYPE Device9::Present(const RECT*, const RECT*, HWND, const RGNDATA*)
{
    if (Front())
    {
        {
            RecGuard rg_(cs);
            cs->Put({}, [this] { Present(nullptr, nullptr, nullptr, nullptr); cs->framesDone.fetch_add(1, std::memory_order_release); });
            cs->Submit();
        }
        uint64_t q = ++cs->framesQueued;
        cs->WaitFrames(q - 1);   // one frame recorded ahead of the worker at most
        return D3D_OK;
    }
    DevLock g(this);
    ComPtr<ID3D12Resource> buf;
    if (FAILED(swap->GetBuffer(swap->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buf)))) return D3DERR_DEVICELOST;
    Image& bb = *backBuffer->img;
    bool msaa = bb.samples > 1;   // multisampled back buffer: resolved into the swap chain
    D3D12_RESOURCE_STATES to = msaa ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(bb, 0, msaa ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { buf.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, to };
    barriers.push_back(b);
    FlushBarriers();
    if (msaa) List()->ResolveSubresource(buf.Get(), 0, bb.res.Get(), 0, DXGI_FORMAT_B8G8R8A8_UNORM);
    else List()->CopyResource(buf.Get(), bb.res.Get());
    b.Transition = { buf.Get(), 0, to, D3D12_RESOURCE_STATE_PRESENT };
    barriers.push_back(b);
    FlushBarriers();
    Submit();
    UINT interval = pres.PresentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE ? 0 : 1;
    DXGI_SWAP_CHAIN_DESC1 sd; swap->GetDesc1(&sd);
    HRESULT hr = swap->Present(interval, interval == 0 && (sd.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) ? DXGI_PRESENT_ALLOW_TEARING : 0);
    NextFrame();
    return SUCCEEDED(hr) ? D3D_OK : D3DERR_DEVICELOST;
}

inline HRESULT STDMETHODCALLTYPE Device9::Reset(D3DPRESENT_PARAMETERS* p)
{
    if (!p) return D3DERR_INVALIDCALL;
    Sync();
    if (cs) { RecGuard rg_(cs); for (auto& r : frontRt) r.Reset(); frontDs.Reset(); }
    HRESULT hr = ResetNow(p);
    if (cs) { RecGuard rg_(cs); for (UINT i = 0; i < 4; i++) frontRt[i] = rt[i]; frontDs = ds; }
    return hr;
}

inline HRESULT Device9::ResetNow(D3DPRESENT_PARAMETERS* p)
{
    DevLock g(this);
    WaitIdle();
    for (auto& r : rt) r.Reset();
    ds.Reset();
    backBuffer.Reset(); autoDepth.Reset();
    WaitIdle();
    for (auto& f : frames) f.garbage.clear();
    pres = *p;
    RECT cr; GetClientRect(wnd, &cr);
    if (!pres.BackBufferWidth) pres.BackBufferWidth = (std::max)(1L, cr.right);
    if (!pres.BackBufferHeight) pres.BackBufferHeight = (std::max)(1L, cr.bottom);
    if (pres.BackBufferFormat == D3DFMT_UNKNOWN) pres.BackBufferFormat = D3DFMT_X8R8G8B8;
    DXGI_SWAP_CHAIN_DESC1 sd; swap->GetDesc1(&sd);
    if (FAILED(swap->ResizeBuffers(swapCount, pres.BackBufferWidth, pres.BackBufferHeight, DXGI_FORMAT_B8G8R8A8_UNORM, sd.Flags))) { Log("d3d12: ResizeBuffers failed"); return D3DERR_DEVICELOST; }
    HRESULT hr = MakeBackBuffer();
    if (FAILED(hr)) return hr;
    DefaultState();
    *p = pres;
    return D3D_OK;
}

inline HRESULT STDMETHODCALLTYPE Direct3D9::CreateDevice(UINT a, D3DDEVTYPE t, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS* p, IDirect3DDevice9** pp)
{
    if (!p || !pp) return D3DERR_INVALIDCALL;
    auto d = new Device9();
    HRESULT hr = d->Init(this, sys, a, t, focus, flags, p);
    if (SUCCEEDED(hr)) { if (g_listThreads > 0) d->StartLists(UINT(g_listThreads)); if (g_threaded) d->StartCs(); *pp = d; g_devices++; return D3D_OK; }
    d->Release();
    g_fallbacks++;
    Log("d3d12: device creation failed (%08X); using Direct3D 9", unsigned(hr));
    return sys->CreateDevice(a, t, focus, flags, p, pp);
}
}
