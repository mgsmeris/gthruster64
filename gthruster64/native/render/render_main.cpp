// g64render.dll: the entry points the thin fronts (materialsystem.dll, shaderapidx9.dll, studiorender.dll) and the in-game module
// call. The Valve-layout objects the engine and the client use are made here and handed out through G64RenderCreateInterface; the
// fronts only carry the stock file names and exports (docs/dll-regroup.md).
#include <windows.h>

#include <cstdio>
#include <mutex>

#include "../matsys/diag.h"
#include "../matsys/material_system.h"

namespace {

using PrintFn = void (*)(const char* format, ...);
PrintFn g_warning = nullptr;
void** g_cvarSlot = nullptr;   // the front's data export "cvar": the shader DLLs and vguimatsurface read it from materialsystem.dll

void forwardWarning(const char* message) {
    if (g_warning) g_warning("%s", message);
    else std::fputs(message, stderr);   // no engine log (offline tests)
}

// The warnings of the material code go to the engine's log, which tier0 exports.
void connectDiagnostics() {
    if (HMODULE tier0 = GetModuleHandleA("tier0.dll")) g_warning = reinterpret_cast<PrintFn>(GetProcAddress(tier0, "Warning"));
    g64ms::SetWarnSink(&forwardWarning);
}

}   // namespace

namespace g64ms {
void PublishCvar(ICvar* cvar) {
    if (g_cvarSlot) *g_cvarSlot = cvar;
}
}   // namespace g64ms

// The front hands over the address of its exported `cvar` variable before the first interface request.
extern "C" void G64RenderSetCvarSlot(void** slot) { g_cvarSlot = slot; }

extern "C" void* G64RenderCreateInterface(const char* name, int* returnCode) {
    static std::once_flag diagnostics;
    std::call_once(diagnostics, connectDiagnostics);
    return g64ms::MaterialSystem::instance().interfaceByName(name, returnCode);
}
