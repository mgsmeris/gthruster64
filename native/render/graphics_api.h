// The renderer's anti-aliasing, HDR output and frame generation switches, looked up by name in g64render.dll: a build of the renderer without them
// leaves the pointers null, and whoever offers the choices (the startup options, the game's Advanced video options) leaves them out.
// Shared by g64render.dll itself (render_options.cpp) and gthruster64.dll (gameui_video.h).
#pragma once
#include <windows.h>

#include <cstring>
#include <string>

#include "../sa12/frame_generation_api.h"
#include "frame_records.h"

namespace g64gfx {

// The relative cost of an anti-aliasing method, as Sa12AaMethodCost reports it.
enum class AaCost { Light = 0, Moderate = 1, Noticeable = 2, Heavy = 3 };

// The name the options file stores for "no anti-aliasing" when the renderer has no method of that name.
constexpr const char* kAaNone = "None";
// The method gfx_aa=1 means when the file names none: the edge smoothing pass the switch started with.
constexpr const char* kAaDefault = "SMAA";

struct RendererGraphics {
    int (*aaMethodCount)() = nullptr;
    const char* (*aaMethodName)(int) = nullptr;
    int (*aaMethodCost)(int) = nullptr;
    // not refused so far: also true before there is a device and while a method's module is still starting
    bool (*aaMethodAvailable)(int) = nullptr;
    void (*setAaMethod)(int) = nullptr;
    int (*getAaMethod)() = nullptr;
    bool (*hdrSupported)() = nullptr;
    bool (*hdrEnabled)() = nullptr;
    void (*setHdr)(bool) = nullptr;
    void (*setFrameGeneration)(bool) = nullptr;
    void (*frameGenerationState)(G64FrameGenerationState*) = nullptr;
    G64RenderClosedFramesFn closedFrames = nullptr;
    void (*setRenderScale)(int percent) = nullptr;
    void (*setImageQuality)(bool antiAlias, bool mipBias, bool shadowRes, bool ssao, bool softShadows, bool hdrTonemap,
                            bool reversedZ) = nullptr;

    bool hasAaMethods() const { return aaMethodCount && aaMethodName && aaMethodCost && aaMethodAvailable && setAaMethod && getAaMethod; }
    bool hasHdrOutput() const { return hdrSupported && hdrEnabled && setHdr; }
    // Game thread, once the game draws. Frames are generated under our material system only, which holds the game to the rate for it.
    bool hasFrameGeneration() const {
        uint64_t closed = 0;
        unsigned long renderThread = 0;
        return setFrameGeneration && frameGenerationState && closedFrames && closedFrames(&closed, &renderThread);
    }

    // The index of the available method called `name` (case ignored), or -1.
    int findAaMethod(const char* name) const {
        if (!hasAaMethods() || !name) return -1;
        const int count = aaMethodCount();
        for (int method = 0; method < count; ++method) {
            const char* candidate = aaMethodName(method);
            if (candidate && _stricmp(candidate, name) == 0 && aaMethodAvailable(method)) return method;
        }
        return -1;
    }
};

template <typename Function>
void Resolve(HMODULE module, const char* name, Function& function) {
    function = reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(module, name)));
}

inline RendererGraphics ResolveRendererGraphics(HMODULE renderer) {
    RendererGraphics api;
    if (!renderer) return api;
    Resolve(renderer, "Sa12AaMethodCount", api.aaMethodCount);
    Resolve(renderer, "Sa12AaMethodName", api.aaMethodName);
    Resolve(renderer, "Sa12AaMethodCost", api.aaMethodCost);
    Resolve(renderer, "Sa12AaMethodAvailable", api.aaMethodAvailable);
    Resolve(renderer, "Sa12SetAaMethod", api.setAaMethod);
    Resolve(renderer, "Sa12GetAaMethod", api.getAaMethod);
    Resolve(renderer, "Sa12HdrSupported", api.hdrSupported);
    Resolve(renderer, "Sa12HdrEnabled", api.hdrEnabled);
    Resolve(renderer, "Sa12SetHdr", api.setHdr);
    Resolve(renderer, "Sa12SetFrameGeneration", api.setFrameGeneration);
    Resolve(renderer, "Sa12FrameGenerationState", api.frameGenerationState);
    Resolve(renderer, "G64RenderClosedFrames", api.closedFrames);
    Resolve(renderer, "Sa12SetRenderScale", api.setRenderScale);
    Resolve(renderer, "Sa12SetImageQuality", api.setImageQuality);
    return api;
}

// The method the options file asks for: gfx_aa off is "None", on is gfx_aa_method or the default (also when the file names
// "None", written while gfx_aa was off). -1 when the renderer has no such method (the method stays as the renderer chose).
inline int ChosenAaMethod(const RendererGraphics& api, bool aaOn, const std::string& methodName) {
    const int none = api.findAaMethod(kAaNone);
    if (!aaOn) return none;
    const int named = methodName.empty() ? -1 : api.findAaMethod(methodName.c_str());
    return named >= 0 && named != none ? named : api.findAaMethod(kAaDefault);
}

}   // namespace g64gfx
