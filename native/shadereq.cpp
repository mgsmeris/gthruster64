// Shader translator equivalence test (sm3hlsl.h), stage 2 of the D3D12 backend.
//
// A sample of GMod's pixel shaders (from the corpus, shadercorpus.py) is drawn twice into a
// 32x32 float render target: by Direct3D 9 from the original bytecode, and by Direct3D 11
// from the translation. Both get the same vertex data, interpolants, constants (float, int,
// bool) and textures (2D and volume bilinear, so a last-bit coordinate difference cannot flip a texel;
// cubes point sampled, as D3D11/12 filter across cube faces and D3D9 does not). The vertex shaders that feed them
// are themselves D3D9 bytecode (vs_2_0 for ps 1.x and 2.x, vs_3_0 for ps 3.0) going through the
// translator for the Direct3D 11 side, so vertex translation is checked too.
//
// A shader matches when at least 99% of its pixels agree within 1e-3 (relative above 1),
// NaN against NaN counting as equal. Disagreements are listed with their worst pixel.
// One-feature cases (interpolants, colours, constants, 2D and cube textures, maths) run first,
// then hand-assembled shader model 1 cases for what the corpus lacks (co-issue, result scales,
// the texture addressing ops, bem, vs 1.1 address register and expp/logp). Every ps 1.x
// shader of the corpus also runs with constants in [-2, 2], past the range ps 1.x clamps to;
// stages its texm3x3tex/spec/vspec sample are cubes.
//
//   shadereq <corpus folder> [count] [--signed]   count: how many pixel shaders (default 2000)
//   shadereq <corpus folder> --one <sha1>          one shader, with the D3D11 debug layer
//   shadereq <corpus folder> --probe <sha1>        first instruction whose result differs (ps 3.0)
//   shadereq <corpus folder> --semantics           D3D9 float rules on this GPU against the translation
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "sm3hlsl.h"

#pragma comment(lib, "d3d9.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "user32.lib")

using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
static CompileFn g_compile;
constexpr int W = 32;

static std::vector<uint8_t> Compile(const std::string& src, const char* target, std::string* err = nullptr)
{
    ID3DBlob *b = nullptr, *m = nullptr;
    HRESULT hr = g_compile(src.data(), src.size(), "t", nullptr, nullptr, "main", target, 0, 0, &b, &m);
    std::vector<uint8_t> out;
    if (SUCCEEDED(hr)) out.assign(static_cast<uint8_t*>(b->GetBufferPointer()), static_cast<uint8_t*>(b->GetBufferPointer()) + b->GetBufferSize());
    else if (err && m) *err = static_cast<char*>(m->GetBufferPointer());
    if (b) b->Release();
    if (m) m->Release();
    return out;
}

// Test vertex shaders: a quad; every interpolant a different function of the position.
static const char* Vs2 = R"(
struct O { float4 p : POSITION; float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;
           float4 t4 : TEXCOORD4; float4 t5 : TEXCOORD5; float4 t6 : TEXCOORD6; float4 t7 : TEXCOORD7; float4 c0 : COLOR0; float4 c1 : COLOR1; };
float4 k[8] : register(c0);
O main(float4 p : POSITION0)
{
    O o; float2 u = p.xy * 0.5 + 0.5; float4 q = float4(u, u.x * u.y, 1);
    o.p = float4(p.xy, 0.5, 1);
    o.t0 = q * k[0]; o.t1 = q.yxzw * k[1]; o.t2 = q.zyxw * k[2] + 0.1; o.t3 = q * k[3] - 0.2;
    o.t4 = q.wzyx * k[4]; o.t5 = q * k[5] + 0.3; o.t6 = q.yxwz * k[6]; o.t7 = q * k[7];
    o.c0 = float4(u, 1 - u.x, 0.75); o.c1 = float4(1 - u.y, u.x * 0.5, u.y, 0.5);
    return o;
}
)";
static const char* Vs3 = R"(
struct O { float4 p : POSITION; float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;
           float4 t4 : TEXCOORD4; float4 t5 : TEXCOORD5; float4 t6 : TEXCOORD6; float4 t7 : TEXCOORD7; float4 c0 : COLOR0; float4 c1 : COLOR1; };
float4 k[10] : register(c0);
O main(float4 p : POSITION0)
{
    O o; float2 u = p.xy * 0.5 + 0.5; float4 q = float4(u, u.x * u.y, 1);
    o.p = float4(p.xy, 0.5, 1);
    o.t0 = q * k[0]; o.t1 = q.yxzw * k[1]; o.t2 = q.zyxw * k[2] + 0.1; o.t3 = q * k[3] - 0.2;
    o.t4 = q.wzyx * k[4]; o.t5 = q * k[5] + 0.3; o.t6 = q.yxwz * k[6]; o.t7 = q * k[7];
    o.c0 = float4(u, 1 - u.x, 0.75); o.c1 = float4(1 - u.y, u.x * 0.5, u.y, 0.5);
    return o;
}
)";

static uint32_t g_rng = 12345;
static uint32_t Rand() { g_rng = g_rng * 1664525u + 1013904223u; return g_rng >> 8; }
static float RandF(float lo, float hi) { return lo + (hi - lo) * (Rand() & 0xFFFF) / 65535.0f; }

struct Consts { float vs[256][4]; float ps[224][4]; int ints[16][4]; BOOL bools[16]; };
struct Tex { int type; std::vector<uint32_t> px; };   // 2: 16x16, 3: 8x8x6, 4: 8x8x8

struct Fixture
{
    IDirect3DDevice9* d9 = nullptr;
    ID3D11Device* d11 = nullptr; ID3D11DeviceContext* ctx = nullptr;
    IDirect3DSurface9 *rt9 = nullptr, *sys9 = nullptr;
    IDirect3DVertexBuffer9* vb9 = nullptr; IDirect3DVertexDeclaration9* decl9 = nullptr;
    ID3D11Texture2D *rt11 = nullptr, *stage11 = nullptr; ID3D11RenderTargetView* rtv = nullptr;
    ID3D11Buffer *vb11 = nullptr, *cbVs = nullptr, *cbPs = nullptr, *cbFixed = nullptr;
    ID3D11SamplerState *smp = nullptr, *smpPoint = nullptr;
    IDirect3DVertexShader9* vs9[2] = {};        // [0] vs_2_0, [1] vs_3_0
    ID3D11VertexShader* vs11[2] = {};
    ID3D11InputLayout* il[2] = {};
};

static bool g_debug;
static void Messages(ID3D11Device* d)
{
    ID3D11InfoQueue* q = nullptr;
    if (FAILED(d->QueryInterface(__uuidof(ID3D11InfoQueue), reinterpret_cast<void**>(&q)))) return;
    for (UINT64 i = 0, n = q->GetNumStoredMessages(); i < n; i++)
    {
        SIZE_T len = 0; q->GetMessage(i, nullptr, &len);
        std::vector<char> b(len); auto m = reinterpret_cast<D3D11_MESSAGE*>(b.data());
        if (SUCCEEDED(q->GetMessage(i, m, &len))) printf("  d3d11: %.*s\n", int(m->DescriptionByteLength), m->pDescription);
    }
    q->ClearStoredMessages();
    q->Release();
}

static bool Setup(Fixture& f, HWND wnd, std::string& why)
{
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    D3DPRESENT_PARAMETERS pp{}; pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = wnd; pp.BackBufferWidth = W; pp.BackBufferHeight = W;
    if (!d3d || FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &f.d9))) { why = "no Direct3D 9 device"; return false; }
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, g_debug ? D3D11_CREATE_DEVICE_DEBUG : 0, nullptr, 0, D3D11_SDK_VERSION, &f.d11, nullptr, &f.ctx))) { why = "no Direct3D 11 device"; return false; }
    if (FAILED(f.d9->CreateRenderTarget(W, W, D3DFMT_A32B32G32R32F, D3DMULTISAMPLE_NONE, 0, FALSE, &f.rt9, nullptr))) { why = "no float render target (9)"; return false; }
    f.d9->CreateOffscreenPlainSurface(W, W, D3DFMT_A32B32G32R32F, D3DPOOL_SYSTEMMEM, &f.sys9, nullptr);
    D3D11_TEXTURE2D_DESC td{ W, W, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 };
    f.d11->CreateTexture2D(&td, nullptr, &f.rt11);
    f.d11->CreateRenderTargetView(f.rt11, nullptr, &f.rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    f.d11->CreateTexture2D(&td, nullptr, &f.stage11);
    // larger than the target: no edge on a pixel centre after the half-pixel shift
    float quad[6][4] = { { -1.5f, -1.5f, 0, 1 }, { -1.5f, 1.5f, 0, 1 }, { 1.5f, 1.5f, 0, 1 }, { -1.5f, -1.5f, 0, 1 }, { 1.5f, 1.5f, 0, 1 }, { 1.5f, -1.5f, 0, 1 } };
    f.d9->CreateVertexBuffer(sizeof quad, 0, 0, D3DPOOL_MANAGED, &f.vb9, nullptr);
    void* p; f.vb9->Lock(0, 0, &p, 0); memcpy(p, quad, sizeof quad); f.vb9->Unlock();
    D3DVERTEXELEMENT9 el[] = { { 0, 0, D3DDECLTYPE_FLOAT4, 0, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
    f.d9->CreateVertexDeclaration(el, &f.decl9);
    D3D11_BUFFER_DESC bd{ sizeof quad, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
    D3D11_SUBRESOURCE_DATA sd{ quad, 0, 0 };
    f.d11->CreateBuffer(&bd, &sd, &f.vb11);
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.ByteWidth = 256 * 16 + 256 + 16; f.d11->CreateBuffer(&bd, nullptr, &f.cbVs);
    bd.ByteWidth = 224 * 16 + 256 + 16; f.d11->CreateBuffer(&bd, nullptr, &f.cbPs);
    bd.ByteWidth = 16 * 16; f.d11->CreateBuffer(&bd, nullptr, &f.cbFixed);
    D3D11_SAMPLER_DESC smd{}; smd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT; smd.AddressU = smd.AddressV = smd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP; smd.MaxLOD = D3D11_FLOAT32_MAX;
    f.d11->CreateSamplerState(&smd, &f.smp);
    smd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    f.d11->CreateSamplerState(&smd, &f.smpPoint);
    // vertex shaders: D3D9 bytecode, translated for 11
    const char* src[2] = { Vs2, Vs3 }; const char* tg[2] = { "vs_2_0", "vs_3_0" };
    for (int i = 0; i < 2; i++)
    {
        std::string e;
        auto bc = Compile(src[i], tg[i], &e);
        if (bc.empty()) { why = "test vertex shader: " + e; return false; }
        f.d9->CreateVertexShader(reinterpret_cast<const DWORD*>(bc.data()), &f.vs9[i]);
        std::string hlsl; sm3::Info info;
        if (!sm3::Translate(reinterpret_cast<const uint32_t*>(bc.data()), bc.size() / 4, {}, hlsl, info, e)) { why = "translate test vertex shader: " + e; return false; }
        auto bc11 = Compile(hlsl, "vs_5_0", &e);
        if (bc11.empty()) { why = "compile translated vertex shader: " + e + "\n" + hlsl; return false; }
        f.d11->CreateVertexShader(bc11.data(), bc11.size(), nullptr, &f.vs11[i]);
        D3D11_INPUT_ELEMENT_DESC ie{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
        f.d11->CreateInputLayout(&ie, 1, bc11.data(), bc11.size(), &f.il[i]);
    }
    return true;
}

static uint32_t g_mask = 0xF;   // channels compared
static int g_px = -1, g_py = -1;   // pixel whose values are always recorded
struct Result { bool ran = false; size_t bad = 0; float worst = 0, a[4] = {}, b[4] = {}; int x = 0, y = 0; std::string why; };

static bool Close(float a, float b)
{
    if (std::isnan(a) || std::isnan(b)) return std::isnan(a) && std::isnan(b);
    if (std::isinf(a) || std::isinf(b)) return a == b;
    float d = std::fabs(a - b), m = std::max(1.0f, std::max(std::fabs(a), std::fabs(b)));
    return d <= 1e-3f * m;
}

// The bump environment matrix of every stage, (m00, m01, m10, m11): D3D9 texture stage states, D9Fixed's dx_bumpenv.
static const float BumpEnv[4] = { 0.06f, -0.03f, 0.04f, 0.05f };

// vs: a vertex shader to draw with instead of the fixture's (D3D9 tokens, input: one float4 position).
static Result Run(Fixture& f, const std::vector<uint32_t>& code, const Consts& k, const std::vector<Tex>& texs,
                  const sm3::Options& options = {}, const std::vector<uint32_t>* vs = nullptr)
{
    Result r;
    std::string hlsl, err; sm3::Info info;
    if (!sm3::Translate(code.data(), code.size(), options, hlsl, info, err)) { r.why = "translate: " + err; return r; }
    auto bc = Compile(hlsl, "ps_5_0", &err);
    if (bc.empty()) { r.why = "compile: " + err.substr(0, err.find('\n')); return r; }
    int v = info.major >= 3 ? 1 : 0;
    IDirect3DPixelShader9* ps9 = nullptr;
    if (FAILED(f.d9->CreatePixelShader(reinterpret_cast<const DWORD*>(code.data()), &ps9))) { r.why = "Direct3D 9 refused the shader"; return r; }
    ID3D11PixelShader* ps11 = nullptr;
    f.d11->CreatePixelShader(bc.data(), bc.size(), nullptr, &ps11);
    IDirect3DVertexShader9* vs9 = f.vs9[v];
    ID3D11VertexShader* vs11 = f.vs11[v];
    ID3D11InputLayout* il = f.il[v];
    if (vs)
    {
        std::string vh; sm3::Info vi;
        if (!sm3::Translate(vs->data(), vs->size(), {}, vh, vi, err)) { r.why = "translate vertex shader: " + err; ps9->Release(); ps11->Release(); return r; }
        auto vbc = Compile(vh, "vs_5_0", &err);
        if (vbc.empty() || FAILED(f.d9->CreateVertexShader(reinterpret_cast<const DWORD*>(vs->data()), &vs9)))
        {
            r.why = vbc.empty() ? "compile vertex shader: " + err.substr(0, err.find('\n')) : "Direct3D 9 refused the vertex shader";
            ps9->Release(); ps11->Release();
            return r;
        }
        f.d11->CreateVertexShader(vbc.data(), vbc.size(), nullptr, &vs11);
        D3D11_INPUT_ELEMENT_DESC ie{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
        f.d11->CreateInputLayout(&ie, 1, vbc.data(), vbc.size(), &il);
    }

    // textures
    std::vector<IDirect3DBaseTexture9*> t9(16, nullptr);
    std::vector<ID3D11ShaderResourceView*> t11(16, nullptr);
    for (int s = 0; s < 16; s++)
    {
        if (!(info.samplers >> s & 1)) continue;
        int ty = info.samplerType[s] ? info.samplerType[s] : 2;
        const Tex& tx = texs[ty == 3 ? 1 : ty == 4 ? 2 : 0];
        D3DLOCKED_RECT lr; D3DLOCKED_BOX lb;
        if (ty == 2)
        {
            IDirect3DTexture9* t; f.d9->CreateTexture(16, 16, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, nullptr);
            t->LockRect(0, &lr, nullptr, 0); for (int y = 0; y < 16; y++) memcpy(static_cast<char*>(lr.pBits) + y * lr.Pitch, &tx.px[y * 16], 64); t->UnlockRect(0);
            t9[s] = t;
            D3D11_TEXTURE2D_DESC d{ 16, 16, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
            D3D11_SUBRESOURCE_DATA sd{ tx.px.data(), 64, 0 };
            ID3D11Texture2D* t2; f.d11->CreateTexture2D(&d, &sd, &t2); f.d11->CreateShaderResourceView(t2, nullptr, &t11[s]); t2->Release();
        }
        else if (ty == 3)
        {
            IDirect3DCubeTexture9* t; f.d9->CreateCubeTexture(8, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, nullptr);
            D3D11_SUBRESOURCE_DATA sd[6];
            for (int face = 0; face < 6; face++)
            {
                t->LockRect(D3DCUBEMAP_FACES(face), 0, &lr, nullptr, 0);
                for (int y = 0; y < 8; y++) memcpy(static_cast<char*>(lr.pBits) + y * lr.Pitch, &tx.px[face * 64 + y * 8], 32);
                t->UnlockRect(D3DCUBEMAP_FACES(face), 0);
                sd[face] = { &tx.px[face * 64], 32, 0 };
            }
            t9[s] = t;
            D3D11_TEXTURE2D_DESC d{ 8, 8, 1, 6, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_TEXTURECUBE };
            ID3D11Texture2D* t2; f.d11->CreateTexture2D(&d, sd, &t2); f.d11->CreateShaderResourceView(t2, nullptr, &t11[s]); t2->Release();
        }
        else
        {
            IDirect3DVolumeTexture9* t; f.d9->CreateVolumeTexture(8, 8, 8, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, nullptr);
            t->LockBox(0, &lb, nullptr, 0);
            for (int z = 0; z < 8; z++) for (int y = 0; y < 8; y++) memcpy(static_cast<char*>(lb.pBits) + z * lb.SlicePitch + y * lb.RowPitch, &tx.px[z * 64 + y * 8], 32);
            t->UnlockBox(0);
            t9[s] = t;
            D3D11_TEXTURE3D_DESC d{ 8, 8, 8, 1, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
            D3D11_SUBRESOURCE_DATA sd{ tx.px.data(), 32, 256 };
            ID3D11Texture3D* t3; f.d11->CreateTexture3D(&d, &sd, &t3); f.d11->CreateShaderResourceView(t3, nullptr, &t11[s]); t3->Release();
        }
    }

    // Direct3D 9
    f.d9->SetRenderTarget(0, f.rt9);
    f.d9->BeginScene();
    f.d9->Clear(0, nullptr, D3DCLEAR_TARGET, 0x80204060, 1, 0);
    f.d9->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE); f.d9->SetRenderState(D3DRS_ZENABLE, FALSE);
    f.d9->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE); f.d9->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    f.d9->SetRenderState(D3DRS_FOGENABLE, FALSE); f.d9->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    f.d9->SetVertexDeclaration(f.decl9); f.d9->SetStreamSource(0, f.vb9, 0, 16);
    f.d9->SetVertexShader(vs9); f.d9->SetPixelShader(ps9);
    f.d9->SetVertexShaderConstantF(0, &k.vs[0][0], 256);
    f.d9->SetPixelShaderConstantF(0, &k.ps[0][0], 224);
    f.d9->SetPixelShaderConstantI(0, &k.ints[0][0], 16);
    f.d9->SetPixelShaderConstantB(0, k.bools, 16);
    for (int s = 0; s < 16; s++)
    {
        f.d9->SetTexture(s, t9[s]);
        // cubes point sampled: D3D11/12 filter across cube faces, D3D9 does not (hardware rule)
        D3DTEXTUREFILTERTYPE ft = info.samplerType[s] == 3 ? D3DTEXF_POINT : D3DTEXF_LINEAR;
        f.d9->SetSamplerState(s, D3DSAMP_MINFILTER, ft); f.d9->SetSamplerState(s, D3DSAMP_MAGFILTER, ft); f.d9->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        for (auto a : { D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_ADDRESSW }) f.d9->SetSamplerState(s, a, D3DTADDRESS_WRAP);
        f.d9->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
        if (s < 8)
        {
            const D3DTEXTURESTAGESTATETYPE bump[4] = { D3DTSS_BUMPENVMAT00, D3DTSS_BUMPENVMAT01, D3DTSS_BUMPENVMAT10, D3DTSS_BUMPENVMAT11 };
            for (int e = 0; e < 4; e++) { DWORD bits; memcpy(&bits, &BumpEnv[e], 4); f.d9->SetTextureStageState(DWORD(s), bump[e], bits); }
        }
    }
    f.d9->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);
    f.d9->EndScene();
    f.d9->GetRenderTargetData(f.rt9, f.sys9);

    // Direct3D 11
    struct { int ci[16][4]; uint32_t cb; uint32_t pad[3]; float c[256][4]; } cvs{};
    memcpy(cvs.c, k.vs, sizeof k.vs); memcpy(cvs.ci, k.ints, sizeof k.ints);
    struct { int ci[16][4]; uint32_t cb; uint32_t pad[3]; float c[224][4]; } cps{};
    memcpy(cps.c, k.ps, sizeof k.ps); memcpy(cps.ci, k.ints, sizeof k.ints);
    for (int i = 0; i < 16; i++) if (k.bools[i]) cps.cb |= 1u << i;
    float fixed[16][4] = { { 1.0f / W, -1.0f / W, 0, 0 } };   // dx_halfpixel: +1/width, -1/height
    for (int s = 0; s < 6; s++) memcpy(fixed[10 + s], BumpEnv, sizeof BumpEnv);   // dx_bumpenv
    f.ctx->UpdateSubresource(f.cbVs, 0, nullptr, &cvs, 0, 0);
    f.ctx->UpdateSubresource(f.cbPs, 0, nullptr, &cps, 0, 0);
    f.ctx->UpdateSubresource(f.cbFixed, 0, nullptr, fixed, 0, 0);
    float clear[4] = { 0x20 / 255.0f, 0x40 / 255.0f, 0x60 / 255.0f, 0x80 / 255.0f };
    f.ctx->ClearRenderTargetView(f.rtv, clear);
    f.ctx->OMSetRenderTargets(1, &f.rtv, nullptr);
    D3D11_VIEWPORT vp{ 0, 0, W, W, 0, 1 }; f.ctx->RSSetViewports(1, &vp);
    f.ctx->IASetInputLayout(il); f.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    UINT stride = 16, off = 0; f.ctx->IASetVertexBuffers(0, 1, &f.vb11, &stride, &off);
    f.ctx->VSSetShader(vs11, nullptr, 0); f.ctx->PSSetShader(ps11, nullptr, 0);
    ID3D11Buffer* vcb[3] = { f.cbVs, nullptr, f.cbFixed }; f.ctx->VSSetConstantBuffers(0, 3, vcb);
    ID3D11Buffer* pcb[3] = { nullptr, f.cbPs, f.cbFixed }; f.ctx->PSSetConstantBuffers(0, 3, pcb);
    f.ctx->PSSetShaderResources(0, 16, t11.data());
    ID3D11SamplerState* ss[16]; for (int s = 0; s < 16; s++) ss[s] = info.samplerType[s] == 3 ? f.smpPoint : f.smp; f.ctx->PSSetSamplers(0, 16, ss);
    f.ctx->Draw(6, 0);
    f.ctx->CopyResource(f.stage11, f.rt11);
    if (g_debug) Messages(f.d11);

    D3DLOCKED_RECT lr; f.sys9->LockRect(&lr, nullptr, D3DLOCK_READONLY);
    D3D11_MAPPED_SUBRESOURCE ms; f.ctx->Map(f.stage11, 0, D3D11_MAP_READ, 0, &ms);
    for (int y = 0; y < W; y++)
        for (int x = 0; x < W; x++)
        {
            const float* a = reinterpret_cast<const float*>(static_cast<char*>(lr.pBits) + y * lr.Pitch) + x * 4;
            const float* b = reinterpret_cast<const float*>(static_cast<char*>(ms.pData) + y * ms.RowPitch) + x * 4;
            bool same = true; float d = 0;
            for (int c = 0; c < 4; c++) { if (!(g_mask >> c & 1)) continue; if (!Close(a[c], b[c])) same = false; float e = std::fabs(a[c] - b[c]); if (e == e && e > d) d = e; }
            if (g_px >= 0 ? (x == g_px && y == g_py) : (x == 0 && y == 0 && !r.bad)) { memcpy(r.a, a, 16); memcpy(r.b, b, 16); }
            if (!same)
            {
                r.bad++;
                if (g_px < 0 && d >= r.worst) { r.worst = d; memcpy(r.a, a, 16); memcpy(r.b, b, 16); r.x = x; r.y = y; }
            }
        }
    f.sys9->UnlockRect(); f.ctx->Unmap(f.stage11, 0);
    for (auto t : t9) if (t) t->Release();
    for (auto t : t11) if (t) t->Release();
    ps9->Release(); ps11->Release();
    if (vs) { vs9->Release(); vs11->Release(); il->Release(); }
    f.d9->SetPixelShader(nullptr);
    r.ran = true;
    return r;
}

// Probe: the shader cut after instruction k, with "mov oC0, r<n>" appended (ps 3.0 only).
// Finds the first instruction whose result differs between Direct3D 9 and the translation.
static int Probe(Fixture& f, const std::vector<uint32_t>& code, const Consts& k, const std::vector<Tex>& texs)
{
    std::vector<size_t> ends;   // token index after each arithmetic/texture instruction
    size_t i = 1;
    while (i < code.size() && code[i] != 0x0000FFFF)
    {
        uint32_t t = code[i], op = t & 0xFFFF;
        size_t len = op == 0xFFFE ? ((t >> 16) & 0x7FFF) : ((t >> 24) & 0xF);
        i += 1 + len;
        if (op != 0xFFFE && op != 31 && op != 81 && op != 47 && op != 48 && op != 30) ends.push_back(i);   // not comment/dcl/def/defi/defb/label
    }
    for (size_t n = 0; n < ends.size(); n++)
    {
        size_t start = n ? ends[n - 1] : 1;
        while (start < ends[n] && (code[start] & 0xFFFF) == 0xFFFE) start += 1 + ((code[start] >> 16) & 0x7FFF);
        uint32_t dst = code[start + 1];
        uint32_t dtype = ((dst >> 28) & 7) | ((dst >> 8) & 0x18);
        if (dtype != 0) continue;   // only temporaries can be probed
        g_mask = (dst >> 16) & 0xF;
        for (uint32_t reg = dst & 0x7FF; reg == (dst & 0x7FF); reg++)
        {
            std::vector<uint32_t> c(code.begin(), code.begin() + ends[n]);
            uint32_t type = reg < 16 ? 0 : 1, num = reg & 15;   // r0-15, then v0-15
            c.push_back(0x02000001);
            c.push_back(0x80000000 | (8u << 28 & 0x70000000) | ((8u >> 3) & 3) << 11 | 0xFu << 16);
            c.push_back(0x80000000 | (type << 28) | 0xE4u << 16 | num);
            c.push_back(0x0000FFFF);
            Result r = Run(f, c, k, texs);
            if (!r.ran || r.bad <= W * W / 100) continue;
            printf("first difference after instruction %zu (opcode %u, tokens", n, code[start] & 0xFFFF);
            for (size_t q = start; q < ends[n]; q++) printf(" %08X", code[q]);
            printf(") in %c%u: %zu pixels; at %d,%d: d3d9 (%.9g %.9g %.9g %.9g) translated (%.9g %.9g %.9g %.9g)\n", reg < 16 ? 'r' : 'v', num, r.bad, r.x, r.y,
                   r.a[0], r.a[1], r.a[2], r.a[3], r.b[0], r.b[1], r.b[2], r.b[3]);
            // the instruction's temporary inputs at that pixel, just before it
            g_px = r.x; g_py = r.y; g_mask = 0xF;
            for (size_t q = start + 2; q < ends[n]; q++)
            {
                uint32_t t = code[q], ty = ((t >> 28) & 7) | ((t >> 8) & 0x18);
                if (ty != 0) continue;
                std::vector<uint32_t> c2(code.begin(), code.begin() + (n ? ends[n - 1] : 1));
                c2.insert(c2.end(), { 0x02000001, 0x80000000 | (8u << 28 & 0x70000000) | 0xFu << 16, 0x80000000 | 0xE4u << 16 | (t & 0x7FF), 0x0000FFFF });
                Result in = Run(f, c2, k, texs);
                printf("  input r%u: d3d9 (%.9g %.9g %.9g %.9g) translated (%.9g %.9g %.9g %.9g)\n", t & 0x7FF, in.a[0], in.a[1], in.a[2], in.a[3], in.b[0], in.b[1], in.b[2], in.b[3]);
            }
            g_px = g_py = -1;
            return 1;
        }
    }
    printf("no register differs at any instruction\n");
    return 0;
}

// ---- shader model 1

// Options of a ps 1.x shader: the stages its texm3x3tex/spec/vspec sample are cubes (as the
// game binds them, environment maps), the rest 2D. Model 1 tokens carry no length: instruction
// tokens have bit 31 clear, operand tokens set, so only def's four literals need skipping.
static sm3::Options Sm1Options(const std::vector<uint32_t>& code)
{
    sm3::Options o;
    if (code.empty() || (code[0] & 0xFFFFFF00) != 0xFFFF0100) return o;
    for (size_t i = 1; i < code.size() && code[i] != 0x0000FFFF; i++)
    {
        const uint32_t t = code[i], op = t & 0xFFFF;
        if (op == 0xFFFE) { i += (t >> 16) & 0x7FFF; continue; }
        if (t & 0x80000000) continue;
        if (op == 81) { i += 5; continue; }   // def
        if ((op == 74 || op == 76 || op == 77) && i + 1 < code.size()) o.sm1Textures |= sm3::Sm1TextureBits(int(code[i + 1] & 7), sm3::Sm1TextureCube);
    }
    return o;
}

static uint32_t Dst(uint32_t type, uint32_t num, uint32_t mask = 0xF, uint32_t shift = 0, bool sat = false)
{
    return 0x80000000 | (type & 7) << 28 | (type >> 3 & 3) << 11 | mask << 16 | (sat ? 1u << 20 : 0) | shift << 24 | num;
}
static uint32_t Src(uint32_t type, uint32_t num, uint32_t swz = 0xE4, uint32_t mod = 0)
{
    return 0x80000000 | (type & 7) << 28 | (type >> 3 & 3) << 11 | mod << 24 | swz << 16 | num;
}
static uint32_t Lit(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

struct Sm1Case { std::string name; std::vector<uint32_t> ps, vs; };

// Hand-assembled cases for what the corpus does not cover. r = 0, v = 1, c = 2, t = 3 (ps) / a0 (vs).
static std::vector<Sm1Case> Sm1Cases()
{
    enum : uint32_t { R = 0, V = 1, C = 2, T = 3, ROut = 4, AttrOut = 5, TexOut = 6 };
    enum : uint32_t { Mov = 1, Add = 2, Mad = 4, Mul = 5, Dp3 = 8, Expp = 78, Logp = 79, Cnd = 80, Def = 81, Dcl = 31,
                      TexCoord = 64, Tex = 66, TexBem = 67, Reg2Ar = 69, M3x2Pad = 71, M3x2Tex = 72, M3x3Pad = 73, M3x3Spec = 76,
                      Dp3Tex = 83, M3x3 = 86, Bem = 89, Phase = 0xFFFD, End = 0xFFFF };
    const uint32_t Coissue = 1u << 30, Alpha = 0xFF, Blue = 0xAA, Bx2 = 4, Neg = 1, Dw = 10, Xyw = 0xF4;
    const uint32_t ps11 = 0xFFFF0101, ps12 = 0xFFFF0102, ps14 = 0xFFFF0104;
    std::vector<Sm1Case> c;
    c.push_back({ "co-issue reads before the pair writes", { ps11,
        Mov, Dst(R, 0), Src(C, 1),
        Mul, Dst(R, 0, 7), Src(C, 2), Src(C, 3),
        Coissue | Add, Dst(R, 0, 8), Src(R, 0, Blue), Src(C, 4), End } });
    c.push_back({ "cnd, _x4, _d2, _bx2, negate", { ps11,
        Tex, Dst(T, 0),
        Mul, Dst(R, 1, 0xF, 2), Src(T, 0), Src(C, 1),
        Mov, Dst(R, 0), Src(T, 0),
        Cnd, Dst(R, 1), Src(R, 0, Alpha), Src(R, 1), Src(T, 0, 0xE4, Neg),
        Add, Dst(R, 0, 0xF, 15), Src(R, 1), Src(T, 0, 0xE4, Bx2), End } });
    c.push_back({ "texcoord saturates, def clamps", { ps11,
        Def, Dst(C, 6), Lit(1.75f), Lit(-1.5f), Lit(0.5f), Lit(0.25f),
        TexCoord, Dst(T, 1),
        Mad, Dst(R, 0), Src(T, 1), Src(C, 6), Src(C, 6), End } });
    c.push_back({ "texbem", { ps11, Tex, Dst(T, 0), TexBem, Dst(T, 1), Src(T, 0), Mov, Dst(R, 0), Src(T, 1), End } });
    c.push_back({ "texreg2ar", { ps11, Tex, Dst(T, 0), Reg2Ar, Dst(T, 1), Src(T, 0), Mov, Dst(R, 0), Src(T, 1), End } });
    c.push_back({ "texm3x2pad, texm3x2tex", { ps11,
        Tex, Dst(T, 0), M3x2Pad, Dst(T, 1), Src(T, 0, 0xE4, Bx2), M3x2Tex, Dst(T, 2), Src(T, 0, 0xE4, Bx2), Mov, Dst(R, 0), Src(T, 2), End } });
    c.push_back({ "texm3x3spec (cube)", { ps11,
        Tex, Dst(T, 0), M3x3Pad, Dst(T, 1), Src(T, 0, 0xE4, Bx2), M3x3Pad, Dst(T, 2), Src(T, 0, 0xE4, Bx2),
        M3x3Spec, Dst(T, 3), Src(T, 0, 0xE4, Bx2), Src(C, 5), Mov, Dst(R, 0), Src(T, 3), End } });
    c.push_back({ "texm3x3, texdp3tex (ps 1.2)", { ps12,
        Tex, Dst(T, 0), M3x3Pad, Dst(T, 1), Src(T, 0), M3x3Pad, Dst(T, 2), Src(T, 0), M3x3, Dst(T, 3), Src(T, 0),
        Mul, Dst(R, 0), Src(T, 3), Src(C, 1), Mov, Dst(R, 0, 8), Src(T, 3, Blue), End } });
    c.push_back({ "texdp3tex (ps 1.2)", { ps12, Tex, Dst(T, 0), Dp3Tex, Dst(T, 1), Src(T, 0), Mov, Dst(R, 0), Src(T, 1), End } });
    c.push_back({ "ps 1.4 texcrd, texld _dw, bem, phase, dependent texld, _x8", { ps14,
        TexCoord, Dst(R, 0, 7), Src(T, 0),
        Tex, Dst(R, 1), Src(T, 1, Xyw, Dw),
        Bem, Dst(R, 0, 3), Src(R, 0), Src(R, 1),
        Phase,
        Tex, Dst(R, 0), Src(R, 0),
        Mul, Dst(R, 2, 7, 3), Src(R, 1), Src(C, 3),
        Mad, Dst(R, 0, 7, 0, true), Src(R, 0), Src(V, 0), Src(R, 2),
        Mov, Dst(R, 0, 8), Src(C, 3), End } });
    c.push_back({ "ps 1.4 dp3, cnd per component, _x2 source", { ps14,
        Tex, Dst(R, 3), Src(T, 2),
        Dp3, Dst(R, 1), Src(R, 3, 0xE4, Bx2), Src(C, 2),
        Cnd, Dst(R, 0), Src(R, 3), Src(R, 1), Src(R, 3, 0xE4, 7), End } });
    // vs 1.1 into a ps 1.4 that outputs a quarter of its first texture coordinate set (texcrd does not clamp)
    const std::vector<uint32_t> showT0 = { ps14, TexCoord, Dst(R, 0, 7), Src(T, 0), Mov, Dst(R, 0, 7, 14), Src(R, 0), Mov, Dst(R, 0, 8), Src(C, 3), End };
    const uint32_t vs11 = 0xFFFE0101, dclPosition = 0x80000000;
    c.push_back({ "vs 1.1 mov a0 floors, c[a0.x + n]", showT0, { vs11,
        Dcl, dclPosition, Dst(V, 0),
        Mad, Dst(R, 0, 1), Src(V, 0, 0x00), Src(C, 0, 0x00), Src(C, 0, 0x55),   // r0.x = x * c0.x + c0.y
        Mov, Dst(T, 0, 1), Src(R, 0, 0x00),                                      // a0.x = floor(r0.x)
        Mov, Dst(ROut, 0), Src(V, 0),
        Mov, Dst(TexOut, 0), Src(C, 2) | 1u << 13, End } });                    // oT0 = c[a0.x + 2]
    c.push_back({ "vs 1.1 expp, logp", showT0, { vs11,
        Dcl, dclPosition, Dst(V, 0),
        Add, Dst(R, 0), Src(V, 0), Src(C, 1),
        Expp, Dst(R, 1), Src(R, 0, 0x00),
        Logp, Dst(R, 2), Src(R, 0, 0x55),
        Mul, Dst(R, 1), Src(R, 1), Src(C, 3),
        Mad, Dst(TexOut, 0), Src(R, 2), Src(C, 3), Src(R, 1),
        Mov, Dst(ROut, 0), Src(V, 0), End } });
    return c;
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: shadereq <corpus folder> [count]\n"); return 2; }
    std::string dir = argv[1];
    int count = argc > 2 ? atoi(argv[2]) : 2000;
    std::string only = argc > 3 && (!strcmp(argv[2], "--one") || !strcmp(argv[2], "--probe")) ? argv[3] : "";
    bool probe = argc > 3 && !strcmp(argv[2], "--probe");
    if (!only.empty()) { g_debug = !probe; count = 1; }
    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    g_compile = comp ? reinterpret_cast<CompileFn>(GetProcAddress(comp, "D3DCompile")) : nullptr;
    if (!g_compile) { printf("FAIL: no d3dcompiler_47.dll\n"); return 1; }
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.lpszClassName = L"shadereq"; RegisterClassW(&wc);
    HWND wnd = CreateWindowW(L"shadereq", L"shadereq", WS_OVERLAPPEDWINDOW, 0, 0, W, W, nullptr, nullptr, nullptr, nullptr);
    Fixture f; std::string why;
    if (!Setup(f, wnd, why)) { printf("FAIL: %s\n", why.c_str()); return 1; }

    std::vector<std::pair<std::string, std::string>> ps, ps1;   // sha, file: models 2-3 (sampled), model 1 (all)
    {
        std::ifstream idx(dir + "/index.txt");
        std::string line;
        while (std::getline(idx, line))
        {
            std::istringstream ls(line); std::string sha, kind, ver, file;
            ls >> sha >> kind >> ver >> file;
            if (kind == "ps" && (only.empty() || sha == only)) (ver[0] == '1' ? ps1 : ps).push_back({ sha, file });
        }
    }
    if (ps.empty() && ps1.empty()) { printf("FAIL: no pixel shaders in the corpus\n"); return 1; }
    size_t step = std::max<size_t>(1, ps.size() / std::max(1, count));

    Consts k{};
    for (auto& r : k.vs) for (auto& x : r) x = RandF(0.25f, 2.0f);
    k.vs[0][0] = 1.0f; k.vs[0][1] = 2.0f;   // the vs 1.1 address case: a0.x = floor(x + 2), 0..3 over the quad
    // Constants 0.05..1 by default, as materials use. --signed: -1..1, a stress run where log/pow of
    // negatives make NaN; there the D3D9 driver's own optimiser decides some pixels, so it passes at 98%.
    bool sign = argc > 3 && !strcmp(argv[3], "--signed");
    for (auto& r : k.ps) for (auto& x : r) x = sign ? RandF(-1.0f, 1.0f) : RandF(0.05f, 1.0f);
    for (int i = 0; i < 16; i++) { k.ints[i][0] = 1 + i % 3; k.ints[i][1] = i % 2; k.ints[i][2] = 1; k.ints[i][3] = 0; k.bools[i] = i % 2; }
    std::vector<Tex> texs(3);
    texs[0] = { 2, std::vector<uint32_t>(256) }; texs[1] = { 3, std::vector<uint32_t>(384) }; texs[2] = { 4, std::vector<uint32_t>(512) };
    for (auto& t : texs) for (auto& p : t.px) p = Rand() | (Rand() << 24);

    if (argc > 2 && !strcmp(argv[2], "--semantics"))
    {
        // Hand-assembled ps_3_0 (no compiler can fold it); c200 = (0, 1, -1, 0) from the application.
        k.ps[200][0] = 0; k.ps[200][1] = 1; k.ps[200][2] = -1; k.ps[200][3] = 0;
        auto D = [](uint32_t type, uint32_t num, uint32_t mask) { return 0x80000000 | (type & 7) << 28 | (type >> 3 & 3) << 11 | mask << 16 | num; };
        auto S = [](uint32_t type, uint32_t num, uint32_t swz, uint32_t mod = 0) { return 0x80000000 | (type & 7) << 28 | (type >> 3 & 3) << 11 | mod << 24 | swz << 16 | num; };
        const uint32_t X = 0x00, Y = 0x55, Z = 0xAA, XYZW = 0xE4, C = 2, R = 0;
        std::vector<uint32_t> pre = {
            0xFFFF0300,
            0x02000006, D(R, 0, 1), S(C, 200, X),                         // r0.x = rcp 0        (inf)
            0x02000007, D(R, 0, 2), S(C, 200, X),                         // r0.y = rsq 0        (inf)
            0x0200000F, D(R, 0, 4), S(C, 200, X),                         // r0.z = log 0        (-inf)
            0x02000013, D(R, 1, 1), S(R, 0, X),                           // r1.x = frc inf      (nan; inf - inf is folded to 0 by the driver)
            0x03000005, D(R, 2, 1), S(C, 200, X), S(R, 0, X),             // r2.x = 0 * inf
            0x03000005, D(R, 2, 2), S(R, 0, X), S(C, 200, X),             // r2.y = inf * 0
            0x03000005, D(R, 2, 4), S(C, 200, X), S(R, 1, X),             // r2.z = 0 * nan
            0x04000004, D(R, 2, 8), S(C, 200, X), S(R, 0, Z), S(C, 200, Y), // r2.w = 0 * -inf + 1
            0x03000008, D(R, 3, 1), S(C, 200, X), S(R, 0, XYZW),          // r3.x = dp3 (0,1,-1).(inf,inf,-inf)
            0x0300000B, D(R, 3, 2), S(R, 1, X), S(C, 200, X),             // r3.y = max(nan, 0)
            0x0300000A, D(R, 3, 4), S(R, 1, X), S(C, 200, X),             // r3.z = min(nan, 0)
            0x0300000B, D(R, 3, 8), S(C, 200, X), S(R, 1, X),             // r3.w = max(0, nan)
            0x0200000E, D(R, 4, 1), S(R, 0, Z),                           // r4.x = exp(-inf)
            0x0200000E, D(R, 4, 2), S(R, 0, X),                           // r4.y = exp(inf)
            0x03000020, D(R, 4, 4), S(C, 200, X), S(C, 200, X),           // r4.z = pow(0, 0)
            0x03000020, D(R, 4, 8), S(R, 1, X), S(C, 200, Y),             // r4.w = pow(nan, 1)
            0x02000013, D(R, 5, 1), S(R, 0, X),                           // r5.x = frc(inf)
            0x02000024, D(R, 5, 2), S(R, 0, X),                           // r5.y = nrm-less: mov sat? (mova unused) -> replaced below
        };
        pre.resize(pre.size() - 3);
        for (uint32_t i = 0; i < 6; i++) pre.insert(pre.begin() + 1 + i * 3, { 0x02000001, D(R, i, 0xF), S(C, 200, Y) });   // every channel defined
        pre.insert(pre.end(), { 0x03000005, D(R, 5, 2), S(R, 1, X), S(C, 200, Y) });   // r5.y = nan * 1
        pre.insert(pre.end(), { 0x02000001, D(R, 5, 4) | 1u << 20, S(R, 1, X) });     // r5.z = sat(nan)
        pre.insert(pre.end(), { 0x04000058, D(R, 5, 8), S(R, 1, X), S(C, 200, Y), S(C, 200, Z) });   // r5.w = cmp(nan >= 0 ? 1 : -1)
        const char* names[6] = { "r0 rcp0 rsq0 log0 -", "r1 frc(inf)", "r2 0*inf inf*0 0*nan 0*-inf+1", "r3 dp3(0.inf) max(nan,0) min(nan,0) max(0,nan)",
                                 "r4 exp(-inf) exp(inf) pow(0,0) pow(nan,1)", "r5 frc(inf) nan*1 sat(nan) cmp(nan)" };
        for (uint32_t reg = 0; reg < 6; reg++)
        {
            std::vector<uint32_t> c = pre;
            c.insert(c.end(), { 0x02000001, D(8, 0, 0xF), S(R, reg, XYZW), 0x0000FFFF });
            Result rr = Run(f, c, k, texs);
            if (!rr.ran) { printf("%s: not run: %s\n", names[reg], rr.why.c_str()); continue; }
            printf("%-48s d3d9 (%g %g %g %g) translated (%g %g %g %g)%s\n", names[reg], rr.a[0], rr.a[1], rr.a[2], rr.a[3], rr.b[0], rr.b[1], rr.b[2], rr.b[3], rr.bad ? "  DIFFERS" : "");
        }
        return 0;
    }
    if (probe)
    {
        std::ifstream fi(dir + "/" + only + ".bin", std::ios::binary);
        std::string s((std::istreambuf_iterator<char>(fi)), {});
        std::vector<uint32_t> code((s.size() + 3) / 4); memcpy(code.data(), s.data(), s.size());
        return Probe(f, code, k, texs);
    }
    int ran = 0, match = 0, notRun = 0;
    std::vector<std::string> report;
    // basic cases first: one feature each, compiled here for ps_2_0 and ps_3_0
    static const char* Basic[][2] = {
        { "t0", "float4 main(float4 t0 : TEXCOORD0) : COLOR { return t0; }" },
        { "t5", "float4 main(float4 t5 : TEXCOORD5) : COLOR { return t5; }" },
        { "colour", "float4 main(float4 c : COLOR0) : COLOR { return c; }" },
        { "constant", "float4 k : register(c3); float4 main() : COLOR { return k; }" },
        { "texture", "sampler2D s : register(s2); float4 main(float4 t : TEXCOORD0) : COLOR { return tex2D(s, t.xy); }" },
        { "cube", "samplerCUBE s : register(s1); float4 main(float4 t : TEXCOORD1) : COLOR { return texCUBE(s, t.xyz - 0.5); }" },
        { "maths", "float4 k[4] : register(c0); float4 main(float4 t : TEXCOORD0) : COLOR { float4 a = t * k[1] + k[2]; return float4(rsqrt(abs(a.x) + 0.1), log2(abs(a.y) + 0.1), exp2(a.z), frac(a.w * 3.7)); }" },
    };
    for (auto& b : Basic)
        for (const char* tg : { "ps_2_0", "ps_3_0" })
        {
            std::string e;
            auto bc = Compile(b[1], tg, &e);
            if (bc.empty()) { report.push_back(std::string("  basic ") + b[0] + " " + tg + ": " + e); notRun++; continue; }
            std::vector<uint32_t> code(bc.size() / 4); memcpy(code.data(), bc.data(), bc.size());
            Result rr = Run(f, code, k, texs);
            char line[400];
            if (!rr.ran) { snprintf(line, sizeof line, "  basic %s %s not run: %s", b[0], tg, rr.why.c_str()); notRun++; }
            else
            {
                ran++;
                if (rr.bad <= W * W / 100) { match++; continue; }
                snprintf(line, sizeof line, "  basic %s %s differs: %zu pixels; at %d,%d: d3d9 (%g %g %g %g) translated (%g %g %g %g)", b[0], tg, rr.bad, rr.x, rr.y,
                         rr.a[0], rr.a[1], rr.a[2], rr.a[3], rr.b[0], rr.b[1], rr.b[2], rr.b[3]);
            }
            report.push_back(line);
        }
    auto record = [&](const std::string& name, const Result& r)
    {
        if (!r.ran) { notRun++; report.push_back("  not run  " + name + ": " + r.why); return; }
        ran++;
        if (r.bad <= W * W / 100) { match++; return; }
        char b[400];
        snprintf(b, sizeof b, "  differs  %s: %zu pixels; worst at %d,%d: d3d9 (%g %g %g %g) translated (%g %g %g %g)",
                 name.c_str(), r.bad, r.x, r.y, r.a[0], r.a[1], r.a[2], r.a[3], r.b[0], r.b[1], r.b[2], r.b[3]);
        report.push_back(b);
    };
    auto load = [&](const std::string& sha)
    {
        std::ifstream fi(dir + "/" + sha + ".bin", std::ios::binary);
        std::string s((std::istreambuf_iterator<char>(fi)), {});
        std::vector<uint32_t> code((s.size() + 3) / 4); memcpy(code.data(), s.data(), s.size());
        return code;
    };
    if (only.empty())
        for (const Sm1Case& c : Sm1Cases()) record("sm1 " + c.name, Run(f, c.ps, k, texs, Sm1Options(c.ps), c.vs.empty() ? nullptr : &c.vs));
    for (size_t i = 0; i < ps.size() && ran + notRun < count; i += step) record(ps[i].first + " " + ps[i].second, Run(f, load(ps[i].first), k, texs));
    // every ps 1.x shader, with the corpus constants and again with constants past the [-1, 1] ps 1.x clamps to
    Consts wide = k;
    for (auto& r : wide.ps) for (auto& x : r) x = RandF(-2.0f, 2.0f);
    for (auto& [sha, file] : ps1)
    {
        std::vector<uint32_t> code = load(sha);
        record(sha + " " + file, Run(f, code, k, texs, Sm1Options(code)));
        record(sha + " " + file + " (constants -2..2)", Run(f, code, wide, texs, Sm1Options(code)));
    }
    for (size_t i = 0; i < report.size() && i < 40; i++) printf("%s\n", report[i].c_str());
    printf("shader equivalence: %d of %d pixel shaders draw the same as Direct3D 9 (%d not run)\n", match, ran, notRun);
    bool pass = ran > 0 && notRun == 0 && (sign ? match * 100 >= ran * 98 : match == ran);
    if (sign) printf("stress run (signed constants): passes at 98%%\n");
    printf(pass ? "PASS\n" : "FAIL\n");
    return pass ? 0 : 1;
}
