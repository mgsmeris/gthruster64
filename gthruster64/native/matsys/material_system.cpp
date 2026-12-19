#include "material_system.h"

#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#include "shaderapi/ishadershadow.h"

#include "console.h"
#include "diag.h"
#include "game_layout.h"
#include "stub_system.h"

extern "C" void* Sa12CreateInterface(const char* name, int* rc);
extern "C" void Sa12SetGameRoot(const wchar_t* root);
extern "C" void Sa12SetLog(void (*log)(const char*), void* stockFactory);

namespace g64ms {

namespace {

constexpr const char* kFileSystemVersion = "VFileSystem022";
constexpr const char* kBaseFileSystemVersion = "VBaseFileSystem011";
constexpr const char* kCvarVersions[] = {"VEngineCvar007", "VEngineCvar004"};
constexpr const char* kHardwareConfigVersion = "MaterialSystemHardwareConfig012";
constexpr const char* kColorCorrectionVersion = "COLORCORRECTION_VERSION_1";
constexpr const char* kStdShaderDll = "stdshader_dx9.dll";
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
    if (!std::strcmp(name, sr::kStudioServicesName) && renderMode() != RenderMode::Immediate) return studio_.serviceSet();
    // The shader API's interfaces that the engine, client.dll, studiorender and vguimatsurface ask the material system for
    // (docs/gmod-materialsystem.md 9); the engine stops with "Could not get the debug texture info interface!" without the first.
    if (!std::strcmp(name, kHardwareConfigVersion) || !std::strcmp(name, "DebugTextureInfo001") || !std::strcmp(name, "VBAllocTracker001"))
        return Sa12CreateInterface(name, returnCode);
    if (!std::strcmp(name, "VMaterialSystemConfig002")) return &config_;
    for (const char* version : kCvarVersions)
        if (!std::strcmp(name, version)) return cvar_;
    if (colorCorrection_ && !std::strcmp(name, kColorCorrectionVersion)) return &colorCorrection_->front();
    if (backend_) {
        if (void* served = backend_->shaders().factory()(name, returnCode)) return served;
    }
    // A name stock serves (or a GMod DLL expects) that we do not: logged once each, so the next missing interface shows in the log
    // and not only as the engine's error box.
    {
        static std::mutex seenLock;
        static std::vector<std::string> seen;
        std::lock_guard<std::mutex> hold(seenLock);
        if (std::find(seen.begin(), seen.end(), name) == seen.end()) {
            seen.emplace_back(name);
            Warn("materialsystem: %s asked for, not served\n", name);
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

    Sa12SetLog([](const char* line) { Warn("sa12: %s\n", line); }, nullptr);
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
    util_ = std::make_unique<ShaderUtil>(config_, *lightmaps_);
    util_->setShaderApi(api_);
    colorCorrection_ = std::make_unique<ColorCorrectionService>(*api_, *files_);
    util_->setColorCorrection(&colorCorrection_->front());
    tail_.reset();
    connected_ = deviceMgr_->Connect(&deviceManagerFactory);
    return connected_;
}

void MaterialSystem::Disconnect() {
    prefetch_.detach();
    studio_.detach();
    backend_.reset();
    tail_.reset();
    if (deviceMgr_ && connected_) deviceMgr_->Disconnect();
    connected_ = false;
    colorCorrection_.reset();
    util_.reset();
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
    return INIT_OK;
}

void MaterialSystem::Shutdown() {
    prefetch_.detach();
    studio_.detach();
    backend_.reset();
    tail_.reset();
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
// first, needs its shader. ModInit only has to mark the mod as running.
void MaterialSystem::ModInit() { modInitialised_ = true; }
void MaterialSystem::ModShutdown() { modInitialised_ = false; }

std::vector<std::wstring> MaterialSystem::shaderDllPaths() const {
    std::vector<std::wstring> paths;
    const char* override = std::getenv(kShaderDirectoryVariable);
    const GameLayoutInputs layout = currentGameLayoutInputs();
    const auto exists = [](const std::filesystem::path& file) { return std::filesystem::exists(file); };
    // Each DLL in its own folder: stdshader_dx9 sits in the game's bin\win64, the game's shaders in garrysmod\bin\win64.
    for (const char* name : {kStdShaderDll, kGameShaderDll}) {
        const std::filesystem::path path = (override ? std::filesystem::path(override) : findShaderDirectory(layout, name, exists)) / name;
        if (exists(path)) paths.push_back(path.wstring());
        else Warn("Shader DLL %s was not found\n", name);
    }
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

bool MaterialSystem::createBackend(void* window) {
    const ShaderDeviceInfo_t info = deviceInfo(config_);
    if (!deviceMgr_->SetMode(window, adapter_, info)) return false;
    MaterialAdapterInfo_t adapter;
    deviceMgr_->GetAdapterInfo(adapter_, adapter);
    std::strncpy(driverName_, adapter.m_pDriverName, sizeof driverName_ - 1);
    identifier_.m_pCardName = driverName_;
    identifier_.m_nVendorID = adapter.m_VendorID;
    identifier_.m_nDeviceID = adapter.m_DeviceID;
    config_.dxSupportLevel = hardware_->GetDXSupportLevel();
    if (backend_) return true;

    RenderBackendParts parts{*api_, *device_, *shadow_, *hardware_, config_, *util_, *lightmaps_, *files_, appFactory_, renderMode(), shaderDllPaths()};
    backend_ = RenderBackend::create(parts);
    if (!backend_) return false;
    prefetch_.attach(*backend_);
    if (QueuedRenderContext* queued = backend_->queuedContext()) studio_.attach(*backend_->queue(), *queued, backend_->immediateContext(), backend_->materials());
    tail_ = std::make_unique<SystemTail>(backend_->materials(), static_cast<SystemTailHost&>(*this));
    if (pendingProxyFactory_) tail_->setProxyFactory(pendingProxyFactory_);
    return true;
}

bool MaterialSystem::SetMode(void* hwnd, const MaterialSystem_Config_t& config) {
    config_ = config;
    if (!createBackend(hwnd)) return false;
    int width = 0, height = 0;
    device_->GetBackBufferDimensions(width, height);
    backend_->textures().onBackBufferResized(width, height);
    for (ModeChangeCallbackFunc_t callback : modeChangeCallbacks_) callback();
    return true;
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

void MaterialSystem::GetModeInfo(int adapter, int mode, MaterialVideoMode_t& info) const {
    std::memset(&info, 0, sizeof info);
    if (!deviceMgr_) return;
    ShaderDisplayMode_t display;
    deviceMgr_->GetModeInfo(&display, adapter, mode);
    info.m_Width = display.m_nWidth;
    info.m_Height = display.m_nHeight;
    info.m_Format = display.m_Format;
    info.m_RefreshRate = display.m_nRefreshRateDenominator ? display.m_nRefreshRateNumerator / display.m_nRefreshRateDenominator : 0;
}

void MaterialSystem::AddModeChangeCallBack(ModeChangeCallbackFunc_t func) { modeChangeCallbacks_.push_back(func); }

void MaterialSystem::RemoveModeChangeCallBack(ModeChangeCallbackFunc_t func) {
    std::erase(modeChangeCallbacks_, func);
}

void MaterialSystem::GetDisplayMode(MaterialVideoMode_t& mode) const {
    mode.m_Width = config_.m_VideoMode.m_Width;
    mode.m_Height = config_.m_VideoMode.m_Height;
    mode.m_Format = config_.m_VideoMode.m_Format;
    mode.m_RefreshRate = config_.m_VideoMode.m_RefreshRate;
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

void MaterialSystem::BeginFrame(float) {
    if (!backend_) return;
    inFrame_ = true;
    backend_->beginFrame();
}

void MaterialSystem::EndFrame() {
    if (!backend_) return;
    backend_->endFrame();
    inFrame_ = false;
}

void MaterialSystem::Flush(bool) { if (backend_) backend_->flush(); }
void MaterialSystem::SwapBuffers() { if (backend_) backend_->swapBuffers(); }
void MaterialSystem::ExecuteQueued() { if (backend_) backend_->flush(); }
bool MaterialSystem::IsInFrame() const { return inFrame_; }

void MaterialSystem::SetThreadMode(MaterialThreadMode_t mode, int serviceThread) {
    threadMode_ = mode;
    serviceThread_ = serviceThread;
    if (backend_) backend_->drain();
}

MaterialThreadMode_t MaterialSystem::GetThreadMode() { return threadMode_; }

bool MaterialSystem::IsRenderThreadSafe() {
    if (!backend_ || backend_->mode() == RenderMode::Immediate) return true;
    return backend_->queue()->framesExecuted() == backend_->queue()->frameNumber();
}

bool MaterialSystem::AllowThreading(bool allow, int serviceThread) {
    serviceThread_ = serviceThread;
    const bool previous = threadingAllowed_;
    threadingAllowed_ = allow;
    return previous;
}

IMatRenderContext* MaterialSystem::GetRenderContext() { return backend_ ? &backend_->context() : nullptr; }

void MaterialSystem::ClearBuffers(bool clearColor, bool clearDepth, bool clearStencil) {
    if (backend_) backend_->context().ClearBuffers(clearColor, clearDepth, clearStencil);
}

MaterialLock_t MaterialSystem::Lock() {
    lock_.lock();
    return reinterpret_cast<MaterialLock_t>(this);
}

void MaterialSystem::Unlock(MaterialLock_t) { lock_.unlock(); }

// ---- device resources

void MaterialSystem::ReleaseResources() {
    if (backend_) backend_->drain();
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
void MaterialSystem::CompactMemory() { if (backend_) backend_->textures().releaseUnusedHandles(); }

// ---- SystemTailHost

bool MaterialSystem::renderQueueTooLarge() {
    if (!backend_ || backend_->mode() == RenderMode::Immediate) return false;
    constexpr uint64_t kMaxFramesAhead = 3;
    return backend_->queue()->frameNumber() - backend_->queue()->framesExecuted() > kMaxFramesAhead;
}

void MaterialSystem::waitForRenderQueue() { if (backend_) backend_->drain(); }
void MaterialSystem::flushRenderQueue() { if (backend_) backend_->flush(); }
bool MaterialSystem::textureExists(const char* name) { return backend_ && backend_->textures().isLoaded(resolveAlias(name).c_str()); }
bool MaterialSystem::unloadTestEnabled() { return false; }
void MaterialSystem::message(const char* text) { Warn("%s", text); }

}   // namespace g64ms
