// Native D3D12 shader API for GMod x64 (docs/shaderapi-d3d12.md).
//
// Implements the shader API interfaces the material system loads from shaderapidx9.dll
// (IShaderDeviceMgr, IShaderDevice, IShaderAPI, IShaderShadow, the hardware config) directly on
// Direct3D 12. Compiled against the reference interface headers (sdk2013) in a translation unit
// of its own; the module reaches it through the C functions at the end (sa12_hook.h).
//
// Interface methods that are not implemented yet are counted stubs (sa12_stubs.h, generated):
// each logs its name once when reached.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

#include "shaderapi/ishaderapi.h"
#include "shaderapi/IShaderDevice.h"
#include "shaderapi/ishadershadow.h"
#include "shaderapi/ishaderutil.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "IHardwareConfigInternal.h"
#include "materialsystem/idebugtextureinfo.h"
#include "materialsystem/ivballoctracker.h"
#include "materialsystem/imesh.h"
#include "sa12_stubs.h"
#include "shadow.h"
#include "frame.h"
#include "shaders.h"
#include "shaderapidx9/meshbase.h"
#include "dynamic.h"
#include "mesh.h"
#include "draw.h"
#include "vtf/vtf.h"
#include "pixelwriter.h"
#include "texture.h"

using Microsoft::WRL::ComPtr;

extern "C" void* Sa12CreateInterfaceImpl(const char* name, int* rc);

namespace sa12
{
// ---------------------------------------------------------------- log

static void (*g_log)(const char*) = nullptr;
static CreateInterfaceFn g_stockFactory = nullptr;

static void Say(const char* fmt, ...)
{
    char b[1024];
    va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    if (g_log) g_log(b); else OutputDebugStringA(b);
}

static std::atomic<uint8_t> g_stubSeen[StubCount];
static std::atomic<uint64_t> g_stubCalls{ 0 };
void Unimplemented(int id, const char* name)
{
    g_stubCalls++;
    if (id >= 0 && id < StubCount && !g_stubSeen[id].exchange(1)) Say("shaderapi12: not implemented yet: %s", name);
}

// ---------------------------------------------------------------- D3D12 entry points

struct Apis
{
    HMODULE d3d12 = nullptr, dxgi = nullptr;
    PFN_D3D12_CREATE_DEVICE createDevice = nullptr;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize = nullptr;
    HRESULT(WINAPI* createFactory2)(UINT, REFIID, void**) = nullptr;
    const char* Load()
    {
        if (createDevice) return nullptr;
        d3d12 = LoadLibraryW(L"d3d12.dll");
        dxgi = LoadLibraryW(L"dxgi.dll");
        if (!d3d12 || !dxgi) return "d3d12.dll or dxgi.dll is missing";
        createDevice = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice"));
        createFactory2 = reinterpret_cast<decltype(createFactory2)>(GetProcAddress(dxgi, "CreateDXGIFactory2"));
        serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(d3d12, "D3D12SerializeRootSignature"));
        if (!createDevice || !createFactory2) return "D3D12CreateDevice or CreateDXGIFactory2 not exported";
        return nullptr;
    }
};
static Apis g_apis;

// ---------------------------------------------------------------- dxsupport.cfg

// The text config the stock shader API reads for recommended settings, parsed into a tree of
// our own. Values keep their text; numbers are typed as KeyValues types them.
struct Kv
{
    std::string name, value;
    bool leaf = false;
    std::vector<Kv> sub;
    const Kv* Find(const char* n) const { for (auto& k : sub) if (!_stricmp(k.name.c_str(), n)) return &k; return nullptr; }
    const char* Str(const char* n, const char* def) const { const Kv* k = Find(n); return k && k->leaf ? k->value.c_str() : def; }
    int Int(const char* n, int def) const { const char* s = Str(n, nullptr); return s ? atoi(s) : def; }
    int Hex(const char* n) const
    {
        const char* s = Str(n, nullptr);
        if (!s) return -1;
        char* e; long v = strtol(s, &e, 16);
        return e != s ? int(v) : -1;
    }
};

static bool KvCondition(const std::string& c)
{
    // [$WIN32], [!$X360], [$WIN32 && !$X360] ...: Windows PC conditions hold, console and other
    // platform ones do not
    bool result = true;
    size_t i = 0;
    while (i < c.size())
    {
        bool neg = false;
        while (i < c.size() && (c[i] == ' ' || c[i] == '&' || c[i] == '|')) i++;
        if (i < c.size() && c[i] == '!') { neg = true; i++; }
        if (i < c.size() && c[i] == '$') i++;
        size_t s = i;
        while (i < c.size() && (isalnum(uint8_t(c[i])) || c[i] == '_')) i++;
        std::string t = c.substr(s, i - s);
        if (t.empty()) { i++; continue; }
        bool v = t == "WIN32" || t == "WINDOWS" || t == "WIN64";
        if (neg) v = !v;
        result = result && v;
    }
    return result;
}

static bool KvParse(const char*& p, const char* e, Kv& into, int depth)
{
    auto skip = [&]
    {
        for (;;)
        {
            while (p < e && isspace(uint8_t(*p))) p++;
            if (p + 1 < e && p[0] == '/' && p[1] == '/') { while (p < e && *p != '\n') p++; continue; }
            break;
        }
    };
    auto token = [&](std::string& t, bool& quoted) -> bool
    {
        skip();
        if (p >= e) return false;
        quoted = false;
        if (*p == '{' || *p == '}') { t.assign(p, 1); p++; return true; }
        if (*p == '"')
        {
            quoted = true; p++;
            const char* s = p;
            while (p < e && *p != '"') p++;
            t.assign(s, p);
            if (p < e) p++;
            return true;
        }
        const char* s = p;
        while (p < e && !isspace(uint8_t(*p)) && *p != '{' && *p != '}' && *p != '"') p++;
        t.assign(s, p);
        return true;
    };
    for (;;)
    {
        std::string name; bool q;
        if (!token(name, q)) return depth == 0;
        if (!q && name == "}") return depth > 0;
        std::string val;
        if (!token(val, q)) return false;
        Kv k; k.name = name;
        if (!q && val == "{")
        {
            if (!KvParse(p, e, k, depth + 1)) return false;
            // an optional condition after the block
            const char* save = p; skip();
            if (p < e && *p == '[') { const char* s = ++p; while (p < e && *p != ']') p++; std::string c(s, p); if (p < e) p++; if (!KvCondition(c)) continue; }
            else p = save;
            into.sub.push_back(std::move(k));
            continue;
        }
        k.leaf = true; k.value = val;
        const char* save = p; skip();
        if (p < e && *p == '[') { const char* s = ++p; while (p < e && *p != ']') p++; std::string c(s, p); if (p < e) p++; if (!KvCondition(c)) continue; }
        else p = save;
        into.sub.push_back(std::move(k));
    }
}

static std::unique_ptr<Kv> LoadDxSupport(const wchar_t* exeDir = nullptr)
{
    // the stock module reads it from EXECUTABLE_PATH: the game's bin folder (the exe is in bin\win64)
    std::wstring dir;
    if (exeDir) { dir = exeDir; dir += L"\\"; }
    else
    {
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        dir = exe; dir.resize(dir.find_last_of(L"\\/") + 1);
    }
    const wchar_t* tries[] = { L"bin\\dxsupport.cfg", L"..\\dxsupport.cfg", L"dxsupport.cfg", L"..\\..\\bin\\dxsupport.cfg" };
    for (auto* t : tries)
    {
        FILE* f = nullptr;
        if (_wfopen_s(&f, (dir + t).c_str(), L"rb") || !f) continue;
        std::string text;
        char buf[65536]; size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
        fclose(f);
        auto root = std::make_unique<Kv>();
        const char* p = text.data();
        if (!KvParse(p, p + text.size(), *root, 0) || root->sub.empty()) continue;
        Say("shaderapi12: read %ls (%zu groups)", t, root->sub[0].sub.size());
        auto top = std::make_unique<Kv>(std::move(root->sub[0]));   // "dxsupport" { ... }
        return top;
    }
    Say("shaderapi12: dxsupport.cfg not found: no recommended settings");
    return nullptr;
}

// ---------------------------------------------------------------- the game's KeyValues

// GMod's KeyValues (tier1, linked into each module): 0x40 bytes, made and freed through
// vstdlib's KeyValuesSystem. Layout observed in materialsystem.dll's KeyValues constructor:
// +0 key symbol, +8 string, +0x10 wide string, +0x18 value, +0x20 type, +0x21 escapes,
// +0x22 conditionals, +0x28 peer, +0x30 first subkey, +0x38 chain.
struct KvNode
{
    int32_t key, pad0;
    char* str;
    wchar_t* wstr;
    union { int i; float f; void* p; uint8_t c[4]; } v;
    uint8_t type, escapes, conditionals, pad1;
    uint32_t pad2;
    KvNode *peer, *sub, *chain;
};
static_assert(sizeof(KvNode) == 0x40, "KeyValues layout");
enum { KvNone = 0, KvString, KvInt, KvFloat };

struct KvSystem
{
    struct Vt
    {
        void (*registerSize)(void*, int);
        void* (*alloc)(void*, int);
        void (*free_)(void*, void*);
        int (*symbol)(void*, const char*, bool);
    };
    void* self = nullptr;
    bool Init()
    {
        if (self) return true;
        HMODULE v = GetModuleHandleW(L"vstdlib.dll");
        auto get = v ? reinterpret_cast<void* (*)()>(GetProcAddress(v, "KeyValuesSystem")) : nullptr;
        self = get ? get() : nullptr;
        return self != nullptr;
    }
    const Vt& vt() const { return **reinterpret_cast<Vt* const*>(self); }
    int Symbol(const char* s, bool create) { return vt().symbol(self, s, create); }
    KvNode* New(const char* name)
    {
        auto* k = static_cast<KvNode*>(vt().alloc(self, int(sizeof(KvNode))));
        if (!k) return nullptr;
        memset(k, 0, sizeof *k);
        k->key = Symbol(name, true);
        k->conditionals = 1;
        return k;
    }
};
static KvSystem g_kvs;

static KvNode* KvFind(KvNode* parent, const char* name, bool create)
{
    int sym = g_kvs.Symbol(name, create);
    if (sym == -1 && !create) return nullptr;
    KvNode* last = nullptr;
    for (KvNode* k = parent->sub; k; k = k->peer) { if (k->key == sym) return k; last = k; }
    if (!create) return nullptr;
    KvNode* k = g_kvs.New(name);
    if (!k) return nullptr;
    if (last) last->peer = k; else parent->sub = k;
    return k;
}

// AddKey of the reference: numbers become ints or floats as KeyValues parsing types them; other
// text is left out (the configuration's string values are not read back as strings).
static void KvAdd(KvNode* dst, const Kv& src)
{
    if (!src.leaf) return;
    const char* s = src.value.c_str();
    char* e;
    long iv = strtol(s, &e, 10);
    if (*s && !*e)
    {
        if (KvNode* k = KvFind(dst, src.name.c_str(), true)) { k->v.i = int(iv); k->type = KvInt; }
        return;
    }
    double fv = strtod(s, &e);
    if (*s && !*e && !strchr(s, 'x') && !strchr(s, 'X'))
    {
        if (KvNode* k = KvFind(dst, src.name.c_str(), true)) { k->v.f = float(fv); k->type = KvFloat; }
    }
}

// ---------------------------------------------------------------- adapters

struct Adapter
{
    ComPtr<IDXGIAdapter1> dxgi;
    DXGI_ADAPTER_DESC1 desc{};
    std::vector<DXGI_MODE_DESC> modes;
    int dxLevel = 95, maxDxLevel = 95;
    LARGE_INTEGER driver{};
};

class DeviceMgr;
static DeviceMgr* g_mgr = nullptr;
class HwConfig;
static HwConfig* g_hw = nullptr;

// ---------------------------------------------------------------- hardware config

// What the D3D12 device can do, on Source's scale. Shader model 3.0 paths, 4096 vertex
// constants' worth of headroom reported as the reference's maximum for SM3, floating-point HDR.
class HwConfig final : public Stub_IHardwareConfigInternal<Stub_IMaterialSystemHardwareConfig<IHardwareConfigInternal>>
{
public:
    int dxLevel = 95, maxDxLevel = 95;
    bool hdrEnabled = false;
    int vramMB = 0;

    bool HasDestAlphaBuffer() const override { return true; }
    bool HasStencilBuffer() const override { return true; }
    int GetFrameBufferColorDepth() const override { return 4; }
    int GetSamplerCount() const override { return 16; }
    bool HasSetDeviceGammaRamp() const override { return false; }
    bool SupportsCompressedTextures() const override { return true; }
    VertexCompressionType_t SupportsCompressedVertices() const override { return VERTEX_COMPRESSION_ON; }
    bool SupportsVertexAndPixelShaders() const override { return true; }
    bool SupportsPixelShaders_1_4() const override { return true; }
    bool SupportsStaticControlFlow() const override { return true; }
    bool SupportsPixelShaders_2_0() const override { return true; }
    bool SupportsVertexShaders_2_0() const override { return true; }
    int MaximumAnisotropicLevel() const override { return 16; }
    int MaxTextureWidth() const override { return 16384; }
    int MaxTextureHeight() const override { return 16384; }
    int TextureMemorySize() const override { return vramMB > 2047 ? 0x7FFFFFFF : vramMB << 20; }
    bool SupportsOverbright() const override { return true; }
    bool SupportsCubeMaps() const override { return true; }
    bool SupportsMipmappedCubemaps() const override { return true; }
    bool SupportsNonPow2Textures() const override { return true; }
    int GetTextureStageCount() const override { return 16; }
    int NumVertexShaderConstants() const override { return 256; }
    int NumPixelShaderConstants() const override { return 224; }
    int MaxNumLights() const override { return 4; }
    bool SupportsHardwareLighting() const override { return true; }
    int MaxBlendMatrices() const override { return 4; }
    int MaxBlendMatrixIndices() const override { return 256; }
    int MaxTextureAspectRatio() const override { return 16384; }
    int MaxVertexShaderBlendMatrices() const override { return 53; }
    int MaxUserClipPlanes() const override { return 6; }
    bool UseFastClipping() const override { return false; }
    int GetDXSupportLevel() const override { return dxLevel; }
    const char* GetShaderDLLName() const override { return "DEFAULT"; }
    bool ReadPixelsFromFrontBuffer() const override { return false; }
    bool PreferDynamicTextures() const override { return false; }
    bool SupportsHDR() const override { return false; }
    bool HasProjectedBumpEnv() const override { return false; }
    bool SupportsSpheremapping() const override { return false; }
    bool NeedsAAClamp() const override { return false; }
    bool NeedsATICentroidHack() const override { return false; }
    bool SupportsColorOnSecondStream() const override { return true; }
    bool SupportsStaticPlusDynamicLighting() const override { return true; }
    bool PreferReducedFillrate() const override { return false; }
    int GetMaxDXSupportLevel() const override { return maxDxLevel; }
    bool SpecifiesFogColorInLinearSpace() const override { return false; }
    bool SupportsSRGB() const override { return true; }
    bool FakeSRGBWrite() const override { return false; }
    bool CanDoSRGBReadFromRTs() const override { return true; }
    bool SupportsGLMixedSizeTargets() const override { return false; }
    bool IsAAEnabled() const override { return false; }
    int GetVertexTextureCount() const override { return 4; }
    int GetMaxVertexTextureDimension() const override { return 16384; }
    int MaxTextureDepth() const override { return 2048; }
    HDRType_t GetHDRType() const override { return hdrEnabled ? HDR_TYPE_FLOAT : HDR_TYPE_NONE; }
    HDRType_t GetHardwareHDRType() const override { return HDR_TYPE_FLOAT; }
    bool SupportsPixelShaders_2_b() const override { return true; }
    bool SupportsStreamOffset() const override { return true; }
    int StencilBufferBits() const override { return 8; }
    int MaxViewports() const override { return 1; }
    void OverrideStreamOffsetSupport(bool, bool) override {}
    int GetShadowFilterMode() const override { return 0; }
    int NeedsShaderSRGBConversion() const override { return 0; }
    bool UsesSRGBCorrectBlending() const override { return true; }
    bool SupportsShaderModel_3_0() const override { return true; }
    bool HasFastVertexTextures() const override { return false; }
    int MaxHWMorphBatchCount() const override { return 0; }
    bool ActuallySupportsPixelShaders_2_b() const override { return true; }
    bool SupportsHDRMode(HDRType_t t) const override { return t == HDR_TYPE_NONE || t == HDR_TYPE_FLOAT || t == HDR_TYPE_INTEGER; }
    bool GetHDREnabled() const override { return hdrEnabled; }
    void SetHDREnabled(bool b) override { hdrEnabled = b; }
    bool SupportsBorderColor() const override { return true; }
    bool SupportsFetch4() const override { return false; }
    const char* GetHWSpecificShaderDLLName() const override { return nullptr; }
};

// ---------------------------------------------------------------- device manager

class DeviceMgr final : public Stub_IShaderDeviceMgr<Stub_IAppSystem<IShaderDeviceMgr>>
{
public:
    std::vector<Adapter> adapters;
    ComPtr<IDXGIFactory6> factory;
    std::unique_ptr<Kv> dxsupport;
    bool dxsupportRead = false;
    int current = 0;
    std::vector<ShaderModeChangeCallbackFunc_t> modeCallbacks;
    CreateInterfaceFn appFactory = nullptr;

    // IAppSystem
    bool Connect(CreateInterfaceFn f) override { appFactory = f; return true; }
    void Disconnect() override { appFactory = nullptr; }
    void* QueryInterface(const char* name) override
    {
        if (!_stricmp(name, SHADER_DEVICE_MGR_INTERFACE_VERSION)) return static_cast<IShaderDeviceMgr*>(this);
        if (!_stricmp(name, MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION)) return static_cast<IMaterialSystemHardwareConfig*>(g_hw);
        return nullptr;
    }
    InitReturnVal_t Init() override
    {
        if (const char* why = g_apis.Load()) { Say("shaderapi12: %s", why); return INIT_FAILED; }
        if (FAILED(g_apis.createFactory2(0, IID_PPV_ARGS(&factory)))) { Say("shaderapi12: no DXGI 1.6 factory"); return INIT_FAILED; }
        Enumerate();
        return adapters.empty() ? INIT_FAILED : INIT_OK;
    }
    void Shutdown() override { adapters.clear(); factory.Reset(); }

    void Enumerate()
    {
        adapters.clear();
        ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)) != DXGI_ERROR_NOT_FOUND; i++, a.Reset())
        {
            Adapter ad;
            a->GetDesc1(&ad.desc);
            if (ad.desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            if (FAILED(g_apis.createDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr))) continue;
            ad.dxgi = a;
            a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &ad.driver);
            ComPtr<IDXGIOutput> out;
            if (SUCCEEDED(a->EnumOutputs(0, &out)))
            {
                UINT n = 0;
                out->GetDisplayModeList(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &n, nullptr);
                ad.modes.resize(n);
                if (n) out->GetDisplayModeList(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &n, ad.modes.data());
                // one entry per size and rate
                std::vector<DXGI_MODE_DESC> u;
                for (auto& m : ad.modes)
                {
                    bool dup = false;
                    for (auto& x : u) if (x.Width == m.Width && x.Height == m.Height && x.RefreshRate.Numerator * m.RefreshRate.Denominator == m.RefreshRate.Numerator * x.RefreshRate.Denominator) dup = true;
                    if (!dup) u.push_back(m);
                }
                ad.modes.swap(u);
            }
            adapters.push_back(std::move(ad));
        }
        Say("shaderapi12: %zu D3D12 adapters", adapters.size());
        for (auto& ad : adapters) Say("shaderapi12:   %ls, %llu MB, %zu modes", ad.desc.Description, (unsigned long long)(ad.desc.DedicatedVideoMemory >> 20), ad.modes.size());
    }

    const Kv* DxSupport()
    {
        if (!dxsupportRead) { dxsupportRead = true; dxsupport = LoadDxSupport(); }
        return dxsupport.get();
    }

    // IShaderDeviceMgr
    int GetAdapterCount() const override { return int(adapters.size()); }
    void GetAdapterInfo(int n, MaterialAdapterInfo_t& info) const override
    {
        memset(&info, 0, sizeof info);
        if (n < 0 || n >= int(adapters.size())) return;
        auto& a = adapters[n];
        WideCharToMultiByte(CP_UTF8, 0, a.desc.Description, -1, info.m_pDriverName, sizeof info.m_pDriverName, nullptr, nullptr);
        info.m_VendorID = a.desc.VendorId; info.m_DeviceID = a.desc.DeviceId; info.m_SubSysID = a.desc.SubSysId; info.m_Revision = a.desc.Revision;
        info.m_nDXSupportLevel = a.dxLevel; info.m_nMaxDXSupportLevel = a.maxDxLevel;
        info.m_nDriverVersionHigh = a.driver.HighPart; info.m_nDriverVersionLow = a.driver.LowPart;
    }
    static int ClosestDxLevel(int l)
    {
        if (l < 90) return 90;
        if (l <= 94) return 90;
        if (l <= 99) return 95;
        return 100;
    }
    bool GetRecommendedConfigurationInfo(int n, int dxLevel, KeyValues* conf) override
    {
        if (n < 0 || n >= int(adapters.size()) || !conf) return false;
        auto& a = adapters[n];
        if (!dxLevel) dxLevel = a.dxLevel;
        dxLevel = ClosestDxLevel(dxLevel);
        if (dxLevel > a.maxDxLevel) return false;
        const Kv* cfg = DxSupport();
        if (!cfg) return true;
        if (!g_kvs.Init()) { Say("shaderapi12: no KeyValuesSystem: recommended settings left out"); return true; }
        auto* dst = reinterpret_cast<KvNode*>(conf);
        int vendor = int(a.desc.VendorId), device = int(a.desc.DeviceId);
        const Kv *byLevel = nullptr, *byLevelVendor = nullptr, *byCard = nullptr;
        for (auto& g : cfg->sub)
        {
            int lvl = g.Int("name", 0);
            if (!byLevel && lvl == dxLevel) byLevel = &g;
            if (!byLevelVendor && lvl == dxLevel && g.Hex("VendorID") == vendor) byLevelVendor = &g;
            if (!byCard && g.Hex("VendorID") == vendor && device >= g.Hex("MinDeviceID") && device <= g.Hex("MaxDeviceID")) byCard = &g;
        }
        auto load = [&](const Kv* g) { if (g) for (auto& k : g->sub) KvAdd(dst, k); };
        if (byCard && byCard->Hex("MinDeviceID") == 0 && byCard->Hex("MaxDeviceID") == 0xffff) { load(byLevel); load(byCard); load(byLevelVendor); }
        else { load(byLevel); load(byCard); }
        // CPU, memory and video memory groups
        MEMORYSTATUSEX ms{ sizeof ms }; GlobalMemoryStatusEx(&ms);
        int ramMB = int(ms.ullTotalPhys >> 20);
        int vidMB = int((std::min<uint64_t>)(a.desc.DedicatedVideoMemory >> 20, 0x7FFFFFFF));
        for (auto& g : cfg->sub)
        {
            int lo = g.Int("min megabytes", -1), hi = g.Int("max megabytes", -1);
            if (lo != -1 && hi != -1 && lo <= ramMB && ramMB < hi) { load(&g); break; }
        }
        for (auto& g : cfg->sub)
        {
            int lo = g.Int("min megatexels", -1), hi = g.Int("max megatexels", -1);
            if (lo == -1 || hi == -1 || !(lo <= vidMB && vidMB < hi)) continue;
            const char* pm = g.Str("ConVar.mat_picmip", nullptr);
            if (pm && (dxLevel == a.maxDxLevel || vidMB < 100))
            {
                KvNode* cur = KvFind(dst, "ConVar.mat_picmip", false);
                int old = cur && cur->type == KvInt ? cur->v.i : 0;
                if (KvNode* k = KvFind(dst, "ConVar.mat_picmip", true)) { k->v.i = (std::max)(atoi(pm), old); k->type = KvInt; }
            }
            break;
        }
        if (KvNode* k = KvFind(dst, "ConVar.mat_dxlevel", true)) { k->v.i = dxLevel; k->type = KvInt; }
        return true;
    }
    int GetModeCount(int n) const override { return n >= 0 && n < int(adapters.size()) ? int(adapters[n].modes.size()) : 0; }
    void GetModeInfo(ShaderDisplayMode_t* info, int n, int mode) const override
    {
        if (!info || n < 0 || n >= int(adapters.size()) || mode < 0 || mode >= int(adapters[n].modes.size())) return;
        auto& m = adapters[n].modes[mode];
        info->m_nWidth = int(m.Width); info->m_nHeight = int(m.Height); info->m_Format = IMAGE_FORMAT_BGRX8888;
        info->m_nRefreshRateNumerator = int(m.RefreshRate.Numerator); info->m_nRefreshRateDenominator = int(m.RefreshRate.Denominator);
    }
    void GetCurrentModeInfo(ShaderDisplayMode_t* info, int) const override
    {
        if (!info) return;
        DEVMODEW dm{}; dm.dmSize = sizeof dm;
        EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm);
        info->m_nWidth = int(dm.dmPelsWidth); info->m_nHeight = int(dm.dmPelsHeight); info->m_Format = IMAGE_FORMAT_BGRX8888;
        info->m_nRefreshRateNumerator = int(dm.dmDisplayFrequency); info->m_nRefreshRateDenominator = 1;
    }
    bool SetAdapter(int n, int) override
    {
        if (n < 0 || n >= int(adapters.size())) return false;
        current = n;
        g_hw->dxLevel = adapters[n].dxLevel; g_hw->maxDxLevel = adapters[n].maxDxLevel;
        g_hw->vramMB = int((std::min<uint64_t>)(adapters[n].desc.DedicatedVideoMemory >> 20, 0x7FFFFFFF));
        return true;
    }
    CreateInterfaceFn SetMode(void* hwnd, int n, const ShaderDeviceInfo_t& mode) override;
    void AddModeChangeCallback(ShaderModeChangeCallbackFunc_t f) override { modeCallbacks.push_back(f); }
    void RemoveModeChangeCallback(ShaderModeChangeCallbackFunc_t f) override
    {
        for (size_t i = 0; i < modeCallbacks.size(); i++) if (modeCallbacks[i] == f) { modeCallbacks.erase(modeCallbacks.begin() + ptrdiff_t(i)); break; }
    }
};

// ---------------------------------------------------------------- device, shader API, shadow

static SnapshotTable s_snapshots;
static ShaderManager s_shaders;
static std::wstring g_gameRoot;   // the GarrysMod folder; empty: from the executable's path

class Device final : public Stub_IShaderDevice<>
{
public:
    HWND wnd = nullptr;
    int adapter = 0;
    ShaderDeviceInfo_t info;
    Frame frame;
    Renderer render;
    Textures tex;

    bool Create(HWND w, int n, Adapter& a, const ShaderDeviceInfo_t& m)
    {
        tex.Destroy();
        render.Destroy();
        frame.Destroy();
        wnd = w; info = m; adapter = n;
        ComPtr<ID3D12Device> d;
        // offline tests: the D3D12 validation layer (SA12_DEBUG=1 in the test's environment)
        char dbg[4] = {};
        if (GetEnvironmentVariableA("SA12_DEBUG", dbg, sizeof dbg) && dbg[0] == '1')
            if (auto get = reinterpret_cast<PFN_D3D12_GET_DEBUG_INTERFACE>(GetProcAddress(g_apis.d3d12, "D3D12GetDebugInterface")))
            {
                ComPtr<ID3D12Debug> debug;
                if (SUCCEEDED(get(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
            }
        if (FAILED(g_apis.createDevice(a.dxgi.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d)))) { Say("shaderapi12: D3D12CreateDevice failed"); return false; }
        UINT width, height;
        WindowSize(width, height);
        if (m.m_DisplayMode.m_nWidth && m.m_DisplayMode.m_nHeight) { width = UINT(m.m_DisplayMode.m_nWidth); height = UINT(m.m_DisplayMode.m_nHeight); }
        if (const char* why = frame.Create(d.Get(), g_mgr->factory.Get(), w, width, height, m.m_bWaitForVSync))
        {
            Say("shaderapi12: %s", why);
            frame.Destroy();
            return false;
        }
        if (!s_shaders.Opened())
        {
            s_shaders.log = Say;
            s_shaders.Open(g_gameRoot.empty() ? ShaderManager::GameRoot() : g_gameRoot);
        }
        if (const char* why = render.Init(frame, g_apis.serialize))
        {
            Say("shaderapi12: %s", why);
            render.Destroy(); frame.Destroy();
            return false;
        }
        if (!tex.Init(render)) { Say("shaderapi12: texture descriptor heaps not made"); render.Destroy(); frame.Destroy(); return false; }
        Say("shaderapi12: D3D12 device, %ux%u flip-model swap chain%s%s", width, height, frame.tearing ? ", tearing allowed" : "", m.m_bWaitForVSync ? ", vsync" : "");
        return true;
    }
    void WindowSize(UINT& w, UINT& h) const
    {
        RECT r{}; GetClientRect(wnd, &r);
        w = UINT(r.right > 0 ? r.right : 1); h = UINT(r.bottom > 0 ? r.bottom : 1);
    }

    void ReleaseResources() override { frame.Idle(); }
    void ReacquireResources() override {}
    ImageFormat GetBackBufferFormat() const override { return IMAGE_FORMAT_BGRA8888; }
    void GetBackBufferDimensions(int& w, int& h) const override { w = int(frame.width); h = int(frame.height); }
    int GetCurrentAdapter() const override { return adapter; }
    bool IsUsingGraphics() const override { return frame.dev != nullptr; }
    void SpewDriverInfo() const override { Say("shaderapi12: Direct3D 12 shader API, %ux%u", frame.width, frame.height); }
    int StencilBufferBits() const override { return 8; }
    bool IsAAEnabled() const override { return false; }
    void Present() override
    {
        if (!frame.dev) return;
        HRESULT hr = frame.Present();
        render.BeginFrame();
        if (FAILED(hr) && hr != DXGI_STATUS_OCCLUDED) Say("shaderapi12: Present failed (0x%08x)", unsigned(hr));
        // a windowed game follows its window's size
        if (info.m_bWindowed)
        {
            UINT w, h; WindowSize(w, h);
            if (w != frame.width || h != frame.height)
                if (const char* why = frame.Resize(w, h)) Say("shaderapi12: resize to %ux%u: %s", w, h, why);
        }
    }
    void GetWindowSize(int& w, int& h) const override { UINT a, b; WindowSize(a, b); w = int(a); h = int(b); }
    void SetHardwareGammaRamp(float, float, float, float, bool) override {}
    bool AddView(void*) override { return true; }
    void RemoveView(void*) override {}
    void SetView(void*) override {}
    void HandleThreadEvent(uint32) override {}

    // meshes and buffers
    IMesh* CreateStaticMesh(VertexFormat_t fmt, const char*, IMaterial*) override { return new Mesh(fmt, false); }
    void DestroyStaticMesh(IMesh* m) override { Release(static_cast<Mesh*>(m)); }
    IVertexBuffer* CreateVertexBuffer(ShaderBufferType_t t, VertexFormat_t fmt, int, const char*) override
    {
        return new Mesh(fmt, t == SHADER_BUFFER_TYPE_DYNAMIC || t == SHADER_BUFFER_TYPE_DYNAMIC_TEMP);
    }
    void DestroyVertexBuffer(IVertexBuffer* b) override { Release(static_cast<Mesh*>(b)); }
    IIndexBuffer* CreateIndexBuffer(ShaderBufferType_t t, MaterialIndexFormat_t f, int, const char*) override
    {
        Mesh* m = new Mesh(0, t == SHADER_BUFFER_TYPE_DYNAMIC || t == SHADER_BUFFER_TYPE_DYNAMIC_TEMP);
        m->indexFormat = f;
        return m;
    }
    void DestroyIndexBuffer(IIndexBuffer* b) override { Release(static_cast<Mesh*>(b)); }
    // GPU memory of a mesh goes once the frames that may read it are done
    void Release(Mesh* m)
    {
        if (!m) return;
        render.retire.Add(std::move(m->gpuV.res), frame.Pending());
        render.retire.Add(std::move(m->gpuI.res), frame.Pending());
        delete m;
    }
};


class ShaderApi final : public Stub_IShaderAPI<Stub_IShaderDynamicAPI<IShaderAPI>>
{
public:
    Shadow* shadow = nullptr;
    Device* device = nullptr;
    float clear[4] = { 0, 0, 0, 1 };
    int vsIndex = 0, psIndex = 0;   // dynamic combos of the current draw
    IMaterial* material = nullptr;
    Transforms xf;
    Constants consts;
    Mesh dynMesh{ 0, true };
    StateSnapshot_t pass = 0;
    DrawCall cur{};                 // the mesh being drawn while the material renders its passes
    ShaderViewport_t viewport{};
    bool viewportSet = false;
    MaterialCullMode_t cullMode = MATERIAL_CULLMODE_CCW;
    D3D12_RECT scissor{}; bool scissorOn = false;
    float fogStart = 0, fogEnd = 0, fogZ = 0, fogMax = 1;
    unsigned char fogColor[3] = {};
    MaterialFogMode_t sceneFog = MATERIAL_FOG_NONE;

    // ---- drawing: the mesh hands its draw here; the material then calls BeginPass/RenderPass
    void Bind(IMaterial* m) override { material = m; }
    IMesh* GetDynamicMesh(IMaterial* m, int bones, bool buffered, IMesh* vo, IMesh* io) override
    {
        return GetDynamicMeshEx(m, 0, bones, buffered, vo, io);
    }
    IMesh* GetDynamicMeshEx(IMaterial* m, VertexFormat_t fmt, int bones, bool, IMesh* vo, IMesh* io) override
    {
        if (!vo && m)
        {
            VertexFormat_t mf = m->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
            if (fmt != 0 && bones < NumBoneWeights(fmt)) bones = NumBoneWeights(fmt);
            fmt = fmt != 0 ? fmt : mf;
            fmt &= ~VERTEX_BONE_WEIGHT_MASK;
            if (bones > 0) fmt |= VERTEX_BONEWEIGHT(2) | VERTEX_BONE_INDEX;
        }
        dynMesh.Begin(fmt, static_cast<Mesh*>(vo), static_cast<Mesh*>(io));
        return &dynMesh;
    }
    void FlushBufferedPrimitives() override {}
    int GetCurrentDynamicVBSize() override { return DYNAMIC_VERTEX_BUFFER_MEMORY; }
    int GetMaxVerticesToRender(IMaterial* m) override
    {
        int size = m ? VertexSize(m->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED) : 0;
        return size ? (std::min)(int(DYNAMIC_VERTEX_BUFFER_MEMORY) / size, 65535) : 0;
    }
    int GetMaxIndicesToRender() override { return INDEX_BUFFER_SIZE; }
    void GetMaxToRender(IMesh* m, bool, int* v, int* i) override
    {
        Mesh* mesh = static_cast<Mesh*>(m);
        if (!mesh) { *v = 0; *i = INDEX_BUFFER_SIZE; return; }
        if (!mesh->dynamic) { *v = 65535; *i = 65535; return; }
        *v = mesh->MaxVertices(); *i = INDEX_BUFFER_SIZE;
    }

    void DrawMesh(const DrawCall& d)
    {
        if (!material || !device->render.dev) return;
        if (IShaderUtil* u = Util())
            if (reinterpret_cast<const uint8_t*>(&u->GetConfig())[0x4B]) return;   // m_bSuppressRendering
        Mesh* vm = d.mesh->vertexOverride ? d.mesh->vertexOverride : d.mesh;
        cur = d;
        // IMaterialInternal::DrawMesh(VertexCompressionType_t): GMod slot 72 (reference 71)
        using Fn = void(__fastcall*)(IMaterial*, VertexCompressionType_t);
        (*reinterpret_cast<Fn* const*>(material))[72](material, CompressionType(vm->format));
        cur = {};
    }
    void BeginPass(StateSnapshot_t s) override { pass = s; }
    void RenderPass(int, int) override
    {
        if (!cur.mesh) return;
        Frame& f = device->frame;
        xf.CommitFastClip(xf.Top(Transforms::View));
        float fog[4];
        FogParams(fog);
        xf.Commit(consts, fog, fogZ);
        DrawState st;
        st.snap = &s_snapshots.Get(pass);
        st.vsIndex = vsIndex; st.psIndex = psIndex;
        st.c = &consts;
        if (viewportSet && viewport.m_nWidth > 0)
            st.viewport = { float(viewport.m_nTopLeftX), float(viewport.m_nTopLeftY), float(viewport.m_nWidth), float(viewport.m_nHeight), viewport.m_flMinZ, viewport.m_flMaxZ };
        else st.viewport = { 0, 0, float(f.width), float(f.height), 0, 1 };
        st.scissor = scissor; st.scissorOn = scissorOn;
        st.cullCW = cullMode == MATERIAL_CULLMODE_CW;
        UpdateTargets();
        PrepareTextures(*st.snap);
        st.tex = &texSet; st.rt = &targets;
        if (!(viewportSet && viewport.m_nWidth > 0)) st.viewport = { 0, 0, float(targets.width), float(targets.height), 0, 1 };
        // D9Fixed: half pixel, alpha ref, fog, fog colour
        st.fixed[0] = 1.0f / (std::max)(st.viewport.Width, 1.0f); st.fixed[1] = -1.0f / (std::max)(st.viewport.Height, 1.0f);
        st.fixed[4] = st.snap->alphaRef / 255.0f;
        st.fixed[8] = fogStart; st.fixed[9] = fogEnd; st.fixed[10] = fogEnd != fogStart ? 1.0f / (fogEnd - fogStart) : 1.0f; st.fixed[11] = fogMax;
        st.fixed[12] = fogColor[0] / 255.0f; st.fixed[13] = fogColor[1] / 255.0f; st.fixed[14] = fogColor[2] / 255.0f; st.fixed[15] = 1;
        device->render.Draw(cur.mesh, cur.prims, cur.count, st, s_shaders, s_snapshots);
    }

    // ---- textures
    Textures& T() const { return device->tex; }
    ShaderAPITextureHandle_t modify = 0;
    ShaderAPITextureHandle_t bound[20] = {};
    uint64_t texVersion = 1, texSetVersion = 0;
    uint16_t texSetSrgb = 0xFFFF;
    TextureSet texSet;
    int anisotropy = 1;
    ShaderAPITextureHandle_t rtColor = SHADER_RENDERTARGET_BACKBUFFER, rtDepth = SHADER_RENDERTARGET_DEPTHBUFFER;
    Targets targets;
    std::vector<std::pair<uint64_t, ShaderAPITextureHandle_t>> depthBySize;   // depth buffers for targets of other sizes

    ShaderAPITextureHandle_t CreateTexture(int w, int h, int d, ImageFormat f, int mips, int, int flags, const char* name, const char*) override
    {
        ShaderAPITextureHandle_t t = device->tex.dev ? T().Create(w, h, d, f, mips, flags, name) : 0;
        if (!t) Say("shaderapi12: texture %s (%dx%dx%d, format %d) not made", name ? name : "?", w, h, d, int(f));
        return t;
    }
    void CreateTextures(ShaderAPITextureHandle_t* out, int n, int w, int h, int d, ImageFormat f, int mips, int copies, int flags, const char* name, const char* group) override
    {
        for (int i = 0; i < n; i++) out[i] = CreateTexture(w, h, d, f, mips, copies, flags, name, group);
    }
    ShaderAPITextureHandle_t CreateDepthTexture(ImageFormat f, int w, int h, const char* name, bool sampled) override
    {
        return device->tex.dev ? T().CreateDepth(f, w, h, name, sampled) : 0;
    }
    void DeleteTexture(ShaderAPITextureHandle_t h) override
    {
        for (auto& b : bound) if (b == h) { b = 0; texVersion++; }
        if (rtColor == h) rtColor = SHADER_RENDERTARGET_BACKBUFFER;
        if (rtDepth == h) rtDepth = SHADER_RENDERTARGET_DEPTHBUFFER;
        if (modify == h) modify = 0;
        T().Delete(h);
    }
    bool IsTexture(ShaderAPITextureHandle_t h) override { return T().Get(h) != nullptr; }
    bool IsTextureResident(ShaderAPITextureHandle_t h) override { return T().Get(h) != nullptr; }
    void ModifyTexture(ShaderAPITextureHandle_t h) override { modify = h; }
    void TexSetPriority(int) override {}
    ImageFormat GetNearestSupportedFormat(ImageFormat f, bool) const override { return NearestFormat(f, false); }
    ImageFormat GetNearestRenderTargetFormat(ImageFormat f) const override { return NearestFormat(f, true); }
    ImageFormat GetShadowDepthTextureFormat() override { return IMAGE_FORMAT_NV_DST24; }
    ImageFormat GetNullTextureFormat() override { return IMAGE_FORMAT_NV_NULL; }
    bool SupportsShadowDepthTextures() override { return true; }
    bool CanDownloadTextures() const override { return device->frame.dev != nullptr; }

    // Bytes of one row of w pixels (or one row of blocks) in format f.
    static size_t RowBytes(const DxFormat& d, int w) { return size_t((w + d.block - 1) / d.block) * d.bytes; }
    static size_t Rows(const DxFormat& d, int h) { return size_t((h + d.block - 1) / d.block); }
    // Source data in the texture's own format: converted by the material system's converter
    const uint8_t* Converted(const Texture& t, const void* src, ImageFormat srcFormat, int w, int h, int srcStride, std::vector<uint8_t>& tmp)
    {
        if (srcFormat == t.format && !srcStride) return static_cast<const uint8_t*>(src);
        size_t row = RowBytes(t.dx, w);
        tmp.resize(row * Rows(t.dx, h));
        IShaderUtil* u = Util();
        if (srcFormat == t.format)
        {
            for (size_t y = 0; y < Rows(t.dx, h); y++) memcpy(tmp.data() + y * row, static_cast<const uint8_t*>(src) + y * size_t(srcStride), row);
            return tmp.data();
        }
        if (!u || !u->ConvertImageFormat(static_cast<unsigned char*>(const_cast<void*>(src)), srcFormat, tmp.data(), t.format, w, h, srcStride, 0)) return nullptr;
        return tmp.data();
    }
    void TexImage2D(int level, int face, ImageFormat, int z, int w, int h, ImageFormat srcFormat, bool, void* data) override
    {
        Texture* t = T().Get(modify);
        if (!t || !t->res || !data || level >= t->mips) return;
        std::vector<uint8_t> tmp;
        const uint8_t* p = Converted(*t, data, srcFormat, w, h, 0, tmp);
        if (p) T().Upload(*t, level, face, 0, 0, z, w, h, p, RowBytes(t->dx, w));
    }
    void TexSubImage2D(int level, int face, int x, int y, int z, int w, int h, ImageFormat srcFormat, int srcStride, bool, void* data) override
    {
        Texture* t = T().Get(modify);
        if (!t || !t->res || !data || level >= t->mips) return;
        std::vector<uint8_t> tmp;
        const uint8_t* p = Converted(*t, data, srcFormat, w, h, srcStride, tmp);
        if (p) T().Upload(*t, level, face, x, y, z, w, h, p, RowBytes(t->dx, w));
    }
    void TexImageFromVTF(IVTFTexture* vtf, int frameIndex) override
    {
        Texture* t = T().Get(modify);
        if (!t || !t->res || !vtf) return;
        ImageFormat src = vtf->Format();
        int faces = vtf->IsCubeMap() ? 6 : 1;
        if (faces != t->faces) faces = (std::min)(faces, t->faces);
        // GMod's IVTFTexture has no GetMipmapRange (its slot runs NormalizeTopMipLevel, which
        // rewrites the image): every mip goes up, as GMod's own loader does (gmod-vtf.md)
        int finest = 0, coarsest = (std::min)(vtf->MipCount(), t->mips) - 1;
        std::vector<uint8_t> tmp;
        for (int face = 0; face < faces; face++)
            for (int mip = finest; mip <= coarsest; mip++)
            {
                int w = 0, h = 0, d = 0;
                vtf->ComputeMipLevelDimensions(mip, &w, &h, &d);
                const uint8_t* data = vtf->ImageData(frameIndex, face, mip);
                if (!data) continue;
                IShaderUtil* u = Util();
                DxFormat sf = FormatOf(src);
                size_t srcSlice = u ? size_t(u->GetMemRequired(w, h, 1, src, false)) : RowBytes(sf, w) * Rows(sf, h);
                for (int z = 0; z < (std::max)(d, 1); z++)
                {
                    const uint8_t* p = Converted(*t, data + srcSlice * size_t(z), src, w, h, 0, tmp);
                    if (p) T().Upload(*t, mip, face, 0, 0, z, w, h, p, RowBytes(t->dx, w));
                }
            }
    }
    bool TexLock(int level, int face, int x, int y, int w, int h, CPixelWriter& writer) override
    {
        Texture* t = T().Get(modify);
        if (!t || !t->res || level >= t->mips || t->dx.block > 1 || w <= 0 || h <= 0) return false;
        t->lockData.assign(RowBytes(t->dx, w) * size_t(h), 0);
        t->lockLevel = level; t->lockFace = face; t->lockX = x; t->lockY = y; t->lockW = w; t->lockH = h;
        writer.SetPixelMemory(t->format, t->lockData.data(), int(RowBytes(t->dx, w)));
        return true;
    }
    void TexUnlock() override
    {
        Texture* t = T().Get(modify);
        if (!t || t->lockLevel < 0) return;
        T().Upload(*t, t->lockLevel, t->lockFace, t->lockX, t->lockY, 0, t->lockW, t->lockH, t->lockData.data(), RowBytes(t->dx, t->lockW));
        t->lockLevel = -1;
        std::vector<uint8_t>().swap(t->lockData);
    }
    void TexMinFilter(ShaderTexFilterMode_t m) override { if (Texture* t = T().Get(modify)) { t->sampler.minFilter = uint8_t(m); texVersion++; } }
    void TexMagFilter(ShaderTexFilterMode_t m) override { if (Texture* t = T().Get(modify)) { t->sampler.magFilter = uint8_t(m); texVersion++; } }
    void TexWrap(ShaderTexCoordComponent_t c, ShaderTexWrapMode_t m) override
    {
        if (Texture* t = T().Get(modify)) if (int(c) >= 0 && int(c) < 3) { t->sampler.wrap[c] = uint8_t(m); texVersion++; }
    }
    void BindTexture(Sampler_t s, ShaderAPITextureHandle_t h) override
    {
        if (int(s) >= 0 && int(s) < 16 && bound[s] != h) { bound[s] = h; texVersion++; }
    }
    void BindVertexTexture(VertexTextureSampler_t s, ShaderAPITextureHandle_t h) override
    {
        if (int(s) >= 0 && int(s) < 4 && bound[16 + s] != h) { bound[16 + s] = h; texVersion++; }
    }
    void BindStandardTexture(Sampler_t s, StandardTextureId_t id) override { if (IShaderUtil* u = Util()) u->BindStandardTexture(s, id); }
    void BindStandardVertexTexture(VertexTextureSampler_t s, StandardTextureId_t id) override { if (IShaderUtil* u = Util()) u->BindStandardVertexTexture(s, id); }
    void GetStandardTextureDimensions(int* w, int* h, StandardTextureId_t id) override { if (IShaderUtil* u = Util()) u->GetStandardTextureDimensions(w, h, id); }

    // The texture tables of the next draw, and the bound textures readable by shaders.
    void PrepareTextures(const Snapshot& s)
    {
        auto* l = device->frame.List();
        for (int i = 0; i < 20; i++)
            if (Texture* t = T().Get(bound[i]))
                if (bound[i] != rtColor && bound[i] != rtDepth)
                    T().To(l, *t, t->depthTarget ? D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                                 : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (texSetVersion == texVersion && texSetSrgb == s.srgbRead) return;
        texSetVersion = texVersion; texSetSrgb = s.srgbRead;
        texSet.depthMask = 0;
        for (int i = 0; i < 20; i++)
        {
            Texture* t = T().Get(bound[i]);
            if (!t || t->srv == ~0u || bound[i] == rtColor || bound[i] == rtDepth) { texSet.srv[i] = {}; texSet.type[i] = 0; continue; }
            bool srgb = i < 16 && (s.srgbRead >> i & 1);
            texSet.srv[i] = T().srvs.At(t->srv + (srgb ? 1 : 0));
            texSet.type[i] = uint8_t(t->volume ? 4 : t->cube ? 3 : 2);
            texSet.smp[i] = T().Sampler(t, t->depthTarget, anisotropy);
            if (t->depthTarget && i < 16) texSet.depthMask |= 1u << i;
        }
        texSet.key = texVersion * 0x10001ull + s.srgbRead;
    }

    // ---- render targets
    void SetRenderTarget(ShaderAPITextureHandle_t c, ShaderAPITextureHandle_t d) override { SetRenderTargetEx(0, c, d); }
    void SetRenderTargetEx(int id, ShaderAPITextureHandle_t c, ShaderAPITextureHandle_t d) override
    {
        if (id != 0) { if (c > 0) Say("shaderapi12: render target %d (multiple targets) not drawn to yet", id); return; }
        rtColor = c; rtDepth = d;
        texVersion++;          // a texture that was the target may be read now
    }
    void UpdateTargets()
    {
        Frame& f = device->frame;
        auto* l = f.List();
        Texture* ct = rtColor > 0 ? T().Get(rtColor) : nullptr;
        if (ct && ct->rtv != ~0u)
        {
            T().To(l, *ct, D3D12_RESOURCE_STATE_RENDER_TARGET);
            targets.rtv = T().rtvs.At(ct->rtv); targets.rtvFormat = ct->dx.rtv; targets.width = UINT(ct->width); targets.height = UINT(ct->height);
        }
        else if (ct)
        {
            targets.rtv = {}; targets.rtvFormat = DXGI_FORMAT_UNKNOWN; targets.width = UINT(ct->width); targets.height = UINT(ct->height);
        }
        else
        {
            f.BackTo(D3D12_RESOURCE_STATE_RENDER_TARGET);
            targets.rtv = f.Rtv(); targets.rtvFormat = DXGI_FORMAT_B8G8R8A8_UNORM; targets.width = f.width; targets.height = f.height;
        }
        Texture* dt = rtDepth > 0 ? T().Get(rtDepth) : nullptr;
        if (dt && dt->dsv != ~0u)
        {
            T().To(l, *dt, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            targets.dsv = T().dsvs.At(dt->dsv); targets.dsvFormat = dt->dx.dsv;
        }
        else if (rtDepth == SHADER_RENDERTARGET_NONE || (rtDepth > 0 && !dt)) { targets.dsv = {}; targets.dsvFormat = DXGI_FORMAT_UNKNOWN; }
        else if (targets.width == f.width && targets.height == f.height) { targets.dsv = f.Dsv(); targets.dsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT; }
        else
        {
            // the shared depth buffer, at this target's size
            uint64_t key = uint64_t(targets.width) << 32 | targets.height;
            ShaderAPITextureHandle_t h = 0;
            for (auto& p : depthBySize) if (p.first == key) h = p.second;
            if (!h) { h = T().CreateDepth(IMAGE_FORMAT_NV_DST24, int(targets.width), int(targets.height), "depth for render target", false); depthBySize.push_back({ key, h }); }
            Texture* t = T().Get(h);
            if (t && t->dsv != ~0u) { T().To(l, *t, D3D12_RESOURCE_STATE_DEPTH_WRITE); targets.dsv = T().dsvs.At(t->dsv); targets.dsvFormat = t->dx.dsv; }
            else { targets.dsv = {}; targets.dsvFormat = DXGI_FORMAT_UNKNOWN; }
        }
        targets.key = (targets.rtv.ptr * 31 + targets.dsv.ptr) ^ (uint64_t(targets.rtvFormat) << 56);
    }
    // Pixels of the current render target, read back after the GPU has drawn them.
    void ReadPixels(int x, int y, int w, int h, unsigned char* data, ImageFormat f) override
    {
        Rect_t r{ x, y, w, h };
        ReadPixels(&r, nullptr, data, f, 0);
    }
    void ReadPixels(Rect_t* src, Rect_t*, unsigned char* data, ImageFormat dstFormat, int dstStride) override
    {
        if (!device->frame.dev || !src || !data || src->width <= 0 || src->height <= 0) return;
        UpdateTargets();
        Frame& f = device->frame;
        Texture* ct = rtColor > 0 ? T().Get(rtColor) : nullptr;
        ID3D12Resource* from = ct ? ct->res.Get() : f.Back();
        if (!from || (ct && ct->dx.block > 1)) return;
        ImageFormat srcFormat = ct ? ct->format : IMAGE_FORMAT_BGRA8888;
        DxFormat dx = FormatOf(srcFormat);
        int w = (std::min)(src->width, int(targets.width) - src->x), h = (std::min)(src->height, int(targets.height) - src->y);
        if (w <= 0 || h <= 0 || src->x < 0 || src->y < 0) return;
        UINT pitch = UINT(Stream::Align(uint64_t(w) * dx.bytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
        ComPtr<ID3D12Resource> rb;
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = uint64_t(pitch) * h; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(f.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)))) return;
        auto* l = f.List();
        if (ct) T().To(l, *ct, D3D12_RESOURCE_STATE_COPY_SOURCE); else f.BackTo(D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION to{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        to.PlacedFootprint.Footprint = { ct ? ct->dx.res : DXGI_FORMAT_B8G8R8A8_UNORM, UINT(w), UINT(h), 1, pitch };
        D3D12_TEXTURE_COPY_LOCATION fromLoc{ from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        D3D12_BOX box{ UINT(src->x), UINT(src->y), 0, UINT(src->x + w), UINT(src->y + h), 1 };
        l->CopyTextureRegion(&to, 0, 0, 0, &fromLoc, &box);
        f.Flush();                       // wait for it; the list reopens with the targets set again
        device->render.upload.Begin(f.slot);
        uint8_t* p = nullptr;
        D3D12_RANGE all{ 0, SIZE_T(rd.Width) };
        if (FAILED(rb->Map(0, &all, reinterpret_cast<void**>(&p)))) return;
        std::vector<uint8_t> packed(size_t(w) * dx.bytes * size_t(h));
        for (int row = 0; row < h; row++) memcpy(packed.data() + size_t(row) * w * dx.bytes, p + size_t(row) * pitch, size_t(w) * dx.bytes);
        rb->Unmap(0, nullptr);
        if (dstFormat == srcFormat && (!dstStride || dstStride == w * dx.bytes)) { memcpy(data, packed.data(), packed.size()); return; }
        if (IShaderUtil* u = Util()) { u->ConvertImageFormat(packed.data(), srcFormat, data, dstFormat, w, h, 0, dstStride); return; }
        if (srcFormat == IMAGE_FORMAT_BGRA8888 && (dstFormat == IMAGE_FORMAT_RGBA8888 || dstFormat == IMAGE_FORMAT_RGB888))   // no converter (offline tests)
        {
            int bpp = dstFormat == IMAGE_FORMAT_RGB888 ? 3 : 4, stride = dstStride ? dstStride : w * bpp;
            for (int row = 0; row < h; row++)
                for (int i = 0; i < w; i++)
                {
                    const uint8_t* s4 = packed.data() + (size_t(row) * w + i) * 4;
                    uint8_t* d = data + size_t(row) * stride + size_t(i) * bpp;
                    d[0] = s4[2]; d[1] = s4[1]; d[2] = s4[0]; if (bpp == 4) d[3] = s4[3];
                }
        }
    }

    void CopyRenderTargetToTexture(ShaderAPITextureHandle_t h) override { CopyRenderTargetToTextureEx(h, 0, nullptr, nullptr); }
    void CopyRenderTargetToTextureEx(ShaderAPITextureHandle_t h, int id, Rect_t* src, Rect_t* dst) override
    {
        Texture* t = T().Get(h);
        if (!t || !t->res || id != 0 || !device->frame.dev) return;
        UpdateTargets();
        Frame& f = device->frame;
        auto* l = f.List();
        Texture* ct = rtColor > 0 ? T().Get(rtColor) : nullptr;
        ID3D12Resource* from = ct ? ct->res.Get() : f.Back();
        DXGI_FORMAT fromFormat = ct ? ct->dx.srv : DXGI_FORMAT_B8G8R8A8_UNORM;
        UINT fw = targets.width, fh = targets.height;
        RECT sr = src ? RECT{ src->x, src->y, src->x + src->width, src->y + src->height } : RECT{ 0, 0, LONG(fw), LONG(fh) };
        RECT dr = dst ? RECT{ dst->x, dst->y, dst->x + dst->width, dst->y + dst->height } : RECT{ 0, 0, t->width, t->height };
        if (!from || t->rtv == ~0u) { Say("shaderapi12: copy to texture %s: it is not a render target", t->name.c_str()); return; }
        if (ct) T().To(l, *ct, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE); else f.BackTo(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        T().To(l, *t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        device->render.Blit(from, fromFormat, fw, fh, sr, T().rtvs.At(t->rtv), t->dx.rtv, dr, true);
        texVersion++;
        UpdateTargets();       // the target goes back to being drawn to
    }
    void CopyTextureToRenderTargetEx(int id, ShaderAPITextureHandle_t h, Rect_t* src, Rect_t* dst) override
    {
        Texture* t = T().Get(h);
        if (!t || !t->res || id != 0 || !device->frame.dev || t->srv == ~0u) return;
        UpdateTargets();
        if (!targets.rtv.ptr) return;
        RECT sr = src ? RECT{ src->x, src->y, src->x + src->width, src->y + src->height } : RECT{ 0, 0, t->width, t->height };
        RECT dr = dst ? RECT{ dst->x, dst->y, dst->x + dst->width, dst->y + dst->height } : RECT{ 0, 0, LONG(targets.width), LONG(targets.height) };
        T().To(device->frame.List(), *t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        device->render.Blit(t->res.Get(), t->dx.srv, UINT(t->width), UINT(t->height), sr, targets.rtv, targets.rtvFormat, dr, true);
        texVersion++;
    }

    // ---- matrices
    void MatrixMode(MaterialMatrixMode_t m) override { xf.mode = int(m) >= 0 && int(m) < Transforms::Modes ? int(m) : Transforms::Model; }
    void PushMatrix() override { xf.Push(); }
    void PopMatrix() override { xf.Pop(); }
    void LoadMatrix(float* m) override { xf.Load(m); }
    void MultMatrix(float* m) override { M4 a; memcpy(a.F(), m, 64); xf.Mult(a); }
    void MultMatrixLocal(float* m) override { M4 a; memcpy(a.F(), m, 64); xf.MultLocal(a); }
    void LoadIdentity() override { xf.LoadIdentity(); }
    void LoadCameraToWorld() override { xf.LoadCameraToWorld(); }
    void GetMatrix(MaterialMatrixMode_t m, float* dst) override { memcpy(dst, xf.Top(int(m) < Transforms::Modes ? int(m) : Transforms::Model).F(), 64); }
    void Ortho(double a, double b, double c, double d, double zn, double zf) override
    {
        xf.MultLocal(OrthoOffCenterRH(float(a), float(c), float(b), float(d), float(zn), float(zf)));
    }
    void PerspectiveX(double fovx, double aspect, double zn, double zf) override
    {
        float w = float(2 * zn * tan(fovx * M_PI / 360.0)), h = w / float(aspect);
        xf.MultLocal(PerspectiveRH(w, h, float(zn), float(zf)));
    }
    void PerspectiveOffCenterX(double fovx, double aspect, double zn, double zf, double bottom, double top, double left, double right) override
    {
        float w = float(2 * zn * tan(fovx * M_PI / 360.0)), h = w / float(aspect);
        float l = float(-(w / 2.0f) * (1.0f - left) + left * (w / 2.0f));
        float r = float(-(w / 2.0f) * (1.0f - right) + right * (w / 2.0f));
        float b = float(-(h / 2.0f) * (1.0f - bottom) + bottom * (h / 2.0f));
        float t = float(-(h / 2.0f) * (1.0f - top) + top * (h / 2.0f));
        xf.MultLocal(PerspectiveOffCenterRH(l, r, b, t, float(zn), float(zf)));
    }
    void Rotate(float angle, float x, float y, float z) override { xf.MultLocal(RotationAxis(x, y, z, float(M_PI) * angle / 180.0f)); }
    void Translate(float x, float y, float z) override { xf.MultLocal(Translation(x, y, z)); }
    void Scale(float x, float y, float z) override { xf.MultLocal(Scaling(x, y, z)); }
    void ScaleXY(float x, float y) override { xf.MultLocal(Scaling(x, y, 1)); }
    void LoadBoneMatrix(int i, const float* m) override
    {
        if (i < 0 || i >= 53) return;
        memcpy(xf.boneMatrices[i], m, 48);
        if (i > xf.maxBoneLoaded) xf.maxBoneLoaded = i;
        if (i == 0)
        {
            xf.mode = Transforms::Model;
            M4 t = M4::Identity();   // the transpose of the 3x4 (row vectors)
            for (int r = 0; r < 3; r++) for (int c = 0; c < 4; c++) t.m[c][r] = m[r * 4 + c];
            xf.Load(t.F());
        }
    }
    void SetNumBoneWeights(int n) override { xf.bones = n; }
    int GetCurrentNumBones() const override { return xf.bones; }
    void SetSkinningMatrices() override { xf.CommitBones(consts); }
    void GetWorldSpaceCameraPosition(float* p) const override { memcpy(p, xf.camera, 12); }
    void SetFastClipPlane(const float* p) override
    {
        float q[4] = { p[0], p[1], p[2], -p[3] };
        if (memcmp(q, xf.fastClipPlane, 16)) { memcpy(xf.fastClipPlane, q, 16); xf.fastClipDirty = true; xf.changed[Transforms::Projection] = true; }
    }
    void EnableFastClip(bool b) override
    {
        if (xf.fastClip != b) { xf.fastClip = b; xf.fastClipDirty = true; xf.changed[Transforms::Projection] = true; }
    }

    // ---- constants
    void SetVertexShaderConstant(int r, const float* v, int n, bool) override { consts.SetVs(r, v, n); }
    void SetPixelShaderConstant(int r, const float* v, int n, bool) override { consts.SetPs(r, v, n); }
    void SetBooleanVertexShaderConstant(int r, const BOOL* v, int n, bool) override { Constants::SetBools(consts.vsBool, r, v, n, consts.vsDirty); }
    void SetBooleanPixelShaderConstant(int r, const BOOL* v, int n, bool) override { Constants::SetBools(consts.psBool, r, v, n, consts.psDirty); }
    void SetIntegerVertexShaderConstant(int r, const int* v, int n, bool) override { Constants::SetInts(consts.vsInt, r, v, n, consts.vsDirty); }
    void SetIntegerPixelShaderConstant(int r, const int* v, int n, bool) override { Constants::SetInts(consts.psInt, r, v, n, consts.psDirty); }

    // ---- viewport, scissor, culling
    void SetViewports(int n, const ShaderViewport_t* v) override { if (n > 0 && v) { viewport = v[0]; viewportSet = true; } }
    int GetViewports(ShaderViewport_t* v, int n) const override
    {
        if (n <= 0 || !v) return 1;
        if (viewportSet) v[0] = viewport;
        else v[0].Init(0, 0, int(device->frame.width), int(device->frame.height));
        return 1;
    }
    void SetScissorRect(const int l, const int t, const int r, const int b, const bool on) override { scissor = { l, t, r, b }; scissorOn = on; }
    void CullMode(MaterialCullMode_t m) override { cullMode = m; }

    // ---- fog
    void FogStart(float v) override { fogStart = v; xf.changed[Transforms::View] = true; }
    void FogEnd(float v) override { fogEnd = v; xf.changed[Transforms::View] = true; }
    void SetFogZ(float v) override { fogZ = v; xf.changed[Transforms::View] = true; }
    void FogMaxDensity(float v) override { fogMax = v; xf.changed[Transforms::View] = true; }
    float GetFogMaxDensity() const override { return fogMax; }
    void GetFogDistances(float* s, float* e, float* z) override { if (s) *s = fogStart; if (e) *e = fogEnd; if (z) *z = fogZ; }
    void SceneFogColor3ub(unsigned char r, unsigned char g, unsigned char b) override { fogColor[0] = r; fogColor[1] = g; fogColor[2] = b; }
    void GetSceneFogColor(unsigned char* rgb) override { memcpy(rgb, fogColor, 3); }
    void SceneFogMode(MaterialFogMode_t m) override { sceneFog = m; }
    MaterialFogMode_t GetSceneFogMode() override { return sceneFog; }
    MaterialFogMode_t GetCurrentFogType() const override { return sceneFog; }
    int GetPixelFogCombo() override { return sceneFog != MATERIAL_FOG_NONE ? int(sceneFog) - 1 : int(MATERIAL_FOG_NONE); }
    void SetPixelShaderFogParams(int reg) override
    {
        float p[4];
        if (sceneFog != MATERIAL_FOG_NONE && s_snapshots.Get(pass).fog != SHADER_FOGMODE_DISABLED)
        {
            float oo = fogEnd != fogStart ? 1.0f / (fogEnd - fogStart) : 1.0f;
            p[0] = fogStart * oo; p[1] = fogZ; p[2] = (std::min)((std::max)(fogMax, 0.0f), 1.0f); p[3] = oo;
            if (sceneFog == MATERIAL_FOG_LINEAR_BELOW_FOG_Z) { p[0] = 0; p[2] = 1; }
        }
        else { p[0] = 0; p[1] = fogZ; p[2] = 1; p[3] = 0; }
        consts.SetPs(reg, p, 1);
    }
    void FogParams(float* p) const      // UpdateVertexShaderFogParams
    {
        float oo = fogEnd != fogStart ? 1.0f / (fogEnd - fogStart) : 1.0f;
        p[0] = oo * fogEnd; p[1] = 1; p[2] = 1 - (std::min)((std::max)(fogMax, 0.0f), 1.0f); p[3] = oo;
    }

    void SetVertexShaderIndex(int i) override { vsIndex = i; }
    void SetPixelShaderIndex(int i) override { psIndex = i; }

    // clears
    void ClearColor3ub(unsigned char r, unsigned char g, unsigned char b) override { ClearColor4ub(r, g, b, 255); }
    void ClearColor4ub(unsigned char r, unsigned char g, unsigned char b, unsigned char a) override
    {
        clear[0] = r / 255.0f; clear[1] = g / 255.0f; clear[2] = b / 255.0f; clear[3] = a / 255.0f;
    }
    void ClearBuffers(bool color, bool depth, bool stencil, int, int) override
    {
        if (!device->frame.dev) return;
        UpdateTargets();
        auto* l = device->frame.List();
        D3D12_RECT rc{ 0, 0, LONG(targets.width), LONG(targets.height) };
        if (viewportSet && viewport.m_nWidth > 0)
            rc = { LONG(viewport.m_nTopLeftX), LONG(viewport.m_nTopLeftY), LONG(viewport.m_nTopLeftX + viewport.m_nWidth), LONG(viewport.m_nTopLeftY + viewport.m_nHeight) };
        rc.right = (std::min)(rc.right, LONG(targets.width)); rc.bottom = (std::min)(rc.bottom, LONG(targets.height));
        if (rc.right <= rc.left || rc.bottom <= rc.top) return;
        if (color && targets.rtv.ptr) l->ClearRenderTargetView(targets.rtv, clear, 1, &rc);
        D3D12_CLEAR_FLAGS f = D3D12_CLEAR_FLAGS(0);
        if (depth) f |= D3D12_CLEAR_FLAG_DEPTH;
        if (stencil) f |= D3D12_CLEAR_FLAG_STENCIL;
        if (f && targets.dsv.ptr) l->ClearDepthStencilView(targets.dsv, f, 1.0f, 0, 1, &rc);
    }

    // snapshots (shadow state)
    StateSnapshot_t TakeSnapshot() override
    {
        int id = s_snapshots.Take(shadow->s);
        if (id < 0) Say("shaderapi12: snapshot table full");
        return StateSnapshot_t(id < 0 ? 0 : id);
    }
    void ClearSnapshots() override { s_snapshots.Clear(); }
    bool IsTranslucent(StateSnapshot_t id) const override { return s_snapshots.Get(id).blend != 0; }
    bool IsAlphaTested(StateSnapshot_t id) const override { return s_snapshots.Get(id).alphaTest != 0; }
    bool UsesVertexAndPixelShaders(StateSnapshot_t id) const override { return s_snapshots.Get(id).UsesShaders(); }
    bool IsDepthWriteEnabled(StateSnapshot_t id) const override { return s_snapshots.Get(id).zWrite != 0; }
    VertexFormat_t ComputeVertexFormat(int n, StateSnapshot_t* ids) const override { return AggregateVertexFormat(s_snapshots, n, ids); }
    VertexFormat_t ComputeVertexUsage(int n, StateSnapshot_t* ids) const override { return AggregateVertexFormat(s_snapshots, n, ids); }
    MorphFormat_t ComputeMorphFormat(int n, StateSnapshot_t* ids) const override
    {
        MorphFormat_t f = 0;
        for (int i = 0; i < n; i++) f |= VertexFlags(s_snapshots.Get(ids[i]).morphUsage);
        return f;
    }
};

class DebugTextures final : public Stub_IDebugTextureInfo<>
{
};

static HwConfig s_hw;
static DeviceMgr s_mgr;
static Device s_dev;
static ShaderApi s_api;
static Shadow s_shadow;
static struct Wire { Wire() { s_shadow.table = &s_snapshots; s_api.shadow = &s_shadow; s_api.device = &s_dev; s_shadow.SetDefaultState(); } } s_wire;
static DebugTextures s_dbg;

IShaderUtil* Util()
{
    static IShaderUtil* u = nullptr;
    if (!u && s_mgr.appFactory) u = static_cast<IShaderUtil*>(s_mgr.appFactory(SHADER_UTIL_INTERFACE_VERSION, nullptr));
    return u;
}
void ApiDrawMesh(const DrawCall& d) { s_api.DrawMesh(d); }
void UploadToBuffer(GpuBuffer& dst, uint64_t offset, const void* src, uint64_t bytes) { s_dev.render.Copy(dst, offset, src, bytes); }
Alloc UploadTemp(const void* src, uint64_t bytes, uint64_t align) { return s_dev.render.Temp(src, bytes, align); }

CreateInterfaceFn DeviceMgr::SetMode(void* hwnd, int n, const ShaderDeviceInfo_t& mode)
{
    if (n < 0 || n >= int(adapters.size())) return nullptr;
    SetAdapter(n, 0);
    if (!s_dev.Create(static_cast<HWND>(hwnd), n, adapters[n], mode)) return nullptr;
    for (auto f : modeCallbacks) f();
    return [](const char* name, int* rc) -> void* { return Sa12CreateInterfaceImpl(name, rc); };
}

}  // namespace sa12

// CPixelWriter::SetPixelMemory (inline, pixelwriter.h) reports unknown formats through tier0's
// Msg; the module does not import tier0, so that one import is served here, into the log.
static void LocalMsg(const char* fmt, ...)
{
    char b[512];
    va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    sa12::Say("shaderapi12: %s", b);
}
extern "C" void (*__imp_Msg)(const char*, ...) = LocalMsg;

// ---------------------------------------------------------------- the module's entry points

extern "C" void* Sa12CreateInterfaceImpl(const char* name, int* rc)
{
    using namespace sa12;
    g_mgr = &s_mgr; g_hw = &s_hw;
    void* p = nullptr;
    if (!_stricmp(name, SHADER_DEVICE_MGR_INTERFACE_VERSION)) p = static_cast<IShaderDeviceMgr*>(&s_mgr);
    else if (!_stricmp(name, MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION)) p = static_cast<IMaterialSystemHardwareConfig*>(&s_hw);
    else if (!_stricmp(name, SHADERAPI_INTERFACE_VERSION)) p = static_cast<IShaderAPI*>(&s_api);
    else if (!_stricmp(name, SHADER_DEVICE_INTERFACE_VERSION)) p = static_cast<IShaderDevice*>(&s_dev);
    else if (!_stricmp(name, SHADERSHADOW_INTERFACE_VERSION)) p = static_cast<IShaderShadow*>(&s_shadow);
    else if (!_stricmp(name, DEBUG_TEXTURE_INFO_VERSION)) p = static_cast<IDebugTextureInfo*>(&s_dbg);
    if (rc) *rc = p ? IFACE_OK : IFACE_FAILED;
    static std::atomic<bool> logged[6];
    int which = p == static_cast<void*>(static_cast<IShaderDeviceMgr*>(&s_mgr)) ? 0 : p == static_cast<void*>(static_cast<IMaterialSystemHardwareConfig*>(&s_hw)) ? 1
              : p == static_cast<void*>(static_cast<IShaderAPI*>(&s_api)) ? 2 : p == static_cast<void*>(static_cast<IShaderDevice*>(&s_dev)) ? 3
              : p == static_cast<void*>(static_cast<IShaderShadow*>(&s_shadow)) ? 4 : 5;
    if (p && !logged[which].exchange(true)) Say("shaderapi12: %s served", name);
    return p;
}

extern "C" void* Sa12CreateInterface(const char* name, int* rc) { return Sa12CreateInterfaceImpl(name, rc); }

extern "C" bool Sa12Probe(char* why, size_t n)
{
    using namespace sa12;
    if (const char* w = g_apis.Load()) { snprintf(why, n, "D3D12 shader API not used: %s", w); return false; }
    ComPtr<IDXGIFactory6> f;
    if (FAILED(g_apis.createFactory2(0, IID_PPV_ARGS(&f)))) { snprintf(why, n, "D3D12 shader API not used: no DXGI 1.6 factory"); return false; }
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)) != DXGI_ERROR_NOT_FOUND; i++, a.Reset())
    {
        DXGI_ADAPTER_DESC1 d; a->GetDesc1(&d);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (SUCCEEDED(g_apis.createDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr)))
        {
            snprintf(why, n, "D3D12 shader API serves this session (%ls)", d.Description);
            return true;
        }
    }
    snprintf(why, n, "D3D12 shader API not used: no adapter makes a D3D12 device");
    return false;
}

extern "C" void Sa12SetLog(void (*log)(const char*), CreateInterfaceFn stock)
{
    sa12::g_log = log;
    sa12::g_stockFactory = stock;
}

// Validation messages of severity error or worse (with SA12_DEBUG=1), for the tests.
extern "C" int Sa12DebugErrors(char* first, size_t n)
{
    using namespace sa12;
    if (n) *first = 0;
    ComPtr<ID3D12InfoQueue> q;
    if (!s_dev.frame.dev || FAILED(s_dev.frame.dev.As(&q))) return -1;
    int errors = 0;
    for (UINT64 i = 0, c = q->GetNumStoredMessages(); i < c; i++)
    {
        SIZE_T len = 0; q->GetMessage(i, nullptr, &len);
        std::vector<char> b(len);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(b.data());
        if (FAILED(q->GetMessage(i, m, &len))) continue;
        if (m->Severity > D3D12_MESSAGE_SEVERITY_ERROR) continue;
        if (!errors++ && n) snprintf(first, n, "%s", m->pDescription);
    }
    return errors;
}

// Where the game's shaders are (offline tests run outside the game folder).
extern "C" void Sa12SetGameRoot(const wchar_t* root) { sa12::g_gameRoot = root ? root : L""; }

// Draw counters, for the log and the tests.
extern "C" void Sa12DrawStats(uint64_t* draws, uint64_t* pipelines, uint64_t* skipped, const char** lastError)
{
    auto& r = sa12::s_dev.render;
    *draws = r.draws; *pipelines = r.psoMade; *skipped = r.skipped; *lastError = r.lastError.c_str();
}

// The stub counters, for the log and the self-test.
extern "C" uint64_t Sa12StubCalls() { return sa12::g_stubCalls.load(); }

// For the offline test: reads the installed dxsupport.cfg with the shader API's own reader.
extern "C" int Sa12TestDxSupport(const wchar_t* exeDir, int* groups, int* dx95, int* vendorGroups)
{
    auto cfg = sa12::LoadDxSupport(exeDir);
    if (!cfg) return 0;
    *groups = int(cfg->sub.size()); *dx95 = 0; *vendorGroups = 0;
    for (auto& g : cfg->sub)
    {
        if (g.Int("name", 0) == 95) *dx95 = int(g.sub.size());
        if (g.Hex("VendorID") >= 0 && g.Hex("MinDeviceID") >= 0) (*vendorGroups)++;
    }
    return 1;
}
