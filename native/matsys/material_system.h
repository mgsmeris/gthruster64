// CMaterialSystem: the object the engine, the client and the shader DLLs call ("VMaterialSystem080", plus the internal slots the
// shader API reaches). It forwards to the pieces behind it and owns none of the drawing: RenderBackend is created when the device is.
#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "game_files.h"
#include "../gamesdk/console_interface.h"
#include "../render/frame_records.h"
#include "gmod/imaterialsystem.h"
#include "lightmaps.h"
#include "material_rebuild.h"
#include "material_var.h"
#include "prefetch_service.h"
#include "render_backend.h"
#include "shader_util.h"
#include "studio_services.h"
#include "system_tail.h"
#include "texture_names.h"

namespace g64ms {

// The console types (ConVar, ICvar and the rest) are shared with the other DLLs we build.
using namespace g64sdk;

class SystemConsole;

// Sets the data export "cvar" of the DLL.
void PublishCvar(ICvar* cvar);

class MaterialSystem final : public IMaterialSystemInternal,
                             private SystemTailHost,
                             private ToneMapSettingsSource,
                             private TextureFallbacks {
public:
    static MaterialSystem& instance();

    // `part` is called on the game thread right before (true) and after (false) the material system's parts of a frame. Null: nobody asks.
    static void setPartObserver(void (*part)(G64GamePart part, bool begins)) { partObserver_.store(part, std::memory_order_release); }

    // The factory the shader API sees for the pieces only the material system can serve (IShaderUtil, the file system).
    void* shaderApiClientInterface(const char* name, int* returnCode);

    // The interface behind a name stock's CreateInterface serves, or null.
    void* interfaceByName(const char* name, int* returnCode);

    CreateInterfaceFn appFactory() const { return appFactory_; }
    // The backend once the device is attached (SetMode): what draws, the textures and the render queue need it.
    RenderBackend* live() const { return backend_ && backend_->hasDevice() ? backend_.get() : nullptr; }
    ShaderUtil* shaderUtil() { return util_.get(); }

    bool Connect(CreateInterfaceFn factory) override;
    void Disconnect() override;
    void* QueryInterface(const char* interfaceName) override;
    InitReturnVal_t Init() override;
    void Shutdown() override;
#include "system_slots.inc"
#include "system_internal_slots.inc"

private:
    struct ObservedPart;
    static inline std::atomic<void (*)(G64GamePart, bool)> partObserver_{nullptr};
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

    // ToneMapSettingsSource
    ToneMapSettings toneMapSettings() const override;

    // TextureFallbacks
    const char* textureName(ITexture* texture) override;
    ITexture* localCubemap() override { return GetLocalCubemap(); }
    ITexture* errorTexture() override { return errorTexture_; }
    ITexture* defaultCubemap() override;
    ITexture* startingCubemap() override { return defaultCubemaps_[0]; }
    void reflectivity(ITexture* texture, float& r, float& g, float& b) override;

    void registerConsole();
    void unregisterConsole();
    bool createBackend(void* window, const MaterialSystem_Config_t& config);   // the device, then createAssets and the device's part of the backend
    // A change of the shader configuration, applied over frames (material_rebuild.h, system_config.cpp).
    const MaterialSystem_Config_t& requestedConfig() const;       // config_, or the one the materials are being rebuilt for
    void showConfig(const MaterialSystem_Config_t& config);       // makes it the one everybody reads
    void stepMaterialRebuild();                                   // one frame's part of the change under way, if any
    void endMaterialRebuild();                                    // the new configuration at once: the caller uncaches every material
    void applyVideoMode();              // the mode config_ asks for, on the device that exists
    bool createAssets();                // the backend without the device: shader DLLs, materials, lightmaps
    void destroyBackend();              // everything createBackend and createAssets made
    std::vector<std::wstring> shaderDllPaths() const;
    // Reads the console variables into a configuration, as UpdateConfig does (system_config.cpp).
    MaterialSystem_Config_t configFromConsole() const;
    void writeConfigToConsole(const MaterialSystem_Config_t& config);
    // The hardware's recommended settings for the current DirectX level, written to the console variables as stock ModInit does.
    void applyRecommendedSettings(bool forceAll);
    // The current value of a material system console variable; `fallback` before the console exists.
    int consoleInt(const char* name, int fallback) const;
    float consoleFloat(const char* name, float fallback) const;
    void setConsole(const char* name, int value);     // a console variable of this DLL; a name it does not have is ignored
    void setConsole(const char* name, float value);
    ShaderDeviceInfo_t deviceInfo(const MaterialSystem_Config_t& config) const;
    RenderMode renderMode() const;
    void forEachMaterial(void (*action)(Material&, void*), void* context);
    // The end of both uncache calls: the textures nobody holds are removed (TextureStack::removeUnused).
    void removeUnusedTextures();
    // mat_reloadtexture: the loaded textures whose name contains `substring` are read again from their files.
    void reloadTexturesNamed(const char* substring);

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
    // A new video mode waits for the next SwapBuffers, as the stock device applies one at its next Present: the engine's mode change
    // callbacks reach the client DLL, which is not loaded yet when the engine first changes the mode at start-up.
    bool videoModePending_ = false;
    bool deviceWindowed_ = true;   // the window mode the device was last given
    bool inStubMode_ = false;
    bool editorMaterials_ = false;
    bool threadingAllowed_ = true;
    int adapter_ = 0;
    int adapterFlags_ = 0;
    int serviceThread_ = -1;
    MaterialThreadMode_t threadMode_ = MATERIAL_SINGLE_THREADED;
    MaterialHeightClipMode_t heightClip_ = MATERIAL_HEIGHTCLIPMODE_DISABLE;
    IMaterialProxyFactory* pendingProxyFactory_ = nullptr;

    MaterialSystem_Config_t config_;   // the engine, the client and the shader DLLs hold references to it
    std::optional<MaterialSystem_Config_t> rebuildingConfig_;   // set while the materials are being rebuilt for it
    MaterialRebuild materialRebuild_;
    MaterialSystemHardwareIdentifier_t identifier_ = {};
    char driverName_[MATERIAL_ADAPTER_NAME_LENGTH] = {};
    std::vector<ModeChangeCallbackFunc_t> modeChangeCallbacks_;
    std::vector<MaterialBufferReleaseFunc_t> releaseFuncs_;
    std::vector<MaterialBufferRestoreFunc_t> restoreFuncs_;
    TextureNames textureNames_;
    std::recursive_mutex lock_;

    std::unique_ptr<LightmapPages> lightmaps_;
    std::unique_ptr<ShaderUtil> util_;
    std::unique_ptr<GameFiles> files_;
    // COLORCORRECTION_VERSION_1, from Connect, after the files it reads: the engine and client.dll look it up before the video mode (and so the
    // backend) exists, as the stock DLL's static object allows.
    std::unique_ptr<ColorCorrectionService> colorCorrection_;
    std::unique_ptr<RenderBackend> backend_;
    ITexture* defaultCubemaps_[2] = {};  // without and with HDR; held as errorTexture_
    ITexture* errorTexture_ = nullptr;   // the texture named "error", one reference held while the device exists
    PrefetchService prefetch_;   // G64MaterialSystem001, served while the backend exists
    StudioServices studio_;      // G64StudioServices: the renderer's part of studiorender's draw path, served in the modes with a render queue
    std::unique_ptr<SystemTail> tail_;
    std::unique_ptr<SystemConsole> console_;
};

}   // namespace g64ms
