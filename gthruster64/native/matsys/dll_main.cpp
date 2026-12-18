// materialsystem.dll: the exports the engine and the other game modules resolve.
#include <windows.h>

#include <cstdio>
#include <mutex>

#include "diag.h"
#include "material_system.h"

// The stock DLL exports its ICvar pointer as the data symbol "cvar"; the shader DLLs and vguimatsurface read it.
extern "C" g64ms::ICvar* g_exportedCvar = nullptr;
#pragma comment(linker, "/EXPORT:cvar=g_exportedCvar,DATA")

namespace {

using PrintFn = void (*)(const char* format, ...);
PrintFn g_warning = nullptr;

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
void PublishCvar(ICvar* cvar) { g_exportedCvar = cvar; }
}   // namespace g64ms

extern "C" __declspec(dllexport) void* CreateInterface(const char* name, int* returnCode) {
    static std::once_flag diagnostics;
    std::call_once(diagnostics, connectDiagnostics);
    return g64ms::MaterialSystem::instance().interfaceByName(name, returnCode);
}
