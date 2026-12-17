// The DLL's entry: the two exports stock studiorender.dll has (docs/studiorender-rewrite.md 1.1) and the one object behind
// "VStudioRender025". engine.dll, client.dll, GameUI, vgui2 and the tools find the interface through CreateInterface and
// call the 53 slots of StudioRenderFront; nothing else of this DLL is visible to them.
#include "studio_front.h"

#include <cstring>
#include <string>

// The tier1 ICvar the stock DLL exports for its users (8 bytes, set in Connect).
extern "C" __declspec(dllexport) void* cvar = nullptr;

namespace {

constexpr char kInterfaceVersion[] = "VStudioRender025";
constexpr char kCvarInterface[] = "VEngineCvar004";
constexpr int kInterfaceOk = 0;
constexpr int kInterfaceFailed = 1;

// The services come from the materials system's G64MaterialSystem001 extension (A2) and the data cache (B2). Until those
// DLLs exist this provider reports the missing extension and Connect fails, as stock's does when its required interfaces
// do not answer, so the engine falls back to its own message instead of drawing through a half-connected object.
class ExtensionServiceProvider final : public sr::ServiceProvider {
public:
    bool connect(sr::CreateInterfaceFn factory, sr::FrontServices*) override;
    void disconnect() override;
};

bool ExtensionServiceProvider::connect(sr::CreateInterfaceFn factory, sr::FrontServices*) {
    ::cvar = factory(kCvarInterface, nullptr);
    return false;
}

void ExtensionServiceProvider::disconnect() {}

ExtensionServiceProvider g_provider;
sr::StudioRenderFront g_studioRender(&g_provider);

}   // namespace

extern "C" __declspec(dllexport) void* CreateInterface(const char* name, int* returnCode) {
    const bool known = name && std::strcmp(name, kInterfaceVersion) == 0;
    if (returnCode) *returnCode = known ? kInterfaceOk : kInterfaceFailed;
    return known ? static_cast<void*>(static_cast<sr::IStudioRenderGMod*>(&g_studioRender)) : nullptr;
}
