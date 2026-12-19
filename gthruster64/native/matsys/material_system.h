// CMaterialSystem: the object the engine, the client and the shader DLLs call ("VMaterialSystem080", plus the internal slots the
// shader API reaches). It forwards to the pieces behind it and owns none of the drawing: RenderBackend is created when the device is.
#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "game_files.h"
#include "../gamesdk/console_interface.h"
#include "gmod/imaterialsystem.h"
#include "lightmaps.h"
#include "prefetch_service.h"
#include "render_backend.h"
#include "shader_util.h"
#include "studio_services.h"
#include "system_tail.h"

namespace g64ms {

// The console types (ConVar, ICvar and the rest) are shared with the other DLLs we build.
using namespace g64sdk;

class SystemConsole;

// Sets the data export "cvar" of the DLL.
void PublishCvar(ICvar* cvar);

class MaterialSystem final : public IMaterialSystemInternal, private SystemTailHost {
public:
    static MaterialSystem& instance();

    // The factory the shader API sees for the pieces only the material system can serve (IShaderUtil, the file system).
    void* shaderApiClientInterface(const char* name, int* returnCode);

    // The interface behind a name stock's CreateInterface serves, or null.
    void* interfaceByName(const char* name, int* returnCode);

    CreateInterfaceFn appFactory() const { return appFactory_; }
    RenderBackend* backend() { return backend_.get(); }
    ShaderUtil* shaderUtil() { return util_.get(); }

    bool Connect(CreateInterfaceFn factory) override;
    void Disconnect() override;
    void* QueryInterface(const char* interfaceName) override;
    InitReturnVal_t Init() override;
    void Shutdown() override;
#include "system_slots.inc"
#include "system_internal_slots.inc"

private:
    friend class SystemConsole;
    MaterialSystem();
    ~MaterialSystem();

    // SystemTailHost
    bool renderQueueTooLarge() override;
    void waitForRenderQueue() override;
    void flushRenderQueue() override;
    bool textureExists(const char* name) override;
    bool unloadTestEnabled() override;
    int threadMode() override { return static_cast<int>(threadMode_); }
    void uncacheUnusedMaterials() override { UncacheUnusedMaterials(false); }
    void message(const char* text) override;

    void registerConsole();
    bool createBackend(void* window);
    std::vector<std::wstring> shaderDllPaths() const;
    // Reads the console variables into a configuration, as UpdateConfig does (system_config.cpp).
    MaterialSystem_Config_t configFromConsole() const;
    // The current value of a material system console variable; `fallback` before the console exists.
    int consoleInt(const char* name, int fallback) const;
    float consoleFloat(const char* name, float fallback) const;
    ShaderDeviceInfo_t deviceInfo(const MaterialSystem_Config_t& config) const;
    RenderMode renderMode() const;
    void forEachMaterial(void (*action)(Material&, void*), void* context);
    std::string resolveAlias(const char* name) const;

    CreateInterfaceFn appFactory_ = nullptr;
    CreateInterfaceFn fileSystemFactory_ = nullptr;
    CreateInterfaceFn cvarFactory_ = nullptr;
    IShaderDeviceMgr* deviceMgr_ = nullptr;
    IShaderAPI* api_ = nullptr;
    IShaderDevice* device_ = nullptr;
    IShaderShadow* shadow_ = nullptr;
    IMaterialSystemHardwareConfig* hardware_ = nullptr;
    ICvar* cvar_ = nullptr;
    BaseFileSystemSlots* baseFiles_ = nullptr;
    bool connected_ = false;
    bool initialised_ = false;
    bool modInitialised_ = false;
    bool inFrame_ = false;
    bool inStubMode_ = false;
    bool editorMaterials_ = false;
    bool threadingAllowed_ = true;
    int adapter_ = 0;
    int adapterFlags_ = 0;
    int serviceThread_ = -1;
    MaterialThreadMode_t threadMode_ = MATERIAL_SINGLE_THREADED;
    MaterialHeightClipMode_t heightClip_ = MATERIAL_HEIGHTCLIPMODE_DISABLE;
    IMaterialProxyFactory* pendingProxyFactory_ = nullptr;

    MaterialSystem_Config_t config_;
    MaterialSystemHardwareIdentifier_t identifier_ = {};
    char driverName_[MATERIAL_ADAPTER_NAME_LENGTH] = {};
    std::vector<ModeChangeCallbackFunc_t> modeChangeCallbacks_;
    std::vector<MaterialBufferReleaseFunc_t> releaseFuncs_;
    std::vector<MaterialBufferRestoreFunc_t> restoreFuncs_;
    std::unordered_map<std::string, std::string> textureAliases_;
    std::recursive_mutex lock_;

    std::unique_ptr<LightmapPages> lightmaps_;
    std::unique_ptr<ShaderUtil> util_;
    std::unique_ptr<GameFiles> files_;
    // COLORCORRECTION_VERSION_1, from Connect, after the files it reads: the engine and client.dll look it up before the video mode (and so the
    // backend) exists, as the stock DLL's static object allows.
    std::unique_ptr<ColorCorrectionService> colorCorrection_;
    std::unique_ptr<RenderBackend> backend_;
    PrefetchService prefetch_;   // G64MaterialSystem001, served while the backend exists
    StudioServices studio_;      // G64StudioServices001: the renderer's part of studiorender's draw path, served in the modes with a render queue
    std::unique_ptr<SystemTail> tail_;
    std::unique_ptr<SystemConsole> console_;
};

}   // namespace g64ms
