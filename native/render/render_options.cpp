// The renderer's switches from the product's options file, for every way the renderer is started: the shaderapidx9 front
// (GMod's material system on our renderer) and our material system both call Sa12ApplyProductOptions before the device is made.
// With no options file (the offline tests) nothing changes, so a test keeps the switches it set itself.
#include <windows.h>
#include <cstdlib>
#include <string>
#include <vector>

#include "../launcher/launcher_core.h"
#include "graphics_api.h"

extern "C" void Sa12SetSwitches(bool constantReuse, bool depthOnlyDraws, bool textureHeaps);
extern "C" void Sa12SetWarmup(bool on, const wchar_t* dir);
extern "C" void Sa12SetDataFolder(const wchar_t* dir);
extern "C" void Sa12SetImageQuality(bool antiAlias, bool mipBias, bool shadowRes, bool ssao, bool softShadows, bool hdrTonemap, bool reversedZ);
extern "C" void Sa12SetGpuFlex(bool on);
extern "C" void Sa12SetHdr(bool on);
extern "C" void Sa12SetFrameGeneration(bool on);
extern "C" void Sa12SetInstancing(bool on);
extern "C" void Sa12SetRenderScale(int percent);
extern "C" void Sa12SetOccludedProps(bool on);
extern "C" void Sa12SetSoftwareOcclusion(bool on);
extern "C" void Sa12SetSkyCoverage(bool on);
extern "C" void Sa12SetFarImpostors(bool on);

namespace {

bool enabled(const std::vector<gtl::Option>& options, const char* key) {
    for (const gtl::Option& option : options)
        if (option.key == key) return option.on;
    return false;
}

HMODULE thisModule() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&thisModule),
                       &self);
    return self;
}

// <GarrysMod>\gthruster64\ : this module is <GarrysMod>\gthruster64\bin\win64\g64render.dll.
std::wstring productFolder() {
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(thisModule(), path, MAX_PATH);
    return gtl::DirOf(gtl::DirOf(gtl::DirOf(std::wstring(path, length))));
}

std::wstring optionsFile() { return gtl::Join(productFolder(), L"gthruster-options.txt"); }
bool exists(const std::wstring& file) { return GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES; }

}  // namespace

// Before the device is made, which decides the window's swap chain (sa12/frame_generation_api.h). Apart from the switches below, because
// only our material system calls it: the limit that leaves time for the generated pictures is in its SwapBuffers.
extern "C" void Sa12ApplyFrameGenerationOption() {
    if (const std::wstring file = optionsFile(); exists(file)) Sa12SetFrameGeneration(enabled(gtl::ReadOptions(file), "gfx_frame_generation"));
}

// Returns false when there is no options file and nothing was set.
extern "C" bool Sa12ApplyProductOptions() {
    const std::wstring folder = productFolder();
    const std::wstring file = optionsFile();
    if (!exists(file)) return false;
    const std::vector<gtl::Option> options = gtl::ReadOptions(file);
    Sa12SetDataFolder(folder.c_str());      // gthruster64\shadercache, shared by both ways the renderer runs
    Sa12SetSwitches(enabled(options, "shaderapi_constant_reuse"), enabled(options, "shaderapi_depth_only_draws"),
                    enabled(options, "shaderapi_texture_heaps"));
    Sa12SetWarmup(enabled(options, "shaderapi_warmup"), nullptr);
    Sa12SetInstancing(enabled(options, "shaderapi_instanced_props"));
    Sa12SetOccludedProps(enabled(options, "shaderapi_occluded_props"));
    Sa12SetSoftwareOcclusion(enabled(options, "shaderapi_software_occlusion"));
    Sa12SetSkyCoverage(enabled(options, "gfx_sky_coverage"));
    Sa12SetFarImpostors(enabled(options, "gfx_far_impostors"));
    Sa12SetImageQuality(enabled(options, "gfx_aa"), enabled(options, "gfx_mip_bias"), enabled(options, "gfx_shadow_res"),
                        enabled(options, "gfx_ssao"), enabled(options, "gfx_soft_shadows"), enabled(options, "gfx_hdr_tonemap"),
                        enabled(options, "gfx_reversed_z"));
    Sa12SetRenderScale(atoi(gtl::ReadOptionValue(file, "gfx_render_scale").c_str()));     // no value: 0, off
    Sa12SetHdr(enabled(options, "gfx_hdr_output"));     // used only where Windows has HDR on for the game's monitor
    // The anti-aliasing method the game's Advanced video options chose, looked up by name: a renderer built without it has none.
    const g64gfx::RendererGraphics graphics = g64gfx::ResolveRendererGraphics(thisModule());
    const int aaMethod = g64gfx::ChosenAaMethod(graphics, enabled(options, "gfx_aa"), gtl::ReadOptionValue(file, "gfx_aa_method"));
    if (aaMethod >= 0) graphics.setAaMethod(aaMethod);
    // our studio renderer, which loads with our material system only, has no CPU flex: with it the model shaders always take their shader model 3.0 paths
    Sa12SetGpuFlex(enabled(options, "gfx_gpu_flex") || (enabled(options, "mod_studiorender") && enabled(options, "mod_materialsystem")));
    return true;
}
