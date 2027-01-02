// Offline test of the native D3D12 shader API (sa12): the export switch on the installed
// shaderapidx9.dll, the factory, the device manager on this machine's adapters, the
// dxsupport.cfg reader, and device plus swap chain creation on a hidden window.
//   sa12test [path to GMod's bin\win64]
#include <windows.h>
#include <dxgiformat.h>
#include <algorithm>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "shaderapi/ishaderapi.h"
#include "shaderapi/IShaderDevice.h"
#include "shaderapi/ishadershadow.h"
#include "shaderapi/ishaderutil.h"
#include "materialsystem/materialsystem_config.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/idebugtextureinfo.h"
#include "IHardwareConfigInternal.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imesh.h"
#include "depth.h"
#include "mathlib/lightdesc.h"
#include "shaderapi/commandbuffer.h"
#include "pixelwriter.h"
#include <cstdlib>
#include "sa12_hook.h"
#include "shaders.h"
#include "normalization_cube.h"

extern "C" int Sa12DebugErrors(char* first, size_t n);
extern "C" void Sa12SetGameRoot(const wchar_t* root);
extern "C" void Sa12SetMeshBaseVertex(IMesh* mesh, int baseVertex);
extern "C" int Sa12Audit(void (*report)(const char*));
extern "C" sa12::ShaderManager* Sa12Shaders();
extern "C" void Sa12DrawStats(uint64_t* draws, uint64_t* pipelines, uint64_t* skipped, const char** lastError);
extern "C" void Sa12DrawSplit(uint64_t out[7]);
extern "C" void Sa12SetSwitches(bool constantReuse, bool depthOnlyDraws, bool textureHeaps);
extern "C" void Sa12TextureHeaps(uint64_t out[7]);
extern "C" void Sa12RetireFences(uint64_t* newest, uint64_t* pending);
extern "C" int Sa12LoopCount(int reg);
extern "C" void Sa12PolygonOffset(StateSnapshot_t snapshot, int depthFormat, int* bias, float* slope);
extern "C" double Sa12Submits(uint64_t out[5]);
extern "C" void Sa12LoseDevice();
extern "C" void Sa12ConstantCheck(bool on, uint64_t* checked, uint64_t* bad, uint64_t* uploads, uint64_t* reused);
extern "C" uint64_t Sa12ConstantBytes();

// A stand-in material: GMod's IMaterialInternal vtable is 101 entries; DrawMesh (slot 72) runs
// one pass of the snapshot the test made, as a shader's DrawElements would.
static IShaderAPI* g_testApi = nullptr;
static StateSnapshot_t g_testSnap = 0;
static VertexFormat_t g_testFormat = 0;
static void* __fastcall FakeZero(void*) { return nullptr; }
static VertexFormat_t __fastcall FakeFormat(void*) { return g_testFormat; }
static bool g_materialConsts = false;   // the fake material sets constants as a material's dynamic state does
static void __fastcall FakeDrawMesh(void*, VertexCompressionType_t)
{
    g_testApi->BeginPass(g_testSnap);
    if (g_materialConsts)
    {
        static const float ps[6][4] = { { 1, 1, 1, 1 }, { 1, 1, 1, 1 }, { 1, 1, 1, 1 }, { 1, 1, 1, 1 }, { 1, 1, 1, 1 }, { 1, 1, 1, 1 } };
        static const float vs[2][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 } };
        g_testApi->SetPixelShaderConstant(0, ps[0], 6);
        g_testApi->SetVertexShaderConstant(48, vs[0], 2);
    }
    g_testApi->SetVertexShaderIndex(0);
    g_testApi->SetPixelShaderIndex(0);
    g_testApi->RenderPass(0, 1);
}
struct FakeMaterial { void** vt; };

extern "C" int Sa12TestDxSupport(const wchar_t* exeDir, int* groups, int* dx95, int* vendorGroups);

static int g_fail = 0;

// The vtable slot a virtual method occupies, from MSVC's vcall thunk for its member pointer:
// mov rax,[rcx]; jmp qword ptr [rax+disp] (disp8 or disp32). -1 if the thunk has another shape.
template <class F> static int Slot(F f)
{
    void* p; memcpy(&p, &f, sizeof p);
    auto b = static_cast<const unsigned char*>(p);
    for (int hop = 0; hop < 2 && b[0] == 0xE9; hop++) { int32_t r; memcpy(&r, b + 1, 4); b += 5 + r; }   // incremental-link jumps
    if (b[0] != 0x48 || b[1] != 0x8B || b[2] != 0x01 || b[3] != 0xFF) return -1;
    if (b[4] == 0x20) return 0;
    if (b[4] == 0x60) return b[5] / 8;
    if (b[4] == 0xA0) { int32_t d; memcpy(&d, b + 5, 4); return d / 8; }
    return -1;
}
static int g_badLog = 0;
static std::string g_standardTextureLog;    // the shader API's reports of the standard textures it bound
// CMeshBuilder::End references materialsystem's index generators; the test never generates indices
void GenerateSequentialIndexBuffer(unsigned short*, int, int) {}
void GenerateQuadIndexBuffer(unsigned short*, int, int) {}
void GeneratePolygonIndexBuffer(unsigned short*, int, int) {}
void GenerateLineStripIndexBuffer(unsigned short*, int, int) {}
void GenerateLineLoopIndexBuffer(unsigned short*, int, int) {}
static void Check(bool ok, const char* what, const char* detail = "")
{
    printf("  %s  %s%s%s\n", ok ? "PASS" : "FAIL", what, *detail ? ": " : "", detail);
    if (!ok) g_fail++;
}

#include "warmtest.inc"
#include "heaptest.inc"
#include "meshheaptest.inc"
#include "uploadblockstest.inc"
#include "qualitytest.inc"
#include "scenefxtest.inc"
#include "hdrtest.inc"
#include "aatest.inc"
#include "aastarttest.inc"
#include "readtest.inc"
#include "renderscaletest.inc"
#include "reversedztest.inc"
#include "framegentest.inc"
#include "passstatetest.inc"
#include "gpupasstest.inc"

int main(int argc, char** argv)
{
    if (argc > 1 && !strcmp(argv[1], "warm")) return WarmSession(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "exit")) return aastarttest::ExitSession(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "lostframegen")) return framegentest::LostSession();
    std::string bin = argc > 1 ? argv[1] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
    setvbuf(stdout, nullptr, _IONBF, 0);      // a crash must not lose the lines before it
    printf("sa12test: native D3D12 shader API\n");
    passstate::PassStateTests();
    gpupasstest::ClassificationTests();

    // 1. the export switch, on the installed module mapped without running it
    {
        printf("export switch (%s\\shaderapidx9.dll)\n", bin.c_str());
        sa12::Sa12SetLog([](const char* l)
        {
            printf("    log: %s\n", l);
            if (strstr(l, "unknown command") || strstr(l, "not implemented")) g_badLog++;
            if (strstr(l, "standard texture")) g_standardTextureLog.append(l).append("\n");
        }, nullptr);
        HMODULE m = LoadLibraryExA((bin + "\\shaderapidx9.dll").c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
        Check(m != nullptr, "shaderapidx9.dll mapped");
        if (m)
        {
            void* stock = reinterpret_cast<void*>(GetProcAddress(m, "CreateInterface"));
            const char* why = sa12::PatchExport(m);
            Check(!why, "CreateInterface export pointed at the switch", why ? why : "");
            void* now = reinterpret_cast<void*>(GetProcAddress(m, "CreateInterface"));
            Check(now && now != stock, "GetProcAddress returns the switch's stub");
            Check(reinterpret_cast<void*>(sa12::g_stock) == stock, "the stock factory is kept");
            sa12::Disarm();
            Check(reinterpret_cast<void*>(GetProcAddress(m, "CreateInterface")) == stock, "Disarm puts the export back");
            // the stub forwards: ask it (through the switch) for our manager
            sa12::PatchExport(m);
            auto f = reinterpret_cast<sa12::CreateInterfaceFn>(GetProcAddress(m, "CreateInterface"));
            int rc = -1;
            void* mgr = f(SHADER_DEVICE_MGR_INTERFACE_VERSION, &rc);
            printf("    switch decided: %s\n", sa12::g_mode == 1 ? "D3D12 shader API" : "stock");
            Check(sa12::g_mode == 1, "this machine gets the D3D12 shader API");
            Check(mgr == sa12::Sa12CreateInterface(SHADER_DEVICE_MGR_INTERFACE_VERSION, nullptr) && rc == 0, "the switch serves our device manager");
            sa12::Disarm();
            // a redirected drop-in carries a build list (redirectfake-ours.dll stands in for it): the switch leaves it alone
            char exe[MAX_PATH];
            std::string obj(exe, GetModuleFileNameA(nullptr, exe, MAX_PATH));
            obj.resize(obj.rfind('\\'));
            HMODULE ours = LoadLibraryExA((obj + "\\redirectfake-ours.dll").c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
            Check(ours && sa12::IsDropIn(ours) && !sa12::IsDropIn(m), "a module with G64TestedBuilds is the drop-in, the game's file is not");
            if (ours) FreeLibrary(ours);
        }
    }

    // 2. the interfaces have GMod's slot layout (sa12/gmod-vtables.md, read from its binaries)
    printf("vtable layout (GMod x64)\n");
    struct { const char* what; int got, want; } slots[] = {
        { "IShaderAPI::SetDepthFeatheringPixelShaderConstant", Slot(&IShaderAPI::SetDepthFeatheringPixelShaderConstant), 98 },
        { "IShaderAPI::SetSamplerBorderAddressing (GMod only)", Slot(&IShaderAPI::SetSamplerBorderAddressing), 99 },
        { "IShaderAPI::ClearBuffers", Slot(&IShaderAPI::ClearBuffers), 100 },
        { "IShaderAPI::SupportsFetch4", Slot(&IShaderAPI::SupportsFetch4), 226 },
        { "IShaderAPI::SupportsNormalMapCompression", Slot(&IShaderAPI::SupportsNormalMapCompression), 246 },
        { "IShaderAPI::ClearBuffersObeyStencilEx", Slot(&IShaderAPI::ClearBuffersObeyStencilEx), 253 },
        { "IShaderAPI::OverrideTextureFilter (GMod only)", Slot(&IShaderAPI::OverrideTextureFilter), 254 },
        { "IShaderAPI::GetFogMaxDensity (GMod only, last)", Slot(&IShaderAPI::GetFogMaxDensity), 257 },
        { "IShaderDevice::HandleThreadEvent (last)", Slot(&IShaderDevice::HandleThreadEvent), 32 },
        { "IShaderDeviceMgr::RemoveModeChangeCallback (last)", Slot(&IShaderDeviceMgr::RemoveModeChangeCallback), 14 },
        { "IShaderShadow::BlendOpSeparateAlpha (last)", Slot(&IShaderShadow::BlendOpSeparateAlpha), 51 },
        { "hardware config SupportsNormalMapCompression", Slot(&IMaterialSystemHardwareConfig::SupportsNormalMapCompression), 7 },
        { "hardware config SupportsFetch4", Slot(&IMaterialSystemHardwareConfig::SupportsFetch4), 72 },
        { "hardware config GetHWSpecificShaderDLLName (last)", Slot(&IHardwareConfigInternal::GetHWSpecificShaderDLLName), 73 },
    };
    for (auto& sl : slots)
    {
        char d[40]; snprintf(d, sizeof d, "slot %d, GMod %d", sl.got, sl.want);
        Check(sl.got == sl.want, sl.what, d);
    }

    // 3. the factory
    printf("factory\n");
    const char* names[] = { SHADER_DEVICE_MGR_INTERFACE_VERSION, MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION, SHADERAPI_INTERFACE_VERSION,
                            SHADER_DEVICE_INTERFACE_VERSION, SHADERSHADOW_INTERFACE_VERSION, DEBUG_TEXTURE_INFO_VERSION };
    for (auto* n : names)
    {
        int rc = -1;
        void* p = sa12::Sa12CreateInterface(n, &rc);
        Check(p && rc == 0, n);
    }
    {
        int rc = 0;
        Check(!sa12::Sa12CreateInterface("VEngineClient015", &rc) && rc == 1, "other names are refused (left to the stock factory)");
    }

    // 3b. shadow state and snapshots
    printf("snapshots\n");
    {
        auto* sh = static_cast<IShaderShadow*>(sa12::Sa12CreateInterface(SHADERSHADOW_INTERFACE_VERSION, nullptr));
        auto* api = static_cast<IShaderAPI*>(sa12::Sa12CreateInterface(SHADERAPI_INTERFACE_VERSION, nullptr));
        sh->SetDefaultState();
        int dims[2] = { 2, 3 };
        sh->VertexShaderVertexFormat(VERTEX_POSITION | VERTEX_NORMAL, 2, dims, 0);
        sh->SetVertexShader("vertexlit_and_unlit_generic_vs20", 3);
        sh->SetPixelShader("vertexlit_and_unlit_generic_ps20b", 5);
        StateSnapshot_t opaque = api->TakeSnapshot();
        sh->EnableBlending(true);
        sh->BlendFunc(SHADER_BLEND_SRC_ALPHA, SHADER_BLEND_ONE_MINUS_SRC_ALPHA);
        sh->EnableDepthWrites(false);
        StateSnapshot_t trans = api->TakeSnapshot();
        sh->SetDefaultState();
        int dims2[1] = { 4 };
        sh->VertexShaderVertexFormat(VERTEX_POSITION | VERTEX_COLOR, 1, dims2, 2);
        sh->SetVertexShader("vertexlit_and_unlit_generic_vs20", 3);
        sh->SetPixelShader("vertexlit_and_unlit_generic_ps20b", 5);
        sh->EnableBlending(true);
        sh->BlendFunc(SHADER_BLEND_SRC_ALPHA, SHADER_BLEND_ONE_MINUS_SRC_ALPHA);
        StateSnapshot_t trans2 = api->TakeSnapshot();
        sh->SetDefaultState();
        sh->VertexShaderVertexFormat(VERTEX_POSITION | VERTEX_NORMAL, 2, dims, 0);
        sh->SetVertexShader("vertexlit_and_unlit_generic_vs20", 3);
        sh->SetPixelShader("vertexlit_and_unlit_generic_ps20b", 5);
        Check(api->TakeSnapshot() == opaque, "same state gives the same snapshot");
        Check(trans != opaque && trans2 != trans, "different state gives a new snapshot");
        Check(!api->IsTranslucent(opaque) && api->IsTranslucent(trans), "IsTranslucent");
        Check(api->IsDepthWriteEnabled(opaque) && !api->IsDepthWriteEnabled(trans), "IsDepthWriteEnabled");
        Check(api->UsesVertexAndPixelShaders(opaque), "UsesVertexAndPixelShaders");
        StateSnapshot_t both[2] = { opaque, trans2 };
        VertexFormat_t f = api->ComputeVertexFormat(2, both);
        char d[120]; snprintf(d, sizeof d, "flags %x, tc0 %d tc1 %d, user %d", VertexFlags(f), TexCoordSize(0, f), TexCoordSize(1, f), UserDataSize(f));
        Check((VertexFlags(f) & (VERTEX_POSITION | VERTEX_NORMAL | VERTEX_COLOR)) == (VERTEX_POSITION | VERTEX_NORMAL | VERTEX_COLOR) && TexCoordSize(0, f) == 4 && TexCoordSize(1, f) == 3 && UserDataSize(f) == 2,
              "ComputeVertexFormat aggregates two passes", d);
        api->ClearSnapshots();
    }

    // 3c. depth bias: Direct3D 9 gave it in depth units, Direct3D 12 takes steps of the depth format
    printf("polygon offset\n");
    {
        auto* sh = static_cast<IShaderShadow*>(sa12::Sa12CreateInterface(SHADERSHADOW_INTERFACE_VERSION, nullptr));
        auto* api = static_cast<IShaderAPI*>(sa12::Sa12CreateInterface(SHADERAPI_INTERFACE_VERSION, nullptr));
        sh->SetDefaultState();
        StateSnapshot_t plain = api->TakeSnapshot();
        sh->EnablePolyOffset(SHADER_POLYOFFSET_DECAL);
        StateSnapshot_t decal = api->TakeSnapshot();
        sh->EnablePolyOffset(SHADER_POLYOFFSET_SHADOW_BIAS);
        StateSnapshot_t shadow = api->TakeSnapshot();
        int bias; float slope;
        Sa12PolygonOffset(plain, DXGI_FORMAT_D24_UNORM_S8_UINT, &bias, &slope);
        Check(bias == 0 && slope == 0, "no polygon offset: no bias");
        Sa12PolygonOffset(decal, DXGI_FORMAT_D24_UNORM_S8_UINT, &bias, &slope);
        Check(bias == -64 && slope == -2.0f, "decal on a 24-bit buffer: -2 slope, 1/-262144 of the depth range", (std::to_string(bias) + ", " + std::to_string(slope)).c_str());
        Sa12PolygonOffset(shadow, DXGI_FORMAT_D24_UNORM_S8_UINT, &bias, &slope);
        Check(bias == 1678 && slope == 2.0f, "shadow map defaults (GMod's cvars: slope 2, bias 0.0001)", (std::to_string(bias) + ", " + std::to_string(slope)).c_str());
        Sa12PolygonOffset(shadow, DXGI_FORMAT_D16_UNORM, &bias, &slope);
        Check(bias == 7, "the same bias on a 16-bit buffer is 256 times fewer steps", std::to_string(bias).c_str());
        api->SetShadowDepthBiasFactors(4.0f, 0.001f);
        Sa12PolygonOffset(shadow, DXGI_FORMAT_D24_UNORM_S8_UINT, &bias, &slope);
        Check(bias == 16777 && slope == 4.0f, "SetShadowDepthBiasFactors reaches the next draw", (std::to_string(bias) + ", " + std::to_string(slope)).c_str());
        api->SetShadowDepthBiasFactors(2.0f, -1000.0f);
        Sa12PolygonOffset(shadow, DXGI_FORMAT_D24_UNORM_S8_UINT, &bias, &slope);
        Check(bias == INT_MIN, "a bias past the integer range is clamped", std::to_string(bias).c_str());
        api->SetShadowDepthBiasFactors(2.0f, 0.0001f);
        api->ClearSnapshots();
    }

    // 4. the device manager
    printf("device manager\n");
    auto* mgr = static_cast<IShaderDeviceMgr*>(sa12::Sa12CreateInterface(SHADER_DEVICE_MGR_INTERFACE_VERSION, nullptr));
    Check(mgr->Connect(nullptr), "Connect");
    Check(mgr->Init() == INIT_OK, "Init (DXGI factory, D3D12 adapters)");
    int n = mgr->GetAdapterCount();
    Check(n > 0, "at least one D3D12 adapter");
    for (int i = 0; i < n; i++)
    {
        MaterialAdapterInfo_t ai;
        mgr->GetAdapterInfo(i, ai);
        char d[700];
        snprintf(d, sizeof d, "%s, vendor %04x device %04x, dx level %d/%d, %d modes", ai.m_pDriverName, ai.m_VendorID, ai.m_DeviceID, ai.m_nDXSupportLevel, ai.m_nMaxDXSupportLevel, mgr->GetModeCount(i));
        Check(ai.m_VendorID != 0 && ai.m_pDriverName[0], "adapter info", d);
    }
    if (n > 0 && mgr->GetModeCount(0) > 0)
    {
        ShaderDisplayMode_t m;
        mgr->GetModeInfo(&m, 0, mgr->GetModeCount(0) - 1);
        char d[100]; snprintf(d, sizeof d, "%dx%d @ %d/%d", m.m_nWidth, m.m_nHeight, m.m_nRefreshRateNumerator, m.m_nRefreshRateDenominator);
        Check(m.m_nWidth > 0 && m.m_nHeight > 0, "largest mode", d);
    }
    if (n > 0)
    {
        // whole hertz over 1, one entry per size and rate (as D3D9 lists modes)
        int bad = 0, dups = 0, count = mgr->GetModeCount(0);
        std::vector<ShaderDisplayMode_t> seen;
        for (int i = 0; i < count; i++)
        {
            ShaderDisplayMode_t m; mgr->GetModeInfo(&m, 0, i);
            if (m.m_nRefreshRateDenominator != 1 || m.m_nRefreshRateNumerator <= 0 || m.m_nRefreshRateNumerator > 1000) bad++;
            for (auto& x : seen) if (x.m_nWidth == m.m_nWidth && x.m_nHeight == m.m_nHeight && x.m_nRefreshRateNumerator == m.m_nRefreshRateNumerator) dups++;
            seen.push_back(m);
        }
        ShaderDisplayMode_t cur; mgr->GetCurrentModeInfo(&cur, 0);
        char d[120]; snprintf(d, sizeof d, "%d modes, %d not whole hertz, %d duplicates, desktop %d/%d", count, bad, dups, cur.m_nRefreshRateNumerator, cur.m_nRefreshRateDenominator);
        Check(bad == 0 && dups == 0 && cur.m_nRefreshRateDenominator == 1, "refresh rates in whole hertz", d);
    }
    {
        ShaderDisplayMode_t m;
        mgr->GetCurrentModeInfo(&m, 0);
        char d[100]; snprintf(d, sizeof d, "%dx%d @ %d", m.m_nWidth, m.m_nHeight, m.m_nRefreshRateNumerator);
        Check(m.m_nWidth > 0, "desktop mode", d);
    }
    Check(mgr->QueryInterface(MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION) == sa12::Sa12CreateInterface(MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION, nullptr),
          "QueryInterface gives the hardware config");

    // 5. dxsupport.cfg
    printf("dxsupport.cfg\n");
    {
        int groups = 0, dx95 = 0, vendors = 0;
        std::wstring wb(bin.begin(), bin.end());
        int ok = Sa12TestDxSupport(wb.c_str(), &groups, &dx95, &vendors);
        char d[160]; snprintf(d, sizeof d, "%d groups, dx level 95 group has %d keys, %d vendor/device groups", groups, dx95, vendors);
        Check(ok && groups > 50 && dx95 > 5 && vendors > 10, "parsed the installed file", d);
    }

    // 5b. shaders: .vcs combos to Shader Model 5
    printf("shaders\n");
    {
        sa12::ShaderManager sm;
        sm.log = [](const char* f, ...) { va_list a; va_start(a, f); printf("    log: "); vprintf(f, a); printf("\n"); va_end(a); };
        std::string root = bin.substr(0, bin.rfind('\\')); root = root.substr(0, root.rfind('\\'));
        sm.Open(std::wstring(root.begin(), root.end()));
        struct { const char* file; bool pixel; } t[] = { { "vertexlit_and_unlit_generic_vs30", false }, { "vertexlit_and_unlit_generic_ps30", true },
                                                        { "lightmappedgeneric_vs20", false }, { "lightmappedgeneric_ps20b", true }, { "screenspaceeffect_vs20", false } };
        for (auto& x : t)
        {
            const sa12::Compiled* c = sm.Get(x.file, 0, 0, x.pixel, sm3::Options{});
            char d[120]; snprintf(d, sizeof d, "static 0 dynamic 0: %zu bytes of SM5, %d float constants", c ? c->code.size() : 0, c ? c->info.constF : 0);
            Check(c && !c->code.empty() && c->info.pixel == x.pixel, x.file, d);
        }
        Check(sm.Get("vertexlit_and_unlit_generic_ps30", 0, 0, true, sm3::Options{}) == sm.Get("vertexlit_and_unlit_generic_ps30", 0, 0, true, sm3::Options{}), "a combo is converted once");
        Check(!sm.Get("no_such_shader_ps20", 0, 0, true, sm3::Options{}), "a missing file gives no shader");
        {
            // a shader of an addon: no folder or pack read above has it, the game's file system does. It is asked as stock asks:
            // the stage's own folder first, then fxc, each under MOD, BSP and THIRDPARTY.
            static std::vector<uint8_t> addonFile;
            static std::string asked;
            static bool mountedLate = false;        // late_addon_shader_vs20 is there from then on
            const std::wstring wroot(root.begin(), root.end());
            sa12::Vpk pack;
            const sa12::Vpk::Entry* shipped = pack.Open(wroot + L"\\garrysmod\\garrysmod_dir.vpk") ? pack.Find("shaders/fxc/screenspaceeffect_vs20.vcs") : nullptr;
            if (shipped) pack.Read(*shipped, addonFile);
            sa12::ShaderManager viaGame;
            viaGame.gameFile = [](const char* path, const char* pathId, std::vector<uint8_t>& out)
            {
                asked += std::string(pathId) + ":" + path + " ";
                const bool there = !strcmp(path, "shaders\\fxc\\addon_shader_vs20.vcs") || (mountedLate && !strcmp(path, "shaders\\fxc\\late_addon_shader_vs20.vcs"));
                if (strcmp(pathId, "THIRDPARTY") || !there) return false;
                out = addonFile;
                return true;
            };
            viaGame.Open(wroot);
            const sa12::Compiled* c = viaGame.Get("addon_shader_vs20", 0, 0, false, sm3::Options{});
            const char* order = "MOD:shaders\\vsh\\addon_shader_vs20.vcs BSP:shaders\\vsh\\addon_shader_vs20.vcs THIRDPARTY:shaders\\vsh\\addon_shader_vs20.vcs "
                                "MOD:shaders\\fxc\\addon_shader_vs20.vcs BSP:shaders\\fxc\\addon_shader_vs20.vcs THIRDPARTY:shaders\\fxc\\addon_shader_vs20.vcs ";
            Check(!addonFile.empty() && c && !c->code.empty() && asked == order, "a shader file that only the game's file system has is found, asked for as stock asks", asked.c_str());
            Check(!sm.Get("addon_shader_vs20", 0, 0, false, sm3::Options{}), "  and without a file system it is not there");
            asked.clear();
            Check(!viaGame.Get("vertexlit_and_unlit_generic_vs30", 0, 0, false, sm3::Options{}) && !asked.empty(), "with a file system the game's folder and packs are not read directly");
            // the warm-up asks from an earlier session's record, before the addon's Lua has mounted its .gma; the draw asks after
            Check(!viaGame.Get("late_addon_shader_vs20", 0, 0, false, sm3::Options{}, true), "a shader file asked for ahead of its addon's mount is not there yet");
            mountedLate = true;
            const sa12::Compiled* late = viaGame.Get("late_addon_shader_vs20", 0, 0, false, sm3::Options{});
            Check(late && !late->code.empty(), "  and the draw that asks once it is mounted finds it");
        }
        char d[80]; snprintf(d, sizeof d, "%llu converted in %llu ms, %llu failed", (unsigned long long)sm.compiled, (unsigned long long)sm.compileMs, (unsigned long long)sm.failed);
        Check(sm.failed == 0, "conversion", d);
    }

    // 5c. the shader disk cache and background compiles
    printf("shader cache\n");
    {
        std::string root = bin.substr(0, bin.rfind('\\')); root = root.substr(0, root.rfind('\\'));
        std::wstring wroot(root.begin(), root.end());
        std::wstring dir = sa12::ShaderManager::ModuleFolder() + L"\\shadercache-test";
        CreateDirectoryW(dir.c_str(), nullptr);
        {
            WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE)
            {
                do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
                while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        }
        struct { const char* file; bool pixel; } t[] = { { "vertexlit_and_unlit_generic_vs30", false }, { "vertexlit_and_unlit_generic_ps30", true },
                                                        { "lightmappedgeneric_vs20", false }, { "lightmappedgeneric_ps20b", true }, { "screenspaceeffect_vs20", false } };
        sm3::Options o{};
        std::vector<std::vector<uint8_t>> first;
        std::vector<int> firstConstF;
        {
            sa12::ShaderManager a;
            a.Open(wroot); a.SetCacheDir(dir);
            for (auto& x : t) { const sa12::Compiled* c = a.Get(x.file, 0, 0, x.pixel, o); first.push_back(c ? c->code : std::vector<uint8_t>{}); firstConstF.push_back(c ? c->info.constF : -1); }
            char d[120]; snprintf(d, sizeof d, "%llu compiled in %llu ms, %llu from disk", (unsigned long long)a.compiled.load(), (unsigned long long)a.compileMs.load(), (unsigned long long)a.diskHits.load());
            Check(a.compiled == 5 && a.diskHits == 0, "an empty cache compiles every combo", d);
        }
        {
            sa12::ShaderManager b;
            b.Open(wroot); b.SetCacheDir(dir);
            bool same = true;
            for (size_t i = 0; i < 5; i++)
            {
                const sa12::Compiled* c = b.Get(t[i].file, 0, 0, t[i].pixel, o);
                same = same && c && !c->code.empty() && c->code == first[i] && c->info.constF == firstConstF[i] && c->info.pixel == t[i].pixel;
            }
            char d[120]; snprintf(d, sizeof d, "%llu compiled, %llu from disk in %llu us (%.0f us each)", (unsigned long long)b.compiled.load(),
                                  (unsigned long long)b.diskHits.load(), (unsigned long long)b.diskUs.load(), b.diskHits ? double(b.diskUs) / double(b.diskHits) : 0.0);
            Check(b.compiled == 0 && b.diskHits == 5 && same, "a second manager loads the same bytecode from the disk cache", d);
        }
        {
            // a file cut short and a file with one byte changed: both ignored and made again
            sa12::ShaderManager c;
            c.Open(wroot); c.SetCacheDir(dir);
            std::wstring f0 = c.CacheFile(t[0].file, 0, 0, t[0].pixel, o), f1 = c.CacheFile(t[1].file, 0, 0, t[1].pixel, o);
            HANDLE h = CreateFileW(f0.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            LARGE_INTEGER sz{}; GetFileSizeEx(h, &sz);
            LARGE_INTEGER half; half.QuadPart = sz.QuadPart / 2;
            SetFilePointerEx(h, half, nullptr, FILE_BEGIN); SetEndOfFile(h); CloseHandle(h);
            h = CreateFileW(f1.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            GetFileSizeEx(h, &sz);
            LARGE_INTEGER mid; mid.QuadPart = sz.QuadPart - 40;
            uint8_t byte = 0; DWORD io = 0;
            SetFilePointerEx(h, mid, nullptr, FILE_BEGIN); ReadFile(h, &byte, 1, &io, nullptr);
            byte ^= 0x5A;
            SetFilePointerEx(h, mid, nullptr, FILE_BEGIN); WriteFile(h, &byte, 1, &io, nullptr); CloseHandle(h);
            const sa12::Compiled* a0 = c.Get(t[0].file, 0, 0, t[0].pixel, o);
            const sa12::Compiled* a1 = c.Get(t[1].file, 0, 0, t[1].pixel, o);
            bool ok = a0 && a0->code == first[0] && a1 && a1->code == first[1];
            char d[120]; snprintf(d, sizeof d, "%llu compiled, %llu from disk", (unsigned long long)c.compiled.load(), (unsigned long long)c.diskHits.load());
            Check(ok && c.compiled == 2 && c.diskHits == 0, "a truncated or changed cache file is ignored and recompiled", d);
            sa12::ShaderManager e;
            e.Open(wroot); e.SetCacheDir(dir);
            e.Get(t[0].file, 0, 0, t[0].pixel, o); e.Get(t[1].file, 0, 0, t[1].pixel, o);
            Check(e.compiled == 0 && e.diskHits == 2, "the recompiled combos are written back");
        }
        {
            // the clean-up: a file no session had loaded for longer than CacheKeepDays when the cache was last in use goes, one loaded
            // since stays, and nothing goes before the folder has recorded last uses for that long
            sa12::ShaderManager p;
            p.Open(wroot); p.SetCacheDir(dir);
            const std::wstring used = p.CacheFile(t[0].file, 0, 0, t[0].pixel, o), unused = p.CacheFile(t[1].file, 0, 0, t[1].pixel, o);
            const std::wstring marker = dir + L"\\last-use-times.since", unfinished = unused + L".1.2.tmp";
            CopyFileW(unused.c_str(), unfinished.c_str(), FALSE);
            auto age = [](const std::wstring& file, int days)
            {
                FILETIME now; GetSystemTimeAsFileTime(&now);
                ULARGE_INTEGER at; at.LowPart = now.dwLowDateTime; at.HighPart = now.dwHighDateTime;
                at.QuadPart -= uint64_t(days) * 864000000000ull;
                const FILETIME then{ at.LowPart, at.HighPart };
                HANDLE h = CreateFileW(file.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
                SetFileTime(h, nullptr, nullptr, &then); CloseHandle(h);
            };
            auto exists = [](const std::wstring& file) { return GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES; };
            const int old = sa12::ShaderManager::CacheKeepDays + 10;
            age(used, old); age(unused, old); age(unfinished, 2);
            DeleteFileW(marker.c_str());
            p.PruneCache();
            Check(exists(marker) && exists(used) && exists(unused) && !exists(unfinished), "the first clean-up of a cache folder deletes only what a killed process left unfinished");
            age(marker, old);
            p.Get(t[0].file, 0, 0, t[0].pixel, o);
            p.PruneCache();
            Check(exists(used) && !exists(unused), "a cache file no session loaded for longer than the limit is deleted, one loaded today is kept");
            p.Get(t[1].file, 0, 0, t[1].pixel, o);
            Check(exists(unused) && p.compiled == 1, "  and the deleted one is compiled and written again when it is asked for");
            // unused is measured against the cache's last use, not against today: the session that comes back to a cache after a
            // long time finds all of it, whether the clean-up runs before or after that session has loaded from the cache
            std::vector<std::wstring> all;
            for (auto& x : t) all.push_back(p.CacheFile(x.file, 0, 0, x.pixel, o));
            auto kept = [&] { size_t n = 0; for (auto& f : all) n += exists(f) ? 1 : 0; return n; };
            const int longAgo = 100;
            for (auto& f : all) age(f, longAgo);
            age(marker, longAgo + 50);
            sa12::ShaderManager back;
            back.Open(wroot); back.SetCacheDir(dir);
            back.PruneCache();
            Check(kept() == all.size(), "a cache whose every file was last used 100 days ago loses nothing");
            back.Get(t[1].file, 0, 0, t[1].pixel, o);
            back.PruneCache();
            Check(back.diskHits == 1 && kept() == all.size(), "  nor once the session has loaded a file of it");
            for (auto& f : all) age(f, longAgo - 50);
            age(all[0], longAgo);
            sa12::ShaderManager later;
            later.SetCacheDir(dir);
            later.PruneCache();
            Check(!exists(all[0]) && kept() == all.size() - 1, "a file last used 100 days ago in a cache used 50 days after that is deleted, the others stay");
        }
        {
            // background compiles: Pending() first, the shader once the pool has made it
            sa12::ShaderManager b;
            b.Open(wroot); b.async = true;
            const sa12::Compiled* p = b.Get("lightmappedgeneric_ps20b", 0, 0, true, o);
            const sa12::Compiled* r = p;
            ULONGLONG until = GetTickCount64() + 60000;
            while (r == sa12::ShaderManager::Pending() && GetTickCount64() < until) { Sleep(5); r = b.Get("lightmappedgeneric_ps20b", 0, 0, true, o); }
            char d[120]; snprintf(d, sizeof d, "%llu answered pending, %llu compiled", (unsigned long long)b.waits.load(), (unsigned long long)b.compiled.load());
            Check(p == sa12::ShaderManager::Pending() && r && r != p && !r->code.empty() && b.compiled == 1, "a background compile is not ready, then ready", d);
            Check(!b.Get("no_such_shader_ps20", 0, 0, true, o), "a missing file is not pending");
            // prefetch: every combo of a static combo made without a draw
            b.Prefetch("screenspaceeffect_vs20", 0, false, o);
            until = GetTickCount64() + 120000;
            while (!b.Idle() && GetTickCount64() < until) Sleep(5);
            int n = b.DynamicCount("screenspaceeffect_vs20", false, 0), ready = 0, exist = 0;
            for (int i = 0; i < n; i++) { int k = b.Ready("screenspaceeffect_vs20", 0, i, false, o); if (k >= 0) exist++; if (k == 1) ready++; }
            snprintf(d, sizeof d, "%d of %d combos ready, %llu prefetched", ready, exist, (unsigned long long)b.prefetched.load());
            Check(exist > 0 && ready == exist && b.prefetched == uint64_t(exist), "Prefetch makes a static combo's combos in the background", d);
        }
    }

    // 5b. every served interface method implemented (compile-time check per method, sa12_audit.inc)
    {
        static std::string list;
        int missing = Sa12Audit([](const char* m) { list += std::string("\n      ") + m; });
        char d[64]; snprintf(d, sizeof d, "%d methods still stubs", missing);
        Check(missing == 0, "every interface method the API serves is implemented", missing ? (std::string(d) + list).c_str() : d);
    }

    // 6. a device and swap chain
    printf("device\n");
    {
        WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"sa12test";
        RegisterClassW(&wc);
        HWND w = CreateWindowExW(0, L"sa12test", L"sa12test", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
        ShaderDeviceInfo_t mode;
        mode.m_DisplayMode.m_nWidth = 640; mode.m_DisplayMode.m_nHeight = 480; mode.m_bWindowed = true; mode.m_nBackBufferCount = 1;
        std::string groot = bin.substr(0, bin.rfind('\\')); groot = groot.substr(0, groot.rfind('\\'));
        Sa12SetGameRoot(std::wstring(groot.begin(), groot.end()).c_str());
        // the whole run with the warm-up on (its own folder): every check must hold the same
        if (getenv("SA12_WARMUP"))
        {
            std::wstring wd = sa12::ShaderManager::ModuleFolder() + L"\\warmup-all\\";
            CreateDirectoryW(wd.c_str(), nullptr);
            Sa12SetWarmup(true, wd.c_str());
        }
        if (!getenv("SA12_BENCH")) SetEnvironmentVariableA("SA12_DEBUG", "1");   // the benchmark runs without the validation layer
        SetEnvironmentVariableA("SA12_SYNC_SHADERS", "1");    // draws are read back at once: shaders made at first draw
        // the options file is read before there is a device: a method that needs one must still be taken
        const bool offered = Sa12AaMethodAvailable(aatest::Fsr) && Sa12AaMethodAvailable(aatest::Msaa4x);
        Sa12SetAaMethod(aatest::Fsr);
        aastarttest::ExitTests();
        aastarttest::ModuleStartTests(mgr, w, mode);
        Sa12SetAaMethod(aatest::Fsr);
        LARGE_INTEGER made0; QueryPerformanceCounter(&made0);
        CreateInterfaceFn f = mgr->SetMode(w, 0, mode);
        const double madeMs = aastarttest::MsSince(made0);
        Check(f != nullptr, "SetMode made the device and swap chain");
        {
            // the vendors' modules start while frames are drawn; what they said of this card holds from then on
            auto* presented = static_cast<IShaderDevice*>(sa12::Sa12CreateInterface(SHADER_DEVICE_INTERFACE_VERSION, nullptr));
            int frames = 0; double startMs = 0;
            const double longest = aastarttest::PresentUntilStarted(presented, frames, startMs);
            char ds[160]; snprintf(ds, sizeof ds, "device made in %.0f ms (the one before it released among them); modules started %.0f ms later, %d frames meanwhile, the longest %.1f ms", madeMs, startMs, frames, longest);
            Check(!Sa12AaModuleStarting(aatest::Dlaa) && !Sa12AaModuleStarting(aatest::Fsr), "the modules' start ends while frames are presented", ds);
        }
        Check(offered && Sa12GetAaMethod() == (Sa12AaMethodAvailable(aatest::Fsr) ? aatest::Fsr : aatest::Smaa),
              "an anti-aliasing method chosen before the device is taken by it, or SMAA where it has none", Sa12AaMethodName(Sa12GetAaMethod()));
        Sa12SetAaMethod(aatest::None);
        static_cast<IShaderDevice*>(sa12::Sa12CreateInterface(SHADER_DEVICE_INTERFACE_VERSION, nullptr))->Present();
        if (f) Check(f(SHADERAPI_INTERFACE_VERSION, nullptr) == sa12::Sa12CreateInterface(SHADERAPI_INTERFACE_VERSION, nullptr), "SetMode's factory gives the shader API");
        auto* hw = static_cast<IMaterialSystemHardwareConfig*>(sa12::Sa12CreateInterface(MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION, nullptr));
        char d[80]; snprintf(d, sizeof d, "dx level %d, max %d", hw->GetDXSupportLevel(), hw->GetMaxDXSupportLevel());
        Check(hw->GetDXSupportLevel() >= 90 && hw->SupportsShaderModel_3_0(), "hardware config after SetAdapter", d);
        {
            // the shader DLL asks for the HDR type several times per draw on the render thread: it
            // must cost a load, not a module or ConVar lookup (it cost ~12 ms per frame in game)
            LARGE_INTEGER q0, q1, fq; QueryPerformanceFrequency(&fq);
            int sum = 0;
            hw->GetHDRType();
            QueryPerformanceCounter(&q0);
            for (int i = 0; i < 200000; i++) sum += int(hw->GetHDRType());
            QueryPerformanceCounter(&q1);
            double ns = double(q1.QuadPart - q0.QuadPart) * 1e9 / double(fq.QuadPart) / 200000.0;
            char dh[80]; snprintf(dh, sizeof dh, "%.1f ns per call (%d)", ns, sum & 1);
            Check(ns < 50.0, "HDR type query is cheap (no lookup per call)", dh);
        }
        {
            // a snapshot queues its shaders' combos; they are made without a draw
            auto* sm = Sa12Shaders();
            auto* sh = static_cast<IShaderShadow*>(sa12::Sa12CreateInterface(SHADERSHADOW_INTERFACE_VERSION, nullptr));
            auto* ap = static_cast<IShaderAPI*>(sa12::Sa12CreateInterface(SHADERAPI_INTERFACE_VERSION, nullptr));
            uint64_t pre0 = sm->prefetched, st0 = sm->prefetchStatics;
            sh->SetDefaultState();
            sh->SetVertexShader("lightmappedgeneric_vs20", 0);
            sh->SetPixelShader("lightmappedgeneric_ps20b", 0);
            ap->TakeSnapshot();
            size_t queued = size_t(sm->prefetchStatics - st0);
            ULONGLONG t0 = GetTickCount64(), until = t0 + 180000;
            while (!sm->Idle() && GetTickCount64() < until) Sleep(5);
            ULONGLONG took = GetTickCount64() - t0;
            sh->SetDefaultState();
            int ready = 0, exist = 0;
            sm3::Options vo{}, po{};
            const char* files[2] = { "lightmappedgeneric_vs20", "lightmappedgeneric_ps20b" };
            for (int k = 0; k < 2; k++)
                for (int i = 0, n = sm->DynamicCount(files[k], k == 1, 0); i < n; i++)
                {
                    int r = sm->Ready(files[k], 0, i, k == 1, k ? po : vo);
                    if (r >= 0) exist++;
                    if (r == 1) ready++;
                }
            char dp[256]; snprintf(dp, sizeof dp, "%zu static combos queued, %d of %d combos ready after %llu ms, %llu compiled by prefetch (the others were already in memory or on disk)",
                                   queued, ready, exist, (unsigned long long)took, (unsigned long long)(sm->prefetched - pre0));
            Check(queued == 2 && exist > 0 && ready == exist, "TakeSnapshot queues its shader combos and they are made without a draw", dp);
        }
        {
            // the game's path: CMaterialSystem::SetMode calls IShaderAPI::SetMode (it was a stub
            // and the game quit at start); DX level 0 means the adapter's own
            auto* api0 = static_cast<IShaderAPI*>(sa12::Sa12CreateInterface(SHADERAPI_INTERFACE_VERSION, nullptr));
            // the engine's mode-change callback reaches the client DLL: never at the first SetMode
            static int modeChanges = 0;
            mgr->AddModeChangeCallback([] { modeChanges++; });
            ShaderDeviceInfo_t m0 = mode; m0.m_nDXLevel = 0;
            bool ok0 = api0->SetMode(w, 0, m0);
            int afterSetMode = modeChanges;
            auto* dev0 = static_cast<IShaderDevice*>(sa12::Sa12CreateInterface(SHADER_DEVICE_INTERFACE_VERSION, nullptr));
            ShaderDeviceInfo_t bigger = mode; bigger.m_DisplayMode.m_nWidth = 800; bigger.m_DisplayMode.m_nHeight = 600;
            api0->ChangeVideoMode(bigger);
            int bw0 = 0, bh0 = 0; dev0->GetBackBufferDimensions(bw0, bh0);
            int beforePresent = modeChanges;
            dev0->Present();
            int bw1 = 0, bh1 = 0; dev0->GetBackBufferDimensions(bw1, bh1);
            int afterPresent = modeChanges;
            dev0->Present();
            char dm[160]; snprintf(dm, sizeof dm, "callbacks %d at SetMode, %d after ChangeVideoMode, %d after Present, %d after another; back buffer %dx%d then %dx%d",
                                   afterSetMode, beforePresent, afterPresent, modeChanges, bw0, bh0, bw1, bh1);
            Check(afterSetMode == 0 && beforePresent == 0 && afterPresent == 1 && modeChanges == 1 && bw0 == 640 && bh0 == 480 && bw1 == 800 && bh1 == 600,
                  "ChangeVideoMode applied at the next Present, callbacks once (as the reference)", dm);
            ShaderDeviceInfo_t resizing = mode; resizing.m_bResizing = true;
            api0->ChangeVideoMode(resizing);
            dev0->Present();
            dev0->GetBackBufferDimensions(bw1, bh1);
            snprintf(dm, sizeof dm, "callbacks %d, back buffer %dx%d", modeChanges, bw1, bh1);
            Check(modeChanges == 1 && bw1 == 800 && bh1 == 600, "a resizing mode change changes nothing (no callbacks, back buffer kept, as ResizeWindow)", dm);
            ShaderDeviceInfo_t m80 = mode; m80.m_nDXLevel = 80;
            bool ok80 = api0->SetMode(w, 0, m80);
            Check(ok0 && ok80 && g_badLog == 0, "IShaderAPI::SetMode makes the device (the game's start-up path)");
        }
        if (f)
        {
            auto* api = static_cast<IShaderAPI*>(sa12::Sa12CreateInterface(SHADERAPI_INTERFACE_VERSION, nullptr));
            auto* dev = static_cast<IShaderDevice*>(sa12::Sa12CreateInterface(SHADER_DEVICE_INTERFACE_VERSION, nullptr));
            ShowWindow(w, SW_SHOWNOACTIVATE);
            LARGE_INTEGER t0, t1, fq; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
            for (int i = 0; i < 120; i++)
            {
                api->ClearColor4ub(uint8_t(i * 2), 64, 160, 255);
                api->ClearBuffers(true, true, true, 640, 480);
                dev->Present();
                MSG msg; while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
                if (i == 60) SetWindowPos(w, nullptr, 0, 0, 800, 600, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            QueryPerformanceCounter(&t1);
            int bw = 0, bh = 0; dev->GetBackBufferDimensions(bw, bh);
            int ww = 0, wh = 0; dev->GetWindowSize(ww, wh);
            char d2[120]; snprintf(d2, sizeof d2, "120 frames in %.1f ms, back buffer %dx%d, window %dx%d", (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart, bw, bh, ww, wh);
            Check(bw == 640 && bh == 480 && ww > 640 && wh > 480, "clear and present 120 frames; the back buffer keeps its mode when the window is resized", d2);
            {
                // minimised: GetWindowSize gives 0 x 0 (CShaderDeviceBase::GetWindowSize)
                ShowWindow(w, SW_MINIMIZE);
                int mw = -1, mh = -1; dev->GetWindowSize(mw, mh);
                ShowWindow(w, SW_SHOWNOACTIVATE);
                int rw = 0, rh = 0; dev->GetWindowSize(rw, rh);
                snprintf(d2, sizeof d2, "minimised %dx%d, restored %dx%d", mw, mh, rw, rh);
                Check(mw == 0 && mh == 0 && rw == ww && rh == wh, "GetWindowSize: 0 x 0 while minimised", d2);
            }
            {
                auto* hw = static_cast<IMaterialSystemHardwareConfig*>(sa12::Sa12CreateInterface(MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION, nullptr));
                MaterialAdapterInfo_t ai; mgr->GetAdapterInfo(0, ai);
                bool fogOk = ai.m_VendorID == 0x10DE ? hw->SpecifiesFogColorInLinearSpace() : true;
                char d5[200]; snprintf(d5, sizeof d5, "stages %d, ps constants %d, vertex texture %d, dynamic textures %d, border colour %d, MSAA 4x %d, fog linear %d",
                                       hw->GetTextureStageCount(), hw->NumPixelShaderConstants(), hw->GetMaxVertexTextureDimension(), hw->PreferDynamicTextures(),
                                       hw->SupportsBorderColor(), api->SupportsMSAAMode(4), hw->SpecifiesFogColorInLinearSpace());
                Check(hw->GetTextureStageCount() == 2 && hw->NumPixelShaderConstants() == 32 && hw->GetMaxVertexTextureDimension() == 4096 && hw->PreferDynamicTextures()
                      && !hw->SupportsBorderColor() && api->SupportsMSAAMode(0) && api->SupportsMSAAMode(4) && !api->SupportsMSAAMode(3) && !api->SupportsMSAAMode(16)
                      && !hw->IsAAEnabled() && fogOk, "hardware config as the reference's for this card (MSAA 4x through the scene's multisampling)", d5);
                LARGE_INTEGER s0, s1; QueryPerformanceCounter(&s0);
                for (int i = 0; i < 5; i++) { api->ForceHardwareSync(); dev->Present(); }
                QueryPerformanceCounter(&s1);
                snprintf(d5, sizeof d5, "5 frames in %.1f ms", (s1.QuadPart - s0.QuadPart) * 1000.0 / fq.QuadPart);
                Check(true, "ForceHardwareSync with present", d5);
            }

            // 7. draws: a snapshot with real Source shaders, a fake material, dynamic and static meshes
            printf("draws\n");
            // from here on every draw's constant buffers are compared with the register file (not in the benchmark)
            if (!getenv("SA12_BENCH")) Sa12ConstantCheck(true, nullptr, nullptr, nullptr, nullptr);
            auto* shadow = static_cast<IShaderShadow*>(sa12::Sa12CreateInterface(SHADERSHADOW_INTERFACE_VERSION, nullptr));
            shadow->SetDefaultState();
            shadow->SetVertexShader("vertexlit_and_unlit_generic_vs30", 0);
            shadow->SetPixelShader("vertexlit_and_unlit_generic_ps30", 0);
            int tc[1] = { 2 };
            shadow->VertexShaderVertexFormat(VERTEX_POSITION | VERTEX_COLOR, 1, tc, 0);
            g_testSnap = api->TakeSnapshot();
            g_testApi = api;
            g_testFormat = VERTEX_POSITION | VERTEX_COLOR | VERTEX_TEXCOORD_SIZE(0, 2);
            static void* vt[101];
            for (auto& e : vt) e = reinterpret_cast<void*>(&FakeZero);
            vt[Slot(&IMaterial::GetVertexFormat)] = reinterpret_cast<void*>(&FakeFormat);
            vt[72] = reinterpret_cast<void*>(&FakeDrawMesh);
            FakeMaterial fm{ vt };
            IMaterial* mat = reinterpret_cast<IMaterial*>(&fm);
            api->Bind(mat);
            // no SetStandardVertexShaderConstants here: the API sets c0 = (0, 1, 2, 0.5) itself, as the
            // reference's ResetRenderState does (the game never calls it; the shaders build w from c0)
            auto fill = [](MeshDesc_t& d, int n, float z)
            {
                for (int i = 0; i < n; i++)
                {
                    float* p = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(d.m_pPosition) + i * d.m_VertexSize_Position);
                    p[0] = float(i & 1) * 100; p[1] = float(i >> 1) * 100; p[2] = z;
                    uint8_t* c = d.m_pColor + i * d.m_VertexSize_Color; c[0] = c[1] = c[2] = c[3] = 255;
                }
            };
            IMesh* sm = dev->CreateStaticMesh(g_testFormat, "test", nullptr);
            {
                MeshDesc_t d; sm->LockMesh(4, 6, d);
                fill(d, 4, 0);
                unsigned short q[6] = { 0, 1, 2, 1, 3, 2 };
                for (int i = 0; i < 6; i++) d.m_pIndices[i] = unsigned short(d.m_nFirstVertex + q[i]);
                sm->UnlockMesh(4, 6, d);
            }
            for (int frame = 0; frame < 30; frame++)
            {
                api->ClearBuffers(true, true, true, 800, 600);
                api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->Ortho(0, 0, 800, 600, -1, 1);
                api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity();
                api->MatrixMode(MATERIAL_MODEL); api->LoadIdentity();
                for (int k = 0; k < 20; k++)       // dynamic: 20 batches of two locks each
                {
                    IMesh* m = api->GetDynamicMeshEx(mat, g_testFormat, 0, true, nullptr, nullptr);
                    m->SetPrimitiveType(MATERIAL_TRIANGLES);
                    for (int lock = 0; lock < 2; lock++)
                    {
                        MeshDesc_t d; m->LockMesh(3, 3, d);
                        fill(d, 3, 0);
                        for (int i = 0; i < 3; i++) d.m_pIndices[i] = unsigned short(d.m_nFirstVertex + i);
                        m->UnlockMesh(3, 3, d);
                    }
                    m->Draw();
                }
                sm->Draw();
                if (frame == 15)
                {
                    MeshDesc_t d; sm->ModifyBegin(0, 4, 0, 6, d);
                    fill(d, 4, 0.5f);
                    sm->ModifyEnd(d);
                }
                dev->Present();
            }
            dev->DestroyStaticMesh(sm);
            uint64_t draws = 0, psos = 0, skipped = 0; const char* err = "";
            Sa12DrawStats(&draws, &psos, &skipped, &err);
            char d3[160]; snprintf(d3, sizeof d3, "%llu draws, %llu pipelines, %llu skipped%s%s", (unsigned long long)draws, (unsigned long long)psos, (unsigned long long)skipped, *err ? ", " : "", err);
            char first[300]; int errs = Sa12DebugErrors(first, sizeof first);
            char d4[360]; snprintf(d4, sizeof d4, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
            Check(errs == 0, "D3D12 validation layer: no errors", d4);
            Check(draws == 30 * 21 && psos >= 1 && skipped == 0 && !*err, "material passes drawn through the D3D12 pipeline", d3);
            {
                // the draw path's stage timers: every draw call and pass counted, the stages nested
                // inside the draws (commit + passes <= draws; setup + textures + recording <= passes)
                uint64_t sp[7]{};   // drawMesh, commit, pass, prep, tex, record, passes
                Sa12DrawSplit(sp);
                char d5[200]; snprintf(d5, sizeof d5, "%llu passes, draws %llu, commit %llu, pass %llu, setup %llu, textures %llu, recording %llu ticks",
                    (unsigned long long)sp[6], (unsigned long long)sp[0], (unsigned long long)sp[1], (unsigned long long)sp[2], (unsigned long long)sp[3], (unsigned long long)sp[4], (unsigned long long)sp[5]);
                Check(sp[6] >= 30 * 21 && sp[1] > 0 && sp[3] > 0 && sp[4] > 0 && sp[5] > 0 && sp[1] + sp[2] <= sp[0] && sp[3] + sp[4] + sp[5] <= sp[2],
                      "draw stage timers: passes counted, stages nested inside the draw time", d5);
            }

            // 8. textures: render targets, clears, copies, uploads, locks, sampling, readback
            printf("textures\n");
            {
                auto px = [&](int x, int y, int w, int h, uint8_t* out) { api->ReadPixels(x, y, w, h, out, IMAGE_FORMAT_RGBA8888); };
                auto same = [](const uint8_t* p, int n, uint8_t r, uint8_t g, uint8_t b, int tol = 1)
                {
                    for (int i = 0; i < n; i++)
                        if (abs(p[i * 4] - r) > tol || abs(p[i * 4 + 1] - g) > tol || abs(p[i * 4 + 2] - b) > tol) return false;
                    return true;
                };
                char d[160];
                ShaderAPITextureHandle_t rt = api->CreateTexture(64, 64, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "rt", "test");
                ShaderAPITextureHandle_t depth = api->CreateDepthTexture(IMAGE_FORMAT_NV_DST24, 64, 64, "depth", true);
                Check(rt && depth && api->IsTexture(rt) && api->IsTexture(depth), "render target and depth texture made");
                api->SetRenderTarget(rt, depth);
                api->ClearColor4ub(10, 20, 30, 255);
                api->ClearBuffers(true, true, true, 64, 64);
                static uint8_t buf[64 * 64 * 4];
                px(0, 0, 64, 64, buf);
                snprintf(d, sizeof d, "first pixel %d %d %d %d", buf[0], buf[1], buf[2], buf[3]);
                Check(same(buf, 64 * 64, 10, 20, 30), "clear a render target and read it back", d);

                ShaderAPITextureHandle_t smallRt = api->CreateTexture(32, 32, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "smallRt", "test");
                api->CopyRenderTargetToTexture(smallRt);
                api->SetRenderTarget(smallRt, SHADER_RENDERTARGET_NONE);
                memset(buf, 0, sizeof buf);
                px(0, 0, 32, 32, buf);
                snprintf(d, sizeof d, "first pixel %d %d %d", buf[0], buf[1], buf[2]);
                Check(same(buf, 32 * 32, 10, 20, 30), "copy a render target into a smaller texture (scaled)", d);

                ShaderAPITextureHandle_t tex = api->CreateTexture(16, 16, 1, IMAGE_FORMAT_RGBA8888, 1, 1, 0, "tex", "test");
                static uint8_t img[16 * 16 * 4];
                for (int i = 0; i < 16 * 16; i++) { img[i * 4] = 200; img[i * 4 + 1] = 100; img[i * 4 + 2] = 50; img[i * 4 + 3] = 255; }
                api->ModifyTexture(tex);
                api->TexImage2D(0, 0, IMAGE_FORMAT_RGBA8888, 0, 16, 16, IMAGE_FORMAT_RGBA8888, false, img);
                CPixelWriter wr;
                bool locked = api->TexLock(0, 0, 0, 0, 4, 4, wr);
                if (locked)
                {
                    for (int y = 0; y < 4; y++) { wr.Seek(0, y); for (int x = 0; x < 4; x++) wr.WritePixel(0, 255, 0, 255); }
                    api->TexUnlock();
                }
                api->SetRenderTarget(rt, depth);
                Rect_t dst{ 0, 0, 16, 16 };
                api->CopyTextureToRenderTargetEx(0, tex, nullptr, &dst);
                memset(buf, 0, sizeof buf);
                px(0, 0, 16, 16, buf);
                bool lockOk = buf[0] == 0 && buf[1] == 255 && buf[2] == 0;
                snprintf(d, sizeof d, "pixel (8,8) %d %d %d, pixel (0,0) %d %d %d", buf[(8 * 16 + 8) * 4], buf[(8 * 16 + 8) * 4 + 1], buf[(8 * 16 + 8) * 4 + 2], buf[0], buf[1], buf[2]);
                Check(same(buf + (8 * 16 + 8) * 4, 1, 200, 100, 50) && same(buf + (15 * 16) * 4, 1, 200, 100, 50), "upload a texture and draw it into a render target", d);
                Check(locked && lockOk, "TexLock writes a region through CPixelWriter", d);
                {
                    // a lock keeps what it does not write (lightmap pages: the whole page is locked, one
                    // surface is written). Page 1 was uploaded before its first lock, page 2 only locked.
                    auto shows = [&](ShaderAPITextureHandle_t h, int x, int y, uint8_t r, uint8_t g, uint8_t b)
                    {
                        api->SetRenderTarget(rt, depth);
                        api->CopyTextureToRenderTargetEx(0, h, nullptr, &dst);
                        memset(buf, 0, sizeof buf); px(0, 0, 16, 16, buf);
                        return same(buf + (y * 16 + x) * 4, 1, r, g, b);
                    };
                    auto write = [&](ShaderAPITextureHandle_t h, int x0, int y0, int n, uint8_t r, uint8_t g, uint8_t b)
                    {
                        CPixelWriter pw; api->ModifyTexture(h);
                        if (!api->TexLock(0, 0, 0, 0, 16, 16, pw)) return;
                        for (int y = 0; y < n; y++) { pw.Seek(x0, y0 + y); for (int x = 0; x < n; x++) pw.WritePixel(r, g, b, 255); }
                        api->TexUnlock();
                    };
                    write(tex, 8, 0, 4, 255, 0, 0);
                    bool first = shows(tex, 9, 1, 255, 0, 0) && shows(tex, 1, 1, 0, 255, 0) && shows(tex, 8, 8, 200, 100, 50);
                    ShaderAPITextureHandle_t page = api->CreateTexture(16, 16, 1, IMAGE_FORMAT_RGBA8888, 1, 1, TEXTURE_CREATE_DYNAMIC, "[lightmap test]", "test");
                    write(page, 0, 0, 16, 40, 50, 60);
                    write(page, 4, 4, 4, 90, 80, 70);
                    write(page, 12, 12, 4, 10, 200, 10);
                    bool second = shows(page, 0, 0, 40, 50, 60) && shows(page, 5, 5, 90, 80, 70) && shows(page, 13, 13, 10, 200, 10);
                    api->ModifyTexture(page);
                    static uint8_t blue[4 * 4 * 4];
                    for (int i = 0; i < 16; i++) { blue[i * 4] = 0; blue[i * 4 + 1] = 0; blue[i * 4 + 2] = 250; blue[i * 4 + 3] = 255; }
                    api->TexSubImage2D(0, 0, 8, 0, 0, 4, 4, IMAGE_FORMAT_RGBA8888, 0, false, blue);
                    write(page, 0, 12, 4, 1, 2, 3);
                    bool third = shows(page, 9, 1, 0, 0, 250) && shows(page, 1, 13, 1, 2, 3) && shows(page, 5, 5, 90, 80, 70);
                    char dk[120]; snprintf(dk, sizeof dk, "uploaded then locked %d, locked three times %d, upload between locks %d", first, second, third);
                    Check(first && second && third, "TexLock keeps the pixels it does not write", dk);
                    api->DeleteTexture(page);
                }

                // a DXT1 texture with its whole mip chain, down to 1x1 (smaller than one block)
                ShaderAPITextureHandle_t dxt = api->CreateTexture(64, 64, 1, IMAGE_FORMAT_DXT1, 7, 1, 0, "dxt", "test");
                api->ModifyTexture(dxt);
                static uint8_t blocks[16 * 16 * 8];
                for (int i = 0; i < 16 * 16; i++) { uint16_t c = 0xF800; memcpy(blocks + i * 8, &c, 2); memcpy(blocks + i * 8 + 2, &c, 2); memset(blocks + i * 8 + 4, 0, 4); }
                for (int mip = 0, s = 64; mip < 7; mip++, s >>= 1) api->TexImage2D(mip, 0, IMAGE_FORMAT_DXT1, 0, s, s, IMAGE_FORMAT_DXT1, false, blocks);
                api->TexMinFilter(SHADER_TEXFILTERMODE_LINEAR_MIPMAP_LINEAR);
                api->TexWrap(SHADER_TEXCOORD_S, SHADER_TEXWRAPMODE_CLAMP);
                // a cube map and a volume texture
                ShaderAPITextureHandle_t cube = api->CreateTexture(8, 8, 1, IMAGE_FORMAT_RGBA8888, 1, 1, TEXTURE_CREATE_CUBEMAP, "cube", "test");
                api->ModifyTexture(cube);
                for (int f = 0; f < 6; f++) api->TexImage2D(0, f, IMAGE_FORMAT_RGBA8888, 0, 8, 8, IMAGE_FORMAT_RGBA8888, false, img);
                ShaderAPITextureHandle_t vol = api->CreateTexture(8, 8, 4, IMAGE_FORMAT_RGBA8888, 1, 1, 0, "volume", "test");
                api->ModifyTexture(vol);
                for (int z = 0; z < 4; z++) api->TexImage2D(0, 0, IMAGE_FORMAT_RGBA8888, z, 8, 8, IMAGE_FORMAT_RGBA8888, false, img);
                Check(dxt && cube && vol, "DXT1 with mips to 1x1, cube map and volume texture made");

                // draws that sample textures, into the render target, then the back buffer again
                api->Bind(mat);
                for (int frame = 0; frame < 4; frame++)
                {
                    api->SetRenderTarget(rt, depth);
                    api->ClearBuffers(true, true, true, 64, 64);
                    for (int s = 0; s < 16; s++) api->BindTexture(Sampler_t(s), (s & 1) ? dxt : tex);
                    IMesh* m = api->GetDynamicMeshEx(mat, g_testFormat, 0, true, nullptr, nullptr);
                    m->SetPrimitiveType(MATERIAL_TRIANGLES);
                    MeshDesc_t md; m->LockMesh(3, 3, md);
                    fill(md, 3, 0);
                    for (int i = 0; i < 3; i++) md.m_pIndices[i] = unsigned short(md.m_nFirstVertex + i);
                    m->UnlockMesh(3, 3, md);
                    m->Draw();
                    api->BindTexture(Sampler_t(0), rt);       // the target itself: must not be read while drawn to
                    api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
                    api->ClearBuffers(true, true, true, 800, 600);
                    m = api->GetDynamicMeshEx(mat, g_testFormat, 0, true, nullptr, nullptr);
                    m->SetPrimitiveType(MATERIAL_TRIANGLES);
                    m->LockMesh(3, 3, md);
                    fill(md, 3, 0);
                    for (int i = 0; i < 3; i++) md.m_pIndices[i] = unsigned short(md.m_nFirstVertex + i);
                    m->UnlockMesh(3, 3, md);
                    m->Draw();
                    dev->Present();
                }
                for (int s = 0; s < 16; s++) api->BindTexture(Sampler_t(s), 0);
                for (ShaderAPITextureHandle_t h : { rt, depth, smallRt, tex, dxt, cube, vol }) api->DeleteTexture(h);
                Check(!api->IsTexture(tex), "deleted textures are gone");
                for (int frame = 0; frame < 4; frame++) dev->Present();     // retire them
                errs = Sa12DebugErrors(first, sizeof first);
                snprintf(d4, sizeof d4, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
                Check(errs == 0, "D3D12 validation layer: no errors with textures", d4);
            }

            HeapTests(api, dev);
            UploadBlockTests();
            ImageQualityTests(api, dev);
            SceneEffectTests(api, dev);
            hdrtest::HdrOutputTests(api, dev);

            // 9. dynamic state: occlusion queries, stencil, user clip planes, command buffers, flex mesh
            printf("state\n");
            {
                char d[200];
                api->Bind(mat);
                auto tri = [&](int nv)   // nv 3: the triangle (0,0) (100,0) (0,100); 4: the 100x100 square
                {
                    IMesh* m = api->GetDynamicMeshEx(mat, g_testFormat, 0, true, nullptr, nullptr);
                    m->SetPrimitiveType(MATERIAL_TRIANGLES);
                    MeshDesc_t md; m->LockMesh(nv, nv == 3 ? 3 : 6, md);
                    fill(md, nv, 0);
                    unsigned short q[6] = { 0, 2, 1, 1, 2, 3 };   // clockwise with y up (Ortho as the reference)
                    for (int i = 0; i < (nv == 3 ? 3 : 6); i++) md.m_pIndices[i] = unsigned short(md.m_nFirstVertex + q[i]);
                    m->UnlockMesh(nv, nv == 3 ? 3 : 6, md);
                    m->Draw();
                };
                auto setup = [&]()
                {
                    api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
                    api->ClearBuffers(true, true, true, 800, 600);
                    int bw = 0, bh = 0; dev->GetBackBufferDimensions(bw, bh);   // one unit per pixel
                    api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->Ortho(0, 0, bw, bh, -1, 1);
                    api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity();
                    api->MatrixMode(MATERIAL_MODEL); api->LoadIdentity();
                };
                auto counted = [&](auto draw)
                {
                    ShaderAPIOcclusionQuery_t q = api->CreateOcclusionQueryObject();
                    api->BeginOcclusionQueryDrawing(q);
                    draw();
                    api->EndOcclusionQueryDrawing(q);
                    int n = api->OcclusionQuery_GetNumPixelsRendered(q, false);
                    for (int tries = 0; n == OCCLUSION_QUERY_RESULT_PENDING && tries < 4; tries++) { dev->Present(); setup(); n = api->OcclusionQuery_GetNumPixelsRendered(q, false); }
                    if (n == OCCLUSION_QUERY_RESULT_PENDING) n = api->OcclusionQuery_GetNumPixelsRendered(q, true);
                    api->DestroyOcclusionQueryObject(q);
                    return n;
                };
                SmoothingTriggerTests(api, dev, setup, [&] { tri(4); });
                SceneEffectTriggerTests(api, dev, setup, [&] { tri(4); });
                hdrtest::HdrSceneTriggerTests(api, dev, setup, [&] { tri(4); });
                {
                    // white: vertex colour times a white constant colour (fixed function)
                    const StateSnapshot_t keep = g_testSnap;
                    shadow->SetDefaultState();
                    shadow->DrawFlags(SHADER_DRAW_POSITION | SHADER_DRAW_COLOR);
                    shadow->EnableConstantColor(true);
                    g_testSnap = api->TakeSnapshot();
                    api->Color4ub(255, 255, 255, 255);
                    AntiAliasingTests(api, dev, [&] { tri(4); });
                    {
                        const StateSnapshot_t opaque = g_testSnap;
                        shadow->EnableBlending(true);
                        shadow->BlendFunc(SHADER_BLEND_SRC_ALPHA, SHADER_BLEND_ONE_MINUS_SRC_ALPHA);
                        shadow->EnableDepthTest(false);
                        shadow->EnableDepthWrites(false);
                        const StateSnapshot_t blended = api->TakeSnapshot();
                        gpupasstest::PassTimeTests(api, dev, opaque, blended, [&] { tri(4); });
                        if (getenv("SA12_PASS_BENCH")) gpupasstest::PassCostBench(api, dev, opaque, blended, [&] { tri(4); });
                    }
                    RenderScaleTests(api, dev, [&] { tri(4); });
                    MainViewSceneEndTests(api, dev, setup, [&] { tri(4); });
                    if (getenv("SA12_BENCH")) { SmoothingBench(api, dev); SceneEffectBench(api, dev); AntiAliasingBench(api, dev, [&] { tri(4); }); }
                    g_testSnap = keep;
                }
                setup();
                int whole = counted([&] { tri(4); });
                snprintf(d, sizeof d, "%d pixels", whole);
                Check(whole >= 9900 && whole <= 10100, "occlusion query counts a 100x100 square", d);

                // stencil: mark the triangle, then count the square where the stencil is 1
                setup();
                api->SetStencilEnable(true);
                api->SetStencilCompareFunction(STENCILCOMPARISONFUNCTION_ALWAYS);
                api->SetStencilPassOperation(STENCILOPERATION_REPLACE);
                api->SetStencilFailOperation(STENCILOPERATION_KEEP);
                api->SetStencilZFailOperation(STENCILOPERATION_KEEP);
                api->SetStencilReferenceValue(1);
                api->SetStencilTestMask(0xFF); api->SetStencilWriteMask(0xFF);
                tri(3);
                api->SetStencilCompareFunction(STENCILCOMPARISONFUNCTION_EQUAL);
                api->SetStencilPassOperation(STENCILOPERATION_KEEP);
                int inStencil = counted([&] { tri(4); });
                api->SetStencilEnable(false);
                snprintf(d, sizeof d, "%d pixels (the triangle has about 5000)", inStencil);
                Check(inStencil >= 4800 && inStencil <= 5200, "stencil written by one draw limits the next", d);

                // a user clip plane: x <= 50 keeps 3750 of the triangle's pixels
                setup();
                float plane[4] = { -1, 0, 0, -50 };
                api->SetClipPlane(0, plane);
                api->EnableClipPlane(0, true);
                int clipped = counted([&] { tri(3); });
                api->EnableClipPlane(0, false);
                snprintf(d, sizeof d, "%d pixels (3750 expected)", clipped);
                Check(clipped >= 3600 && clipped <= 3900, "user clip plane in world space clips the draw", d);

                // depth override: the square drawn again with depth off still counts; ForceDepthFuncEquals at another z counts nothing
                setup();
                tri(4);
                api->ForceDepthFuncEquals(true);
                int equalOther = counted([&] {
                    IMesh* m = api->GetDynamicMeshEx(mat, g_testFormat, 0, true, nullptr, nullptr);
                    m->SetPrimitiveType(MATERIAL_TRIANGLES);
                    MeshDesc_t md; m->LockMesh(4, 6, md); fill(md, 4, 0.5f);
                    unsigned short q[6] = { 0, 2, 1, 1, 2, 3 };   // clockwise with y up (Ortho as the reference)
                    for (int i = 0; i < 6; i++) md.m_pIndices[i] = unsigned short(md.m_nFirstVertex + q[i]);
                    m->UnlockMesh(4, 6, md); m->Draw(); });
                api->ForceDepthFuncEquals(false);
                setup(); tri(4);                     // the square's depth again (counted() may have cleared it)
                api->ForceDepthFuncEquals(true);
                int equalSame = counted([&] { tri(4); });
                api->ForceDepthFuncEquals(false);
                snprintf(d, sizeof d, "%d pixels at another depth, %d at the same", equalOther, equalSame);
                Check(equalOther == 0 && equalSame == 10000, "ForceDepthFuncEquals passes only equal depth", d);

                // world brushes (gl_rsurf.cpp): indices built into the dynamic mesh against the static world
                // mesh, BeginBatch(that mesh), then BindBatch asks for the dynamic mesh with the world mesh as
                // vertex override and the same dynamic mesh as index override, and DrawBatch draws ranges
                {
                    IMesh* world = dev->CreateStaticMesh(g_testFormat, "world", nullptr);
                    world->SetPrimitiveType(MATERIAL_TRIANGLES);      // CMeshBuilder::Begin sets it
                    { MeshDesc_t md; world->LockMesh(4, 6, md); fill(md, 4, 0); unsigned short q2[6] = { 0, 2, 1, 1, 2, 3 };
                      for (int i = 0; i < 6; i++) md.m_pIndices[i] = q2[i]; world->UnlockMesh(4, 6, md); }
                    setup();
                    {
                        // a static mesh's first upload (its GPU buffer is made then) must fill it
                        int own = counted([&] { world->Draw(); });
                        snprintf(d, sizeof d, "%d pixels (10000 expected)", own);
                        Check(own >= 9900 && own <= 10100, "static mesh drawn from its first upload", d);
                    }
                    setup();
                    IMesh* build = api->GetDynamicMeshEx(mat, 0, 0, false, world, nullptr);
                    build->SetPrimitiveType(MATERIAL_TRIANGLES);
                    MeshDesc_t md; build->LockMesh(0, 6, md);
                    unsigned short q[6] = { 0, 2, 1, 1, 2, 3 };
                    for (int i = 0; i < 6; i++) md.m_pIndices[i] = q[i];
                    build->UnlockMesh(0, 6, md);
                    int direct = counted([&] { build->Draw(0, 6); });
                    snprintf(d, sizeof d, "%d pixels (10000 expected)", direct);
                    Check(direct >= 9900 && direct <= 10100, "dynamic indices over a static mesh's vertices (vertex override)", d);
                    int px = counted([&] {
                        IMesh* batch = api->GetDynamicMeshEx(mat, 0, 0, false, world, build);   // BindBatch
                        batch->Draw(0, 3);                                                     // DrawBatch: first triangle
                        batch = api->GetDynamicMeshEx(mat, 0, 0, false, world, build);         // the next BindBatch
                        batch->Draw(3, 3);                                                     // second triangle
                    });
                    dev->DestroyStaticMesh(world);
                    snprintf(d, sizeof d, "%d pixels (10000 expected)", px);
                    Check(px >= 9900 && px <= 10100, "world batches: indices of the dynamic mesh kept when it is its own index override", d);
                }

                MeshHeapTests(dev, fill, setup, counted);
                {
                    // a range of a large model: its vertices begin past the 65,536 entries of the vertex ID buffer, which the
                    // shaders of this pass do not read
                    const int before = 70000;
                    IMesh* model = dev->CreateStaticMesh(g_testFormat, "large model", nullptr);
                    model->SetPrimitiveType(MATERIAL_TRIANGLES);
                    MeshDesc_t md; model->LockMesh(before + 4, 6, md);
                    fill(md, 4, 0.0f);
                    uint8_t* vertices = reinterpret_cast<uint8_t*>(md.m_pPosition);
                    memcpy(vertices + size_t(before) * md.m_ActualVertexSize, vertices, size_t(4) * md.m_ActualVertexSize);
                    memset(vertices, 0, size_t(before) * md.m_ActualVertexSize);
                    static const unsigned short corners[6] = { 0, 2, 1, 1, 2, 3 };
                    for (int i = 0; i < 6; i++) md.m_pIndices[i] = corners[i];
                    model->UnlockMesh(before + 4, 6, md);
                    Sa12SetMeshBaseVertex(model, before);
                    setup();
                    const int px = counted([&] { model->Draw(0, 6); });
                    dev->DestroyStaticMesh(model);
                    snprintf(d, sizeof d, "%d pixels (10000 expected)", px);
                    Check(px >= 9900 && px <= 10100, "a model's range that begins past vertex 65,536 is drawn", d);
                }
                if (getenv("SA12_BENCH")) MeshHeapBench(dev, fill, setup);

                // a command buffer with every command the shaders emit
                {
                    static uint8_t cb[1024]; static uint8_t sub[64];
                    uint8_t* w = cb;
                    auto put = [&](uint8_t*& q, const void* v, size_t n) { memcpy(q, v, n); q += n; };
                    auto pi = [&](uint8_t*& q, int v) { put(q, &v, 4); };
                    uint8_t* sw = sub; pi(sw, CBCMD_SET_PSHINDEX); pi(sw, 0); pi(sw, CBCMD_END);
                    float c4[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
                    pi(w, CBCMD_SET_PIXEL_SHADER_FLOAT_CONST); pi(w, 10); pi(w, 2); put(w, c4, 32);
                    pi(w, CBCMD_SET_VERTEX_SHADER_FLOAT_CONST); pi(w, 48); pi(w, 1); put(w, c4, 16);
                    pi(w, CBCMD_SETPIXELSHADERFOGPARAMS); pi(w, 31);
                    pi(w, CBCMD_STORE_EYE_POS_IN_PSCONST); pi(w, 40);
                    pi(w, CBCMD_COMMITPIXELSHADERLIGHTING); pi(w, 20);
                    pi(w, CBCMD_SETPIXELSHADERSTATEAMBIENTLIGHTCUBE); pi(w, 4);
                    pi(w, CBCMD_SETAMBIENTCUBEDYNAMICSTATEVERTEXSHADER);
                    float fs = 1.0f; pi(w, CBCMD_SET_DEPTH_FEATHERING_CONST); pi(w, 13); put(w, &fs, 4);
                    pi(w, CBCMD_BIND_SHADERAPI_TEXTURE_HANDLE); pi(w, 0); ShaderAPITextureHandle_t none = 0; put(w, &none, sizeof none);
                    pi(w, CBCMD_JSR); uint8_t* sp = sub; put(w, &sp, sizeof sp);
                    pi(w, CBCMD_SET_VSHINDEX); pi(w, 0);
                    pi(w, 2004); pi(w, 0); pi(w, 1);     // GMod: point filtering on sampler 0
                    pi(w, CBCMD_END);
                    int before = g_badLog;
                    api->ExecuteCommandBuffer(cb);
                    Check(g_badLog == before, "a command buffer with every shader command runs to its end");
                }

                // GMod's OverrideBlend: ZERO/ZERO blacks out the square over a cleared colour, then releases
                {
                    int bw = 0, bh = 0; dev->GetBackBufferDimensions(bw, bh);
                    std::vector<uint8_t> img(size_t(bw) * bh * 4);
                    auto black = [&]() {
                        api->ReadPixels(0, 0, bw, bh, img.data(), IMAGE_FORMAT_RGBA8888);
                        int n = 0;
                        for (size_t i = 0; i < img.size(); i += 4) n += img[i] == 0 && img[i + 1] == 0 && img[i + 2] == 0;
                        return n;
                    };
                    api->ClearColor3ub(10, 20, 30);
                    setup();
                    api->OverrideBlend(true, true, SHADER_BLEND_ZERO, SHADER_BLEND_ZERO, SHADER_BLEND_OP_ADD);
                    api->OverrideBlendAlpha(true, true, SHADER_BLEND_ONE, SHADER_BLEND_ZERO, SHADER_BLEND_OP_ADD);
                    tri(4);
                    int over = black();
                    api->OverrideBlend(false, false, 0, 0, 0);
                    api->OverrideBlendAlpha(false, false, 0, 0, 0);
                    setup();
                    api->OverrideBlend(true, true, SHADER_BLEND_ONE, SHADER_BLEND_ONE, SHADER_BLEND_OP_ADD);   // additive: the cleared colour stays (the material is black)
                    tri(4);
                    int off = black();
                    api->OverrideBlend(false, false, 0, 0, 0);
                    snprintf(d, sizeof d, "%d black pixels with ZERO/ZERO, %d with ONE/ONE", over, off);
                    Check(over >= 9900 && over <= 10100 && off < 100, "OverrideBlend and OverrideBlendAlpha", d);
                }
                // GMod's FlashlightState_t (0x98 bytes) comes back whole, its extra tail included
                {
                    alignas(16) uint8_t fl[0x98];
                    for (int i = 0; i < 0x98; i++) fl[i] = uint8_t(i * 7 + 1);
                    VMatrix m; for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) m.m[r][c] = float(r * 4 + c + 1); VMatrix got; ITexture* dt = nullptr;
                    api->SetFlashlightStateEx(*reinterpret_cast<FlashlightState_t*>(fl), m, nullptr);
                    const FlashlightState_t& back = api->GetFlashlightStateEx(got, &dt);
                    Check(memcmp(&back, fl, 0x98) == 0, "FlashlightState_t round trip with GMod's 0x98 bytes");
                    Check(memcmp(&got, &m, sizeof m) == 0, "flashlight world-to-texture matrix round trip");
                }
                // The normalisation cube maps (stock materialsystem.dll makes "normalize" and "normalizesigned"): every texel a
                // unit vector whose cube lookup, by Direct3D's face selection, lands on that same texel. Bound by id, the shader
                // API makes them when the material system binds nothing (flashlight_ps20b reads one on sampler 2).
                {
                    const int size = sa12::NormalizationCubeSize;
                    std::vector<uint8_t> face(size_t(size) * size * 4);
                    int wrong[2] = {};
                    for (int isSigned = 0; isSigned < 2; isSigned++)
                        for (int f = 0; f < 6; f++)
                        {
                            sa12::FillNormalizationCubeFace(f, size, isSigned != 0, face.data());
                            for (int y = 0; y < size; y++)
                                for (int x = 0; x < size; x++)
                                {
                                    const uint8_t* t = &face[(size_t(y) * size + x) * 4];
                                    float r[3];
                                    for (int c = 0; c < 3; c++)
                                        r[c] = isSigned ? int8_t(t[c]) / 127.0f : t[2 - c] / 255.0f * 2.0f - 1.0f;
                                    const float length = sqrtf(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
                                    const float ax = fabsf(r[0]), ay = fabsf(r[1]), az = fabsf(r[2]);
                                    int lf; float sc, tc, ma;
                                    if (ax >= ay && ax >= az) { ma = ax; lf = r[0] > 0 ? 0 : 1; sc = r[0] > 0 ? -r[2] : r[2]; tc = -r[1]; }
                                    else if (ay >= az) { ma = ay; lf = r[1] > 0 ? 2 : 3; sc = r[0]; tc = r[1] > 0 ? r[2] : -r[2]; }
                                    else { ma = az; lf = r[2] > 0 ? 4 : 5; sc = r[2] > 0 ? r[0] : -r[0]; tc = -r[1]; }
                                    const int lx = int((sc / ma + 1.0f) * 0.5f * size), ly = int((tc / ma + 1.0f) * 0.5f * size);
                                    const bool alphaOk = isSigned ? t[3] == 0 : t[3] == 255;
                                    if (fabsf(length - 1.0f) > 0.02f || lf != f || lx != x || ly != y || !alphaOk) wrong[isSigned]++;
                                }
                        }
                    char nd[96]; snprintf(nd, sizeof nd, "%d unsigned and %d signed texels off", wrong[0], wrong[1]);
                    Check(wrong[0] == 0 && wrong[1] == 0, "normalisation cube maps: each texel is the unit direction it is looked up by", nd);
                    g_standardTextureLog.clear();
                    api->BindStandardTexture(SHADER_SAMPLER2, TEXTURE_NORMALIZATION_CUBEMAP);
                    api->BindStandardTexture(SHADER_SAMPLER5, TEXTURE_NORMALIZATION_CUBEMAP_SIGNED);
                    api->BindTexture(SHADER_SAMPLER2, 0);
                    api->BindTexture(SHADER_SAMPLER5, 0);
                    Check(g_standardTextureLog.find("bound [gthruster64 normalize] 32x32") != std::string::npos
                              && g_standardTextureLog.find("bound [gthruster64 normalizesigned] 32x32") != std::string::npos,
                          "TEXTURE_NORMALIZATION_CUBEMAP and _SIGNED bind 32x32 cube maps", g_standardTextureLog.c_str());
                }
                // vertex layouts (our ComputeVertexDesc, from GMod's shaderapidx9 0x5A60, gmod-structs.md §1-2)
                {
                    alignas(16) static unsigned char vb[256];
                    auto off = [&](const void* p) { return int(static_cast<const unsigned char*>(p) - vb); };
                    MeshDesc_t d{};
                    // position, normal, color, 2D texcoord 0: 12+12+4+8 = 36 bytes, rounded to 48
                    api->ComputeVertexDescription(vb, VertexFormat_t(0x1 | 0x2 | 0x4 | (2ull << 17)), d);
                    Check(d.m_ActualVertexSize == 48 && off(d.m_pPosition) == 0 && off(d.m_pNormal) == 12 && off(d.m_pColor) == 24 &&
                          off(d.m_pTexCoord[0]) == 28 && d.m_VertexSize_Position == 48 && d.m_VertexSize_TexCoord[0] == 48 &&
                          d.m_VertexSize_Specular == 0 && d.m_VertexSize_TexCoord[1] == 0 && d.m_CompressionType == VERTEX_COMPRESSION_NONE,
                          "vertex layout: position, normal, color, texcoord 0 (48 bytes)");
                    // compressed, two bone weights with indices, user data 4 (inside the normal): 12+4+4+4+8 = 32
                    api->ComputeVertexDescription(vb, VertexFormat_t(0x1 | 0x2 | 0x80 | 0x400 | (2ull << 11) | (4ull << 14) | (2ull << 17)), d);
                    Check(d.m_ActualVertexSize == 32 && off(d.m_pBoneWeight) == 12 && off(d.m_pBoneMatrixIndex) == 16 && off(d.m_pNormal) == 20 &&
                          off(d.m_pTexCoord[0]) == 24 && d.m_VertexSize_UserData == 0 && d.m_NumBoneWeights == 2 &&
                          d.m_CompressionType == VERTEX_COMPRESSION_ON, "vertex layout: compressed, bones, user data in the normal");
                    // exact format keeps 28 bytes; wrinkle sits right after the position
                    api->ComputeVertexDescription(vb, VertexFormat_t(0x1 | 0x40 | 0x2 | 0x200), d);
                    Check(d.m_ActualVertexSize == 28 && off(d.m_pWrinkle) == 12 && off(d.m_pNormal) == 16, "vertex layout: exact format, wrinkle");
                    // tangents and 3D texcoord 1 after texcoord 0, uncompressed user data 2 last
                    api->ComputeVertexDescription(vb, VertexFormat_t(0x1 | 0x10 | 0x20 | (2ull << 14) | (2ull << 17) | (3ull << 20)), d);
                    Check(off(d.m_pTexCoord[1]) == 20 && off(d.m_pTangentS) == 32 && off(d.m_pTangentT) == 44 && off(d.m_pUserData) == 56 &&
                          d.m_ActualVertexSize == 64, "vertex layout: texcoords, tangents, user data");
                }
                // fixed-function materials (DrawFlags, no shaders): the stage setup of the reference
                {
                    int bw = 0, bh = 0; dev->GetBackBufferDimensions(bw, bh);
                    std::vector<uint8_t> img(size_t(bw) * bh * 4);
                    auto count = [&](int r, int g, int b) {
                        api->ReadPixels(0, 0, bw, bh, img.data(), IMAGE_FORMAT_RGBA8888);
                        int n = 0;
                        for (size_t i = 0; i < img.size(); i += 4)
                            n += abs(img[i] - r) <= 2 && abs(img[i + 1] - g) <= 2 && abs(img[i + 2] - b) <= 2;
                        return n;
                    };
                    StateSnapshot_t keep = g_testSnap;
                    VertexFormat_t keepFormat = g_testFormat;
                    // vertex colour (white) times the constant colour
                    shadow->SetDefaultState();
                    shadow->DrawFlags(SHADER_DRAW_POSITION | SHADER_DRAW_COLOR);
                    shadow->EnableConstantColor(true);
                    g_testSnap = api->TakeSnapshot();
                    VertexFormat_t ffFormat = api->ComputeVertexFormat(1, &g_testSnap);
                    api->ClearColor3ub(0, 0, 0);
                    setup();
                    api->Color4ub(255, 0, 0, 255);
                    tri(4);
                    int red = count(255, 0, 0);
                    // a texture modulated by the vertex colour
                    ShaderAPITextureHandle_t green = api->CreateTexture(4, 4, 1, IMAGE_FORMAT_RGBA8888, 1, 1, 0, "ffgreen", "test");
                    {
                        uint8_t px[4 * 4 * 4];
                        for (int i = 0; i < 16; i++) { px[i * 4] = 0; px[i * 4 + 1] = 200; px[i * 4 + 2] = 0; px[i * 4 + 3] = 255; }
                        api->ModifyTexture(green);
                        api->TexImage2D(0, 0, IMAGE_FORMAT_RGBA8888, 0, 4, 4, IMAGE_FORMAT_RGBA8888, false, px);
                    }
                    shadow->SetDefaultState();
                    shadow->DrawFlags(SHADER_DRAW_POSITION | SHADER_DRAW_COLOR | SHADER_DRAW_TEXCOORD0);
                    shadow->EnableTexture(SHADER_SAMPLER0, true);
                    g_testSnap = api->TakeSnapshot();
                    setup();
                    api->BindTexture(SHADER_SAMPLER0, green);
                    tri(4);
                    int tex = count(0, 200, 0);
                    api->BindTexture(SHADER_SAMPLER0, 0);
                    // a custom stage: SELECTARG1 of the constant colour, then ADD of the vertex colour times 0
                    shadow->SetDefaultState();
                    shadow->DrawFlags(SHADER_DRAW_POSITION | SHADER_DRAW_COLOR);
                    shadow->EnableCustomPixelPipe(true);
                    shadow->CustomTextureStages(1);
                    shadow->CustomTextureOperation(SHADER_TEXTURE_STAGE0, SHADER_TEXCHANNEL_COLOR, SHADER_TEXOP_SELECTARG1, SHADER_TEXARG_CONSTANTCOLOR, SHADER_TEXARG_NONE);
                    shadow->CustomTextureOperation(SHADER_TEXTURE_STAGE0, SHADER_TEXCHANNEL_ALPHA, SHADER_TEXOP_SELECTARG1, SHADER_TEXARG_CONSTANTCOLOR, SHADER_TEXARG_NONE);
                    g_testSnap = api->TakeSnapshot();
                    setup();
                    api->Color4ub(0, 0, 255, 255);
                    tri(4);
                    int blue = count(0, 0, 255);
                    // sRGB writes: the same constant colour (128) through the sRGB view comes out about 188
                    shadow->SetDefaultState();
                    shadow->DrawFlags(SHADER_DRAW_POSITION | SHADER_DRAW_COLOR);
                    shadow->EnableConstantColor(true);
                    shadow->EnableSRGBWrite(true);
                    g_testSnap = api->TakeSnapshot();
                    setup();
                    api->Color4ub(128, 128, 128, 255);
                    tri(4);
                    int srgbOn = count(188, 188, 188);
                    shadow->EnableSRGBWrite(false);
                    g_testSnap = api->TakeSnapshot();
                    setup();
                    tri(4);
                    int srgbOff = count(128, 128, 128);
                    {
                        char ds[96]; snprintf(ds, sizeof ds, "%d pixels at 188 with sRGB writes, %d at 128 without", srgbOn, srgbOff);
                        Check(srgbOn >= 9900 && srgbOn <= 10100 && srgbOff >= 9900 && srgbOff <= 10100, "sRGB writes go through the sRGB view (D3DRS_SRGBWRITEENABLE)", ds);
                    }
                    api->Color4ub(255, 255, 255, 255);
                    dev->Present();
                    api->DeleteTexture(green);
                    g_testSnap = keep; g_testFormat = keepFormat;
                    uint64_t draws = 0, pipes = 0, skipped = 0; const char* why = "";
                    Sa12DrawStats(&draws, &pipes, &skipped, &why);
                    snprintf(d, sizeof d, "constant x vertex %d red, texture x vertex %d green, custom stage %d blue (each 10000); format %s",
                             red, tex, blue, (ffFormat & VERTEX_COLOR) ? "with colour" : "without colour");
                    Check(red >= 9900 && red <= 10100 && tex >= 9900 && tex <= 10100 && blue >= 9900 && blue <= 10100 && (ffFormat & VERTEX_COLOR),
                          "fixed-function materials draw as D3D9's texture stages", d);
                }
                // multiple render targets: target 1 is cleared with target 0 and bound with it for draws
                {
                    ShaderAPITextureHandle_t ra = api->CreateTexture(128, 128, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "mrt0", "test");
                    ShaderAPITextureHandle_t rb = api->CreateTexture(128, 128, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "mrt1", "test");
                    api->SetRenderTargetEx(0, ra, SHADER_RENDERTARGET_DEPTHBUFFER);
                    api->SetRenderTargetEx(1, rb, SHADER_RENDERTARGET_DEPTHBUFFER);
                    api->ClearColor3ub(40, 50, 60);
                    api->ClearBuffers(true, true, true, 128, 128);
                    api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->Ortho(0, 0, 128, 128, -1, 1);
                    api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity();
                    api->MatrixMode(MATERIAL_MODEL); api->LoadIdentity();
                    tri(3);
                    api->SetRenderTargetEx(1, 0, 0);
                    api->SetRenderTarget(rb, SHADER_RENDERTARGET_DEPTHBUFFER);
                    uint8_t px[4] = {};
                    api->ReadPixels(120, 4, 1, 1, px, IMAGE_FORMAT_RGBA8888);
                    api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
                    dev->Present();
                    api->DeleteTexture(ra); api->DeleteTexture(rb);
                    snprintf(d, sizeof d, "target 1 reads (%d, %d, %d) after the clear", px[0], px[1], px[2]);
                    Check(abs(px[0] - 40) <= 2 && abs(px[1] - 50) <= 2 && abs(px[2] - 60) <= 2, "multiple render targets: cleared and drawn with target 0", d);
                }
                // GMod's filter and border overrides reach the sampler (validation checks the descriptors)
                {
                    ShaderAPITextureHandle_t ft = api->CreateTexture(8, 8, 1, IMAGE_FORMAT_RGBA8888, 4, 1, 0, "filter", "test");
                    setup();
                    api->BindTexture(Sampler_t(0), ft);
                    api->OverrideTextureFilter(true, 1); api->OverrideTextureFilter(false, 3);
                    api->SetSamplerBorderAddressing(0);
                    tri(4);
                    api->OverrideTextureFilter(true, 0); api->OverrideTextureFilter(false, 0);
                    api->BindTexture(Sampler_t(0), 0);
                    tri(4);
                    dev->Present();
                    api->DeleteTexture(ft);
                    Check(true, "OverrideTextureFilter and SetSamplerBorderAddressing draw");
                }

                // ReadPixels submits the frame's work so far and waits. What the frame records after it must
                // not reuse memory the rest of the frame reads, and a buffer replaced after it lives until
                // the whole frame is done. (A game session ended in a GPU hang with three such submits in
                // each of its last frames.)
                {
                    uint64_t bad0 = 0, bad1 = 0, n0 = 0, n1 = 0;
                    Sa12ConstantCheck(true, &n0, &bad0, nullptr, nullptr);
                    setup();
                    uint8_t one[4];
                    for (int k = 0; k < 3; k++) tri(4);
                    api->ReadPixels(0, 0, 1, 1, one, IMAGE_FORMAT_RGBA8888);
                    for (int k = 0; k < 12; k++) tri(4);
                    Sa12ConstantCheck(true, &n1, &bad1, nullptr, nullptr);
                    snprintf(d, sizeof d, "%llu of %llu draws read other values than were set", (unsigned long long)(bad1 - bad0), (unsigned long long)(n1 - n0));
                    Check(n1 > n0 && bad1 == bad0, "constants stay intact after a submit within the frame", d);

                    auto square = [&](IMesh* m, int nv)
                    {
                        m->SetPrimitiveType(MATERIAL_TRIANGLES);
                        MeshDesc_t md; m->LockMesh(nv, 6, md);
                        fill(md, 4, 0);
                        unsigned short q[6] = { 0, 2, 1, 1, 2, 3 };
                        for (int i = 0; i < 6; i++) md.m_pIndices[i] = unsigned short(md.m_nFirstVertex + q[i]);
                        m->UnlockMesh(nv, 6, md);
                        m->Draw();
                    };
                    IMesh* grown = dev->CreateStaticMesh(g_testFormat, "grown", nullptr);
                    setup();
                    square(grown, 4);
                    api->ReadPixels(0, 0, 1, 1, one, IMAGE_FORMAT_RGBA8888);
                    grown->Draw();
                    square(grown, 400);                  // larger: a new buffer; the draw above reads the old one
                    uint64_t newest = 0, pending = 0;
                    Sa12RetireFences(&newest, &pending);
                    snprintf(d, sizeof d, "kept until fence %llu, the frame signals %llu", (unsigned long long)newest, (unsigned long long)pending);
                    Check(newest >= pending, "a buffer replaced after a submit within the frame lives until the frame is done", d);
                    dev->Present();
                    dev->DestroyStaticMesh(grown);

                    // a loop runs at most 255 times, as Direct3D 9's integer registers allow
                    int loops[4] = { 0x7FFFFFFF, 0, 1, 0 }, none[4] = { 0, 0, 0, 0 }, got = 0;
                    api->SetIntegerVertexShaderConstant(3, loops, 1, true);
                    got = Sa12LoopCount(3);
                    api->SetIntegerVertexShaderConstant(3, none, 1, true);
                    snprintf(d, sizeof d, "2147483647 asked, %d kept", got);
                    Check(got == 255, "loop counts are limited to 255", d);
                }

                // A query result asked with flush is submitted, not waited for (D3DGETDATA_FLUSH), and one
                // whose frame was presented needs no submit at all. The frame goes on in its upload memory.
                {
                    uint64_t s0[5], s1[5], s2[5];
                    setup();
                    ShaderAPIOcclusionQuery_t q = api->CreateOcclusionQueryObject();
                    api->BeginOcclusionQueryDrawing(q); tri(4); api->EndOcclusionQueryDrawing(q);
                    double w0 = Sa12Submits(s0);
                    int asked = 0, n;
                    while ((n = api->OcclusionQuery_GetNumPixelsRendered(q, true)) == OCCLUSION_QUERY_RESULT_PENDING) asked++;
                    double w1 = Sa12Submits(s1);
                    for (int k = 0; k < 12; k++) tri(4);
                    uint8_t in[4] = {}, out[4] = {};
                    api->ReadPixels(50, 550, 1, 1, in, IMAGE_FORMAT_RGBA8888); api->ReadPixels(400, 300, 1, 1, out, IMAGE_FORMAT_RGBA8888);
                    snprintf(d, sizeof d, "%d pixels, %llu submit, %.3f ms waited inside, pending %d times; drawn (%d, %d, %d), beside it (%d, %d, %d)", n, (unsigned long long)(s1[0] - s0[0]), w1 - w0, asked,
                             in[0], in[1], in[2], out[0], out[1], out[2]);
                    Check(n >= 9900 && n <= 10100 && s1[0] - s0[0] == 1 && w1 == w0 && memcmp(in, out, 3) != 0, "a query asked with flush is submitted without waiting", d);

                    setup();
                    api->BeginOcclusionQueryDrawing(q); tri(4); api->EndOcclusionQueryDrawing(q);
                    dev->Present();
                    setup(); tri(4);
                    Sa12Submits(s1);
                    while ((n = api->OcclusionQuery_GetNumPixelsRendered(q, true)) == OCCLUSION_QUERY_RESULT_PENDING) {}
                    Sa12Submits(s2);
                    snprintf(d, sizeof d, "%d pixels, %llu submits", n, (unsigned long long)(s2[0] - s1[0]));
                    Check(n >= 9900 && n <= 10100 && s2[0] == s1[0], "a query of a presented frame needs no submit", d);

                    // ReleaseResources waits for the GPU: recorded work must run before its fence passes
                    setup();
                    api->BeginOcclusionQueryDrawing(q); tri(3); api->EndOcclusionQueryDrawing(q);
                    dev->ReleaseResources();
                    n = api->OcclusionQuery_GetNumPixelsRendered(q, false);
                    snprintf(d, sizeof d, "%d pixels (the triangle has about 5000)", n);
                    Check(n > 4800 && n < 5200, "waiting for the GPU within a frame runs what is recorded", d);
                    api->DestroyOcclusionQueryObject(q);
                    dev->Present();
                }

                // SA12_LOSE=1: the card is lost here; the process reports it and ends with code 1
                if (getenv("SA12_LOSE"))
                {
                    setup(); tri(4);
                    fflush(stdout); setvbuf(stdout, nullptr, _IONBF, 0);   // the process ends without flushing
                    Sa12LoseDevice();
                    for (int k = 0; k < 4; k++) { tri(4); dev->Present(); }
                    Check(false, "a lost device ends the process");
                }

                // passes without a pixel shader (WriteZ, DepthWrite, Occlusion, WriteStencil): D3D9 drew
                // them with its fixed-function pixel stage and colour writes off, so they write depth
                // only. Skipped before (226 draws a frame in game); now the depth they write limits a
                // later draw at the same depth with ForceDepthFuncEquals, and no colour is written.
                {
                    StateSnapshot_t keep = g_testSnap;
                    shadow->SetDefaultState();
                    shadow->EnableColorWrites(false);
                    shadow->EnableAlphaWrites(false);
                    shadow->SetVertexShader("writez_vs20", 0);
                    shadow->VertexShaderVertexFormat(VERTEX_POSITION | VERTEX_FORMAT_COMPRESSED, 1, nullptr, 0);
                    StateSnapshot_t writez = api->TakeSnapshot();
                    int bw = 0, bh = 0; dev->GetBackBufferDimensions(bw, bh);
                    std::vector<uint8_t> img(size_t(bw) * bh * 4);
                    auto run = [&](bool on, int& black, uint64_t& skippedNow) {
                        Sa12SetSwitches(true, on, true);
                        uint64_t dr0 = 0, ps0 = 0, sk0 = 0; const char* e0 = "";
                        Sa12DrawStats(&dr0, &ps0, &sk0, &e0);
                        api->ClearColor3ub(0, 0, 0);
                        setup();
                        g_testSnap = writez;
                        tri(4);
                        g_testSnap = keep;
                        api->ReadPixels(0, 0, bw, bh, img.data(), IMAGE_FORMAT_RGBA8888);
                        black = 0;
                        for (size_t i = 0; i < img.size(); i += 4) black += img[i] == 0 && img[i + 1] == 0 && img[i + 2] == 0;
                        uint64_t dr1 = 0, ps1 = 0, sk1 = 0; const char* e1 = "";
                        Sa12DrawStats(&dr1, &ps1, &sk1, &e1);
                        skippedNow = sk1 - sk0;
                        api->ForceDepthFuncEquals(true);
                        int n = counted([&] { tri(4); });
                        api->ForceDepthFuncEquals(false);
                        return n;
                    };
                    int blackOn = 0, blackOff = 0; uint64_t skOn = 0, skOff = 0;
                    int off = run(false, blackOff, skOff);
                    int on = run(true, blackOn, skOn);
                    snprintf(d, sizeof d, "%d pixels at its depth (10000 expected), %d of %d unchanged, %llu skipped; switched off: %d pixels, %llu skipped",
                             on, blackOn, bw * bh, (unsigned long long)skOn, off, (unsigned long long)skOff);
                    Check(on == 10000 && blackOn == bw * bh && skOn == 0 && off == 0 && skOff == 1,
                          "a vertex shader without pixel shader (WriteZ) draws depth only, as D3D9's fixed-function pixel stage with colour writes off", d);
                    dev->Present();
                }
                // Passes over the same surface with different shaders (the flashlight and other light
                // passes over the first pass) are drawn where the depth is equal or nearer. D3D9 drivers
                // gave the same position for the same arithmetic in every shader; D3D12 only promises it
                // for positions computed as "precise" (sm3hlsl.h). A tilted wall of small triangles in
                // perspective, drawn with one shader, then with another where the depth is equal.
                {
                    StateSnapshot_t keep = g_testSnap;
                    struct Pass { const char* vs; int vsStatic; const char* ps; int psStatic; };
                    static const Pass passes[] = {
                        { "lightmappedgeneric_vs30", 0, "lightmappedgeneric_ps30", 0 }, { "lightmappedgeneric_vs30", 96, "lightmappedgeneric_ps30", 221952 },
                        { "lightmappedgeneric_vs30", 608, "lightmappedgeneric_ps30", 7299840 }, { "flashlight_vs30", 0, "flashlight_ps30", 0 }, { "flashlight_vs20", 0, "flashlight_ps20b", 0 },
                        { "vertexlit_and_unlit_generic_vs20", 0, "vertexlit_and_unlit_generic_ps20b", 0 }, { "vertexlit_and_unlit_generic_vs30", 0, "vertexlit_and_unlit_generic_ps30", 0 },
                        { "vertexlit_and_unlit_generic_bump_vs20", 0, "vertexlit_and_unlit_generic_bump_ps20b", 0 }, { "writez_vs20", 0, nullptr, 0 }, { "depthwrite_vs20", 0, nullptr, 0 } };
                    auto* sm2 = Sa12Shaders();
                    std::vector<StateSnapshot_t> snaps; std::vector<std::string> names;
                    for (const Pass& q : passes)
                    {
                        if (!sm2->Has(q.vs, false) || (q.ps && !sm2->Has(q.ps, true))) { printf("  (not in this game: %s)\n", q.vs); continue; }
                        shadow->SetDefaultState();
                        if (!q.ps) { shadow->EnableColorWrites(false); shadow->EnableAlphaWrites(false); }
                        shadow->SetVertexShader(q.vs, q.vsStatic);
                        if (q.ps) shadow->SetPixelShader(q.ps, q.psStatic);
                        int tc1[2] = { 2, 2 };
                        shadow->VertexShaderVertexFormat(VERTEX_POSITION, 2, tc1, 0);
                        snaps.push_back(api->TakeSnapshot()); names.push_back(std::string(q.vs) + " " + std::to_string(q.vsStatic));
                    }
                    for (ULONGLONG until = GetTickCount64() + 180000; !sm2->Idle() && GetTickCount64() < until;) Sleep(5);
                    constexpr int G = 40;
                    auto wall = [&] {
                        IMesh* m = api->GetDynamicMeshEx(mat, g_testFormat, 0, true, nullptr, nullptr);
                        m->SetPrimitiveType(MATERIAL_TRIANGLES);
                        MeshDesc_t md; m->LockMesh((G + 1) * (G + 1), G * G * 6, md);
                        for (int i = 0; i < (G + 1) * (G + 1); i++)
                        {
                            float* v = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(md.m_pPosition) + i * md.m_VertexSize_Position);
                            float u = float(i % (G + 1)), w2 = float(i / (G + 1));
                            v[0] = 1017.3f + u * 13.7f + w2 * 1.13f; v[1] = -2311.9f + w2 * 11.9f; v[2] = 77.7f + u * 3.31f + w2 * 2.17f;
                        }
                        int n = 0;
                        for (int y = 0; y < G; y++)
                            for (int x = 0; x < G; x++)
                            {
                                int v0 = md.m_nFirstVertex + y * (G + 1) + x;
                                for (int k : { v0, v0 + G + 1, v0 + 1, v0 + 1, v0 + G + 1, v0 + G + 2 }) md.m_pIndices[n++] = unsigned short(k);
                            }
                        m->UnlockMesh((G + 1) * (G + 1), G * G * 6, md);
                        m->Draw();
                    };
                    // worst share of pixels a second shader draws at another depth
                    int covered = 0, worst = 0, pairs = 0, off = 0; std::string worstName;
                    for (size_t i = 0; i < snaps.size(); i++)
                        for (size_t j = 0; j < snaps.size(); j++)
                        {
                            auto view = [&] {
                                setup();
                                api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->PerspectiveX(75, 800.0 / 600, 7, 28378);
                                api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity();
                                api->Rotate(17.3f, 1, 0, 0); api->Rotate(31.7f, 0, 1, 0); api->Translate(-1270.0f, 2080.0f, -900.0f);
                                g_testSnap = snaps[i];
                            };
                            view();
                            int all = counted(wall);
                            view();
                            wall();                      // the depth again: counted() ends the frame and clears it
                            g_testSnap = snaps[j];
                            api->ForceDepthFuncEquals(true);
                            int eq = counted(wall);
                            api->ForceDepthFuncEquals(false);
                            covered = (std::max)(covered, all);
                            pairs++;
                            if (all - eq) off++;
                            if (getenv("SA12_DEPTH")) printf("    %-42s then %-42s %7d of %7d at equal depth\n", names[i].c_str(), names[j].c_str(), eq, all);
                            if (all - eq > worst) { worst = all - eq; worstName = names[i] + " then " + names[j]; }
                        }
                    g_testSnap = keep;
                    snprintf(d, sizeof d, "%d of %d shader pairs differ, at worst %d of %d pixels", off, pairs, worst, covered);
                    Check(covered > 20000 && off == 0, "every shader gives a vertex the same depth (no z-fighting between passes)", (std::string(d) + (worst ? ": " + worstName : "")).c_str());
                    dev->Present();
                }
                // constant buffers reused while the registers a shader reads are unchanged: the same
                // pixels with reuse on and off, and (checked for every draw of the test) the same
                // values in each draw's buffers as in the register file
                {
                    int bw = 0, bh = 0; dev->GetBackBufferDimensions(bw, bh);
                    auto scene = [&](bool reuse, std::vector<uint8_t>& out, uint64_t& made, uint64_t& kept) {
                        Sa12SetSwitches(reuse, true, true);
                        uint64_t u0 = 0, r0 = 0, u1 = 0, r1 = 0;
                        Sa12ConstantCheck(!getenv("SA12_BENCH"), nullptr, nullptr, &u0, &r0);
                        api->ClearColor3ub(40, 50, 60);
                        setup();
                        g_materialConsts = true;
                        for (int k = 0; k < 6; k++)
                        {
                            // a register no shader of the scene reads, one the vertex shader reads, the model
                            // matrix, and two passes with nothing changed in between
                            float hi[4] = { float(k), 0, 0, 0 };
                            api->SetVertexShaderConstant(220, hi, 1);
                            api->MatrixMode(MATERIAL_MODEL); api->LoadIdentity(); api->Translate(float(k * 110), float((k & 1) * 120), 0);
                            tri(k & 1 ? 3 : 4);
                            tri(k & 1 ? 3 : 4);
                        }
                        api->MatrixMode(MATERIAL_MODEL); api->LoadIdentity();
                        g_materialConsts = false;
                        out.resize(size_t(bw) * bh * 4);
                        api->ReadPixels(0, 0, bw, bh, out.data(), IMAGE_FORMAT_RGBA8888);
                        Sa12ConstantCheck(!getenv("SA12_BENCH"), nullptr, nullptr, &u1, &r1);
                        made = u1 - u0; kept = r1 - r0;
                        dev->Present();
                    };
                    std::vector<uint8_t> a, b;
                    uint64_t madeOn = 0, keptOn = 0, madeOff = 0, keptOff = 0;
                    scene(false, a, madeOff, keptOff);
                    scene(true, b, madeOn, keptOn);
                    size_t diff = 0, lit = 0;
                    for (size_t i = 0; i < a.size(); i += 4) { diff += memcmp(&a[i], &b[i], 3) != 0; lit += a[i] != 40 || a[i + 1] != 50 || a[i + 2] != 60; }
                    snprintf(d, sizeof d, "%zu pixels differ (%zu drawn); buffers made: %llu with reuse (%llu reused), %llu without",
                             diff, lit, (unsigned long long)madeOn, (unsigned long long)keptOn, (unsigned long long)madeOff);
                    Check(diff == 0 && lit > 40000 && keptOn > 0 && madeOn < madeOff, "constant buffers reused while unchanged: the same image as uploading every draw", d);
                }

                // lights and the ambient cube, then a draw
                LightDesc_t l; memset(&l, 0, sizeof l);
                l.m_Type = MATERIAL_LIGHT_SPOT; l.m_Color.Init(1, 1, 1); l.m_Theta = 0.5f; l.m_Phi = 1.0f; l.m_Attenuation0 = 1;
                api->SetLight(0, l);
                l.m_Type = MATERIAL_LIGHT_DIRECTIONAL; api->SetLight(1, l);
                Vector4D cube[6]; for (auto& c : cube) c.Init(0.2f, 0.2f, 0.2f, 0);
                api->SetAmbientLightCube(cube);
                LightState_t ls; api->GetDX9LightState(&ls);
                snprintf(d, sizeof d, "%d lights, ambient %d", ls.m_nNumLights, ls.m_bAmbientLight ? 1 : 0);
                Check(ls.m_nNumLights == 2 && ls.m_bAmbientLight, "lights and ambient cube", d);
                api->DisableAllLocalLights();
                api->GetDX9LightState(&ls);
                Check(ls.m_nNumLights == 0, "DisableAllLocalLights");

                // the flex mesh: deltas through CMeshBuilder, on stream 2 of a static mesh's draw
                IMesh* fm = api->GetFlexMesh();
                IMesh* model = dev->CreateStaticMesh(g_testFormat, "flexed", nullptr);
                {
                    MeshDesc_t md; model->LockMesh(4, 6, md);
                    fill(md, 4, 0);
                    unsigned short q[6] = { 0, 2, 1, 1, 2, 3 };   // clockwise with y up (Ortho as the reference)
                    for (int i = 0; i < 6; i++) md.m_pIndices[i] = unsigned short(md.m_nFirstVertex + q[i]);
                    model->UnlockMesh(4, 6, md);
                }
                for (int frame = 0; frame < 3; frame++)
                {
                    setup();
                    for (int k = 0; k < 3; k++)
                    {
                        CMeshBuilder mb;
                        int offset = 0;
                        mb.Begin(fm, MATERIAL_HETEROGENOUS, 4, 0, &offset);
                        for (int i = 0; i < 4; i++) { mb.Position3f(0, 0, 0); mb.NormalDelta3f(0, 0, 0); mb.Wrinkle1f(0); mb.AdvanceVertex(); }
                        mb.End(false, false);
                        model->SetFlexMesh(fm, offset);
                        model->Draw();
                    }
                    model->DisableFlexMesh();
                    dev->Present();
                }
                dev->DestroyStaticMesh(model);

                if (getenv("SA12_BENCH")) HeapBench(api, dev);
                readtest::ReadPixelsTests(api, dev);
                if (getenv("SA12_BENCH")) readtest::ReadPixelsBench(api, dev);
                // submission cost: 10,000 draws a frame (static mesh, alternating two textures), calling thread only
                if (getenv("SA12_BENCH"))
                {
                    IMesh* bm = dev->CreateStaticMesh(g_testFormat, "bench", nullptr);
                    { MeshDesc_t md; bm->LockMesh(4, 6, md); fill(md, 4, 0); unsigned short q[6] = { 0, 2, 1, 1, 2, 3 };
                      for (int i = 0; i < 6; i++) md.m_pIndices[i] = unsigned short(md.m_nFirstVertex + q[i]); bm->UnlockMesh(4, 6, md); }
                    ShaderAPITextureHandle_t t1 = api->CreateTexture(4, 4, 1, IMAGE_FORMAT_RGBA8888, 1, 1, 0, "b1", "test");
                    ShaderAPITextureHandle_t t2 = api->CreateTexture(4, 4, 1, IMAGE_FORMAT_RGBA8888, 1, 1, 0, "b2", "test");
                    double best = 1e9;
                    for (int frame = 0; frame < 40; frame++)
                    {
                        setup();
                        LARGE_INTEGER a0, a1, fq; QueryPerformanceCounter(&a0);
                        for (int k = 0; k < 10000; k++) { api->BindTexture(Sampler_t(0), (k & 1) ? t1 : t2); bm->Draw(); }
                        QueryPerformanceCounter(&a1); QueryPerformanceFrequency(&fq);
                        double ms = double(a1.QuadPart - a0.QuadPart) * 1000.0 / double(fq.QuadPart);
                        if (frame >= 5 && ms < best) best = ms;
                        dev->Present();
                    }
                    printf("  bench: 10,000 draws in %.2f ms on the calling thread (best of 35 frames)\n", best);
                    // as in game: a model matrix per draw and the material's constants set again each draw
                    for (int reuse = 0; reuse < 2; reuse++)
                    {
                        Sa12SetSwitches(reuse != 0, true, true);
                        g_materialConsts = true;
                        double bestC = 1e9; uint64_t u0 = 0, r0 = 0, u1 = 0, r1 = 0;
                        uint64_t sp0[7]{}, sp1[7]{}, b0 = 0, b1 = 0;
                        for (int frame = 0; frame < 40; frame++)
                        {
                            setup();
                            if (frame == 39) { Sa12ConstantCheck(false, nullptr, nullptr, &u0, &r0); Sa12DrawSplit(sp0); b0 = Sa12ConstantBytes(); }
                            LARGE_INTEGER a0, a1, fq; QueryPerformanceCounter(&a0);
                            for (int k = 0; k < 10000; k++)
                            {
                                api->BindTexture(Sampler_t(0), (k & 1) ? t1 : t2);
                                if ((k & 3) == 0) { api->MatrixMode(MATERIAL_MODEL); api->LoadIdentity(); api->Translate(float(k % 300), 0, 0); }
                                bm->Draw();
                            }
                            QueryPerformanceCounter(&a1); QueryPerformanceFrequency(&fq);
                            if (frame == 39) { Sa12ConstantCheck(false, nullptr, nullptr, &u1, &r1); Sa12DrawSplit(sp1); b1 = Sa12ConstantBytes(); }
                            double ms = double(a1.QuadPart - a0.QuadPart) * 1000.0 / double(fq.QuadPart);
                            if (frame >= 5 && ms < bestC) bestC = ms;
                            dev->Present();
                        }
                        g_materialConsts = false;
                        api->MatrixMode(MATERIAL_MODEL); api->LoadIdentity();
                        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
                        printf("  bench: 10,000 draws with a model matrix every 4th draw and material constants, constant reuse %s: %.2f ms (best of 35 frames); "
                               "%llu buffers made, %llu reused, %.0f KB constants; targets and textures %.2f ms, recording %.2f ms in the last frame\n",
                               reuse ? "on" : "off", bestC, (unsigned long long)(u1 - u0), (unsigned long long)(r1 - r0), double(b1 - b0) / 1024.0,
                               double(sp1[4] - sp0[4]) * 1000.0 / double(fq.QuadPart), double(sp1[5] - sp0[5]) * 1000.0 / double(fq.QuadPart));
                    }
                    Sa12SetSwitches(true, true, true);
                    api->DeleteTexture(t1); api->DeleteTexture(t2);
                    dev->DestroyStaticMesh(bm);
                }
                int errs2 = Sa12DebugErrors(first, sizeof first);
                snprintf(d4, sizeof d4, "%d messages%s%s", errs2, errs2 > 0 ? ": " : "", errs2 > 0 ? first : "");
                Check(errs2 == 0, "D3D12 validation layer: no errors with dynamic state", d4);
                if (!getenv("SA12_BENCH"))
                {
                    uint64_t checked = 0, bad = 0;
                    Sa12ConstantCheck(false, &checked, &bad, nullptr, nullptr);
                    snprintf(d, sizeof d, "%llu shader stages checked, %llu differ", (unsigned long long)checked, (unsigned long long)bad);
                    Check(checked > 500 && bad == 0, "every draw's constant buffers hold the register file's values for the registers its shaders read", d);
                }

                // viewports are clamped to the current target (CShaderAPIDx8::SetViewports)
                {
                    int bw = 0, bh = 0; dev->GetBackBufferDimensions(bw, bh);
                    ShaderViewport_t big; big.Init(0, 0, 5000, 4000);
                    api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
                    api->SetViewports(1, &big);
                    ShaderViewport_t got; api->GetViewports(&got, 1);
                    ShaderAPITextureHandle_t vrt = api->CreateTexture(64, 32, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "vprt", "test");
                    api->SetRenderTarget(vrt, SHADER_RENDERTARGET_NONE);
                    api->SetViewports(1, &big);
                    ShaderViewport_t gotRt; api->GetViewports(&gotRt, 1);
                    ShaderViewport_t tiny; tiny.Init(2, 3, 10, 12);
                    api->SetViewports(1, &tiny);
                    ShaderViewport_t gotSmall; api->GetViewports(&gotSmall, 1);
                    api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
                    big.Init(0, 0, bw, bh); api->SetViewports(1, &big);
                    api->DeleteTexture(vrt);
                    snprintf(d, sizeof d, "back buffer %dx%d, 64x32 target %dx%d, small %d,%d %dx%d", got.m_nWidth, got.m_nHeight, gotRt.m_nWidth, gotRt.m_nHeight,
                             gotSmall.m_nTopLeftX, gotSmall.m_nTopLeftY, gotSmall.m_nWidth, gotSmall.m_nHeight);
                    Check(got.m_nWidth == bw && got.m_nHeight == bh && gotRt.m_nWidth == 64 && gotRt.m_nHeight == 32
                          && gotSmall.m_nTopLeftX == 2 && gotSmall.m_nTopLeftY == 3 && gotSmall.m_nWidth == 10 && gotSmall.m_nHeight == 12, "viewports clamped to the target", d);
                }

                // the material system (a stand-in IShaderUtil, connected last: the API keeps it):
                // a mode change runs callbacks, release, swap chain reset, restore with the factory
                {
                    static std::string order;
                    static void* restoredApi = nullptr;
                    static MaterialSystem_Config_t cfg;
                    cfg.dxSupportLevel = 90;
                    static void* ut[64];
                    for (auto& e : ut) e = reinterpret_cast<void*>(&FakeZero);
                    struct U
                    {
                        static MaterialSystem_Config_t* __fastcall Config(void*) { return &cfg; }
                        static void __fastcall Release(void*) { order += 'R'; }
                        static void __fastcall Restore(void*, CreateInterfaceFn f, int)
                        {
                            order += 'S';
                            restoredApi = f ? f(SHADERAPI_INTERFACE_VERSION, nullptr) : nullptr;
                            auto* dv = static_cast<IShaderDevice*>(f(SHADER_DEVICE_INTERFACE_VERSION, nullptr));
                            int bw = 0, bh = 0; dv->GetBackBufferDimensions(bw, bh);
                            order += bw == 720 && bh == 400 ? "+" : "-";
                        }
                    };
                    ut[Slot(&IShaderUtil::GetConfig)] = reinterpret_cast<void*>(&U::Config);
                    ut[Slot(&IShaderUtil::ReleaseShaderObjects)] = reinterpret_cast<void*>(&U::Release);
                    ut[Slot(&IShaderUtil::RestoreShaderObjects)] = reinterpret_cast<void*>(&U::Restore);
                    static struct { void** vt; } util{ ut };
                    mgr->Connect([](const char* name, int* rc) -> void* {
                        if (rc) *rc = 0;
                        return !strcmp(name, SHADER_UTIL_INTERFACE_VERSION) ? static_cast<void*>(&util) : nullptr; });
                    mgr->AddModeChangeCallback([] { order += 'C'; });
                    ShaderDeviceInfo_t nm = mode; nm.m_DisplayMode.m_nWidth = 720; nm.m_DisplayMode.m_nHeight = 400;
                    api->ChangeVideoMode(nm);
                    order += 'P';
                    dev->Present();
                    auto* hw = static_cast<IMaterialSystemHardwareConfig*>(sa12::Sa12CreateInterface(MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION, nullptr));
                    int lvl = hw->GetDXSupportLevel();
                    for (int frame = 0; frame < 3; frame++) dev->Present();
                    int errs3 = Sa12DebugErrors(first, sizeof first);
                    snprintf(d, sizeof d, "order %s (C callbacks, R release, S restore, + new size), dx level %d with mat_dxlevel 90, %d validation messages", order.c_str(), lvl, errs3);
                    Check(order == "PCRS+" && restoredApi == api && lvl == 90 && errs3 == 0, "mode change through the material system's release and restore", d);

                    // What each format reads as, without and with an sRGB read. The expected values were
                    // measured with a Direct3D 9 device on an RTX 3060. Direct3D 9 decodes L8, A8L8 and
                    // 16-bit colour too; DXGI has no sRGB view for them.
                    struct Conv      // the material system's converter, for the formats used here
                    {
                        static bool __fastcall Image(void*, unsigned char* src, ImageFormat sf, unsigned char* dst, ImageFormat df, int w, int h, int, int)
                        {
                            if (df != IMAGE_FORMAT_BGRA8888 && df != IMAGE_FORMAT_BGRX8888) return false;
                            for (int i = 0; i < w * h; i++, dst += 4)
                            {
                                uint16_t v; memcpy(&v, src + (sf == IMAGE_FORMAT_I8 ? i & ~1 : i * 2), 2);
                                auto five = [](int c) { return (unsigned char)((c & 31) * 255 / 31); };
                                dst[3] = 255;
                                if (sf == IMAGE_FORMAT_I8) dst[0] = dst[1] = dst[2] = src[i];
                                else if (sf == IMAGE_FORMAT_IA88) { dst[0] = dst[1] = dst[2] = src[i * 2]; dst[3] = src[i * 2 + 1]; }
                                else if (sf == IMAGE_FORMAT_BGR565) { dst[0] = five(v); dst[1] = (unsigned char)((v >> 5 & 63) * 255 / 63); dst[2] = five(v >> 11); }
                                else if (sf == IMAGE_FORMAT_BGRA5551) { dst[0] = five(v); dst[1] = five(v >> 5); dst[2] = five(v >> 10); dst[3] = v >> 15 ? 255 : 0; }
                                else return false;
                            }
                            return true;
                        }
                    };
                    ut[Slot(&IShaderUtil::ConvertImageFormat)] = reinterpret_cast<void*>(&Conv::Image);
                    // not queued: the mesh calls go through
                    auto yes = reinterpret_cast<void*>(+[](void*) { return true; });
                    ut[Slot(&IShaderUtil::OnSetPrimitiveType)] = yes;
                    ut[Slot(static_cast<bool (IShaderUtil::*)(IMesh*, int, int)>(&IShaderUtil::OnDrawMesh))] = yes;
                    ut[Slot(static_cast<bool (IShaderUtil::*)(IMesh*, CPrimList*, int)>(&IShaderUtil::OnDrawMesh))] = yes;
                    StateSnapshot_t keep = g_testSnap;
                    auto textured = [&](bool srgb, bool alphaTest)
                    {
                        shadow->SetDefaultState();
                        shadow->DrawFlags(SHADER_DRAW_POSITION | SHADER_DRAW_COLOR | SHADER_DRAW_TEXCOORD0);
                        shadow->EnableTexture(SHADER_SAMPLER0, true);
                        shadow->EnableSRGBRead(SHADER_SAMPLER0, srgb);
                        shadow->EnableAlphaTest(alphaTest);
                        g_testSnap = api->TakeSnapshot();
                    };
                    auto centre = [&](uint8_t* p)
                    {
                        int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
                        ShaderViewport_t full; full.Init(0, 0, w, h); api->SetViewports(1, &full);
                        api->ClearColor3ub(40, 50, 60);
                        setup();
                        api->Color4ub(255, 255, 255, 255);
                        tri(4);
                        api->ReadPixels(50, h - 50, 1, 1, p, IMAGE_FORMAT_BGRA8888);
                    };
                    static const struct { ImageFormat f; const char* name; int bytes, block; uint8_t px[16]; int linear[3], srgb[3]; } formats[] = {
                        { IMAGE_FORMAT_I8, "I8", 1, 0, { 128 }, { 128, 128, 128 }, { 55, 55, 55 } },
                        { IMAGE_FORMAT_IA88, "IA88", 2, 0, { 128, 64 }, { 128, 128, 128 }, { 55, 55, 55 } },
                        { IMAGE_FORMAT_BGR565, "BGR565", 2, 0, { 0x10, 0x84 }, { 132, 130, 132 }, { 59, 57, 59 } },
                        { IMAGE_FORMAT_BGRA5551, "BGRA5551", 2, 0, { 0x10, 0x42 }, { 132, 132, 132 }, { 59, 59, 59 } },
                        { IMAGE_FORMAT_BGRA8888, "BGRA8888", 4, 0, { 64, 96, 128, 160 }, { 128, 96, 64 }, { 55, 30, 13 } },
                        { IMAGE_FORMAT_DXT1, "DXT1", 8, 1, { 0x10, 0x84, 0x10, 0x84 }, { 132, 130, 132 }, { 59, 57, 59 } },
                        { IMAGE_FORMAT_UV88, "UV88", 2, 0, { 0x40, 0x20 }, { 128, 64, 255 }, { 128, 64, 255 } },
                        { IMAGE_FORMAT_R32F, "R32F", 4, 0, { 0, 0, 0x80, 0x3E }, { 64, 255, 255 }, { 64, 255, 255 } },
                        { IMAGE_FORMAT_ATI1N, "ATI1N", 8, 1, { 0x80, 0x80 }, { 128, 0, 0 }, { 128, 0, 0 } },
                        { IMAGE_FORMAT_ATI2N, "ATI2N", 16, 1, { 0x40, 0x40, 0, 0, 0, 0, 0, 0, 0xC0, 0xC0 }, { 192, 64, 255 }, { 192, 64, 255 } },
                    };
                    for (auto& t : formats)
                    {
                        uint8_t img[4 * 4 * 4], got[2][4] = {};
                        for (int i = 0; i < (t.block ? 1 : 16); i++) memcpy(img + i * t.bytes, t.px, size_t(t.bytes));
                        ImageFormat stored = api->GetNearestSupportedFormat(t.f);
                        ShaderAPITextureHandle_t h = api->CreateTexture(4, 4, 1, stored, 1, 1, 0, t.name, "test");
                        api->ModifyTexture(h);
                        api->TexImage2D(0, 0, stored, 0, 4, 4, t.f, false, img);
                        bool same = true;
                        for (int s = 0; s < 2; s++)
                        {
                            textured(s != 0, false);
                            api->BindTexture(SHADER_SAMPLER0, h);
                            centre(got[s]);
                            const int* want = s ? t.srgb : t.linear;
                            for (int c = 0; c < 3; c++) same = same && abs(got[s][2 - c] - want[c]) <= 2;
                        }
                        api->BindTexture(SHADER_SAMPLER0, 0);
                        api->DeleteTexture(h);
                        snprintf(d, sizeof d, "%s reads (%d, %d, %d), with sRGB (%d, %d, %d); Direct3D 9 (%d, %d, %d), (%d, %d, %d)", t.name, got[0][2], got[0][1], got[0][0],
                                 got[1][2], got[1][1], got[1][0], t.linear[0], t.linear[1], t.linear[2], t.srgb[0], t.srgb[1], t.srgb[2]);
                        Check(same, "a texture format reads as in Direct3D 9", d);
                    }
                    {
                        // nothing bound: Direct3D 9 reads opaque black, so the pass passes its alpha test
                        uint8_t p[4] = {};
                        textured(false, true);
                        centre(p);
                        snprintf(d, sizeof d, "(%d, %d, %d) over (40, 50, 60)", p[2], p[1], p[0]);
                        Check(p[0] == 0 && p[1] == 0 && p[2] == 0, "a sampler with no texture reads opaque black", d);
                    }
                    g_testSnap = keep;
                    dev->Present();
                    errs3 = Sa12DebugErrors(first, sizeof first);
                    Check(errs3 == 0, "D3D12 validation layer: no errors with the texture formats", errs3 ? first : "");
                }

                // the last of the draws: the device is made again in the other depth convention and as it was, and with generated frames
                reversedz::ReversedZTests(api, dev, shadow, mat, w);
                FrameGenerationTests(api, dev, shadow, mat, w, mode);
            }
        }
        DestroyWindow(w);
    }
    mgr->Shutdown();
    WarmupTests(bin);

    printf(g_fail ? "sa12test: FAIL (%d)\n" : "sa12test: PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
