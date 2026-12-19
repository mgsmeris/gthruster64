// Offline test of the Direct3D 9 layer (d3d9layer.h), stage 1 of the D3D12 backend.
//
// 1. The same scene is drawn on a system device and on a device made through the layer:
//    render target texture, vertex and index buffers, a declaration, SM3 shaders with
//    float/int/bool constants, a sampled texture, scissor, viewport, both draw calls,
//    StretchRect, then GetRenderTargetData. Pixels must be equal.
// 2. Identity: Get* returns what Set* was given; GetSurfaceLevel and GetContainer agree;
//    GetDevice gives the layered device; an unknown interface request is refused.
// 3. Lifetime: no wrapper is left once the device and IDirect3D9 are released.
// 4. Census: the draw calls were counted.
// 5. Install: with the layer armed for this program, d3d9.dll loaded afterwards hands
//    out the layer through Direct3DCreate9; another module would get the system object.
//
// Exit code 0 on PASS.
#include "d3d9layer.h"
#include <d3dcompiler.h>
#include <string>

static int g_fail;
static void Check(bool ok, const char* what)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_fail++;
}

using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
static CompileFn g_compile;

static std::string Compile(const char* src, const char* entry, const char* target)
{
    ID3DBlob *code = nullptr, *err = nullptr;
    if (FAILED(g_compile(src, strlen(src), "t", nullptr, nullptr, entry, target, 0, 0, &code, &err)))
    {
        printf("  compile %s: %s\n", target, err ? static_cast<char*>(err->GetBufferPointer()) : "?");
        return {};
    }
    std::string s(static_cast<char*>(code->GetBufferPointer()), code->GetBufferSize());
    code->Release();
    return s;
}

static const char* VsSrc = R"(
float4x4 mvp : register(c0);
float4 tint : register(c4);
struct I { float3 p : POSITION; float4 c : COLOR0; float2 t : TEXCOORD0; };
struct O { float4 p : POSITION; float4 c : COLOR0; float2 t : TEXCOORD0; };
O main(I i) { O o; o.p = mul(float4(i.p, 1), mvp); o.c = i.c * tint; o.t = i.t; return o; }
)";
static const char* PsSrc = R"(
sampler2D s0 : register(s0);
float4 k : register(c2);
int4 n : register(i0);
bool b : register(b0);
float4 main(float4 c : COLOR0, float2 t : TEXCOORD0) : COLOR
{
    float4 r = tex2D(s0, t) * c + k;
    [loop] for (int i = 0; i < n.x; i++) r.g *= 0.9;
    if (b) r.b = 1 - r.b;
    return r;
}
)";

struct Vtx { float x, y, z; DWORD c; float u, v; };

// Draws the scene and returns the 64x64 result. dev may be a system device or the layer.
static bool Draw(IDirect3DDevice9* dev, std::vector<uint32_t>& out, bool checks)
{
    const int W = 64;
    IDirect3DTexture9 *rt = nullptr, *tex = nullptr, *rt2 = nullptr;
    IDirect3DSurface9 *rtS = nullptr, *rt2S = nullptr, *sys = nullptr, *old = nullptr;
    IDirect3DVertexBuffer9* vb = nullptr; IDirect3DIndexBuffer9* ib = nullptr;
    IDirect3DVertexDeclaration9* decl = nullptr;
    IDirect3DVertexShader9* vs = nullptr; IDirect3DPixelShader9* ps = nullptr;
    if (FAILED(dev->CreateTexture(W, W, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &rt, nullptr))) return false;
    dev->CreateTexture(W, W, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &rt2, nullptr);
    dev->CreateTexture(4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr);
    D3DLOCKED_RECT lr;
    tex->LockRect(0, &lr, nullptr, 0);
    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++)
        reinterpret_cast<uint32_t*>(static_cast<char*>(lr.pBits) + y * lr.Pitch)[x] = 0xFF000000u | (x * 60) << 16 | (y * 60) << 8 | 0x40;
    tex->UnlockRect(0);
    rt->GetSurfaceLevel(0, &rtS);
    rt2->GetSurfaceLevel(0, &rt2S);
    dev->CreateOffscreenPlainSurface(W, W, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr);

    Vtx v[4] = { { -0.9f, -0.9f, 0.5f, 0xFFFF8040, 0, 1 }, { -0.9f, 0.9f, 0.5f, 0xFF40FF80, 0, 0 },
                 { 0.9f, 0.9f, 0.5f, 0xFF8040FF, 1, 0 }, { 0.9f, -0.9f, 0.5f, 0xFFFFFFFF, 1, 1 } };
    dev->CreateVertexBuffer(sizeof v, D3DUSAGE_WRITEONLY | D3DUSAGE_DYNAMIC, 0, D3DPOOL_DEFAULT, &vb, nullptr);
    void* p;
    vb->Lock(0, 0, &p, D3DLOCK_DISCARD); memcpy(p, v, sizeof v); vb->Unlock();
    uint16_t idx[6] = { 0, 1, 2, 0, 2, 3 };
    dev->CreateIndexBuffer(sizeof idx, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, nullptr);
    ib->Lock(0, 0, &p, 0); memcpy(p, idx, sizeof idx); ib->Unlock();
    D3DVERTEXELEMENT9 el[] = { { 0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0 }, { 0, 12, D3DDECLTYPE_D3DCOLOR, 0, D3DDECLUSAGE_COLOR, 0 },
                               { 0, 16, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0 }, D3DDECL_END() };
    dev->CreateVertexDeclaration(el, &decl);
    std::string vsb = Compile(VsSrc, "main", "vs_3_0"), psb = Compile(PsSrc, "main", "ps_3_0");
    if (vsb.empty() || psb.empty()) return false;
    dev->CreateVertexShader(reinterpret_cast<const DWORD*>(vsb.data()), &vs);
    dev->CreatePixelShader(reinterpret_cast<const DWORD*>(psb.data()), &ps);

    dev->GetRenderTarget(0, &old);
    dev->SetRenderTarget(0, rtS);
    dev->BeginScene();
    dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF102030, 1, 0);
    float mvp[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 }, tint[4] = { 1, 0.8f, 0.9f, 1 }, k[4] = { 0.05f, 0, 0.1f, 0 };
    int n[4] = { 3, 0, 0, 0 }; BOOL b = TRUE;
    dev->SetVertexShaderConstantF(0, mvp, 4); dev->SetVertexShaderConstantF(4, tint, 1);
    dev->SetPixelShaderConstantF(2, k, 1); dev->SetPixelShaderConstantI(0, n, 1); dev->SetPixelShaderConstantB(0, &b, 1);
    dev->SetVertexDeclaration(decl); dev->SetVertexShader(vs); dev->SetPixelShader(ps);
    dev->SetStreamSource(0, vb, 0, sizeof(Vtx)); dev->SetIndices(ib);
    dev->SetTexture(0, tex);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT); dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
    RECT sc = { 8, 8, 40, 56 };
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE); dev->SetScissorRect(&sc);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA); dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    tint[3] = 0.5f; dev->SetVertexShaderConstantF(4, tint, 1);
    dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1);
    dev->EndScene();
    RECT half = { 0, 0, 32, 64 };
    dev->StretchRect(rtS, &half, rt2S, nullptr, D3DTEXF_POINT);
    dev->GetRenderTargetData(rt2S, sys);
    sys->LockRect(&lr, nullptr, D3DLOCK_READONLY);
    out.resize(W * W);
    for (int y = 0; y < W; y++) memcpy(&out[y * W], static_cast<char*>(lr.pBits) + y * lr.Pitch, W * 4);
    sys->UnlockRect();

    if (checks)
    {
        IDirect3DBaseTexture9* gt = nullptr; dev->GetTexture(0, &gt);
        Check(gt == tex, "GetTexture returns the texture given to SetTexture");
        if (gt) gt->Release();
        IDirect3DSurface9* s2 = nullptr; rt->GetSurfaceLevel(0, &s2);
        Check(s2 == rtS, "GetSurfaceLevel returns the same surface object twice");
        if (s2) s2->Release();
        IDirect3DSurface9* cur = nullptr; dev->GetRenderTarget(0, &cur);
        Check(cur == rtS, "GetRenderTarget returns the surface given to SetRenderTarget");
        if (cur) cur->Release();
        IDirect3DTexture9* cont = nullptr; rtS->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&cont));
        Check(cont == rt, "GetContainer returns the texture");
        if (cont) cont->Release();
        IDirect3DDevice9* d2 = nullptr; vb->GetDevice(&d2);
        Check(d2 == dev, "GetDevice returns the layered device");
        if (d2) d2->Release();
        IDirect3DVertexBuffer9* sv = nullptr; UINT off, st; dev->GetStreamSource(0, &sv, &off, &st);
        Check(sv == vb, "GetStreamSource returns the buffer");
        if (sv) sv->Release();
        IUnknown* u = nullptr;
        Check(dev->QueryInterface(__uuidof(IDirect3DDevice9Ex), reinterpret_cast<void**>(&u)) == E_NOINTERFACE && !u, "an unknown interface request is refused");
        Check(tex->QueryInterface(__uuidof(IDirect3DBaseTexture9), reinterpret_cast<void**>(&u)) == S_OK && u == tex, "a texture answers as its base interface");
        if (u) u->Release();
        Check(d3dl::IsWrapper(tex) && d3dl::IsWrapper(rtS) && d3dl::IsWrapper(vs), "objects handed out are wrappers");
    }
    dev->SetRenderTarget(0, old); old->Release();
    dev->SetTexture(0, nullptr); dev->SetStreamSource(0, nullptr, 0, 0); dev->SetIndices(nullptr);
    dev->SetVertexShader(nullptr); dev->SetPixelShader(nullptr); dev->SetVertexDeclaration(nullptr);
    for (IUnknown* o : std::initializer_list<IUnknown*>{ rtS, rt2S, sys, rt, rt2, tex, vb, ib, decl, vs, ps }) o->Release();
    return true;
}

static IDirect3DDevice9* MakeDevice(IDirect3D9* d3d, HWND wnd)
{
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = wnd;
    pp.BackBufferWidth = 64; pp.BackBufferHeight = 64; pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    IDirect3DDevice9* dev = nullptr;
    d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, &pp, &dev);
    return dev;
}

int main()
{
    printf("d3d9 layer (stage 1 of the D3D12 backend)\n");
    // 5 first: arm before d3d9.dll is in the process
    char why[200];
    Check(!GetModuleHandleW(L"d3d9.dll"), "d3d9.dll not loaded before arming");
    bool armed = d3dl::Arm(L"d3dtest.exe", nullptr, why, sizeof why, true);
    printf("  arm: %s\n", why);
    Check(armed, "armed for this program");
    HMODULE d3d9 = LoadLibraryW(L"d3d9.dll");
    auto create = reinterpret_cast<d3dl::Create9Fn>(GetProcAddress(d3d9, "Direct3DCreate9"));
    Check(d3dl::g_exportSlot != nullptr, "the export was redirected when d3d9.dll was mapped");
    IDirect3D9* layered = create ? create(D3D_SDK_VERSION) : nullptr;
    Check(d3dl::IsWrapper(layered), "Direct3DCreate9 from this program gives the layer");
    IDirect3D9* sysD3d = d3dl::g_realCreate ? d3dl::g_realCreate(D3D_SDK_VERSION) : nullptr;
    Check(sysD3d && !d3dl::IsWrapper(sysD3d), "the system Direct3DCreate9 is still reachable");
    wcscpy_s(d3dl::g_forModule, L"shaderapidx9.dll");
    IDirect3D9* other = create ? create(D3D_SDK_VERSION) : nullptr;
    Check(other && !d3dl::IsWrapper(other), "callers in other modules get the system object");
    if (other) other->Release();
    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    g_compile = comp ? reinterpret_cast<CompileFn>(GetProcAddress(comp, "D3DCompile")) : nullptr;
    if (!g_compile || !layered || !sysD3d) { printf("FAIL (no compiler or Direct3D 9)\n"); return 1; }

    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.lpszClassName = L"d3dtest"; RegisterClassW(&wc);
    HWND wnd = CreateWindowW(L"d3dtest", L"d3dtest", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);

    std::vector<uint32_t> a, b;
    IDirect3DDevice9* devA = MakeDevice(sysD3d, wnd);
    IDirect3DDevice9* devB = MakeDevice(layered, wnd);
    Check(devA && devB, "devices created on both");
    if (!devA || !devB) { printf("FAIL\n"); return 1; }
    Check(d3dl::IsWrapper(devB) && !d3dl::IsWrapper(devA), "the layered device is a wrapper");
    bool drewA = Draw(devA, a, false), drewB = Draw(devB, b, true);
    Check(drewA && drewB, "scene drawn on both");
    size_t diff = 0;
    for (size_t i = 0; i < a.size() && i < b.size(); i++) diff += a[i] != b[i];
    char line[160];
    snprintf(line, sizeof line, "pixels equal through the layer (%zu of %zu differ; centre %08X)", diff, a.size(), a.empty() ? 0 : a[32 * 64 + 16]);
    Check(diff == 0 && a.size() == 4096, line);
    uint32_t distinct = 0; for (auto px : a) distinct |= px ^ a[0];
    Check(distinct != 0, "the scene is not one flat colour");

    uint64_t draws = d3dl::g_stats[d3dl::M_Direct3DDevice9_DrawIndexedPrimitive].calls[1] + d3dl::g_stats[d3dl::M_Direct3DDevice9_DrawPrimitive].calls[1];
    Check(draws == 2, "census counted both draw calls");
    int lines = 0;
    d3dl::Report([](const char* l) { printf("    %s\n", l); }, 1.0);
    (void)lines;

    devA->Release();
    ULONG left = devB->Release();
    Check(left == 0, "the layered device is released");
    Check(d3dl::LiveWrappers() == 1, "only the IDirect3D9 wrapper is left after the device");
    layered->Release();
    sysD3d->Release();
    Check(d3dl::LiveWrappers() == 0, "no wrapper left");
    d3dl::RestoreExport();
    Check(GetProcAddress(d3d9, "Direct3DCreate9") == reinterpret_cast<FARPROC>(d3dl::g_realCreate), "the export is restored");
    DestroyWindow(wnd);
    printf(g_fail ? "FAIL (%d)\n" : "PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
