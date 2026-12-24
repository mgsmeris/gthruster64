// g64dlaa.dll: NVIDIA DLAA for the D3D12 renderer, behind the interface of sa12/aa_module.h. DLAA is DLSS
// with the render size equal to the output size. It runs through NVIDIA's NGX SDK (linked statically,
// nvsdk_ngx_s.lib), which loads nvngx_dlss.dll from this module's folder, where it ships.
//
// The renderer calls in from one thread at a time (its render thread, or the one an instance is made on), for one device.
#include <windows.h>
#include <d3d12.h>
#include <cstdio>
#include <string>
#include "../sa12/aa_module.h"
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_d3d.h>

#pragma comment(linker, "/EXPORT:G64AaModule=G64DlaaGetModule")

namespace
{
// NGX asks an application without an NVIDIA application id for a GUID-like project id of its own,
// with the custom engine type.
constexpr char ProjectId[] = "ec9e92d6-3588-4256-9846-fa37cfc11d73";
constexpr char EngineVersion[] = "1.0";
constexpr unsigned SingleGpuNodeMask = 1;

ID3D12Device* g_device = nullptr;           // the device NGX runs on, from start to stop
NVSDK_NGX_Parameter* g_params = nullptr;    // NGX's capability parameters, also those of create and evaluate
void (*g_log)(const char*) = nullptr;

void Report(const char* what, NVSDK_NGX_Result result)
{
    char line[256];
    snprintf(line, sizeof line, "DLAA: %s (NGX 0x%08x, %ls)", what, unsigned(result), GetNGXResultAsString(result));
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

void Stop()
{
    if (g_params) NVSDK_NGX_D3D12_DestroyParameters(g_params);
    g_params = nullptr;
    if (g_device) NVSDK_NGX_D3D12_Shutdown1(g_device);
    g_device = nullptr;
}

// Whether NGX offers DLSS on this card and driver; a line says why not.
bool SuperSamplingAvailable()
{
    int available = 0;
    NVSDK_NGX_Parameter_GetI(g_params, NVSDK_NGX_Parameter_SuperSampling_Available, &available);
    if (available) return true;
    int needsDriver = 0;
    unsigned major = 0, minor = 0;
    NVSDK_NGX_Parameter_GetI(g_params, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
    NVSDK_NGX_Parameter_GetUI(g_params, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &major);
    NVSDK_NGX_Parameter_GetUI(g_params, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minor);
    if (needsDriver)
    {
        char line[128];
        snprintf(line, sizeof line, "DLAA needs NVIDIA driver %u.%u or newer", major, minor);
        g_log(line);
        return false;
    }
    int initResult = NVSDK_NGX_Result_Fail;
    NVSDK_NGX_Parameter_GetI(g_params, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &initResult);
    Report("DLSS is not available on this card", NVSDK_NGX_Result(initResult));
    return false;
}

bool Start(ID3D12Device* device, const wchar_t* dataFolder, void (*log)(const char*))
{
    g_log = log;
    const std::wstring folder = ModuleFolder();
    const wchar_t* featurePaths[] = { folder.c_str() };
    NVSDK_NGX_FeatureCommonInfo info{};
    info.PathListInfo.Path = featurePaths;
    info.PathListInfo.Length = 1;
    NVSDK_NGX_Result result = NVSDK_NGX_D3D12_Init_with_ProjectID(ProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, EngineVersion, dataFolder, device, &info);
    if (NVSDK_NGX_FAILED(result))
    {
        Report("NGX does not run on this card", result);
        return false;
    }
    g_device = device;
    result = NVSDK_NGX_D3D12_GetCapabilityParameters(&g_params);
    if (NVSDK_NGX_FAILED(result))
    {
        Report("NGX capabilities not read", result);
        Stop();
        return false;
    }
    if (!SuperSamplingAvailable())
    {
        Stop();
        return false;
    }
    return true;
}

G64AaFeature* Create(const G64AaFrame* frame)
{
    NVSDK_NGX_DLSS_Create_Params create{};
    create.Feature.InWidth = create.Feature.InTargetWidth = frame->width;
    create.Feature.InHeight = create.Feature.InTargetHeight = frame->height;
    create.Feature.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_DLAA;
    // the motion is at the render size (which is the output size) and of the pixel without the jitter; the
    // colour is the tone-mapped scene
    create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | (frame->reversedDepth ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0);
    NVSDK_NGX_Handle* handle = nullptr;
    const NVSDK_NGX_Result result = NGX_D3D12_CREATE_DLSS_EXT(frame->list, SingleGpuNodeMask, SingleGpuNodeMask, &handle, g_params, &create);
    if (NVSDK_NGX_FAILED(result))
    {
        Report("the DLAA feature was not made", result);
        return nullptr;
    }
    return reinterpret_cast<G64AaFeature*>(handle);
}

bool Evaluate(G64AaFeature* feature, const G64AaFrame* frame)
{
    NVSDK_NGX_D3D12_DLSS_Eval_Params eval{};
    eval.Feature.pInColor = frame->color;
    eval.Feature.pInOutput = frame->output;
    eval.pInDepth = frame->depth;
    eval.pInMotionVectors = frame->motion;
    // the projection's offset as it is (pixels, x right and y down): measured on the test's edges, each other sign of
    // the two doubles the error or more
    eval.InJitterOffsetX = frame->jitterX;
    eval.InJitterOffsetY = frame->jitterY;
    eval.InRenderSubrectDimensions = { frame->width, frame->height };
    eval.InReset = int(frame->reset);
    // the motion is in texture coordinates; NGX takes pixels
    eval.InMVScaleX = float(frame->width);
    eval.InMVScaleY = float(frame->height);
    const NVSDK_NGX_Result result = NGX_D3D12_EVALUATE_DLSS_EXT(frame->list, reinterpret_cast<NVSDK_NGX_Handle*>(feature), g_params, &eval);
    if (NVSDK_NGX_FAILED(result))
    {
        Report("a frame was refused", result);
        return false;
    }
    return true;
}

void Release(G64AaFeature* feature)
{
    NVSDK_NGX_D3D12_ReleaseFeature(reinterpret_cast<NVSDK_NGX_Handle*>(feature));
}

constexpr G64AaModuleApi Module{ G64AaModuleVersion, Start, Create, Evaluate, Release, Stop };
}  // namespace

extern "C" const G64AaModuleApi* G64DlaaGetModule()
{
    return &Module;
}
