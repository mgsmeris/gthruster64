// Stage 3 test: the same scenes drawn by the system Direct3D 9 device and by the Direct3D 12
// device (d3d9on12.h), read back and compared pixel by pixel.
//
//   d12test [--scene N] [--frames N] [--dump dir]
//
// Every scene is drawn several frames in a row (Present in between) so the frame ring, buffer
// renaming and descriptor reuse are exercised, and the last frame is compared. A scene passes
// when at most 0.2% of pixels differ by more than 2/255 in a channel.
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include "d3d9on12.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <random>
#pragma comment(lib, "d3d9.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")

namespace {

constexpr UINT W = 128, H = 128;

// ---------------------------------------------------------------- shaders (Direct3D 9 bytecode)

const char* kVs = R"(
float4 off : register(c0);
struct O { float4 p : POSITION; float4 c : COLOR0; float2 t : TEXCOORD0; float f : FOG; };
O main(float4 p : POSITION, float4 c : COLOR0, float2 t : TEXCOORD0) { O o; o.p = float4(p.xy * off.z + off.xy, p.z, p.w); o.c = c; o.t = t; o.f = 1; return o; })";
const char* kVs2 = R"(
float4 off : register(c0);
struct O { float4 p : POSITION; float4 c : COLOR0; float2 t : TEXCOORD0; };
O main(float4 p : POSITION, float4 c : COLOR0, float2 t : TEXCOORD0) { O o; o.p = float4(p.xy * off.z + off.xy, p.z, p.w); o.c = c; o.t = t; return o; })";
const char* kVsTexFetch = R"(
sampler2D vt : register(s0);
struct O { float4 p : POSITION; float4 c : COLOR0; float2 t : TEXCOORD0; };
O main(float4 p : POSITION, float4 c : COLOR0, float2 t : TEXCOORD0) { O o; float4 h = tex2Dlod(vt, float4(t, 0, 0)); o.p = float4(p.x, p.y + h.x * 0.25, p.z, p.w); o.c = h; o.t = t; return o; })";
const char* kVsInt = R"(
float4 cols[4] : register(c4);
struct O { float4 p : POSITION; float4 c : COLOR0; };
O main(float4 p : POSITION, float4 idx : BLENDINDICES, float2 s : TEXCOORD1) { O o; o.p = float4(p.xy + s / 512.0, p.z, p.w); o.c = cols[idx.y]; return o; })";
const char* kPsColor = "float4 main(float4 c : COLOR0) : COLOR { return c; }";
const char* kPsTex = "sampler2D s0 : register(s0); float4 main(float4 c : COLOR0, float2 t : TEXCOORD0) : COLOR { return tex2D(s0, t) * c; }";
const char* kPsTexOnly = "sampler2D s0 : register(s0); float4 main(float2 t : TEXCOORD0) : COLOR { return tex2D(s0, t); }";
const char* kPsCube = "samplerCUBE s0 : register(s0); float4 main(float2 t : TEXCOORD0) : COLOR { return texCUBE(s0, float3(t.x * 2 - 1, t.y * 2 - 1, 0.6)); }";
const char* kPsMrt = "struct O { float4 a : COLOR0; float4 b : COLOR1; }; O main(float4 c : COLOR0, float2 t : TEXCOORD0) { O o; o.a = c; o.b = float4(t, 1 - t.x, 1); return o; }";
const char* kPsShadow = "sampler2D sm : register(s0); float4 main(float2 t : TEXCOORD0) : COLOR { return tex2Dproj(sm, float4(t, 0.5, 1)).xxxx; }";
const char* kPsDepth = "sampler2D s0 : register(s0); float4 main(float2 t : TEXCOORD0) : COLOR { float d = tex2D(s0, t).x; return float4(d, d, d, 1); }";
const char* kPsConst = R"(
float4 k[8] : register(c0); int4 n : register(i0); bool flip : register(b0);
float4 main(float2 t : TEXCOORD0) : COLOR { float4 a = 0; for (int i = 0; i < n.x; i++) a += k[i] * t.x; if (flip) a = 1 - a; return a; })";

std::vector<DWORD> Compile(const char* src, const char* profile)
{
    ID3DBlob *b = nullptr, *e = nullptr;
    if (FAILED(D3DCompile(src, strlen(src), "t", nullptr, nullptr, "main", profile, 0, 0, &b, &e)))
    {
        printf("compile %s failed: %s\n", profile, e ? static_cast<char*>(e->GetBufferPointer()) : "?");
        exit(2);
    }
    std::vector<DWORD> v(b->GetBufferSize() / 4);
    memcpy(v.data(), b->GetBufferPointer(), v.size() * 4);
    b->Release();
    return v;
}

struct Vtx { float x, y, z, w; D3DCOLOR c; float u, v; };

// ---------------------------------------------------------------- per-device context

struct Ctx
{
    IDirect3DDevice9* d = nullptr;
    IDirect3DSurface9 *rt = nullptr, *ds = nullptr;
    IDirect3DVertexDeclaration9* decl = nullptr;
    IDirect3DVertexBuffer9* vb = nullptr;
    UINT vbUsed = 0;
    std::map<const char*, IUnknown*> shaders;
    std::vector<IUnknown*> keep;   // per-scene resources, released after the scene
    std::vector<uint32_t> out;

    template <class T> T* Keep(T* p) { keep.push_back(p); return p; }
    IDirect3DVertexShader9* Vs(const char* src, const char* prof = "vs_3_0")
    {
        auto& s = shaders[src];
        if (!s) { auto c = Compile(src, prof); IDirect3DVertexShader9* v; d->CreateVertexShader(c.data(), &v); s = v; }
        return static_cast<IDirect3DVertexShader9*>(s);
    }
    IDirect3DPixelShader9* Ps(const char* src, const char* prof = "ps_3_0")
    {
        auto& s = shaders[src];
        if (!s) { auto c = Compile(src, prof); IDirect3DPixelShader9* v; d->CreatePixelShader(c.data(), &v); s = v; }
        return static_cast<IDirect3DPixelShader9*>(s);
    }
    // vertices through a dynamic buffer: NOOVERWRITE appends, DISCARD when full
    UINT Put(const Vtx* v, UINT n)
    {
        UINT bytes = n * sizeof(Vtx);
        DWORD flags = D3DLOCK_NOOVERWRITE;
        if (vbUsed + bytes > 65536) { vbUsed = 0; flags = D3DLOCK_DISCARD; }
        void* p;
        d->SetStreamSource(0, nullptr, 0, 0);
        vb->Lock(vbUsed, bytes, &p, flags);
        memcpy(p, v, bytes);
        vb->Unlock();
        UINT start = vbUsed / sizeof(Vtx);
        vbUsed += bytes;
        d->SetStreamSource(0, vb, 0, sizeof(Vtx));
        return start;
    }
    // pixel rectangle as two triangles
    void Quad(float x0, float y0, float x1, float y1, float z, D3DCOLOR c, float u0 = 0, float v0 = 0, float u1 = 1, float v1 = 1)
    {
        auto X = [](float x) { return x / (W / 2.0f) - 1.0f; };
        auto Y = [](float y) { return 1.0f - y / (H / 2.0f); };
        Vtx v[6] = { { X(x0), Y(y0), z, 1, c, u0, v0 }, { X(x1), Y(y0), z, 1, c, u1, v0 }, { X(x0), Y(y1), z, 1, c, u0, v1 },
                     { X(x1), Y(y0), z, 1, c, u1, v0 }, { X(x1), Y(y1), z, 1, c, u1, v1 }, { X(x0), Y(y1), z, 1, c, u0, v1 } };
        d->DrawPrimitive(D3DPT_TRIANGLELIST, Put(v, 6), 2);
    }
    void Read(IDirect3DSurface9* s)
    {
        D3DSURFACE_DESC sd; s->GetDesc(&sd);
        IDirect3DSurface9* m;
        if (FAILED(d->CreateOffscreenPlainSurface(sd.Width, sd.Height, sd.Format, D3DPOOL_SYSTEMMEM, &m, nullptr))) { out.push_back(0xDEAD0001); return; }
        if (FAILED(d->GetRenderTargetData(s, m))) { out.push_back(0xDEAD0002); m->Release(); return; }
        D3DLOCKED_RECT lr;
        m->LockRect(&lr, nullptr, D3DLOCK_READONLY);
        for (UINT y = 0; y < sd.Height; y++)
            for (UINT x = 0; x < sd.Width; x++)
                out.push_back(reinterpret_cast<const uint32_t*>(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch)[x]);
        m->UnlockRect();
        m->Release();
    }
};

void Defaults(Ctx& c)
{
    IDirect3DDevice9* d = c.d;
    d->SetRenderTarget(0, c.rt);
    for (DWORD i = 1; i < 4; i++) d->SetRenderTarget(i, nullptr);
    d->SetDepthStencilSurface(c.ds);
    d->SetRenderState(D3DRS_ZENABLE, FALSE); d->SetRenderState(D3DRS_ZWRITEENABLE, TRUE); d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE); d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE); d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE); d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE); d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, 15); d->SetRenderState(D3DRS_COLORWRITEENABLE1, 15);
    for (DWORD s = 0; s < 4; s++)
    {
        d->SetTexture(s, nullptr);
        d->SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_POINT); d->SetSamplerState(s, D3DSAMP_MAGFILTER, D3DTEXF_POINT); d->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        d->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP); d->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
        d->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
    }
    d->SetTexture(D3DVERTEXTEXTURESAMPLER0, nullptr);
    D3DVIEWPORT9 vp{ 0, 0, W, H, 0, 1 }; d->SetViewport(&vp);
    float off[4] = { 0, 0, 1, 0 }; d->SetVertexShaderConstantF(0, off, 1);
    d->SetVertexDeclaration(c.decl);
    d->SetVertexShader(c.Vs(kVs));
    d->SetPixelShader(c.Ps(kPsColor));
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0xFF202020, 1.0f, 0);
}

IDirect3DTexture9* Checker(Ctx& c, UINT size, UINT levels, D3DFORMAT f = D3DFMT_A8R8G8B8, uint32_t seed = 1)
{
    IDirect3DTexture9* t;
    if (FAILED(c.d->CreateTexture(size, size, levels, 0, f, D3DPOOL_MANAGED, &t, nullptr))) return nullptr;
    std::mt19937 rng(seed);
    for (UINT l = 0; l < t->GetLevelCount(); l++)
    {
        D3DLOCKED_RECT lr;
        t->LockRect(l, &lr, nullptr, 0);
        UINT s = (std::max)(size >> l, 1u);
        if (f == D3DFMT_DXT1 || f == D3DFMT_DXT5)
        {
            UINT bytes = f == D3DFMT_DXT1 ? 8 : 16;
            for (UINT y = 0; y < (s + 3) / 4; y++)
                for (UINT x = 0; x < (s + 3) / 4 * bytes; x++) static_cast<uint8_t*>(lr.pBits)[y * lr.Pitch + x] = uint8_t(rng());
        }
        else
            for (UINT y = 0; y < s; y++)
                for (UINT x = 0; x < s; x++)
                {
                    uint32_t v = ((x ^ y) & 1) ? 0xFFE04020 : 0xFF2040E0;
                    if (l) v = 0xFF000000 | (l * 70) << 16 | (255 - l * 60) << 8 | (x * 255 / s);
                    if (f == D3DFMT_A8R8G8B8) v = (v & 0x00FFFFFF) | uint32_t((x * 37 + y * 11) & 255) << 24;
                    reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch)[x] = v;
                }
        t->UnlockRect(l);
    }
    return c.Keep(t);
}

// ---------------------------------------------------------------- scenes

struct Scene { const char* name; std::function<void(Ctx&)> run; };

std::vector<Scene> Scenes()
{
    std::vector<Scene> s;
    s.push_back({ "clear rects", [](Ctx& c) {
        D3DRECT r[2] = { { 10, 10, 50, 40 }, { 30, 60, 120, 127 } };
        c.d->Clear(2, r, D3DCLEAR_TARGET, 0x80402010, 1, 0);
        D3DVIEWPORT9 vp{ 64, 0, 64, 64, 0, 1 }; c.d->SetViewport(&vp);
        c.d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF00FF00, 1, 0);   // clipped to the viewport
        c.Read(c.rt); } });
    s.push_back({ "triangles", [](Ctx& c) {
        Vtx v[6] = { { -0.9f, 0.9f, 0, 1, 0xFFFF0000, 0, 0 }, { 0.8f, 0.7f, 0, 1, 0xFF00FF00, 0, 0 }, { -0.5f, -0.9f, 0, 1, 0xFF0000FF, 0, 0 },
                     { 0.1f, 0.1f, 0, 1, 0x80FFFFFF, 0, 0 }, { 0.95f, -0.2f, 0, 1, 0xFF808000, 0, 0 }, { 0.3f, -0.95f, 0, 1, 0xFF008080, 0, 0 } };
        c.d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(v, 6), 2);
        c.Read(c.rt); } });
    s.push_back({ "strip, fan, index buffer", [](Ctx& c) {
        Vtx v[8];
        for (int i = 0; i < 8; i++) { float a = i * 0.785f; v[i] = { cosf(a) * 0.8f, sinf(a) * 0.8f, 0, 1, D3DCOLOR(0xFF000000 | (i * 32) << 16 | (255 - i * 30) << 8 | 0x40), 0, 0 }; }
        UINT b = c.Put(v, 8);
        c.d->DrawPrimitive(D3DPT_TRIANGLEFAN, b, 6);
        IDirect3DIndexBuffer9* ib;
        c.d->CreateIndexBuffer(64, 0, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, nullptr); c.Keep(ib);
        uint16_t* p; ib->Lock(0, 0, reinterpret_cast<void**>(&p), 0);
        uint16_t idx[] = { 0, 2, 1, 3, 4, 7, 6, 5, 4, 3, 2, 1 };
        memcpy(p, idx, sizeof idx); ib->Unlock();
        c.d->SetIndices(ib);
        float off[4] = { 0.1f, 0.1f, 0.5f, 0 }; c.d->SetVertexShaderConstantF(0, off, 1);
        c.d->DrawIndexedPrimitive(D3DPT_TRIANGLESTRIP, INT(b), 0, 8, 0, 2);
        c.d->DrawIndexedPrimitive(D3DPT_TRIANGLEFAN, INT(b), 0, 8, 4, 3);
        c.d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, INT(b), 0, 8, 8, 1);
        c.Read(c.rt); } });
    s.push_back({ "textures, filters, address, mips", [](Ctx& c) {
        c.d->SetPixelShader(c.Ps(kPsTex));
        c.d->SetTexture(0, Checker(c, 16, 0));
        c.Quad(0, 0, 64, 64, 0, 0xFFFFFFFF, -1, -1, 2, 2);
        c.d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); c.d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        c.d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); c.d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_MIRROR);
        c.Quad(64, 0, 128, 64, 0, 0xFFFFFFFF, -0.5f, -0.5f, 1.5f, 1.5f);
        c.d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_POINT); c.d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP); c.d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
        c.Quad(0, 64, 64, 128, 0, 0xFFFFFFFF, 0, 0, 8, 8);   // minified: lower mips
        c.d->SetSamplerState(0, D3DSAMP_MAXMIPLEVEL, 1);
        c.Quad(64, 64, 128, 128, 0, 0xFF80FF80, 0, 0, 1, 1);
        c.d->SetSamplerState(0, D3DSAMP_MAXMIPLEVEL, 0);
        c.Read(c.rt); } });
    s.push_back({ "compressed textures", [](Ctx& c) {
        c.d->SetPixelShader(c.Ps(kPsTexOnly));
        c.d->SetTexture(0, Checker(c, 32, 1, D3DFMT_DXT1, 7));
        c.Quad(0, 0, 64, 128, 0, 0xFFFFFFFF);
        c.d->SetTexture(0, Checker(c, 32, 1, D3DFMT_DXT5, 9));
        c.Quad(64, 0, 128, 128, 0, 0xFFFFFFFF);
        c.Read(c.rt); } });
    s.push_back({ "depth, blending, stencil", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        d->SetRenderState(D3DRS_ZENABLE, TRUE); d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESS);
        c.Quad(10, 10, 90, 90, 0.5f, 0xFFFF0000);
        c.Quad(40, 40, 120, 120, 0.7f, 0xFF00FF00);   // behind: hidden where they overlap
        c.Quad(20, 70, 60, 110, 0.3f, 0xFF0000FF);
        d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE); d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA); d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        c.Quad(0, 50, 128, 80, 0.1f, 0x80FFFF00);
        d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE); d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE); d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_REVSUBTRACT);
        c.Quad(50, 0, 80, 128, 0.1f, 0xFF303030);
        d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD); d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        d->SetRenderState(D3DRS_ZENABLE, FALSE);
        d->SetRenderState(D3DRS_STENCILENABLE, TRUE); d->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS); d->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
        d->SetRenderState(D3DRS_STENCILREF, 3); d->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
        c.Quad(5, 5, 60, 30, 0, 0xFFFFFFFF);
        d->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_INCR);
        c.Quad(30, 15, 100, 25, 0, 0xFFFFFFFF);
        d->SetRenderState(D3DRS_COLORWRITEENABLE, 15); d->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
        d->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_EQUAL); d->SetRenderState(D3DRS_STENCILREF, 4);
        c.Quad(0, 0, 128, 40, 0, 0xFFFF00FF);
        d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        c.Read(c.rt); } });
    s.push_back({ "dynamic buffer, many draws, constants", [](Ctx& c) {
        for (int i = 0; i < 400; i++)
        {
            float off[4] = { (i % 20) / 10.0f - 0.95f, (i / 20) / 10.0f - 0.95f, 0.05f, 0 };
            c.d->SetVertexShaderConstantF(0, off, 1);
            Vtx v[3] = { { 0, 0, 0, 1, D3DCOLOR(0xFF000000 | i * 0x10307), 0, 0 }, { 1, 0, 0, 1, 0xFFFFFFFF, 0, 0 }, { 0, -1, 0, 1, 0xFF000000, 0, 0 } };
            c.d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(v, 3), 1);
        }
        c.Read(c.rt); } });
    s.push_back({ "render to texture, StretchRect, cube", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        IDirect3DTexture9* rtt; d->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &rtt, nullptr); c.Keep(rtt);
        IDirect3DSurface9* rts; rtt->GetSurfaceLevel(0, &rts); c.Keep(rts);
        d->SetRenderTarget(0, rts);
        d->SetDepthStencilSurface(nullptr);
        d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF103050, 1, 0);
        Vtx v[3] = { { -1, 1, 0, 1, 0xFFFF8000, 0, 0 }, { 1, 0.5f, 0, 1, 0xFF00FF80, 0, 0 }, { -0.3f, -1, 0, 1, 0xFF8000FF, 0, 0 } };
        d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(v, 3), 1);
        d->SetRenderTarget(0, c.rt);
        d->SetDepthStencilSurface(c.ds);
        d->SetPixelShader(c.Ps(kPsTexOnly));
        d->SetTexture(0, rtt);
        d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        c.Quad(0, 0, 64, 64, 0, 0xFFFFFFFF);
        // scaled copy into a render target surface, then a 1:1 copy
        IDirect3DSurface9* big; d->CreateRenderTarget(96, 96, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &big, nullptr); c.Keep(big);
        RECT sr{ 0, 0, 64, 64 }, dr{ 0, 0, 96, 96 };
        d->StretchRect(rts, &sr, big, &dr, D3DTEXF_POINT);
        RECT s2{ 0, 0, 64, 64 }, d2{ 64, 0, 128, 64 };
        d->StretchRect(big, &s2, c.rt, &d2, D3DTEXF_NONE);
        // cube map, one colour per face
        IDirect3DCubeTexture9* cube; d->CreateCubeTexture(8, 1, 0, D3DFMT_X8R8G8B8, D3DPOOL_MANAGED, &cube, nullptr); c.Keep(cube);
        D3DCOLOR fc[6] = { 0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFFFFF00, 0xFF00FFFF, 0xFFFF00FF };
        for (int f = 0; f < 6; f++)
        {
            D3DLOCKED_RECT lr; cube->LockRect(D3DCUBEMAP_FACES(f), 0, &lr, nullptr, 0);
            for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch)[x] = fc[f] - x * 0x080808 * ((fc[f] & 0x010101) ? 1 : 0);
            cube->UnlockRect(D3DCUBEMAP_FACES(f), 0);
        }
        d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT); d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        d->SetTexture(0, cube);
        d->SetPixelShader(c.Ps(kPsCube));
        c.Quad(0, 64, 128, 128, 0, 0xFFFFFFFF);
        c.Read(c.rt); } });
    s.push_back({ "alpha test, fog (ps_2_0)", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        d->SetVertexShader(c.Vs(kVs2, "vs_2_0"));
        d->SetPixelShader(c.Ps(kPsColor, "ps_2_0"));
        d->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE); d->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER); d->SetRenderState(D3DRS_ALPHAREF, 0x80);
        Vtx v[3] = { { -1, 1, 0, 1, 0x00FF0000, 0, 0 }, { 1, 1, 0, 1, 0xFF00FF00, 0, 0 }, { -1, -1, 0, 1, 0xFF0000FF, 0, 0 } };
        d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(v, 3), 1);
        d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        float fs = 0.2f, fe = 0.8f;
        d->SetRenderState(D3DRS_FOGENABLE, TRUE); d->SetRenderState(D3DRS_FOGTABLEMODE, D3DFOG_LINEAR); d->SetRenderState(D3DRS_FOGCOLOR, 0xFF8080FF);
        d->SetRenderState(D3DRS_FOGSTART, *reinterpret_cast<DWORD*>(&fs)); d->SetRenderState(D3DRS_FOGEND, *reinterpret_cast<DWORD*>(&fe));
        Vtx w[3] = { { 1, -1, 0, 1, 0xFFFF0000, 0, 0 }, { 1, 1, 1, 1, 0xFFFF0000, 0, 0 }, { -1, -1, 0.5f, 1, 0xFFFF0000, 0, 0 } };
        d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(w, 3), 1);
        d->SetRenderState(D3DRS_FOGENABLE, FALSE);
        c.Read(c.rt); } });
    s.push_back({ "viewport, scissor, culling", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        D3DVIEWPORT9 vp{ 16, 8, 80, 100, 0, 1 }; d->SetViewport(&vp);
        RECT sc{ 30, 20, 110, 70 }; d->SetScissorRect(&sc);
        d->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
        c.Quad(0, 0, 128, 128, 0, 0xFFC08040);
        d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        D3DVIEWPORT9 full{ 0, 0, W, H, 0, 1 }; d->SetViewport(&full);
        d->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
        Vtx cw[3] = { { -1, -0.2f, 0, 1, 0xFF00FF00, 0, 0 }, { -0.2f, -0.2f, 0, 1, 0xFF00FF00, 0, 0 }, { -1, -1, 0, 1, 0xFF00FF00, 0, 0 } };
        Vtx ccw[3] = { { 0, -0.2f, 0, 1, 0xFFFF0000, 0, 0 }, { 0, -1, 0, 1, 0xFFFF0000, 0, 0 }, { 0.8f, -0.2f, 0, 1, 0xFFFF0000, 0, 0 } };
        d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(cw, 3), 1);
        d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(ccw, 3), 1);   // culled
        d->SetRenderState(D3DRS_CULLMODE, D3DCULL_CW);
        d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(cw, 3), 1);    // culled
        Vtx ccw2[3] = { { 0.1f, -0.3f, 0, 1, 0xFF0000FF, 0, 0 }, { 0.1f, -1, 0, 1, 0xFF0000FF, 0, 0 }, { 0.9f, -0.3f, 0, 1, 0xFF0000FF, 0, 0 } };
        d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(ccw2, 3), 1);
        c.Read(c.rt); } });
    s.push_back({ "write masks, separate alpha, blend factor", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        d->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_ALPHA);
        c.Quad(0, 0, 64, 64, 0, 0x80FFFFFF);
        d->SetRenderState(D3DRS_COLORWRITEENABLE, 15);
        d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE); d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
        d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_BLENDFACTOR); d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVBLENDFACTOR);
        d->SetRenderState(D3DRS_SRCBLENDALPHA, D3DBLEND_ZERO); d->SetRenderState(D3DRS_DESTBLENDALPHA, D3DBLEND_ONE);
        d->SetRenderState(D3DRS_BLENDFACTOR, 0x40C08020);
        c.Quad(32, 32, 128, 128, 0, 0xFF20E0A0);
        d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_DESTCOLOR); d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
        c.Quad(0, 80, 100, 110, 0, 0xFF808080);
        c.Read(c.rt); } });
    s.push_back({ "sRGB read and write", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        d->SetPixelShader(c.Ps(kPsTexOnly));
        d->SetTexture(0, Checker(c, 16, 1));
        d->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, TRUE);
        c.Quad(0, 0, 64, 128, 0, 0xFFFFFFFF);
        d->SetRenderState(D3DRS_SRGBWRITEENABLE, TRUE);
        c.Quad(64, 0, 128, 64, 0, 0xFFFFFFFF);
        d->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
        c.Quad(64, 64, 128, 128, 0, 0xFFFFFFFF);
        d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        c.Read(c.rt); } });
    s.push_back({ "occlusion and event queries", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        IDirect3DQuery9 *q, *e;
        d->CreateQuery(D3DQUERYTYPE_OCCLUSION, &q); d->CreateQuery(D3DQUERYTYPE_EVENT, &e); c.Keep(q); c.Keep(e);
        d->SetRenderState(D3DRS_ZENABLE, TRUE);
        c.Quad(0, 0, 64, 64, 0.2f, 0xFFFF0000);
        q->Issue(D3DISSUE_BEGIN);
        c.Quad(32, 32, 96, 96, 0.5f, 0xFF00FF00);   // a quarter hidden
        q->Issue(D3DISSUE_END);
        e->Issue(D3DISSUE_END);
        DWORD n = 0; BOOL done = FALSE;
        for (int i = 0; i < 100000 && q->GetData(&n, sizeof n, D3DGETDATA_FLUSH) == S_FALSE; i++) Sleep(0);
        for (int i = 0; i < 100000 && e->GetData(&done, sizeof done, D3DGETDATA_FLUSH) == S_FALSE; i++) Sleep(0);
        c.Read(c.rt);
        c.out.push_back(n); c.out.push_back(done); } });
    s.push_back({ "vertex texture fetch", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        IDirect3DTexture9* t;
        if (FAILED(d->CreateTexture(4, 4, 1, 0, D3DFMT_A32B32G32R32F, D3DPOOL_MANAGED, &t, nullptr))) { c.out.push_back(0xDEAD0003); return; }
        c.Keep(t);
        D3DLOCKED_RECT lr; t->LockRect(0, &lr, nullptr, 0);
        for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) { float* p = reinterpret_cast<float*>(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch) + x * 4; p[0] = x * 0.25f; p[1] = y * 0.25f; p[2] = 0.5f; p[3] = 1; }
        t->UnlockRect(0);
        d->SetTexture(D3DVERTEXTEXTURESAMPLER0, t);
        d->SetSamplerState(D3DVERTEXTEXTURESAMPLER0, D3DSAMP_MINFILTER, D3DTEXF_POINT); d->SetSamplerState(D3DVERTEXTEXTURESAMPLER0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        d->SetVertexShader(c.Vs(kVsTexFetch));
        Vtx v[3] = { { -0.9f, 0.5f, 0, 1, 0, 0.1f, 0.1f }, { 0.9f, 0.5f, 0, 1, 0, 0.9f, 0.1f }, { 0, -0.8f, 0, 1, 0, 0.6f, 0.9f } };
        d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(v, 3), 1);
        d->SetTexture(D3DVERTEXTEXTURESAMPLER0, nullptr);
        c.Read(c.rt); } });
    s.push_back({ "multiple render targets", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        IDirect3DSurface9* rt2; d->CreateRenderTarget(W, H, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &rt2, nullptr); c.Keep(rt2);
        d->SetRenderTarget(1, rt2);
        d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF000000, 1, 0);
        d->SetPixelShader(c.Ps(kPsMrt));
        c.Quad(10, 10, 118, 118, 0, 0xFF40C0FF);
        d->SetRenderTarget(1, nullptr);
        c.Read(c.rt); c.Read(rt2); } });
    s.push_back({ "integer vertex inputs, integer and bool constants", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        D3DVERTEXELEMENT9 el[] = { { 0, 0, D3DDECLTYPE_FLOAT4, 0, D3DDECLUSAGE_POSITION, 0 }, { 0, 16, D3DDECLTYPE_UBYTE4, 0, D3DDECLUSAGE_BLENDINDICES, 0 },
                                   { 0, 20, D3DDECLTYPE_SHORT2, 0, D3DDECLUSAGE_TEXCOORD, 1 }, D3DDECL_END() };
        IDirect3DVertexDeclaration9* decl; d->CreateVertexDeclaration(el, &decl); c.Keep(decl);
        d->SetVertexDeclaration(decl);
        d->SetVertexShader(c.Vs(kVsInt));
        float cols[16] = { 1, 0, 0, 1, 0, 1, 0, 1, 0, 0, 1, 1, 1, 1, 0, 1 };
        d->SetVertexShaderConstantF(4, cols, 4);
        struct V { float x, y, z, w; uint8_t i[4]; int16_t s[2]; } v[6] = {
            { -1, 1, 0, 1, { 0, 0, 0, 0 }, { 0, 0 } }, { 0, 1, 0, 1, { 0, 1, 0, 0 }, { 0, 0 } }, { -1, 0, 0, 1, { 0, 2, 0, 0 }, { 0, 0 } },
            { 0, 0, 0, 1, { 0, 3, 0, 0 }, { 100, -50 } }, { 1, 0, 0, 1, { 0, 3, 0, 0 }, { 100, -50 } }, { 0.5f, -1, 0, 1, { 0, 1, 0, 0 }, { 100, -50 } } };
        IDirect3DVertexBuffer9* vb; d->CreateVertexBuffer(sizeof v, D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &vb, nullptr); c.Keep(vb);
        void* p; vb->Lock(0, 0, &p, 0); memcpy(p, v, sizeof v); vb->Unlock();
        d->SetStreamSource(0, vb, 0, sizeof(V));
        d->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);
        d->SetVertexDeclaration(c.decl);
        d->SetVertexShader(c.Vs(kVs));
        d->SetPixelShader(c.Ps(kPsConst));
        float k[32]; for (int i = 0; i < 32; i++) k[i] = 0.03f * (i % 7) + 0.02f;
        d->SetPixelShaderConstantF(0, k, 8);
        int n[4] = { 5, 0, 1, 0 }; d->SetPixelShaderConstantI(0, n, 1);
        BOOL b = TRUE; d->SetPixelShaderConstantB(0, &b, 1);
        c.Quad(0, 100, 128, 128, 0, 0xFFFFFFFF);
        c.Read(c.rt); } });
    s.push_back({ "UpdateTexture, UpdateSurface, ColorFill", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        IDirect3DTexture9 *sys, *gpu;
        d->CreateTexture(32, 32, 2, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr); c.Keep(sys);
        d->CreateTexture(32, 32, 2, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &gpu, nullptr); c.Keep(gpu);
        for (UINT l = 0; l < 2; l++)
        {
            D3DLOCKED_RECT lr; sys->LockRect(l, &lr, nullptr, 0);
            for (UINT y = 0; y < (32u >> l); y++) for (UINT x = 0; x < (32u >> l); x++) reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch)[x] = 0xFF000000 | (x * 8) << 16 | (y * 8) << 8 | l * 200;
            sys->UnlockRect(l);
        }
        d->UpdateTexture(sys, gpu);
        IDirect3DSurface9 *ss, *gs; sys->GetSurfaceLevel(0, &ss); gpu->GetSurfaceLevel(0, &gs); c.Keep(ss); c.Keep(gs);
        RECT r{ 4, 4, 12, 20 }; POINT p{ 20, 2 };
        d->UpdateSurface(ss, &r, gs, &p);
        d->SetPixelShader(c.Ps(kPsTexOnly));
        d->SetTexture(0, gpu);
        c.Quad(0, 0, 64, 64, 0, 0xFFFFFFFF);
        d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
        c.Quad(64, 0, 80, 16, 0, 0xFFFFFFFF);   // minified to level 1
        RECT f{ 10, 80, 100, 120 };
        d->ColorFill(c.rt, &f, 0xFF336699);
        c.Read(c.rt); } });
    s.push_back({ "depth textures: INTZ and hardware shadow compare", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        for (int kind = 0; kind < 2; kind++)
        {
            IDirect3DTexture9* dt;
            D3DFORMAT f = kind ? D3DFMT_D24S8 : D3DFORMAT(MAKEFOURCC('I', 'N', 'T', 'Z'));
            if (FAILED(d->CreateTexture(64, 64, 1, D3DUSAGE_DEPTHSTENCIL, f, D3DPOOL_DEFAULT, &dt, nullptr))) { c.out.push_back(0xDEAD0010 + kind); continue; }
            c.Keep(dt);
            IDirect3DSurface9* ds; dt->GetSurfaceLevel(0, &ds); c.Keep(ds);
            IDirect3DSurface9* tmp; d->CreateRenderTarget(64, 64, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &tmp, nullptr); c.Keep(tmp);
            d->SetRenderTarget(0, tmp);
            d->SetDepthStencilSurface(ds);
            d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
            d->SetRenderState(D3DRS_ZENABLE, TRUE);
            Vtx v[3] = { { -1, 1, 0.1f, 1, 0, 0, 0 }, { 1, 1, 0.9f, 1, 0, 0, 0 }, { -1, -1, 0.4f, 1, 0, 0, 0 } };
            d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(v, 3), 1);
            d->SetRenderState(D3DRS_ZENABLE, FALSE);
            d->SetRenderTarget(0, c.rt);
            d->SetDepthStencilSurface(c.ds);
            d->SetPixelShader(c.Ps(kind ? kPsShadow : kPsDepth));
            d->SetTexture(0, dt);
            c.Quad(kind * 64.0f, 0, kind * 64.0f + 64, 64, 0, 0xFFFFFFFF);
            d->SetTexture(0, nullptr);
        }
        c.Read(c.rt); } });
    s.push_back({ "FVF codes in place of a declaration", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        d->SetFVF(D3DFVF_XYZW | D3DFVF_DIFFUSE | D3DFVF_TEX1);   // the same layout as Vtx
        c.d->SetPixelShader(c.Ps(kPsTex));
        c.d->SetTexture(0, Checker(c, 8, 1));
        c.Quad(8, 8, 120, 60, 0, 0xFFFFC080, 0, 0, 2, 1);
        DWORD f = 0; d->GetFVF(&f);
        d->SetVertexDeclaration(c.decl);
        DWORD f2 = 1; d->GetFVF(&f2);
        c.Quad(8, 70, 120, 120, 0, 0xFF80C0FF, 0, 0, 1, 2);
        c.Read(c.rt);
        c.out.push_back(f); c.out.push_back(f2); } });
    s.push_back({ "texture left bound while it is a render target", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        IDirect3DTexture9* rtt; d->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &rtt, nullptr); c.Keep(rtt);
        IDirect3DSurface9* rts; rtt->GetSurfaceLevel(0, &rts); c.Keep(rts);
        d->SetPixelShader(c.Ps(kPsTexOnly));
        d->SetTexture(0, rtt);
        for (int pass = 0; pass < 3; pass++)
        {
            d->SetRenderTarget(0, rts);   // still bound at s0; this draw does not sample it
            d->SetDepthStencilSurface(nullptr);
            d->SetPixelShader(c.Ps(kPsColor));
            d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF000000 | pass * 0x305070, 1, 0);
            Vtx v[3] = { { -1, 1, 0, 1, D3DCOLOR(0xFFFF0000 >> (pass * 8)), 0, 0 }, { 1, 1, 0, 1, 0xFFFFFFFF, 0, 0 }, { -1, -1, 0, 1, 0xFF00FF00, 0, 0 } };
            d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(v, 3), 1);
            d->SetRenderTarget(0, c.rt);
            d->SetDepthStencilSurface(c.ds);
            d->SetPixelShader(c.Ps(kPsTexOnly));   // samples it, without a new SetTexture
            c.Quad(pass * 40.0f, 0, pass * 40.0f + 40, 128, 0, 0xFFFFFFFF);
        }
        c.Read(c.rt); } });
    s.push_back({ "multisampled target, resolve and scaled StretchRect", [](Ctx& c) {
        IDirect3DDevice9* d = c.d;
        IDirect3DSurface9* ms;
        if (FAILED(d->CreateRenderTarget(W, H, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &ms, nullptr))) { c.out.push_back(0xDEAD0020); return; }
        c.Keep(ms);
        IDirect3DSurface9* msd; d->CreateDepthStencilSurface(W, H, D3DFMT_D24S8, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &msd, nullptr); c.Keep(msd);
        d->SetRenderTarget(0, ms);
        d->SetDepthStencilSurface(msd);
        d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF102030, 1, 0);
        d->SetRenderState(D3DRS_ZENABLE, TRUE);
        // rectangles with edges on pixel boundaries: every pixel is fully covered or not at all.
        // (Sample positions of the D3D9 driver and of D3D12 differ, so partly covered pixels
        // on slanted edges resolve differently; that is not compared.)
        c.Quad(4.5f, 6.5f, 90.5f, 70.5f, 0.5f, 0xFFFF8040);
        c.Quad(30.5f, 40.5f, 120.5f, 120.5f, 0.7f, 0xFF4080FF);   // partly behind
        c.Quad(20.5f, 90.5f, 50.5f, 126.5f, 0.3f, 0xFFFFFFFF);
        d->SetRenderState(D3DRS_ZENABLE, FALSE);
        // 1:1 resolve into the left half (edges and all)
        RECT half{ 0, 0, 64, 128 };
        d->StretchRect(ms, &half, c.rt, &half, D3DTEXF_NONE);
        // 2:1 down-scale into a texture shown on the right. Edge-free content: scaling from a
        // multisampled surface, the D3D9 driver reads raw samples on antialiased edges.
        d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF000000, 1, 0);
        Vtx g[6] = { { -1, 1, 0, 1, 0xFF000000, 0, 0 }, { 1, 1, 0, 1, 0xFF800000, 0, 0 }, { -1, -1, 0, 1, 0xFF008000, 0, 0 },
                     { 1, 1, 0, 1, 0xFF800000, 0, 0 }, { 1, -1, 0, 1, 0xFF808040, 0, 0 }, { -1, -1, 0, 1, 0xFF008000, 0, 0 } };
        d->DrawPrimitive(D3DPT_TRIANGLELIST, c.Put(g, 6), 2);
        IDirect3DTexture9* down; d->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &down, nullptr); c.Keep(down);
        IDirect3DSurface9* ss; down->GetSurfaceLevel(0, &ss); c.Keep(ss);
        d->StretchRect(ms, nullptr, ss, nullptr, D3DTEXF_POINT);
        d->SetRenderTarget(0, c.rt);
        d->SetDepthStencilSurface(c.ds);
        d->SetPixelShader(c.Ps(kPsTexOnly));
        d->SetTexture(0, down);
        c.Quad(64, 0, 128, 64, 0, 0xFFFFFFFF);
        c.Read(c.rt); } });
    return s;
}

// ---------------------------------------------------------------- devices

HWND MakeWindow()
{
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"d12test";
    RegisterClassW(&wc);
    return CreateWindowW(L"d12test", L"d12test", WS_OVERLAPPEDWINDOW, 0, 0, W + 16, H + 39, nullptr, nullptr, wc.hInstance, nullptr);
}

IDirect3DDevice9* MakeDevice(IDirect3D9* d3d, HWND wnd, bool msaa = false)
{
    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth = W; pp.BackBufferHeight = H; pp.BackBufferFormat = D3DFMT_X8R8G8B8; pp.BackBufferCount = 1;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = wnd; pp.Windowed = TRUE;
    pp.EnableAutoDepthStencil = TRUE; pp.AutoDepthStencilFormat = D3DFMT_D24S8; pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    if (msaa) pp.MultiSampleType = D3DMULTISAMPLE_4_SAMPLES;   // the back buffer and its depth only; scenes draw to their own targets
    IDirect3DDevice9* d = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &pp, &d);
    if (FAILED(hr)) { printf("CreateDevice failed %08X\n", unsigned(hr)); return nullptr; }
    return d;
}

bool Setup(Ctx& c, IDirect3DDevice9* d)
{
    c.d = d;
    if (FAILED(d->CreateRenderTarget(W, H, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &c.rt, nullptr))) return false;
    if (FAILED(d->CreateDepthStencilSurface(W, H, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &c.ds, nullptr))) return false;
    D3DVERTEXELEMENT9 el[] = { { 0, 0, D3DDECLTYPE_FLOAT4, 0, D3DDECLUSAGE_POSITION, 0 }, { 0, 16, D3DDECLTYPE_D3DCOLOR, 0, D3DDECLUSAGE_COLOR, 0 },
                               { 0, 20, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0 }, D3DDECL_END() };
    d->CreateVertexDeclaration(el, &c.decl);
    return SUCCEEDED(d->CreateVertexBuffer(65536, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &c.vb, nullptr));
}

void Teardown(Ctx& c)
{
    c.d->SetStreamSource(0, nullptr, 0, 0); c.d->SetIndices(nullptr);
    c.d->SetVertexShader(nullptr); c.d->SetPixelShader(nullptr); c.d->SetVertexDeclaration(nullptr);
    for (DWORD i = 0; i < 4; i++) c.d->SetTexture(i, nullptr);
    c.d->SetTexture(D3DVERTEXTEXTURESAMPLER0, nullptr);
    c.d->SetRenderTarget(0, nullptr);
    c.d->SetDepthStencilSurface(nullptr);
    for (auto* k : c.keep) k->Release();
    c.keep.clear();
    for (auto& s : c.shaders) s.second->Release();
    c.rt->Release(); c.ds->Release(); c.decl->Release(); c.vb->Release();
}

// ---------------------------------------------------------------- submission benchmark

// A frame shaped like Source's: many small indexed draws, each with its own vertex constants
// (a matrix) and pixel constants, textures changing every few draws, blend and sampler state
// now and then, shaders and buffers switching every few dozen. The GPU work is tiny, so the
// time is what the calling thread spends submitting. Returns ms per frame (calling thread).
const char* kVsBench = R"(
float4x4 m : register(c20); float4 tint : register(c24);
struct O { float4 p : POSITION; float4 c : COLOR0; float2 t : TEXCOORD0; };
O main(float4 p : POSITION, float4 c : COLOR0, float2 t : TEXCOORD0) { O o; o.p = mul(p, m); o.c = c * tint; o.t = t; return o; })";
const char* kPsBench[4] = {
    "sampler2D a : register(s0); float4 k[2] : register(c0); float4 main(float4 c : COLOR0, float2 t : TEXCOORD0) : COLOR { return tex2D(a, t) * c * k[0] + k[1]; }",
    "sampler2D a : register(s0); sampler2D b : register(s1); float4 k[2] : register(c0); float4 main(float4 c : COLOR0, float2 t : TEXCOORD0) : COLOR { return tex2D(a, t) * tex2D(b, t * 2) * k[0] + c * k[1]; }",
    "sampler2D a : register(s0); float4 k[2] : register(c0); float4 main(float4 c : COLOR0, float2 t : TEXCOORD0) : COLOR { float4 x = tex2D(a, t); return lerp(x, c, k[0].x) + k[1]; }",
    "sampler2D a : register(s0); sampler2D b : register(s1); float4 k[2] : register(c0); float4 main(float2 t : TEXCOORD0) : COLOR { return tex2D(a, t) + tex2D(b, t) * k[0]; }" };

// busy: if given, gets the calling thread's ms per frame without the time it waited for the
// command stream thread
double Bench(IDirect3DDevice9* d, int frames, int draws, double* busy = nullptr)
{
    std::atomic<uint64_t>* waitNs = nullptr;
    if (busy) { auto* x = static_cast<d12::Device9*>(d); if (x->cs) waitNs = &x->cs->waitNs; }
    uint64_t waited = 0;
    Ctx c;
    Setup(c, d);
    IDirect3DTexture9* tex[8];
    for (int i = 0; i < 8; i++) tex[i] = Checker(c, 64, 0, D3DFMT_A8R8G8B8, i + 1);
    IDirect3DVertexBuffer9* vb[2]; IDirect3DIndexBuffer9* ib[2];
    for (int k = 0; k < 2; k++)
    {
        d->CreateVertexBuffer(4096 * sizeof(Vtx), D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &vb[k], nullptr); c.Keep(vb[k]);
        Vtx* v; vb[k]->Lock(0, 0, reinterpret_cast<void**>(&v), 0);
        for (int i = 0; i < 4096; i++) { float x = (i % 64) / 32.0f - 1, y = (i / 64) / 32.0f - 1; v[i] = { x, y, 0.5f, 1, D3DCOLOR(0xFF000000 | i * 2654435761u), float(i & 1), float(i >> 1 & 1) }; }
        vb[k]->Unlock();
        d->CreateIndexBuffer(6 * 1024 * 2, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib[k], nullptr); c.Keep(ib[k]);
        uint16_t* p; ib[k]->Lock(0, 0, reinterpret_cast<void**>(&p), 0);
        for (int q = 0; q < 1024; q++) { uint16_t b = uint16_t(q * 4 % 4000); uint16_t t[6] = { b, uint16_t(b + 1), uint16_t(b + 64), uint16_t(b + 1), uint16_t(b + 65), uint16_t(b + 64) }; memcpy(p + q * 6, t, 12); }
        ib[k]->Unlock();
    }
    IDirect3DVertexShader9* vs = c.Vs(kVsBench);
    IDirect3DPixelShader9* ps[4];
    for (int i = 0; i < 4; i++) ps[i] = c.Ps(kPsBench[i]);
    double total = 0;
    int warm = 5;
    for (int f = 0; f < frames + warm; f++)
    {
        auto t0 = std::chrono::steady_clock::now();
        uint64_t w0 = waitNs ? waitNs->load() : 0;
        d->BeginScene();
        d->SetRenderTarget(0, c.rt);
        d->SetDepthStencilSurface(c.ds);
        d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF000000, 1, 0);
        d->SetVertexDeclaration(c.decl);
        d->SetVertexShader(vs);
        d->SetRenderState(D3DRS_ZENABLE, TRUE); d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE); d->SetRenderState(D3DRS_LIGHTING, FALSE);
        for (int i = 0; i < draws; i++)
        {
            if (i % 40 == 0) { d->SetPixelShader(ps[(i / 40) & 3]); d->SetStreamSource(0, vb[(i / 40) & 1], 0, sizeof(Vtx)); d->SetIndices(ib[(i / 80) & 1]); }
            if (i % 3 == 0) { d->SetTexture(0, tex[i % 8]); d->SetTexture(1, tex[(i + 3) % 8]); }
            if (i % 10 == 0)
            {
                d->SetRenderState(D3DRS_ALPHABLENDENABLE, (i / 10) & 1);
                d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA); d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
                d->SetSamplerState(0, D3DSAMP_MINFILTER, (i / 20) & 1 ? D3DTEXF_LINEAR : D3DTEXF_POINT);
            }
            float s = 0.02f, x = (i % 97) / 48.0f - 1, y = (i % 89) / 44.0f - 1;
            float m[20] = { s, 0, 0, 0, 0, s, 0, 0, 0, 0, 1, 0, x, y, 0, 1, 1, 1, 1, 1 };
            d->SetVertexShaderConstantF(20, m, 5);
            float k[8] = { 1, 1, 1, 1, float(i & 7) / 8.0f, 0, 0, 0 };
            d->SetPixelShaderConstantF(0, k, 2);
            d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4096, (i % 1000) * 6, 2);
        }
        d->EndScene();
        d->Present(nullptr, nullptr, nullptr, nullptr);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (f >= warm) { total += ms; if (waitNs) waited += waitNs->load() - w0; }
    }
    Teardown(c);
    if (busy) *busy = (total - waited / 1e6) / frames;
    return total / frames;
}

void Dump(const char* dir, const char* tag, int scene, const std::vector<uint32_t>& px)
{
    if (!dir || px.size() < W * H) return;
    char name[512]; snprintf(name, sizeof name, "%s\\scene%02d-%s.ppm", dir, scene, tag);
    FILE* f = fopen(name, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", W, H);
    for (UINT i = 0; i < W * H; i++) { uint8_t rgb[3] = { uint8_t(px[i] >> 16), uint8_t(px[i] >> 8), uint8_t(px[i]) }; fwrite(rgb, 1, 3, f); }
    fclose(f);
}

}   // namespace

int main(int argc, char** argv)
{
    int only = -1, frames = 4;
    bool msaa = false;
    int bench = 0;   // draws per frame
    const char* dump = nullptr;
    for (int i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "--scene") && i + 1 < argc) only = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = (std::max)(1, atoi(argv[++i]));
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = argv[++i];
        else if (!strcmp(argv[i], "--debug")) d12::g_debugLayer = true;
        else if (!strcmp(argv[i], "--msaa")) msaa = true;
        else if (!strcmp(argv[i], "--threaded")) d12::g_threaded = true;
        else if (!strcmp(argv[i], "--lists") && i + 1 < argc) d12::g_listThreads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bench") && i + 1 < argc) bench = atoi(argv[++i]);
    }
    d12::g_log = [](const char* s) { printf("  [d12] %s\n", s); };
    HWND wnd = MakeWindow();
    IDirect3D9* sys = Direct3DCreate9(D3D_SDK_VERSION);
    if (!sys) { printf("no Direct3D 9\n"); return 2; }
    sys->AddRef();
    auto* ours = new d12::Direct3D9(sys);   // takes the second reference
    IDirect3DDevice9* ref = MakeDevice(sys, wnd);
    IDirect3DDevice9* dev = MakeDevice(ours, wnd, msaa);
    if (!ref || !dev) return 2;
    if (d12::g_fallbacks) { printf("the Direct3D 12 device was not created (fell back to Direct3D 9)\n"); return 2; }

    if (bench)
    {
        // each device twice, alternating, so clocks and caches settle; the second run counts
        // then the same on a device with the command stream thread
        bool threadedOnly = d12::g_threaded;
        double r9 = 0, r12 = 0, rT = 0, busy = 0;
        if (!threadedOnly)
            for (int round = 0; round < 2; round++) { r9 = Bench(ref, 100, bench); r12 = Bench(dev, 100, bench); }
        dev->Release();
        d12::g_threaded = true;
        dev = MakeDevice(ours, MakeWindow(), msaa);   // a window of its own: the old swap chain may still hold the first
        if (!dev || d12::g_fallbacks) { printf("the threaded Direct3D 12 device was not created\n"); return 2; }
        for (int round = 0; round < 2; round++) { if (round) d12::g_stats.emitNs = 0; rT = Bench(dev, 100, bench, &busy); }
        auto& st = d12::g_stats;
        auto* cs = static_cast<d12::Device9*>(dev)->cs;
        printf("submission, %d draws per frame, 100 frames, ms per frame on the calling thread:\n", bench);
        if (!threadedOnly) printf("  Direct3D 9 %.2f, Direct3D 12 %.2f\n", r9, r12);
        printf("  Direct3D 12 threaded %.2f per frame, of which recording %.2f (the rest waits for the worker)\n", rT, busy);
        printf("d3d12: %llu submits, %llu CPU waits on the GPU; command stream %llu chunks, %llu caller waits\n", (unsigned long long)st.flushes.load(), (unsigned long long)st.waits.load(),
               (unsigned long long)cs->chunks.load(), (unsigned long long)cs->waits.load());
        if (d12::g_listThreads > 0)
            printf("parallel lists: %d emitter threads, %llu lists, emitters busy %.2f ms per frame (threaded run, all threads)\n", d12::g_listThreads,
                   (unsigned long long)st.lists.load(), st.emitNs.load() / 1e6 / 105.0);
        dev->Release(); ref->Release(); ours->Release();
        return 0;
    }
    auto scenes = Scenes();
    int pass = 0, run = 0;
    double tRef = 0, tDev = 0;
    for (int si = 0; si < int(scenes.size()); si++)
    {
        if (only >= 0 && si != only) continue;
        run++;
        std::vector<uint32_t> out[2];
        IDirect3DDevice9* devs[2] = { ref, dev };
        for (int k = 0; k < 2; k++)
        {
            Ctx c;
            if (!Setup(c, devs[k])) { printf("setup failed on %s\n", k ? "d3d12" : "d3d9"); return 2; }
            auto t0 = std::chrono::steady_clock::now();
            for (int f = 0; f < frames; f++)
            {
                c.out.clear();
                c.d->BeginScene();
                Defaults(c);
                scenes[si].run(c);
                c.d->EndScene();
                c.d->Present(nullptr, nullptr, nullptr, nullptr);
                if (f + 1 < frames) { for (auto* r : c.keep) r->Release(); c.keep.clear(); }
            }
            (k ? tDev : tRef) += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            out[k] = c.out;
            Teardown(c);
        }
        // whole images first; values after them (query results, FVF codes) must be equal
        size_t n = (std::min)(out[0].size(), out[1].size()), px = n - n % (W * H), bad = 0, first = SIZE_MAX;
        int worst = 0;
        bool extraOk = true;
        for (size_t i = 0; i < n; i++)
        {
            if (i >= px) { extraOk &= out[0][i] == out[1][i]; continue; }
            int m = 0;
            for (int ch = 0; ch < 32; ch += 8) m = (std::max)(m, std::abs(int(out[0][i] >> ch & 255) - int(out[1][i] >> ch & 255)));
            worst = (std::max)(worst, m);
            if (m > 2) { bad++; if (first == SIZE_MAX) first = i; }
        }
        bool ok = out[0].size() == out[1].size() && bad * 500 <= px && extraOk;
        printf("%-2d %-50s %s  %zu of %zu pixels differ (max %d)", si, scenes[si].name, ok ? "PASS" : "FAIL", bad, px, worst);
        for (size_t i = px; i < n; i++) printf("  value %u/%u", out[0][i], out[1][i]);
        if (first != SIZE_MAX) printf("  first at %zu,%zu: %08X vs %08X", first % W, (first / W) % H, out[0][first], out[1][first]);
        printf("\n");
        if (!ok) { Dump(dump, "d3d9", si, out[0]); Dump(dump, "d3d12", si, out[1]); }
        pass += ok;
    }
    // Reset to another size, then draw once more
    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth = 200; pp.BackBufferHeight = 150; pp.BackBufferFormat = D3DFMT_X8R8G8B8; pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = wnd; pp.Windowed = TRUE; pp.EnableAutoDepthStencil = TRUE; pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    HRESULT hr = dev->Reset(&pp);
    IDirect3DSurface9* bb = nullptr;
    D3DSURFACE_DESC bd{};
    if (SUCCEEDED(hr) && SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) { bb->GetDesc(&bd); bb->Release(); }
    bool resetOk = SUCCEEDED(hr) && bd.Width == 200 && bd.Height == 150 && SUCCEEDED(dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1, 0)) && SUCCEEDED(dev->Present(nullptr, nullptr, nullptr, nullptr));
    printf("Reset to 200x150: %s\n", resetOk ? "PASS" : "FAIL");
    auto& st = d12::g_stats;
    printf("d3d12 device: %llu draws (%llu skipped), %llu shaders compiled (%llu ms), %llu pipeline states (%llu ms), %llu uploads, %llu submits, %llu waits\n",
           (unsigned long long)st.draws.load(), (unsigned long long)st.drawsSkipped.load(), (unsigned long long)st.shadersCompiled.load(), (unsigned long long)st.shaderMs.load(),
           (unsigned long long)st.psoCreated.load(), (unsigned long long)st.psoMs.load(), (unsigned long long)st.uploads.load(), (unsigned long long)st.flushes.load(), (unsigned long long)st.waits.load());
    printf("time: d3d9 %.0f ms, d3d12 %.0f ms (includes first-use compiles)\n", tRef, tDev);
    ULONG left = dev->Release();
    ref->Release();
    ours->Release();
    printf("device references left after release: %lu\n", left);
    if (d12::g_debugLayer) printf("debug layer: %llu errors and warnings\n", (unsigned long long)d12::g_debugMessages.load());
    bool all = pass == run && resetOk && left == 0 && !d12::g_debugMessages;
    printf("d3d12 device: %d of %d scenes match Direct3D 9\n%s\n", pass, run, all ? "PASS" : "FAIL");
    return all ? 0 : 1;
}
