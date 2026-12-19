// materialsystem.dll: the stock name the engine and the client load. It carries the exports the stock DLL has (CreateInterface and the data
// export `cvar`) and forwards every request to g64render.dll, which holds the material system and the renderer behind it.
#include <windows.h>

#include "../render/render_link.h"
#include "../tested_builds.h"

// The shader DLLs and vguimatsurface read the ICvar pointer from this data export; g64render writes it.
extern "C" void* g_exportedCvar = nullptr;
#pragma comment(linker, "/EXPORT:cvar=g_exportedCvar,DATA")

extern "C" void G64RenderSetCvarSlot(void** slot);
extern "C" void* G64RenderCreateInterface(const char* name, int* returnCode);

namespace {
constexpr int kInterfaceFailed = 1;
}

extern "C" __declspec(dllexport) void* CreateInterface(const char* name, int* returnCode) {
    static const bool linked = [] {
        if (!g64render::LoadRenderDll()) return false;
        G64RenderSetCvarSlot(&g_exportedCvar);
        return true;
    }();
    if (!linked) {
        if (returnCode) *returnCode = kInterfaceFailed;
        return nullptr;
    }
    return G64RenderCreateInterface(name, returnCode);
}
