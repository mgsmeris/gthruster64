// The DLL's entry: the two exports stock studiorender.dll has (docs/studiorender-rewrite.md 1.1) and the one object behind
// "VStudioRender025". engine.dll, client.dll, GameUI, vgui2 and the tools find the interface through CreateInterface and
// call the 53 slots of StudioRenderFront; nothing else of this DLL is visible to them.
#include "studio_front.h"

#include "core_jobs.h"
#include "stock_services.h"

#include <cstring>
#include <memory>
#include <string>

// The tier1 ICvar the stock DLL exports for its users (8 bytes, set in Connect).
extern "C" __declspec(dllexport) void* cvar = nullptr;

namespace {

constexpr char kInterfaceVersion[] = "VStudioRender025";
constexpr char kCvarInterface[] = "VEngineCvar004";
constexpr char kMaterialSystemInterface[] = "VMaterialSystem080";
constexpr int kInterfaceOk = 0;
constexpr int kInterfaceFailed = 1;

// The services of the draw path come from the material system the engine connected: its G64StudioServices001 when it has one (ours,
// which records into the command stream the render thread executes), otherwise the stock-interface path over its render context, which
// carries every draw out at the call. The model files (B2, the data cache) have no source yet, so Connect still reports failure, as
// stock's does when an interface it needs does not answer, and the engine falls back to its own message instead of drawing through a
// half-connected object.
class ExtensionServiceProvider final : public sr::ServiceProvider {
public:
    bool connect(sr::CreateInterfaceFn factory, sr::FrontServices* services) override;
    void disconnect() override;

private:
    std::unique_ptr<sr::MaterialSystemServices> materialSystem_;
    std::unique_ptr<sr::CoreJobs> jobs_;
};

bool ExtensionServiceProvider::connect(sr::CreateInterfaceFn factory, sr::FrontServices* services) {
    ::cvar = factory(kCvarInterface, nullptr);
    const G64Core* core = G64CoreGet();
    materialSystem_ = sr::connectMaterialSystem(factory(kMaterialSystemInterface, nullptr));
    if (!materialSystem_ || !core) return false;
    jobs_ = std::make_unique<sr::CoreJobs>(*core);
    services->jobs = jobs_.get();
    services->front = materialSystem_->front;
    services->geometry = materialSystem_->geometry;
    services->materials = materialSystem_->materials;
    services->decalMaterials = materialSystem_->decalMaterials;
    services->textures = materialSystem_->textures;
    services->direct = materialSystem_->direct;
    services->mode = materialSystem_->front->recordsAsynchronously() ? sr::StudioDrawer::Mode::Parallel : sr::StudioDrawer::Mode::Inline;
    return services->files != nullptr;
}

void ExtensionServiceProvider::disconnect() {
    materialSystem_.reset();
    jobs_.reset();
}

ExtensionServiceProvider g_provider;
sr::StudioRenderFront g_studioRender(&g_provider);

}   // namespace

extern "C" __declspec(dllexport) void* CreateInterface(const char* name, int* returnCode) {
    const bool known = name && std::strcmp(name, kInterfaceVersion) == 0;
    if (returnCode) *returnCode = known ? kInterfaceOk : kInterfaceFailed;
    return known ? static_cast<void*>(static_cast<sr::IStudioRenderGMod*>(&g_studioRender)) : nullptr;
}
