// g64fsr.dll: AMD FSR as an anti-aliasing method of the D3D12 renderer, behind the interface of sa12/aa_module.h. FSR runs with
// the render size equal to the output size ("native AA"). AMD's upscaler (amd_fidelityfx_upscaler_dx12.dll) picks the version for
// the card itself: the analytic FSR 3.1 everywhere, a later one where the card has it. It is reached through AMD's loader,
// and both ship in this module's folder.
//
// The renderer calls in from one thread at a time (its render thread, or the one an instance is made on), for one device.
#include <windows.h>
#include <d3d12.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include "../sa12/aa_module.h"
#include <dx12/ffx_api_dx12.h>
#include <ffx_api_loader.h>
#include <ffx_upscale.h>

#pragma comment(linker, "/EXPORT:G64AaModule=G64FsrGetModule")

struct G64AaFeature
{
    ffxContext context = nullptr;
    std::chrono::steady_clock::time_point lastFrame{};
};

namespace
{
constexpr float MetersPerUnit = 0.01905f;       // a Source unit is 3/4 inch
// AMD asks for at least a millisecond; a frame after a pause does not continue the last one
constexpr float ShortestFrameMs = 1.0f, LongestFrameMs = 100.0f;

ffxFunctions g_ffx{};
ID3D12Device* g_device = nullptr;               // from start to stop
void (*g_log)(const char*) = nullptr;

void Report(const char* what, ffxReturnCode_t result)
{
    char line[160];
    snprintf(line, sizeof line, "FSR: %s (code %u)", what, result);
    g_log(line);
}

void Message(uint32_t type, const wchar_t* text)
{
    char line[512];
    snprintf(line, sizeof line, "FSR: %s: %ls", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", text);
    g_log(line);
}

std::wstring ModuleFolder()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ModuleFolder), &self);
    wchar_t path[MAX_PATH];
    std::wstring folder(path, GetModuleFileNameW(self, path, MAX_PATH));
    return folder.substr(0, folder.find_last_of(L'\\'));
}

bool LoadFunctions()
{
    if (g_ffx.CreateContext) return true;
    const std::wstring path = ModuleFolder() + L"\\amd_fidelityfx_loader_dx12.dll";
    HMODULE loader = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!loader)
    {
        g_log("FSR: amd_fidelityfx_loader_dx12.dll is not there");
        return false;
    }
    ffxFunctions functions{};
    ffxLoadFunctions(&functions, loader);
    if (!functions.CreateContext || !functions.DestroyContext || !functions.Query || !functions.Dispatch)
    {
        g_log("FSR: AMD's loader lacks a function");
        FreeLibrary(loader);
        return false;
    }
    g_ffx = functions;
    return true;
}

bool Start(ID3D12Device* device, const wchar_t*, void (*log)(const char*))
{
    g_log = log;
    if (!LoadFunctions()) return false;
    uint64_t versions = 0;
    ffxQueryDescGetVersions query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    query.device = device;
    query.outputCount = &versions;
    const ffxReturnCode_t result = g_ffx.Query(nullptr, &query.header);
    if (result != FFX_API_RETURN_OK || !versions)
    {
        Report("no version of it runs on this card", result);
        return false;
    }
    g_device = device;
    return true;
}

G64AaFeature* Create(const G64AaFrame* frame)
{
    ffxCreateContextDescUpscaleVersion version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    version.version = FFX_UPSCALER_VERSION;
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.header.pNext = &version.header;
    backend.device = g_device;
    ffxCreateContextDescUpscale create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    create.header.pNext = &backend.header;
    // the colour is the tone-mapped scene as it is shown
    create.flags = FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE | (frame->reversedDepth ? FFX_UPSCALE_ENABLE_DEPTH_INVERTED : 0u);
    create.maxRenderSize = create.maxUpscaleSize = { frame->width, frame->height };
    create.fpMessage = Message;
    auto feature = std::make_unique<G64AaFeature>();
    const ffxReturnCode_t result = g_ffx.CreateContext(&feature->context, &create.header, nullptr);
    if (result != FFX_API_RETURN_OK)
    {
        Report("the instance was not made", result);
        return nullptr;
    }
    ffxQueryGetProviderVersion provider{};
    provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (g_ffx.Query(&feature->context, &provider.header) == FFX_API_RETURN_OK && provider.versionName)
    {
        char line[128];
        snprintf(line, sizeof line, "FSR: version %s at %ux%u", provider.versionName, frame->width, frame->height);
        g_log(line);
    }
    return feature.release();
}

// The milliseconds since the instance's last frame.
float FrameTime(G64AaFeature& feature)
{
    const auto now = std::chrono::steady_clock::now();
    const float ms = std::chrono::duration<float, std::milli>(now - feature.lastFrame).count();
    feature.lastFrame = now;
    return std::clamp(ms, ShortestFrameMs, LongestFrameMs);
}

bool Evaluate(G64AaFeature* feature, const G64AaFrame* frame)
{
    ffxDispatchDescUpscale dispatch{};
    dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dispatch.commandList = frame->list;
    dispatch.color = ffxApiGetResourceDX12(frame->color, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dispatch.depth = ffxApiGetResourceDX12(frame->depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dispatch.motionVectors = ffxApiGetResourceDX12(frame->motion, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dispatch.output = ffxApiGetResourceDX12(frame->output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatch.jitterOffset = { frame->jitterX, frame->jitterY };
    // the motion is in texture coordinates; FSR takes pixels
    dispatch.motionVectorScale = { float(frame->width), float(frame->height) };
    dispatch.renderSize = dispatch.upscaleSize = { frame->width, frame->height };
    dispatch.frameTimeDelta = FrameTime(*feature);
    dispatch.preExposure = 1.0f;
    dispatch.reset = frame->reset != 0;
    dispatch.cameraNear = frame->nearPlane;
    dispatch.cameraFar = frame->farPlane;
    dispatch.cameraFovAngleVertical = frame->verticalFov;
    dispatch.viewSpaceToMetersFactor = MetersPerUnit;
    dispatch.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
    const ffxReturnCode_t result = g_ffx.Dispatch(&feature->context, &dispatch.header);
    if (result != FFX_API_RETURN_OK) Report("a frame was refused", result);
    return result == FFX_API_RETURN_OK;
}

void Release(G64AaFeature* feature)
{
    g_ffx.DestroyContext(&feature->context, nullptr);
    delete feature;
}

void Stop() { g_device = nullptr; }

constexpr G64AaModuleApi Module{ G64AaModuleVersion, Start, Create, Evaluate, Release, Stop };
}  // namespace

extern "C" const G64AaModuleApi* G64FsrGetModule()
{
    return &Module;
}
