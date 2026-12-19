// shaderapidx9.dll, our drop-in: a thin front with the game's file name and its one export. The native D3D12 shader API
// (shaderapi12.cpp) is in g64render.dll beside it, which this file loads on the first request (docs/shaderapi-d3d12.md,
// docs/dll-regroup.md).
//
// The redirect loader (redirect.h) hands materialsystem.dll this file from
// <GarrysMod>\gthruster64\bin\win64\ when mod_shaderapi is 1 and the build list below allows it.
// materialsystem takes the CreateInterface export and asks it for the seven interfaces the
// stock module serves; nothing else is exported.
//
// The shared core (core/g64core.h) sits in the gthruster64 folder, two folders above this file.
// It is loaded by its full path on the first CreateInterface call: the loader lock is never
// held there, as it would be in DllMain.
#include <windows.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "../core/g64core.h"
#include "../launcher/launcher_core.h"
#include "../render/render_link.h"

extern "C" void* Sa12CreateInterface(const char* name, int* rc);
extern "C" void Sa12SetLog(void (*log)(const char* line), void* (*stock)(const char* name, int* rc));
extern "C" void Sa12SetProfiler(void (*add)(int id, uint64_t ticks), int (*idOf)(const char* name), void (*nameThread)(const char* name));
extern "C" void Sa12SetSwitches(bool constantReuse, bool depthOnlyDraws, bool textureHeaps);
extern "C" void Sa12SetWarmup(bool on, const wchar_t* dir);
extern "C" void Sa12SetDataFolder(const wchar_t* dir);
extern "C" void Sa12SetImageQuality(bool aniso, bool antiAlias, bool mipBias, bool shadowRes, bool ssao, bool softShadows, bool hdrTonemap, bool reversedZ);
extern "C" void Sa12SetGpuFlex(bool on);

// The build lock (redirect.h). Not exported yet: this DLL has not been run in the game, so the
// redirect loader keeps refusing it ("no readable G64TestedBuilds export"). When it has been
// tested, the package step writes the line below with the SHA-256 of the game's engine.dll,
// client.dll and stock shaderapidx9.dll, one "<sha256> <path from the game folder>" per line:
//
// extern "C" __declspec(dllexport) const char G64TestedBuilds[] =
//     "<sha256> bin\\win64\\engine.dll\n"
//     "<sha256> garrysmod\\bin\\win64\\client.dll\n"
//     "<sha256> bin\\win64\\shaderapidx9.dll\n";

namespace
{
const G64Core* g_core = nullptr;     // written once, inside g_connected

void LogLine(const char* line)
{
    if (g_core) g_core->Log("%s", line);
    else OutputDebugStringA(line);
}

// <GarrysMod>\gthruster64\ : this file is <GarrysMod>\gthruster64\bin\win64\shaderapidx9.dll.
std::wstring ProductFolder()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ProductFolder), &self);
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(self, path, MAX_PATH);
    return gtl::DirOf(gtl::DirOf(gtl::DirOf(std::wstring(path, length))));
}

void ConnectCore(const std::wstring& folder)
{
    HMODULE module = LoadLibraryExW(gtl::Join(folder, L"gthruster64_core.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    const auto get = module ? reinterpret_cast<G64CoreGetFn>(GetProcAddress(module, "G64CoreGet")) : nullptr;
    const G64Core* core = get ? get() : nullptr;
    if (!core || core->size < sizeof(G64Core))
    {
        OutputDebugStringA("shaderapidx9 (gThruster64): gthruster64_core.dll not found or too old; no log\n");
        return;
    }
    core->LogOpen(gtl::Join(folder, L"gthruster64-dll.log").c_str());     // the first user of the core names the file
    g_core = core;
    Sa12SetProfiler(core->ProfAdd, core->ProfId, core->ProfNameThread);
}

bool Enabled(const std::vector<gtl::Option>& options, const char* key)
{
    for (const gtl::Option& o : options)
        if (o.key == key) return o.on;
    return false;
}

// The same switches the in-game module hands to the shader API (gthruster64_dll.cpp, DllMain).
void ApplyOptions(const std::wstring& folder)
{
    const std::vector<gtl::Option> options = gtl::ReadOptions(gtl::Join(folder, L"gthruster-options.txt"));
    Sa12SetSwitches(Enabled(options, "shaderapi_constant_reuse"), Enabled(options, "shaderapi_depth_only_draws"),
                    Enabled(options, "shaderapi_texture_heaps"));
    Sa12SetWarmup(Enabled(options, "shaderapi_warmup"), nullptr);
    Sa12SetImageQuality(Enabled(options, "gfx_aniso"), Enabled(options, "gfx_aa"), Enabled(options, "gfx_mip_bias"), Enabled(options, "gfx_shadow_res"),
                        Enabled(options, "gfx_ssao"), Enabled(options, "gfx_soft_shadows"), Enabled(options, "gfx_hdr_tonemap"),
                        Enabled(options, "gfx_reversed_z"));
    Sa12SetGpuFlex(Enabled(options, "gfx_gpu_flex") || Enabled(options, "mod_studiorender"));
}

std::once_flag g_connected;

void Connect()
{
    const std::wstring folder = ProductFolder();
    ConnectCore(folder);
    Sa12SetLog(LogLine, nullptr);
    Sa12SetDataFolder(folder.c_str());      // gthruster64\shadercache, the cache the in-module path fills
    ApplyOptions(folder);
    LogLine("shaderapidx9: gThruster64 D3D12 shader API loaded as the game's shader API module");
}
}   // namespace

extern "C" __declspec(dllexport) void* CreateInterface(const char* name, int* rc)
{
    if (!g64render::LoadRenderDll())
    {
        if (rc) *rc = 1;
        return nullptr;
    }
    std::call_once(g_connected, Connect);
    return Sa12CreateInterface(name, rc);
}
