// The DLL's entry: the two exports stock studiorender.dll has (docs/studiorender-rewrite.md 1.1) and the one object behind
// "VStudioRender025". engine.dll, client.dll, GameUI, vgui2 and the tools find the interface through CreateInterface and
// call the 53 slots of StudioRenderFront; nothing else of this DLL is visible to them.
#include "studio_front.h"

#include "core_jobs.h"
#include "model_files.h"
#include "prop_pass.h"
#include "stock_services.h"
#include "../launcher/launcher_core.h"
#include "../tested_builds.h"

#include <cstddef>
#include <cstring>
#include <memory>
#include <string>

// The tier1 ICvar the stock DLL exports for its users (8 bytes, set in Connect).
extern "C" __declspec(dllexport) void* cvar = nullptr;

namespace {

constexpr char kInterfaceVersion[] = "VStudioRender025";
constexpr char kCvarInterface[] = "VEngineCvar004";
constexpr char kMaterialSystemInterface[] = "VMaterialSystem080";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig012";
constexpr int kSupportsColorOnSecondStreamSlot = 41;     // IMaterialSystemHardwareConfig, counting the DEFCONFIGMETHOD slots
constexpr int kInterfaceOk = 0;
constexpr int kInterfaceFailed = 1;

// The services of the draw path come from the material system and the data cache the engine connected: the material system's
// G64StudioServices004 when it has one (ours, which records into the command stream the render thread executes), otherwise the
// stock-interface path over its render context, which carries every draw out at the call. The model files come from the data cache's
// own interfaces. Connect fails, as stock's does when an interface it needs does not answer, when the material system, the data
// cache or the shared core is missing, and the engine falls back to its own message instead of drawing through a half-connected object.
class ExtensionServiceProvider final : public sr::ServiceProvider {
public:
    bool connect(sr::CreateInterfaceFn factory, sr::FrontServices* services) override;
    void disconnect() override;

private:
    std::unique_ptr<sr::MaterialSystemServices> materialSystem_;
    std::unique_ptr<sr::CoreJobs> jobs_;
    std::unique_ptr<sr::EngineModelFiles> files_;
};

// A switch of the product's options file, <GarrysMod>\gthruster64\gthruster-options.txt; this DLL is
// <GarrysMod>\gthruster64\bin\win64\studiorender.dll. Off when the file or the line is missing.
bool productOptionOn(const char* key) {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&productOptionOn), &self);
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(self, path, MAX_PATH);
    const std::wstring file = gtl::Join(gtl::DirOf(gtl::DirOf(gtl::DirOf(std::wstring(path, length)))), L"gthruster-options.txt");
    for (const gtl::Option& option : gtl::ReadOptions(file))
        if (option.key == key) return option.on;
    return false;
}

bool ExtensionServiceProvider::connect(sr::CreateInterfaceFn factory, sr::FrontServices* services) {
    ::cvar = factory(kCvarInterface, nullptr);
    const G64Core* core = G64CoreGet();
    materialSystem_ = sr::connectMaterialSystem(factory(kMaterialSystemInterface, nullptr));
    if (!materialSystem_ || !core) return false;
    jobs_ = std::make_unique<sr::CoreJobs>(*core);
    files_ = sr::EngineModelFiles::connect(factory);
    if (!files_) return false;
    services->jobs = jobs_.get();
    services->files = files_.get();
    // The studio variables (studio_queue_mode, r_hwmorph, the glint pair) are registered with the engine's console, as stock does.
    services->cvar = static_cast<g64sdk::ICvar*>(::cvar);
    services->log = [core](const std::string& message) { core->Log("studiorender: %s", message.c_str()); };
    services->front = materialSystem_->front;
    services->geometry = materialSystem_->geometry;
    services->materials = materialSystem_->materials;
    services->decalMaterials = materialSystem_->decalMaterials;
    services->textures = materialSystem_->textures;
    services->direct = materialSystem_->direct;
    // Stock asks the hardware config on every model draw (studiorender.dll 0x14121) and drops the colour meshes when the
    // device cannot take colour on a second vertex stream.
    if (void* hardware = factory(kHardwareConfigInterface, nullptr)) {
        services->colorMeshesUsed = [hardware] {
            using SupportsColorOnSecondStream = bool (*)(void*);
            return (*static_cast<SupportsColorOnSecondStream**>(hardware))[kSupportsColorOnSecondStreamSlot](hardware);
        };
    }
    // The far LODs only make sense without the far plane and the distance fades, so they follow the patch gthruster64.dll
    // reports installed (gfx_view_distance above the map's own, which can change while the game runs).
    if (core->size >= offsetof(G64Core, PatchState) + sizeof core->PatchState)
        services->farView = [core] { return (core->PatchState() & G64_PATCH_FAR_VIEW) != 0; };
    services->mode = materialSystem_->front->recordsAsynchronously() ? sr::StudioDrawer::Mode::Parallel : sr::StudioDrawer::Mode::Inline;
    return true;
}

void ExtensionServiceProvider::disconnect() {
    materialSystem_.reset();
    files_.reset();
    jobs_.reset();
}

ExtensionServiceProvider g_provider;
sr::StudioRenderFront g_studioRender(&g_provider);

class StudioPropPass final : public sr::PropPass {
public:
    void* studioRender() override { return static_cast<sr::IStudioRenderGMod*>(&g_studioRender); }
    bool ready() override { return g_studioRender.attached(); }
    void begin() override { g_studioRender.beginPropPass(); }
    void end() override { g_studioRender.endPropPass(); }
    bool hidden(const void* hardware, const float* modelToWorld) override {
        return g_studioRender.propHidden(hardware, *reinterpret_cast<const sr::Matrix3x4*>(modelToWorld));
    }
    bool overridden() override { return g_studioRender.overridden(); }
    bool hasProxies(const void* hardware) override { return g_studioRender.propHasProxies(hardware); }
    bool holdsWhite(const void* hardware, int skin) override { return g_studioRender.propHoldsWhite(hardware, skin); }
    void passBy(const void* info, const float* modelToWorld, int flags) override {
        g_studioRender.passPropBy(*static_cast<const sr::DrawModelInfo*>(info), *reinterpret_cast<const sr::Matrix3x4*>(modelToWorld), flags);
    }
    void draw(const void* info, const float* modelToWorld, int flags) override {
        g_studioRender.drawVisibleProp(*static_cast<const sr::DrawModelInfo*>(info), *reinterpret_cast<const sr::Matrix3x4*>(modelToWorld), flags);
    }
};
StudioPropPass g_propPass;

}   // namespace

extern "C" __declspec(dllexport) sr::PropPass* G64StudioPropPass2() { return &g_propPass; }

extern "C" __declspec(dllexport) void* CreateInterface(const char* name, int* returnCode) {
    const bool known = name && std::strcmp(name, kInterfaceVersion) == 0;
    if (returnCode) *returnCode = known ? kInterfaceOk : kInterfaceFailed;
    return known ? static_cast<void*>(static_cast<sr::IStudioRenderGMod*>(&g_studioRender)) : nullptr;
}
