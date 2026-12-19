// IMaterialSystem ("VMaterialSystem080") as GMod x64's materialsystem.dll lays it out: 129 slots (0..128), then the 17 slots of
// IMaterialSystemInternal (129..145) that the shader API and the shader DLLs call on the same object.
// engine.dll, client.dll, studiorender, vguimatsurface and the shader DLLs call this vtable, so the order is forced by them.
//
// It is the SDK 2013 interface (V080) with these differences (docs/gmod-materialsystem.md section 4):
//   - CreateRenderContext and SetRenderContext do not exist (V080 slots 106 and 107);
//   - SetRenderTargetFrameBufferSizeOverrides, GetRenderTargetFrameBufferDimensions, GetDisplayDeviceName, the texture
//     compositor and AsyncFindTexture do not exist;
//   - GMod adds slots 120 to 125 and 128, and orders the tail CreateTextureFromBits (126), CreateNamedTextureFromBitsEx (127).
// The SDK's own types are used for everything but IMaterial, ITexture, IMatRenderContext, IShader and KeyValues, which are the
// ones of this folder. The numbers in the comments are the GMod slots.
//
// Two methods exist in the IAppSystem part: slots 0..4. MSVC lays overloads out in reverse declaration order, which only
// matters for Init: the IAppSystem Init() (slot 3) is declared in the base class, so the two Init overloads do not swap.
#pragma once
#include "appframework/IAppSystem.h"

#include "imatrendercontext.h"
#include "ishader.h"
#include "material_proxies.h"

namespace g64ms {

constexpr const char* kMaterialSystemVersion = "VMaterialSystem080";
constexpr const char* kMaterialSystemStubVersion = "VMaterialSystemStub001";
constexpr int kMaterialSystemSlotCount = 129;
constexpr int kMaterialSystemInternalSlotCount = 17;

class IMaterialSystem : public ::IAppSystem {
public:
    // 0..4 are IAppSystem: Connect, Disconnect, QueryInterface, Init, Shutdown.
    virtual CreateInterfaceFn Init(char const* shaderApiDll, IMaterialProxyFactory* proxyFactory, CreateInterfaceFn fileSystemFactory,
                                   CreateInterfaceFn cvarFactory = nullptr) = 0;                                                     // 5
    virtual void SetShaderAPI(char const* shaderApiDll) = 0;                                                                         // 6
    virtual void SetAdapter(int adapter, int flags) = 0;                                                                             // 7
    virtual void ModInit() = 0;                                                                                                      // 8
    virtual void ModShutdown() = 0;                                                                                                  // 9
    virtual void SetThreadMode(MaterialThreadMode_t mode, int serviceThread = -1) = 0;                                               // 10
    virtual MaterialThreadMode_t GetThreadMode() = 0;                                                                                // 11
    virtual bool IsRenderThreadSafe() = 0;                                                                                           // 12
    virtual void ExecuteQueued() = 0;                                                                                                // 13
    virtual IMaterialSystemHardwareConfig* GetHardwareConfig(const char* version, int* returnCode) = 0;                              // 14
    virtual bool UpdateConfig(bool forceUpdate) = 0;                                                                                 // 15
    virtual bool OverrideConfig(const MaterialSystem_Config_t& config, bool forceUpdate) = 0;                                        // 16
    virtual const MaterialSystem_Config_t& GetCurrentConfigForVideoCard() const = 0;                                                 // 17
    virtual bool GetRecommendedConfigurationInfo(int dxLevel, KeyValues* keyValues) = 0;                                             // 18
    virtual int GetDisplayAdapterCount() const = 0;                                                                                  // 19
    virtual int GetCurrentAdapter() const = 0;                                                                                       // 20
    virtual void GetDisplayAdapterInfo(int adapter, MaterialAdapterInfo_t& info) const = 0;                                          // 21
    virtual int GetModeCount(int adapter) const = 0;                                                                                 // 22
    virtual void GetModeInfo(int adapter, int mode, MaterialVideoMode_t& info) const = 0;                                            // 23
    virtual void AddModeChangeCallBack(ModeChangeCallbackFunc_t func) = 0;                                                           // 24
    virtual void GetDisplayMode(MaterialVideoMode_t& mode) const = 0;                                                                // 25
    virtual bool SetMode(void* hwnd, const MaterialSystem_Config_t& config) = 0;                                                     // 26
    virtual bool SupportsMSAAMode(int msaaMode) = 0;                                                                                 // 27
    virtual const MaterialSystemHardwareIdentifier_t& GetVideoCardIdentifier() const = 0;                                            // 28
    virtual void SpewDriverInfo() const = 0;                                                                                         // 29
    virtual void GetDXLevelDefaults(uint& maxDxLevel, uint& recommendedDxLevel) = 0;                                                 // 30
    virtual void GetBackBufferDimensions(int& width, int& height) const = 0;                                                         // 31
    virtual ImageFormat GetBackBufferFormat() const = 0;                                                                             // 32
    virtual bool SupportsHDRMode(HDRType_t hdrMode) = 0;                                                                             // 33
    virtual bool AddView(void* hwnd) = 0;                                                                                            // 34
    virtual void RemoveView(void* hwnd) = 0;                                                                                         // 35
    virtual void SetView(void* hwnd) = 0;                                                                                            // 36
    virtual void BeginFrame(float frameTime) = 0;                                                                                    // 37
    virtual void EndFrame() = 0;                                                                                                     // 38
    virtual void Flush(bool flushHardware = false) = 0;                                                                              // 39
    virtual void SwapBuffers() = 0;                                                                                                  // 40
    virtual void EvictManagedResources() = 0;                                                                                        // 41
    virtual void ReleaseResources() = 0;                                                                                             // 42
    virtual void ReacquireResources() = 0;                                                                                           // 43
    virtual void AddReleaseFunc(MaterialBufferReleaseFunc_t func) = 0;                                                               // 44
    virtual void RemoveReleaseFunc(MaterialBufferReleaseFunc_t func) = 0;                                                            // 45
    virtual void AddRestoreFunc(MaterialBufferRestoreFunc_t func) = 0;                                                               // 46
    virtual void RemoveRestoreFunc(MaterialBufferRestoreFunc_t func) = 0;                                                            // 47
    virtual void ResetTempHWMemory(bool exitingLevel = false) = 0;                                                                   // 48
    virtual void HandleDeviceLost() = 0;                                                                                             // 49
    virtual int ShaderCount() const = 0;                                                                                             // 50
    virtual int GetShaders(int firstShader, int maxCount, IShader** shaderList) const = 0;                                           // 51
    virtual int ShaderFlagCount() const = 0;                                                                                         // 52
    virtual const char* ShaderFlagName(int index) const = 0;                                                                         // 53
    virtual void GetShaderFallback(const char* shaderName, char* fallbackShader, int fallbackLength) = 0;                            // 54
    virtual IMaterialProxyFactory* GetMaterialProxyFactory() = 0;                                                                    // 55
    virtual void SetMaterialProxyFactory(IMaterialProxyFactory* factory) = 0;                                                        // 56
    virtual void EnableEditorMaterials() = 0;                                                                                        // 57
    virtual void SetInStubMode(bool inStubMode) = 0;                                                                                 // 58
    virtual void DebugPrintUsedMaterials(const char* searchSubString, bool verbose) = 0;                                             // 59
    virtual void DebugPrintUsedTextures() = 0;                                                                                       // 60
    virtual void ToggleSuppressMaterial(char const* materialName) = 0;                                                               // 61
    virtual void ToggleDebugMaterial(char const* materialName) = 0;                                                                  // 62
    virtual bool UsingFastClipping() = 0;                                                                                            // 63
    virtual int StencilBufferBits() = 0;                                                                                             // 64
    virtual void UncacheAllMaterials() = 0;                                                                                          // 65
    virtual void UncacheUnusedMaterials(bool recomputeStateSnapshots = false) = 0;                                                   // 66
    virtual void CacheUsedMaterials() = 0;                                                                                           // 67
    virtual void ReloadTextures() = 0;                                                                                               // 68
    virtual void ReloadMaterials(const char* subString = nullptr) = 0;                                                               // 69
    virtual IMaterial* CreateMaterial(const char* materialName, KeyValues* vmtKeyValues) = 0;                                       // 70
    virtual IMaterial* FindMaterial(char const* materialName, const char* textureGroupName, bool complain = true,
                                    const char* complainPrefix = nullptr) = 0;                                                       // 71
    virtual bool IsMaterialLoaded(char const* materialName) = 0;                                                                     // 72
    virtual MaterialHandle_t FirstMaterial() const = 0;                                                                              // 73
    virtual MaterialHandle_t NextMaterial(MaterialHandle_t handle) const = 0;                                                        // 74
    virtual MaterialHandle_t InvalidMaterial() const = 0;                                                                            // 75
    virtual IMaterial* GetMaterial(MaterialHandle_t handle) const = 0;                                                               // 76
    virtual int GetNumMaterials() const = 0;                                                                                         // 77
    virtual void SetAsyncTextureLoadCache(void* fileCache) = 0;                                                                      // 78
    virtual ITexture* FindTexture(char const* textureName, const char* textureGroupName, bool complain = true,
                                  int additionalCreationFlags = 0) = 0;                                                              // 79
    virtual bool IsTextureLoaded(char const* textureName) const = 0;                                                                 // 80
    virtual ITexture* CreateProceduralTexture(const char* textureName, const char* textureGroupName, int width, int height,
                                              ImageFormat format, int flags) = 0;                                                    // 81
    virtual void BeginRenderTargetAllocation() = 0;                                                                                  // 82
    virtual void EndRenderTargetAllocation() = 0;                                                                                    // 83
    virtual ITexture* CreateRenderTargetTexture(int width, int height, RenderTargetSizeMode_t sizeMode, ImageFormat format,
                                                MaterialRenderTargetDepth_t depth = MATERIAL_RT_DEPTH_SHARED) = 0;                   // 84
    virtual ITexture* CreateNamedRenderTargetTextureEx(const char* name, int width, int height, RenderTargetSizeMode_t sizeMode,
                                                       ImageFormat format, MaterialRenderTargetDepth_t depth = MATERIAL_RT_DEPTH_SHARED,
                                                       unsigned int textureFlags = TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT,
                                                       unsigned int renderTargetFlags = 0) = 0;                                      // 85
    virtual ITexture* CreateNamedRenderTargetTexture(const char* name, int width, int height, RenderTargetSizeMode_t sizeMode,
                                                     ImageFormat format, MaterialRenderTargetDepth_t depth = MATERIAL_RT_DEPTH_SHARED,
                                                     bool clampTexCoords = true, bool autoMipMap = false) = 0;                       // 86
    virtual ITexture* CreateNamedRenderTargetTextureEx2(const char* name, int width, int height, RenderTargetSizeMode_t sizeMode,
                                                        ImageFormat format, MaterialRenderTargetDepth_t depth = MATERIAL_RT_DEPTH_SHARED,
                                                        unsigned int textureFlags = TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT,
                                                        unsigned int renderTargetFlags = 0) = 0;                                     // 87
    virtual void BeginLightmapAllocation() = 0;                                                                                      // 88
    virtual void EndLightmapAllocation() = 0;                                                                                        // 89
    virtual int AllocateLightmap(int width, int height, int offsetIntoLightmapPage[2], IMaterial* material) = 0;                     // 90
    virtual int AllocateWhiteLightmap(IMaterial* material) = 0;                                                                      // 91
    virtual void UpdateLightmap(int lightmapPageId, int lightmapSize[2], int offsetIntoLightmapPage[2], float* floatImage,
                                float* floatImageBump1, float* floatImageBump2, float* floatImageBump3) = 0;                         // 92
    virtual int GetNumSortIDs() = 0;                                                                                                 // 93
    virtual void GetSortInfo(MaterialSystem_SortInfo_t* sortInfoArray) = 0;                                                          // 94
    virtual void GetLightmapPageSize(int lightmap, int* width, int* height) const = 0;                                               // 95
    virtual void ResetMaterialLightmapPageInfo() = 0;                                                                                // 96
    virtual void ClearBuffers(bool clearColor, bool clearDepth, bool clearStencil = false) = 0;                                      // 97
    virtual IMatRenderContext* GetRenderContext() = 0;                                                                               // 98
    virtual bool SupportsShadowDepthTextures() = 0;                                                                                  // 99
    virtual void BeginUpdateLightmaps() = 0;                                                                                         // 100
    virtual void EndUpdateLightmaps() = 0;                                                                                           // 101
    virtual MaterialLock_t Lock() = 0;                                                                                               // 102
    virtual void Unlock(MaterialLock_t lock) = 0;                                                                                    // 103
    virtual ImageFormat GetShadowDepthTextureFormat() = 0;                                                                           // 104
    virtual bool SupportsFetch4() = 0;                                                                                               // 105
    virtual bool SupportsCSAAMode(int numSamples, int qualityLevel) = 0;                                                             // 106
    virtual void RemoveModeChangeCallBack(ModeChangeCallbackFunc_t func) = 0;                                                        // 107
    virtual IMaterial* FindProceduralMaterial(const char* materialName, const char* textureGroupName, KeyValues* vmtKeyValues) = 0;  // 108
    virtual ImageFormat GetNullTextureFormat() = 0;                                                                                  // 109
    virtual void AddTextureAlias(const char* alias, const char* realName) = 0;                                                       // 110
    virtual void RemoveTextureAlias(const char* alias) = 0;                                                                          // 111
    virtual int AllocateDynamicLightmap(int lightmapSize[2], int* outOffsetIntoPage, int frameId) = 0;                               // 112
    virtual void SetExcludedTextures(const char* scriptName) = 0;                                                                    // 113
    virtual void UpdateExcludedTextures() = 0;                                                                                       // 114
    virtual bool IsInFrame() const = 0;                                                                                              // 115
    virtual void CompactMemory() = 0;                                                                                                // 116
    virtual void ReloadFilesInList(IFileList* filesToReload) = 0;                                                                    // 117
    virtual bool AllowThreading(bool allow, int serviceThread) = 0;                                                                  // 118
    virtual IMaterial* FindMaterialEx(char const* materialName, const char* textureGroupName, int context, bool complain = true,
                                      const char* complainPrefix = nullptr) = 0;                                                     // 119
    // GMod-only (system_tail.h has the meaning of each).
    virtual void FlushIfRenderQueueTooLarge() = 0;                                                                                   // 120
    virtual bool TextureExistsByName(const char* name) = 0;                                                                          // 121
    virtual bool IsMissing(const char* name) = 0;                                                                                    // 122
    virtual IMaterial* GetErrorMaterialRealTimeVersion() = 0;                                                                        // 123
    virtual void NoteMissing(const char* name) = 0;                                                                                  // 124
    virtual void ClearMissing(bool unloadUnreferenced) = 0;                                                                          // 125
    virtual ITexture* CreateTextureFromBits(int width, int height, int mips, ImageFormat format, int srcBufferSize, byte* srcBits) = 0;  // 126
    virtual ITexture* CreateNamedTextureFromBitsEx(const char* name, const char* textureGroupName, int width, int height, int mips,
                                                   ImageFormat format, int srcBufferSize, byte* srcBits, int flags) = 0;             // 127
    virtual void SetFlag(bool value) = 0;                                                                                            // 128
};

// IMaterialSystemInternal: the part of CMaterialSystem the shader API, the shader DLLs and studiorender reach through the same
// object. Names follow the SDK's TF branch header, whose order and kinds match the bodies (docs/gmod-materialsystem.md).
class IMaterialSystemInternal : public IMaterialSystem {
public:
    virtual IMaterial* GetCurrentMaterial() = 0;                                                                                     // 129
    virtual int GetLightmapPage() = 0;                                                                                               // 130
    virtual int GetLightmapWidth(int lightmap) const = 0;                                                                            // 131
    virtual int GetLightmapHeight(int lightmap) const = 0;                                                                           // 132
    virtual ITexture* GetLocalCubemap() = 0;                                                                                         // 133
    virtual void ForceDepthFuncEquals(bool enable) = 0;                                                                              // 134
    virtual MaterialHeightClipMode_t GetHeightClipMode() = 0;                                                                        // 135
    virtual void AddMaterialToMaterialList(IMaterialInternal* material) = 0;                                                         // 136
    virtual void RemoveMaterial(IMaterialInternal* material) = 0;                                                                    // 137
    virtual void RemoveMaterialSubRect(IMaterialInternal* material) = 0;                                                             // 138
    virtual bool InFlashlightMode() const = 0;                                                                                       // 139
    virtual bool CanUseEditorMaterials() const = 0;                                                                                  // 140
    virtual const char* GetForcedTextureLoadPathID() = 0;                                                                            // 141
    virtual ICallQueue* GetRenderCallQueue() = 0;                                                                                    // 142
    virtual void UnbindMaterial(IMaterial* material) = 0;                                                                            // 143
    virtual unsigned long GetRenderThreadId() const = 0;                                                                             // 144
    virtual bool DetermineProxyReplacements(IMaterialInternal* material, KeyValues* vmtKeyValues, KeyValues* patchKeyValues) = 0;    // 145
};

// The stub client.dll holds (VMaterialSystemStub001): IMaterialSystem and one more slot that points the stub at the real system.
class IMaterialSystemStub : public IMaterialSystem {
public:
    virtual void SetRealMaterialSystem(IMaterialSystem* realSystem) = 0;                                                             // 129
};

}   // namespace g64ms
