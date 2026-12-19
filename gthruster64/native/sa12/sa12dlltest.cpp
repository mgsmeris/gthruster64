// The drop-in shaderapidx9.dll (sa12/shaderapidx9_dll.cpp), loaded as the game would load it:
// by LoadLibrary, from <game>\gthruster64\bin\win64\, with the core in <game>\gthruster64\.
//   sa12dlltest [path to shaderapidx9.dll] [path to gthruster64_core.dll] [path to g64render.dll]
// The drop-in is a front: the renderer is g64render.dll, which sits beside it. The files are copied into a scratch folder with the game's layout first. The DLL stays loaded
// until the test exits, so the folder is emptied at the start of the next run.
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "shaderapi/ishaderapi.h"
#include "shaderapi/IShaderDevice.h"
#include "shaderapi/ishadershadow.h"
#include "materialsystem/materialsystem_config.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/idebugtextureinfo.h"
#include "materialsystem/ivballoctracker.h"
#include "IHardwareConfigInternal.h"
#include "../core/g64core.h"
#include "../launcher/launcher_core.h"

static int g_fail = 0;

static void Check(bool ok, const char* what, const char* detail = "")
{
    printf("  %s  %s%s%s\n", ok ? "PASS" : "FAIL", what, *detail ? ": " : "", detail);
    if (!ok) g_fail++;
}

// The vtable slot a virtual method occupies, from MSVC's vcall thunk for its member pointer:
// mov rax,[rcx]; jmp qword ptr [rax+disp] (disp8 or disp32). -1 if the thunk has another shape.
template <class F> static int Slot(F f)
{
    void* p;
    memcpy(&p, &f, sizeof p);
    auto b = static_cast<const unsigned char*>(p);
    for (int hop = 0; hop < 2 && b[0] == 0xE9; hop++)      // incremental-link jumps
    {
        int32_t rel;
        memcpy(&rel, b + 1, 4);
        b += 5 + rel;
    }
    if (b[0] != 0x48 || b[1] != 0x8B || b[2] != 0x01 || b[3] != 0xFF) return -1;
    if (b[4] == 0x20) return 0;
    if (b[4] == 0x60) return b[5] / 8;
    if (b[4] == 0xA0)
    {
        int32_t disp;
        memcpy(&disp, b + 5, 4);
        return disp / 8;
    }
    return -1;
}

// The interfaces the stock shaderapidx9.dll serves, found in its strings (sa12/gmod-vtables.md,
// docs/shaderapi-d3d12.md). slots: GMod's interface slots; last: the slot of the header's last method.
struct Served
{
    const char* name;
    int slots;
    int last;
};

static std::wstring Widen(const char* s) { return gtl::Widen(s); }

// The slot of a vtable entry must hold code of the module under test.
static bool AllSlotsInModule(void* object, int slots, HMODULE module)
{
    auto base = reinterpret_cast<const unsigned char*>(module);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto size = nt->OptionalHeader.SizeOfImage;
    auto vtable = *static_cast<void* const* const*>(object);
    for (int i = 0; i < slots; i++)
    {
        auto at = static_cast<const unsigned char*>(vtable[i]);
        if (at < base || at >= base + size) return false;
    }
    return true;
}

// Every export of the module by name.
static std::vector<std::string> ExportNames(HMODULE module)
{
    auto base = reinterpret_cast<const unsigned char*>(module);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    std::vector<std::string> names;
    if (!dir.VirtualAddress) return names;
    auto ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    auto rvas = reinterpret_cast<const DWORD*>(base + ex->AddressOfNames);
    for (DWORD i = 0; i < ex->NumberOfNames; i++) names.emplace_back(reinterpret_cast<const char*>(base + rvas[i]));
    return names;
}

static bool CopyTo(const std::wstring& from, const std::wstring& to)
{
    return CopyFileW(from.c_str(), to.c_str(), FALSE) != 0;
}

int main(int argc, char** argv)
{
    printf("sa12dlltest: the drop-in shaderapidx9.dll\n");
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::wstring obj = gtl::DirOf(exe);
    const std::wstring dllSource = argc > 1 ? Widen(argv[1]) : gtl::Join(obj, L"sa12\\shaderapidx9.dll");
    const std::wstring coreSource = argc > 2 ? Widen(argv[2]) : gtl::Join(obj, L"gthruster64_core.dll");
    const std::wstring renderSource = argc > 3 ? Widen(argv[3]) : gtl::Join(obj, L"g64render.dll");

    // g64render.dll imports tier0 and vstdlib, which the game has loaded; here they come from the game's folder.
    wchar_t gmodBin[MAX_PATH];
    if (!GetEnvironmentVariableW(L"GMOD_BIN", gmodBin, MAX_PATH))
        wcscpy_s(gmodBin, L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    SetDllDirectoryW(gmodBin);

    // the game's layout: <scratch>\gthruster64\bin\win64\shaderapidx9.dll, the core and the options one folder above bin
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const std::wstring scratch = gtl::Join(temp, L"sa12dlltest");
    std::error_code ignored;
    std::filesystem::remove_all(scratch, ignored);     // the last run's files, shader cache included
    const std::wstring product = gtl::Join(scratch, L"gthruster64");
    const std::wstring binDir = gtl::Join(gtl::Join(product, L"bin"), L"win64");
    gtl::MakeDirs(binDir);
    const std::wstring dll = gtl::Join(binDir, L"shaderapidx9.dll");
    const std::wstring log = gtl::Join(product, L"gthruster64-dll.log");
    gtl::WriteAll(gtl::Join(product, L"gthruster-options.txt"), "shaderapi_constant_reuse=1\nshaderapi_depth_only_draws=1\nshaderapi_texture_heaps=1\nshaderapi_warmup=0\n");
    Check(CopyTo(dllSource, dll), "shaderapidx9.dll copied to gthruster64\\bin\\win64");
    Check(CopyTo(coreSource, gtl::Join(product, L"gthruster64_core.dll")), "gthruster64_core.dll copied to gthruster64");
    Check(CopyTo(renderSource, gtl::Join(binDir, L"g64render.dll")), "g64render.dll copied to gthruster64\\bin\\win64");

    // 1. the file: loads by name, exports exactly CreateInterface, has no build list yet
    printf("module\n");
    HMODULE module = LoadLibraryW(dll.c_str());
    Check(module != nullptr, "LoadLibrary");
    if (!module) return 1;
    const std::vector<std::string> exports = ExportNames(module);
    Check(exports.size() == 2 && exports[0] == "CreateInterface" && exports[1] == "G64TestedBuilds", "the exports are CreateInterface and G64TestedBuilds");
    const auto* tested = reinterpret_cast<const char*>(GetProcAddress(module, "G64TestedBuilds"));
    Check(tested && strstr(tested, " bin\\win64\\shaderapidx9.dll\n"), "G64TestedBuilds lists the stock shaderapidx9.dll");
    auto create = reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(module, "CreateInterface"));
    Check(create != nullptr, "CreateInterface found");
    if (!create) return 1;

    // 2. the interfaces, by name, with GMod's slot counts. The objects are the renderer's: the first request loaded g64render.dll from
    // beside the front, and every vtable entry is code of it.
    printf("interfaces\n");
    void* first = create(SHADER_DEVICE_MGR_INTERFACE_VERSION, nullptr);
    const HMODULE renderer = GetModuleHandleW(L"g64render.dll");
    Check(first != nullptr && renderer != nullptr, "the first request loaded g64render.dll");
    if (!renderer) return 1;
    const Served served[] = {
        { SHADER_DEVICE_MGR_INTERFACE_VERSION, 15, Slot(&IShaderDeviceMgr::RemoveModeChangeCallback) },
        { MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION, 74, Slot(&IHardwareConfigInternal::GetHWSpecificShaderDLLName) },
        { SHADERAPI_INTERFACE_VERSION, 258, Slot(&IShaderAPI::GetFogMaxDensity) },
        { SHADER_DEVICE_INTERFACE_VERSION, 33, Slot(&IShaderDevice::HandleThreadEvent) },
        { SHADERSHADOW_INTERFACE_VERSION, 52, Slot(&IShaderShadow::BlendOpSeparateAlpha) },
        { DEBUG_TEXTURE_INFO_VERSION, 6, Slot(&IDebugTextureInfo::SetDebugTextureRendering) },
        { VB_ALLOC_TRACKER_INTERFACE_VERSION, 3, Slot(&IVBAllocTracker::TrackMeshAllocations) },
    };
    void* api = nullptr;
    for (const Served& s : served)
    {
        int rc = -1;
        void* object = create(s.name, &rc);
        char detail[100];
        snprintf(detail, sizeof detail, "header's last slot %d, GMod has %d slots", s.last, s.slots);
        Check(object && rc == IFACE_OK && s.last == s.slots - 1 && AllSlotsInModule(object, s.slots, renderer), s.name, detail);
        Check(create(s.name, nullptr) == object, "  asked again, the same object");
        if (!strcmp(s.name, SHADERAPI_INTERFACE_VERSION)) api = object;
    }
    {
        int rc = IFACE_OK;
        Check(!create("VEngineClient015", &rc) && rc == IFACE_FAILED, "a name the stock module does not serve is refused");
        Check(!create("VShaderUtil001", nullptr), "VShaderUtil001 (an interface it asks for) is refused");
    }

    // 3. the device manager on this machine, and a device and swap chain on a hidden window
    printf("device\n");
    auto* mgr = static_cast<IShaderDeviceMgr*>(create(SHADER_DEVICE_MGR_INTERFACE_VERSION, nullptr));
    Check(mgr->Connect(nullptr), "Connect");
    Check(mgr->Init() == INIT_OK, "Init (DXGI factory, D3D12 adapters)");
    const int adapters = mgr->GetAdapterCount();
    Check(adapters > 0, "at least one D3D12 adapter");
    if (adapters > 0)
    {
        MaterialAdapterInfo_t info;
        mgr->GetAdapterInfo(0, info);
        Check(info.m_VendorID != 0 && info.m_pDriverName[0], "adapter info", info.m_pDriverName);
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"sa12dlltest";
        RegisterClassW(&wc);
        HWND window = CreateWindowExW(0, L"sa12dlltest", L"sa12dlltest", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
        ShaderDeviceInfo_t mode;
        mode.m_DisplayMode.m_nWidth = 640;
        mode.m_DisplayMode.m_nHeight = 480;
        mode.m_bWindowed = true;
        mode.m_nBackBufferCount = 1;
        CreateInterfaceFn factory = mgr->SetMode(window, 0, mode);
        Check(factory != nullptr, "SetMode made the device and swap chain");
        if (factory) Check(factory(SHADERAPI_INTERFACE_VERSION, nullptr) == api, "SetMode's factory gives the shader API");
        Check(gtl::DirExists(gtl::Join(product, L"shadercache")) && !gtl::DirExists(gtl::Join(binDir, L"shadercache")),
              "the shader cache is gthruster64\\shadercache, the in-module path's folder");
        auto* hardware = static_cast<IMaterialSystemHardwareConfig*>(create(MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION, nullptr));
        Check(hardware->GetDXSupportLevel() >= 90 && hardware->SupportsShaderModel_3_0(), "hardware config after SetMode");
        DestroyWindow(window);
    }

    // 4. the core: the log the DLL opened in the gthruster64 folder
    printf("core\n");
    HMODULE core = GetModuleHandleW(L"gthruster64_core.dll");
    auto get = core ? reinterpret_cast<G64CoreGetFn>(GetProcAddress(core, "G64CoreGet")) : nullptr;
    Check(get != nullptr, "the DLL loaded the core from gthruster64\\ by full path");
    if (get)
    {
        get()->LogFlush();
        std::string text;
        gtl::ReadAll(log, text);
        Check(text.find("gThruster64 D3D12 shader API loaded") != std::string::npos, "the log has the DLL's first line");
        Check(text.find("ShaderDeviceMgr001 served") != std::string::npos, "the log has the shader API's lines");
    }

    printf(g_fail ? "sa12dlltest: %d FAILED\n" : "sa12dlltest: all PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
