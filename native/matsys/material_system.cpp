#include "material_system.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

#include "shaderapi/ishadershadow.h"

#include "console.h"
#include "diag.h"
#include "draw_lightmap.h"
#include "game_layout.h"
#include "var_block.h"
#include "stub_system.h"

extern "C" void* Sa12CreateInterface(const char* name, int* rc);
extern "C" void Sa12ApplyVideoMode();
extern "C" void Sa12SetGameRoot(const wchar_t* root);
extern "C" void Sa12SetLog(void (*log)(const char*), void* stockFactory);
extern "C" bool Sa12ApplyProductOptions();
extern "C" void Sa12ApplyFrameGenerationOption();
extern "C" uint64_t Sa12FrameGenerationCapNanoseconds();

namespace g64ms {

namespace {

// What the studio renderer binds with while there is no render thread: `system` is the MaterialSystem.
RenderContext& contextOf(void* system) { return *static_cast<RenderContext*>(static_cast<MaterialSystem*>(system)->GetRenderContext()); }

sr::PlainBind PlainBindFor(MaterialSystem& system) {
    sr::PlainBind bind;
    bind.system = &system;
    bind.keepValues = [](void* self, void* material) -> void* { return contextOf(self).keepValues(static_cast<IMaterial*>(material)); };
    bind.bind = [](void*, void* context, void* material, void* values, void* glint) {
        auto& target = *static_cast<RenderContext*>(static_cast<IMatRenderContext*>(context));
        if (values) target.bindWithValues(static_cast<IMaterial*>(material), *static_cast<VarBlock*>(values), static_cast<ITexture*>(glint));
        else target.bindWithoutProxies(static_cast<IMaterial*>(material));
    };
    bind.unbind = [](void* self, void* material) { contextOf(self).unbindValues(static_cast<IMaterial*>(material)); };
    bind.dropValues = [](void*, void* values) { static_cast<VarBlock*>(values)->release(); };
    bind.setLightmap = [](void* self, void* material, void* texture) {
        writeLightmap(static_cast<Material&>(*static_cast<IMaterial*>(material)), static_cast<ITexture*>(texture),
                      [self](const char* name) { return static_cast<MaterialSystem*>(self)->FindTexture(name, sr::kLightmapGroup, true, 0); });
    };
    bind.readsModelMatrix = [](void* material) { return static_cast<Material&>(*static_cast<IMaterial*>(material)).readsModelMatrix(); };
    return bind;
}

constexpr const char* kFileSystemVersion = "VFileSystem022";
constexpr const char* kBaseFileSystemVersion = "VBaseFileSystem011";
constexpr const char* kCvarVersions[] = {"VEngineCvar007", "VEngineCvar004"};
constexpr const char* kHardwareConfigVersion = "MaterialSystemHardwareConfig012";
constexpr const char* kColorCorrectionVersion = "COLORCORRECTION_VERSION_1";
constexpr const char* kDebugShaderDll = "stdshader_dbg.dll";   // the debug views' shaders (DebugLuxels, ...), loaded first as in the stock DLL
// One DLL per dx level from the lowest up to the hardware's, as stock's CShaderSystem::Init (0x490C0) and ModInit (0x4A283) load
// them: stdshader_dx6 holds shaders the later DLLs dropped (Eyeball, Decal, ...), game_shader_dx<n> are the mod's (GMod ships none).
constexpr const char* kStdShaderDllFormat = "stdshader_dx%d.dll";
constexpr const char* kGameLevelShaderDllFormat = "game_shader_dx%d.dll";
constexpr int kLowestShaderDllLevel = 6;
constexpr int kDxLevelsPerShaderDll = 10;   // dx level 95 loads up to stdshader_dx9
constexpr const char* kErrorTextureName = "error";
constexpr const char* kErrorTextureGroup = "Other textures";   // TEXTURE_GROUP_OTHER
constexpr const char* kGameShaderDll = "game_shader_generic_garrysmod.dll";
constexpr const char* kModeVariable = "G64_MATSYS_MODE";
constexpr const char* kGameRootVariable = "G64_GAME_ROOT";   // the game folder, when this DLL is not in its bin\win64 (tests)
constexpr const char* kShaderDirectoryVariable = "G64_SHADER_DLL_DIR";   // where the shader DLLs are, when not beside this DLL (tests)
constexpr int kRenderModeImmediate = 0;
constexpr int kRenderModeQueuedInline = 1;

// The factories the material system hands to the shader API and takes from the engine are plain function pointers, which
// carry no context: they find the one material system through instance().
void* deviceManagerFactory(const char* name, int* returnCode) { return MaterialSystem::instance().shaderApiClientInterface(name, returnCode); }
void* shaderApiFactory(const char* name, int* returnCode) { return Sa12CreateInterface(name, returnCode); }

// ShaderDLL004 as the stock material system serves it (CShaderDLL, vtable 0xB9910): it holds no shaders of its own, so it counts none, and
// connecting it only succeeds.
class EmptyShaderDll final : public IShaderDllInternal {
public:
    bool Connect(CreateInterfaceFn, bool) override { return true; }
    void Disconnect(bool) override {}
    int ShaderCount() const override { return 0; }
    IShader* GetShader(int) override { return nullptr; }
};

CreateInterfaceFn s_initCvarFactory = nullptr;
CreateInterfaceFn s_initFileSystemFactory = nullptr;
void* initFactory(const char* name, int* returnCode) {
    if (s_initCvarFactory) {
        if (void* found = s_initCvarFactory(name, returnCode)) return found;
    }
    return s_initFileSystemFactory ? s_initFileSystemFactory(name, returnCode) : nullptr;
}

}   // namespace

MaterialSystem& MaterialSystem::instance() {
    static MaterialSystem system;
    return system;
}

// ---- the interfaces this DLL serves

void* MaterialSystem::interfaceByName(const char* name, int* returnCode) {
    if (returnCode) *returnCode = 0;
    if (!std::strcmp(name, kMaterialSystemVersion)) return static_cast<IMaterialSystem*>(this);
    if (!std::strcmp(name, kMaterialSystemStubVersion)) {
        static StubSystem stub;
        return &stub;
    }
    if (!std::strcmp(name, "ShaderDLL004")) {
        static EmptyShaderDll shaderDll;
        return &shaderDll;
    }
    if (!std::strcmp(name, kMaterialExtensionName)) return static_cast<IG64MaterialSystem*>(&prefetch_);
    if (!std::strcmp(name, sr::kPlainBindName) && renderMode() == RenderMode::Immediate) {
        static sr::PlainBind plainBind = PlainBindFor(*this);
        return &plainBind;
    }
    if (!std::strcmp(name, sr::kStudioServicesName) && renderMode() != RenderMode::Immediate) return studio_.serviceSet();
    // The shader API's interfaces that the engine, client.dll, studiorender and vguimatsurface ask the material system for
    // (docs/gmod-materialsystem.md 9); the engine stops with "Could not get the debug texture info interface!" without the first.
    if (!std::strcmp(name, kHardwareConfigVersion) || !std::strcmp(name, "DebugTextureInfo001") || !std::strcmp(name, "VBAllocTracker001"))
        return Sa12CreateInterface(name, returnCode);
    if (!std::strcmp(name, "VMaterialSystemConfig002")) return &config_;
    for (const char* version : kCvarVersions)
        if (!std::strcmp(name, version)) return cvar_;
    if (colorCorrection_ && !std::strcmp(name, kColorCorrectionVersion)) return &colorCorrection_->front();
    if (backend_)
        if (void* served = backend_->shaders().ownInterface(name)) return served;
    // A name stock serves (or a GMod DLL expects) that we do not: logged once each, so the next missing interface shows in the log
    // and not only as the engine's error box.
    {
        static std::mutex seenLock;
        static std::vector<std::string> seen;
        std::lock_guard<std::mutex> hold(seenLock);
        if (std::find(seen.begin(), seen.end(), name) == seen.end()) {
            seen.emplace_back(name);
            Note("%s asked for, not served", name);
        }
    }
    if (returnCode) *returnCode = 1;
    return nullptr;
}

void* MaterialSystem::QueryInterface(const char* interfaceName) { return interfaceByName(interfaceName, nullptr); }

void* MaterialSystem::shaderApiClientInterface(const char* name, int* returnCode) {
    if (returnCode) *returnCode = 0;
    if (!std::strcmp(name, "VShaderUtil001")) return util_.get();
    if (!std::strcmp(name, kFileSystemVersion) || !std::strcmp(name, "QueuedLoaderVersion004")) return appFactory_ ? appFactory_(name, returnCode) : nullptr;
    if (appFactory_) {
        if (void* found = appFactory_(name, returnCode)) return found;
    }
    return nullptr;
}

// ---- lifecycle

bool MaterialSystem::Connect(CreateInterfaceFn factory) {
    if (!factory) {
        Warn("The material system no factory!\n");
        return false;
    }
    appFactory_ = factory;
    auto* fileSystem = static_cast<BaseFileSystemSlots*>(factory(kBaseFileSystemVersion, nullptr));
    if (!fileSystem) fileSystem = static_cast<BaseFileSystemSlots*>(factory(kFileSystemVersion, nullptr));
    if (!fileSystem) {
        Warn("The material system requires the filesystem to run!\n");
        return false;
    }
    baseFiles_ = fileSystem;
    files_ = std::make_unique<GameFiles>(*baseFiles_);
    for (const char* version : kCvarVersions)
        if (!cvar_) cvar_ = static_cast<ICvar*>(factory(version, nullptr));
    PublishCvar(cvar_);

    // To the log only: the first draws of a place write a hundred lines and more on the render thread, and the console is slow. The player
    // sees what concerns a choice of his own: an anti-aliasing method the graphics card refuses.
    Sa12SetLog([](const char* line) {
        if (std::strstr(line, "is not available on this device")) Warn("sa12: %s\n", line);
        else Note("sa12: %s\n", line);
    }, nullptr);
    // the renderer's switches before any device exists (render_options.cpp)
    if (Sa12ApplyProductOptions()) Warn("sa12: switches from gthruster-options.txt applied\n");
    Sa12ApplyFrameGenerationOption();
    deviceMgr_ = static_cast<IShaderDeviceMgr*>(Sa12CreateInterface(SHADER_DEVICE_MGR_INTERFACE_VERSION, nullptr));
    api_ = static_cast<IShaderAPI*>(Sa12CreateInterface(SHADERAPI_INTERFACE_VERSION, nullptr));
    device_ = static_cast<IShaderDevice*>(Sa12CreateInterface(SHADER_DEVICE_INTERFACE_VERSION, nullptr));
    shadow_ = static_cast<IShaderShadow*>(Sa12CreateInterface(SHADERSHADOW_INTERFACE_VERSION, nullptr));
    hardware_ = static_cast<IMaterialSystemHardwareConfig*>(Sa12CreateInterface(kHardwareConfigVersion, nullptr));
    if (!deviceMgr_ || !api_ || !device_ || !shadow_ || !hardware_) {
        Warn("Missing shader API\n");
        return false;
    }
    lightmaps_ = std::make_unique<LightmapPages>(*api_);
    textureNames_.usePages([pages = lightmaps_.get()](int page) { return pages->handle(page); });
    util_ = std::make_unique<ShaderUtil>(config_, *lightmaps_);
    util_->setShaderApi(api_);
    colorCorrection_ = std::make_unique<ColorCorrectionService>(*api_, *files_);
    util_->setColorCorrection(&colorCorrection_->front());
    tail_.reset();
    connected_ = deviceMgr_->Connect(&deviceManagerFactory);
    return connected_;
}

void MaterialSystem::destroyBackend() {
    // Whoever reads a texture value stops first: the frames recorded so far and the load jobs, whose shaders use the answer unchecked.
    if (live()) {
        live()->drain();
        live()->materials().cancelLoads();
    }
    SetTextureFallbacks(nullptr);
    if (errorTexture_ && live()) live()->textures().services().release(errorTexture_);
    errorTexture_ = nullptr;
    for (ITexture*& cubemap : defaultCubemaps_) {
        if (cubemap && live()) live()->textures().services().release(cubemap);
        cubemap = nullptr;
    }
    prefetch_.detach();
    studio_.detach();
    endMaterialRebuild();
    materialRebuild_ = {};
    backend_.reset();
    tail_.reset();
}

void MaterialSystem::Disconnect() {
    unregisterConsole();
    destroyBackend();
    if (deviceMgr_ && connected_) deviceMgr_->Disconnect();
    connected_ = false;
    colorCorrection_.reset();
    util_.reset();
    textureNames_.usePages(nullptr);
    lightmaps_.reset();
    files_.reset();
}

InitReturnVal_t MaterialSystem::Init() {
    if (!connected_) return INIT_FAILED;
    deviceMgr_->SetAdapter(adapter_, adapterFlags_);
    const InitReturnVal_t status = deviceMgr_->Init();
    if (status != INIT_OK) return status;
    const char* rootOverride = std::getenv(kGameRootVariable);
    const std::filesystem::path root = rootOverride ? std::filesystem::path(rootOverride) : gameRoot(currentGameLayoutInputs());
    Sa12SetGameRoot(root.c_str());
    initialised_ = true;
    registerConsole();
    // The engine copies the configuration before it sets a video mode, and its video options page shows mat_dxlevel: both
    // carry the hardware's level from here on, as the stock DLL has them after its Init.
    if (hardware_) {
        config_.dxSupportLevel = hardware_->GetDXSupportLevel();
        setConsole("mat_dxlevel", config_.dxSupportLevel);
    }
    // The materials exist from here, before the video mode: vguimatsurface's Init makes its own, as the stock DLL allows.
    if (!createAssets()) {
        Warn("The material system could not make its materials\n");
        return INIT_FAILED;
    }
    return INIT_OK;
}

void MaterialSystem::Shutdown() {
    destroyBackend();
    if (deviceMgr_ && initialised_) deviceMgr_->Shutdown();
    initialised_ = false;
}

CreateInterfaceFn MaterialSystem::Init(char const* shaderApiDll, IMaterialProxyFactory* proxyFactory, CreateInterfaceFn fileSystemFactory,
                                       CreateInterfaceFn cvarFactory) {
    SetShaderAPI(shaderApiDll);
    cvarFactory_ = cvarFactory;
    fileSystemFactory_ = fileSystemFactory;
    s_initCvarFactory = cvarFactory;
    s_initFileSystemFactory = fileSystemFactory;
    if (!Connect(&initFactory) || Init() != INIT_OK) return nullptr;
    pendingProxyFactory_ = proxyFactory;
    if (backend_) SetMaterialProxyFactory(proxyFactory);
    return &shaderApiFactory;
}

void MaterialSystem::SetShaderAPI(char const*) {}   // the shader API is this DLL's own (sa12): there is nothing to load
void MaterialSystem::SetAdapter(int adapter, int flags) {
    adapter_ = adapter;
    adapterFlags_ = flags;
}

// The shader DLLs are loaded when the backend is made rather than in ModInit: the error material, which the dictionary makes
// first, needs its shader. What is left of stock's ModInit (0x18001E960) is the recommended settings of the hardware's dx level,
// written into the console variables; the configuration takes them with the engine's next UpdateConfig.
void MaterialSystem::ModInit() {
    modInitialised_ = true;
    applyRecommendedSettings(false);
}
void MaterialSystem::ModShutdown() { modInitialised_ = false; }

std::vector<std::wstring> MaterialSystem::shaderDllPaths() const {
    std::vector<std::wstring> paths;
    const char* override = std::getenv(kShaderDirectoryVariable);
    const GameLayoutInputs layout = currentGameLayoutInputs();
    const auto exists = [](const std::filesystem::path& file) { return std::filesystem::exists(file); };
    // Each DLL in its own folder: the stdshader DLLs sit in the game's bin\win64, the game's shaders in garrysmod\bin\win64.
    // A shader of a later DLL replaces one of the same name in an earlier DLL (stock's FindShader, 0x48DA0, searches the last first).
    // Stock skips a missing level DLL silently; of the game's own DLL it says it could not load it.
    const auto add = [&](const std::string& name, bool required) {
        const std::filesystem::path path = (override ? std::filesystem::path(override) : findShaderDirectory(layout, name.c_str(), exists)) / name;
        if (exists(path)) paths.push_back(path.wstring());
        else if (required) Warn("Couldn't load shader dll: %s\n", name.c_str());
    };
    const auto levelDll = [](const char* format, int level) {
        char name[MAX_PATH];
        std::snprintf(name, sizeof name, format, level);
        return std::string(name);
    };
    const int highestLevel = (hardware_ ? hardware_->GetDXSupportLevel() : config_.dxSupportLevel) / kDxLevelsPerShaderDll;
    add(kDebugShaderDll, true);
    for (int level = kLowestShaderDllLevel; level <= highestLevel; ++level) add(levelDll(kStdShaderDllFormat, level), true);
    for (int level = kLowestShaderDllLevel; level <= highestLevel; ++level) add(levelDll(kGameLevelShaderDllFormat, level), false);
    add(kGameShaderDll, true);
    return paths;
}

// ---- device and configuration

RenderMode MaterialSystem::renderMode() const {
    if (const char* text = std::getenv(kModeVariable)) {
        const int value = std::atoi(text);
        if (value == kRenderModeImmediate) return RenderMode::Immediate;
        if (value == kRenderModeQueuedInline) return RenderMode::QueuedInline;
    }
    return RenderMode::QueuedThreaded;
}

ShaderDeviceInfo_t MaterialSystem::deviceInfo(const MaterialSystem_Config_t& config) const {
    ShaderDeviceInfo_t info;
    info.m_DisplayMode.m_nWidth = config.m_VideoMode.m_Width;
    info.m_DisplayMode.m_nHeight = config.m_VideoMode.m_Height;
    info.m_DisplayMode.m_Format = config.m_VideoMode.m_Format;
    info.m_DisplayMode.m_nRefreshRateNumerator = config.m_VideoMode.m_RefreshRate;
    info.m_DisplayMode.m_nRefreshRateDenominator = config.m_VideoMode.m_RefreshRate ? 1 : 0;
    info.m_nBackBufferCount = 1;
    info.m_nAASamples = config.m_nAASamples;
    info.m_nDXLevel = config.dxSupportLevel;
    info.m_nWindowedSizeLimitWidth = config.m_WindowedSizeLimitWidth;
    info.m_nWindowedSizeLimitHeight = config.m_WindowedSizeLimitHeight;
    info.m_bWindowed = config.Windowed();
    info.m_bResizing = config.Resizing();
    info.m_bUseStencil = config.Stencil();
    info.m_bLimitWindowedSize = (config.m_Flags & MATSYS_VIDCFG_FLAGS_LIMIT_WINDOWED_SIZE) != 0;
    info.m_bWaitForVSync = config.WaitForVSync();
    info.m_bScaleToOutputResolution = (config.m_Flags & MATSYS_VIDCFG_FLAGS_SCALE_TO_OUTPUT_RESOLUTION) != 0;
    info.m_bUsingMultipleWindows = (config.m_Flags & MATSYS_VIDCFG_FLAGS_USING_MULTIPLE_WINDOWS) != 0;
    return info;
}

bool MaterialSystem::createBackend(void* window, const MaterialSystem_Config_t& config) {
    const ShaderDeviceInfo_t info = deviceInfo(config);
    if (!deviceMgr_->SetMode(window, adapter_, info)) {
        Warn("The shader API could not set the video mode\n");
        return false;
    }
    deviceWindowed_ = info.m_bWindowed;
    MaterialAdapterInfo_t adapter;
    deviceMgr_->GetAdapterInfo(adapter_, adapter);
    std::strncpy(driverName_, adapter.m_pDriverName, sizeof driverName_ - 1);
    identifier_.m_pCardName = driverName_;
    identifier_.m_nVendorID = adapter.m_VendorID;
    identifier_.m_nDeviceID = adapter.m_DeviceID;
    config_.dxSupportLevel = hardware_->GetDXSupportLevel();
    if (!createAssets()) return false;
    if (!backend_->attachDevice()) {
        Warn("The texture library could not start on the device\n");
        return false;
    }
    // Stock's texture manager makes its error texture under this name; a file of that name is not expected, and a texture whose
    // file is missing draws as the error pattern.
    if (!errorTexture_) errorTexture_ = backend_->textures().services().load(kErrorTextureName, kErrorTextureGroup, 0);
    if (!defaultCubemaps_[0]) {
        defaultCubemaps_[0] = backend_->textures().services().loadCubeMap("engine/defaultcubemap", 0);
        defaultCubemaps_[1] = backend_->textures().services().loadCubeMap("engine/defaultcubemap.hdr", 0);
    }
    backend_->textures().setTargetClear([this](ITexture* target) {
        if (!live()) return;
        IMatRenderContext& context = live()->context();
        context.PushRenderTargetAndViewport(target);
        context.ClearColor4ub(0, 0, 0, 255);
        context.ClearBuffers(true, false, false);
        context.PopRenderTargetAndViewport();
    });
    SetTextureFallbacks(this);
    prefetch_.attach(*backend_);
    if (QueuedRenderContext* queued = backend_->queuedContext()) studio_.attach(*backend_->queue(), *queued, backend_->immediateContext(), backend_->materials());
    return true;
}

bool MaterialSystem::createAssets() {
    if (backend_) return true;
    RenderBackendParts parts{*api_, *device_, *shadow_, *hardware_, config_, *util_, *lightmaps_, *files_, textureNames_, appFactory_, renderMode(), shaderDllPaths(),
                             static_cast<const ToneMapSettingsSource*>(this)};
    backend_ = RenderBackend::create(parts);
    if (!backend_) return false;
    tail_ = std::make_unique<SystemTail>(backend_->materials(), static_cast<SystemTailHost&>(*this));
    if (pendingProxyFactory_) tail_->setProxyFactory(pendingProxyFactory_);
    return true;
}

// The first call makes the device. A later one changes the mode of the device that exists: everything loaded on it stays, where the
// stock DLL makes a new device and loads everything again.
//
// What it keeps of `config` is what the stock SetMode (0x23340) keeps: the video mode and the window and stencil flags. Everything else
// goes into the console variables, and reaches the configuration with the engine's next UpdateConfig. The first call makes the device;
// a later one gives the device that exists its new mode at the next SwapBuffers.
bool MaterialSystem::SetMode(void* hwnd, const MaterialSystem_Config_t& config) {
    const bool firstMode = !live();
    Note("SetMode: %dx%d at %d Hz, flags %X, multisampling %d/%d%s", config.m_VideoMode.m_Width, config.m_VideoMode.m_Height,
         config.m_VideoMode.m_RefreshRate, config.m_Flags, config.m_nAASamples, config.m_nAAQuality, firstMode ? "" : " (on the device that exists)");
    if (firstMode && !createBackend(hwnd, config)) return false;
    MaterialSystem_Config_t kept = requestedConfig();
    kept.m_VideoMode = config.m_VideoMode;
    kept.SetFlag(MATSYS_VIDCFG_FLAGS_WINDOWED, config.Windowed());
    kept.SetFlag(MATSYS_VIDCFG_FLAGS_STENCIL, config.Stencil());
    writeConfigToConsole(config);
    if (!firstMode) {
        OverrideConfig(kept, false);   // its result asks for a lightmap redownload; SetMode reports success
        return true;
    }
    config_ = kept;
    if (backend_) backend_->shaders().setFlashlightSupport(config_.m_bSupportFlashlight);
    int width = 0, height = 0;
    device_->GetBackBufferDimensions(width, height);
    live()->backBufferResized(width, height);
    return true;
}

// The order of the stock device (CShaderDeviceDx8::ResizeWindow): the engine's callbacks, then the new back buffer. Called on the game
// thread with every recorded frame drawn, so the callbacks and the resize see no frame in flight.
//
// The callbacks have the engine rebuild what depends on the back buffer (its fonts, the client's HUD). The stock device resets for every
// change of mode; ours keeps its back buffer unless the size or the window mode changes, and a change of anything else leaves the engine
// nothing to rebuild, so the callbacks stay out of it.
void MaterialSystem::applyVideoMode() {
    videoModePending_ = false;
    const ShaderDeviceInfo_t info = deviceInfo(config_);
    int width = 0, height = 0;
    device_->GetBackBufferDimensions(width, height);
    const bool sameBackBuffer = info.m_bWindowed == deviceWindowed_ && (!info.m_DisplayMode.m_nWidth || info.m_DisplayMode.m_nWidth == width) &&
                                (!info.m_DisplayMode.m_nHeight || info.m_DisplayMode.m_nHeight == height);
    live()->drain();
    if (!sameBackBuffer)
        for (ModeChangeCallbackFunc_t callback : modeChangeCallbacks_) callback();
    api_->ChangeVideoMode(info);
    Sa12ApplyVideoMode();
    deviceWindowed_ = info.m_bWindowed;
    device_->GetBackBufferDimensions(width, height);
    live()->backBufferResized(width, height);
    Note("video mode applied: %dx%d, %s%s", width, height, deviceWindowed_ ? "windowed" : "full screen",
         sameBackBuffer ? " (same back buffer, the engine's callbacks not called)" : "");
}

IMaterialSystemHardwareConfig* MaterialSystem::GetHardwareConfig(const char* version, int* returnCode) {
    return static_cast<IMaterialSystemHardwareConfig*>(Sa12CreateInterface(version, returnCode));
}

const MaterialSystem_Config_t& MaterialSystem::GetCurrentConfigForVideoCard() const { return config_; }
bool MaterialSystem::GetRecommendedConfigurationInfo(int dxLevel, KeyValues* keyValues) { return deviceMgr_ && deviceMgr_->GetRecommendedConfigurationInfo(adapter_, dxLevel, reinterpret_cast<::KeyValues*>(keyValues)); }
int MaterialSystem::GetDisplayAdapterCount() const { return deviceMgr_ ? deviceMgr_->GetAdapterCount() : 0; }
int MaterialSystem::GetCurrentAdapter() const { return adapter_; }

void MaterialSystem::GetDisplayAdapterInfo(int adapter, MaterialAdapterInfo_t& info) const {
    std::memset(&info, 0, sizeof info);
    if (deviceMgr_) deviceMgr_->GetAdapterInfo(adapter, info);
}

int MaterialSystem::GetModeCount(int adapter) const { return deviceMgr_ ? deviceMgr_->GetModeCount(adapter) : 0; }

namespace {

MaterialVideoMode_t videoModeOf(const ShaderDisplayMode_t& display) {
    MaterialVideoMode_t mode{};
    mode.m_Width = display.m_nWidth;
    mode.m_Height = display.m_nHeight;
    mode.m_Format = display.m_Format;
    mode.m_RefreshRate = display.m_nRefreshRateDenominator ? display.m_nRefreshRateNumerator / display.m_nRefreshRateDenominator : 0;
    return mode;
}

}  // namespace

void MaterialSystem::GetModeInfo(int adapter, int mode, MaterialVideoMode_t& info) const {
    std::memset(&info, 0, sizeof info);
    if (!deviceMgr_) return;
    ShaderDisplayMode_t display;
    deviceMgr_->GetModeInfo(&display, adapter, mode);
    info = videoModeOf(display);
}

void MaterialSystem::AddModeChangeCallBack(ModeChangeCallbackFunc_t func) { modeChangeCallbacks_.push_back(func); }

void MaterialSystem::RemoveModeChangeCallBack(ModeChangeCallbackFunc_t func) {
    std::erase(modeChangeCallbacks_, func);
}

// The adapter's current display mode, the desktop's, as stock answers (0x1cf10: the device manager's GetCurrentModeInfo). It is not
// the game's own size: at every start the engine lowers the saved window size to this (engine.dll 1131d3) and writes the result back
// to the registry, so the game's size here, 640x480 before the first mode, started every game at 640x480 and saved that.
void MaterialSystem::GetDisplayMode(MaterialVideoMode_t& mode) const {
    std::memset(&mode, 0, sizeof mode);
    if (!deviceMgr_) return;
    ShaderDisplayMode_t display;
    deviceMgr_->GetCurrentModeInfo(&display, adapter_);
    mode = videoModeOf(display);
}

bool MaterialSystem::SupportsMSAAMode(int msaaMode) { return api_ && api_->SupportsMSAAMode(msaaMode); }
const MaterialSystemHardwareIdentifier_t& MaterialSystem::GetVideoCardIdentifier() const { return identifier_; }

void MaterialSystem::SpewDriverInfo() const {
    Warn("Driver: %s (vendor %x device %x), dx level %d\n", driverName_, identifier_.m_nVendorID, identifier_.m_nDeviceID, config_.dxSupportLevel);
}

void MaterialSystem::GetDXLevelDefaults(uint& maxDxLevel, uint& recommendedDxLevel) {
    maxDxLevel = hardware_ ? hardware_->GetMaxDXSupportLevel() : 0;
    recommendedDxLevel = hardware_ ? hardware_->GetDXSupportLevel() : 0;
}

void MaterialSystem::GetBackBufferDimensions(int& width, int& height) const {
    width = height = 0;
    if (device_) device_->GetBackBufferDimensions(width, height);
}

ImageFormat MaterialSystem::GetBackBufferFormat() const { return device_ ? device_->GetBackBufferFormat() : IMAGE_FORMAT_UNKNOWN; }
bool MaterialSystem::SupportsHDRMode(HDRType_t hdrMode) { return hardware_ && hardware_->SupportsHDRMode(hdrMode); }
bool MaterialSystem::AddView(void* hwnd) { return device_ && device_->AddView(hwnd); }
void MaterialSystem::RemoveView(void* hwnd) { if (device_) device_->RemoveView(hwnd); }
void MaterialSystem::SetView(void* hwnd) { if (device_) device_->SetView(hwnd); }

// ---- the frame

struct MaterialSystem::ObservedPart {
    explicit ObservedPart(G64GamePart part) : part_(part), observer_(partObserver_.load(std::memory_order_acquire)) {
        if (observer_) observer_(part_, true);
    }
    ~ObservedPart() {
        if (observer_) observer_(part_, false);
    }
    ObservedPart(const ObservedPart&) = delete;
    ObservedPart& operator=(const ObservedPart&) = delete;

private:
    const G64GamePart part_;
    void (*const observer_)(G64GamePart, bool);
};

void MaterialSystem::BeginFrame(float frameTime) {
    if (!live()) return;
    const ObservedPart observed(G64GamePart::BeginFrame);
    inFrame_ = true;
    live()->beginFrame(frameTime);
}

void MaterialSystem::EndFrame() {
    if (!live()) return;
    const ObservedPart observed(G64GamePart::EndFrame);
    live()->endFrame();
    inFrame_ = false;
}

void MaterialSystem::Flush(bool) { if (live()) live()->flush(); }
void MaterialSystem::SwapBuffers() {
    if (!live()) return;
    const ObservedPart observed(G64GamePart::Swap);
    live()->swapBuffers();
    if (videoModePending_) applyVideoMode();
    stepMaterialRebuild();
    // Last: what follows is the engine's next frame, which begins with its input.
    GeneratedFrameLimit& limit = live()->generatedFrameLimit();
    if (const uint64_t shortest = Sa12FrameGenerationCapNanoseconds()) {
        const ObservedPart waiting(G64GamePart::RenderWait);
        limit.wait(shortest);
    } else {
        limit.forget();
    }
}
void MaterialSystem::ExecuteQueued() { if (live()) live()->flush(); }
bool MaterialSystem::IsInFrame() const { return inFrame_; }

void MaterialSystem::SetThreadMode(MaterialThreadMode_t mode, int serviceThread) {
    threadMode_ = mode;
    serviceThread_ = serviceThread;
    if (live()) live()->drain();
}

MaterialThreadMode_t MaterialSystem::GetThreadMode() { return threadMode_; }

bool MaterialSystem::IsRenderThreadSafe() {
    if (!live() || live()->mode() == RenderMode::Immediate) return true;
    return live()->queue()->framesExecuted() == live()->queue()->frameNumber();
}

bool MaterialSystem::AllowThreading(bool allow, int serviceThread) {
    serviceThread_ = serviceThread;
    const bool previous = threadingAllowed_;
    threadingAllowed_ = allow;
    return previous;
}

IMatRenderContext* MaterialSystem::GetRenderContext() { return live() ? &live()->context() : nullptr; }

void MaterialSystem::ClearBuffers(bool clearColor, bool clearDepth, bool clearStencil) {
    if (live()) live()->context().ClearBuffers(clearColor, clearDepth, clearStencil);
}

MaterialLock_t MaterialSystem::Lock() {
    lock_.lock();
    return reinterpret_cast<MaterialLock_t>(this);
}

void MaterialSystem::Unlock(MaterialLock_t) { lock_.unlock(); }

// ---- device resources

void MaterialSystem::ReleaseResources() {
    if (live()) live()->drain();
    for (MaterialBufferReleaseFunc_t release : releaseFuncs_) release();
    if (device_) device_->ReleaseResources();
}

void MaterialSystem::ReacquireResources() {
    if (device_) device_->ReacquireResources();
    for (MaterialBufferRestoreFunc_t restore : restoreFuncs_) restore(0);
}

void MaterialSystem::HandleDeviceLost() { ReleaseResources(); }
void MaterialSystem::EvictManagedResources() {}
void MaterialSystem::AddReleaseFunc(MaterialBufferReleaseFunc_t func) { releaseFuncs_.push_back(func); }
void MaterialSystem::RemoveReleaseFunc(MaterialBufferReleaseFunc_t func) { std::erase(releaseFuncs_, func); }
void MaterialSystem::AddRestoreFunc(MaterialBufferRestoreFunc_t func) { restoreFuncs_.push_back(func); }
void MaterialSystem::RemoveRestoreFunc(MaterialBufferRestoreFunc_t func) { std::erase(restoreFuncs_, func); }
void MaterialSystem::ResetTempHWMemory(bool) {}
void MaterialSystem::CompactMemory() {
    if (!live()) return;
    waitForRenderQueue();   // the handles are the render thread's while it draws
    live()->textures().releaseUnusedHandles();
}

// ---- SystemTailHost

bool MaterialSystem::renderQueueTooLarge() {
    if (!live() || live()->mode() == RenderMode::Immediate) return false;
    constexpr uint64_t kMaxFramesAhead = 3;
    return live()->queue()->frameNumber() - live()->queue()->framesExecuted() > kMaxFramesAhead;
}

void MaterialSystem::waitForRenderQueue() { if (live()) live()->drain(); }
void MaterialSystem::flushRenderQueue() { if (live()) live()->flush(); }
bool MaterialSystem::textureExists(const char* name) { return live() && live()->textures().isLoaded(name); }
bool MaterialSystem::unloadTestEnabled() { return false; }
void MaterialSystem::message(const char* text) { Warn("%s", text); }

}   // namespace g64ms
