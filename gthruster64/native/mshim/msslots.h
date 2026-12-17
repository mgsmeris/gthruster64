// Slot numbers and names of GMod x64 materialsystem.dll's interfaces (docs/gmod-materialsystem.md,
// sections 4-7), the interface numbers used in trace record codes, and the argument types the typed
// slots are declared with (mstyped.inc).
//
// The slot numbers are those of the stock binary, not of the SDK header where they differ:
// IMaterialSystem has 129 slots (V080 has 130), IMatRenderContext has no AddRef/Release.
#pragma once
#include <type_traits>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace msc {

// Record code = slot | (interface << 8).
enum Iface : uint8_t {
    IF_CTL = 0,         // events of the shim itself (control records, see mstrace.h)
    IF_MS,              // VMaterialSystem080: 129 interface slots, 17 IMaterialSystemInternal slots, 1 class slot
    IF_CTX,             // IMatRenderContext: 199 interface slots, 30 internal slots, 7 class slots
    IF_HWCFG,           // MaterialSystemHardwareConfig012
    IF_CC,              // COLORCORRECTION_VERSION_1
    IF_SHSYS,           // ShaderSystem002
    IF_SHDLL,           // ShaderDLL004
    IF_STUB,            // VMaterialSystemStub001, primary base
    IF_STUBCTX,         // VMaterialSystemStub001, second base (the stub's IMatRenderContext)
    IF_FACTORY,         // the CreateInterface function the engine gave the stock DLL (requests it makes)
    IF_COUNT
};

constexpr int kSlotCount[IF_COUNT] = { 0, 147, 236, 78, 29, 7, 6, 148, 200, 0 };

constexpr uint16_t makeCode(Iface i, int slot) { return uint16_t((i << 8) | slot); }

// Control records (IF_CTL): the slot field says which.
enum CtlEvent : int {
    CTL_START = 0,          // [qpc frequency, qpc at start, stock module path]
    CTL_CREATE_INTERFACE,   // [name, returned pointer, proxied (0/1), return code]
    CTL_CVAR_SYNC,          // [value of our `cvar` export cell, value of the stock DLL's cell before the copy]
    CTL_STOP
};

// Names of the slots, for dumps. Overloads that MSVC lays out in reverse declaration order carry the
// parameter that tells them apart.
inline constexpr const char* kMsNames[147] = {
    "Connect", "Disconnect", "QueryInterface", "Init", "Shutdown", "InitWithFactories", "SetShaderAPI", "SetAdapter",
    "ModInit", "ModShutdown", "SetThreadMode", "GetThreadMode", "IsRenderThreadSafe", "ExecuteQueued",
    "GetHardwareConfig", "UpdateConfig", "OverrideConfig", "GetCurrentConfigForVideoCard",
    "GetRecommendedConfigurationInfo", "GetDisplayAdapterCount", "GetCurrentAdapter", "GetDisplayAdapterInfo",
    "GetModeCount", "GetModeInfo", "AddModeChangeCallBack", "GetDisplayMode", "SetMode", "SupportsMSAAMode",
    "GetVideoCardIdentifier", "SpewDriverInfo", "GetDXLevelDefaults", "GetBackBufferDimensions",
    "GetBackBufferFormat", "SupportsHDRMode", "AddView", "RemoveView", "SetView", "BeginFrame", "EndFrame", "Flush",
    "SwapBuffers", "EvictManagedResources", "ReleaseResources", "ReacquireResources", "AddReleaseFunc",
    "RemoveReleaseFunc", "AddRestoreFunc", "RemoveRestoreFunc", "ResetTempHWMemory", "HandleDeviceLost",
    "ShaderCount", "GetShaders", "ShaderFlagCount", "ShaderFlagName", "GetShaderFallback", "GetMaterialProxyFactory",
    "SetMaterialProxyFactory", "EnableEditorMaterials", "SetInStubMode", "DebugPrintUsedMaterials",
    "DebugPrintUsedTextures", "ToggleSuppressMaterial", "ToggleDebugMaterial", "UsingFastClipping",
    "StencilBufferBits", "UncacheAllMaterials", "UncacheUnusedMaterials", "CacheUsedMaterials", "ReloadTextures",
    "ReloadMaterials", "CreateMaterial", "FindMaterial", "IsMaterialLoaded", "FirstMaterial", "NextMaterial",
    "InvalidMaterial", "GetMaterial", "GetNumMaterials", "SetAsyncTextureLoadCache", "FindTexture", "IsTextureLoaded",
    "CreateProceduralTexture", "BeginRenderTargetAllocation", "EndRenderTargetAllocation", "CreateRenderTargetTexture",
    "CreateNamedRenderTargetTextureEx", "CreateNamedRenderTargetTexture", "CreateNamedRenderTargetTextureEx2",
    "BeginLightmapAllocation", "EndLightmapAllocation", "AllocateLightmap", "AllocateWhiteLightmap", "UpdateLightmap",
    "GetNumSortIDs", "GetSortInfo", "GetLightmapPageSize", "ResetMaterialLightmapPageInfo", "ClearBuffers",
    "GetRenderContext", "SupportsShadowDepthTextures", "BeginUpdateLightmaps", "EndUpdateLightmaps", "Lock", "Unlock",
    "GetShadowDepthTextureFormat", "SupportsFetch4", "SupportsCSAAMode", "RemoveModeChangeCallBack",
    "FindProceduralMaterial", "GetNullTextureFormat", "AddTextureAlias", "RemoveTextureAlias",
    "AllocateDynamicLightmap", "SetExcludedTextures", "UpdateExcludedTextures", "IsInFrame", "CompactMemory",
    "ReloadFilesInList", "AllowThreading", "FindMaterialEx",
    // GMod-only slots (docs/gmod-materialsystem.md section 4; names are inferred from the bodies)
    "FlushIfQueueTooLarge", "Gmod121", "IsMissingMaterialListed", "GetErrorMaterialRealTimeVersion",
    "NoteMissingMaterial", "ClearMissingMaterials", "CreateTextureFromBits", "CreateNamedTextureFromBitsEx", "Gmod128",
    // IMaterialSystemInternal
    "GetCurrentMaterial", "GetLightmapPage", "GetLightmapWidth", "GetLightmapHeight", "GetLocalCubemap",
    "ForceDepthFuncEquals", "GetHeightClipMode", "AddMaterialToMaterialList", "RemoveMaterial",
    "RemoveMaterialSubRect", "InFlashlightMode", "CanUseEditorMaterials", "GetForcedTextureLoadPathID",
    "GetRenderCallQueue", "UnbindMaterial", "GetRenderThreadId", "DetermineProxyReplacements",
    "ClassSlot146"
};

inline constexpr const char* kCtxNames[236] = {
    "BeginRender", "EndRender", "Flush", "BindLocalCubemap", "SetRenderTarget", "GetRenderTarget",
    "GetRenderTargetDimensions", "Bind", "BindLightmapPage", "DepthRange", "ClearBuffers", "ReadPixels",
    "SetAmbientLight", "SetLight", "SetAmbientLightCube", "CopyRenderTargetToTexture", "SetFrameBufferCopyTexture",
    "GetFrameBufferCopyTexture", "MatrixMode", "PushMatrix", "PopMatrix", "LoadMatrix(3x4)", "LoadMatrix(VMatrix)",
    "MultMatrix(3x4)", "MultMatrix(VMatrix)", "MultMatrixLocal(3x4)", "MultMatrixLocal(VMatrix)", "GetMatrix(3x4)",
    "GetMatrix(VMatrix)", "LoadIdentity", "Ortho", "PerspectiveX", "PickMatrix", "Rotate", "Translate", "Scale",
    "Viewport", "GetViewport", "CullMode", "SetHeightClipMode", "SetHeightClipZ", "FogMode", "FogStart", "FogEnd",
    "SetFogZ", "GetFogMode", "FogColor3f", "FogColor3fv", "FogColor3ub", "FogColor3ubv", "GetFogColor",
    "SetNumBoneWeights", "CreateStaticMesh", "DestroyStaticMesh", "GetDynamicMesh", "CreateStaticVertexBuffer",
    "CreateStaticIndexBuffer", "DestroyVertexBuffer", "DestroyIndexBuffer", "GetDynamicVertexBuffer",
    "GetDynamicIndexBuffer", "BindVertexBuffer", "BindIndexBuffer", "Draw", "SelectionMode", "SelectionBuffer",
    "ClearSelectionNames", "LoadSelectionName", "PushSelectionName", "PopSelectionName", "ClearColor3ub",
    "ClearColor4ub", "OverrideDepthEnable", "DrawScreenSpaceQuad", "SyncToken", "ComputePixelWidthOfSphere",
    "CreateOcclusionQueryObject", "DestroyOcclusionQueryObject", "BeginOcclusionQueryDrawing",
    "EndOcclusionQueryDrawing", "OcclusionQuery_GetNumPixelsRendered", "SetFlashlightMode", "SetFlashlightState",
    "GetHeightClipMode", "ComputePixelDiameterOfSphere", "EnableUserClipTransformOverride", "UserClipTransform",
    "GetFlashlightMode", "ResetOcclusionQueryObject", "Unused3", "CreateMorph", "DestroyMorph", "BindMorph",
    "SetFlexWeights", "Unused4", "Unused5", "Unused6", "Unused7", "Unused8", "ReadPixelsAndStretch", "GetWindowSize",
    "DrawScreenSpaceRectangle", "LoadBoneMatrix", "PushRenderTargetAndViewport(tex,depth,rect)",
    "PushRenderTargetAndViewport(tex,rect)", "PushRenderTargetAndViewport(tex)", "PushRenderTargetAndViewport()",
    "PopRenderTargetAndViewport", "BindLightmapTexture", "CopyRenderTargetToTextureEx", "CopyTextureToRenderTargetEx",
    "PerspectiveOffCenterX", "SetFloatRenderingParameter", "SetIntRenderingParameter", "SetVectorRenderingParameter",
    "SetStencilEnable", "SetStencilFailOperation", "SetStencilZFailOperation", "SetStencilPassOperation",
    "SetStencilCompareFunction", "SetStencilReferenceValue", "SetStencilTestMask", "SetStencilWriteMask",
    "ClearStencilBufferRectangle", "SetRenderTargetEx", "PushCustomClipPlane", "PopCustomClipPlane", "GetMaxToRender",
    "GetMaxVerticesToRender", "GetMaxIndicesToRender", "DisableAllLocalLights", "CompareMaterialCombos",
    "GetFlexMesh", "SetFlashlightStateEx", "GetLocalCubemap", "ClearBuffersObeyStencil", "EnableClipping",
    "GetFogDistances", "BeginPIXEvent", "EndPIXEvent", "SetPIXMarker", "BeginBatch", "BindBatch", "DrawBatch",
    "EndBatch", "GetCallQueue", "GetWorldSpaceCameraPosition", "GetWorldSpaceCameraVectors", "ResetToneMappingScale",
    "SetGoalToneMappingScale", "TurnOnToneMapping", "SetToneMappingScaleLinear", "GetToneMappingScaleLinear",
    "SetShadowDepthBiasFactors", "PerformFullScreenStencilOperation", "SetLightingOrigin", "SetScissorRect",
    "BeginMorphAccumulation", "EndMorphAccumulation", "AccumulateMorph", "PushDeformation", "PopDeformation",
    "GetNumActiveDeformations", "GetMorphAccumulatorTexCoord", "GetDynamicMeshEx", "FogMaxDensity",
    "GetCurrentMaterial", "GetCurrentNumBones", "GetCurrentProxy", "EnableColorCorrection", "AddLookup",
    "RemoveLookup", "LockLookup", "LoadLookup", "UnlockLookup", "SetLookupWeight", "ResetLookupWeights",
    "SetResetable", "SetFullScreenDepthTextureValidityFlag", "SetNonInteractivePacifierTexture",
    "SetNonInteractiveTempFullscreenBuffer", "EnableNonInteractiveMode", "RefreshFrontBufferNonInteractive",
    "LockRenderData", "UnlockRenderData", "AddRefRenderData", "ReleaseRenderData", "IsRenderData", "PrintfVA", "Printf",
    "Knob", "OverrideAlphaWriteEnable", "OverrideColorWriteEnable", "ClearBuffersObeyStencilEx",
    // GMod-only slots 194-198 (docs/gmod-materialsystem.md section 5)
    "SetFilterOverride", "FlushAndWait", "Gmod196", "Gmod197", "GetFogMaxDensity",
    // IMatRenderContextInternal, minus the async texture methods
    "GetFloatRenderingParameter", "GetIntRenderingParameter", "GetVectorRenderingParameter", "SwapBuffers",
    "SetCurrentMaterialInternal", "GetCurrentMaterialInternal", "GetLightmapPage", "ForceDepthFuncEquals",
    "InFlashlightMode", "BindStandardTexture", "GetLightmapDimensions", "GetBoundMorphFormat", "GetRenderTargetEx",
    "DrawClearBufferQuad", "OnHook213", "OnHook214", "OnHook215", "OnHook216", "OnHook217", "OnHook218",
    "SyncMatrices", "SyncMatrix", "ForceHardwareSync", "BeginFrame", "EndFrame", "SetFrameTime", "SetCurrentProxy",
    "MarkRenderDataUnused", "GetCallQueueInternal", "QueueIsTooLarge",
    // class-level virtuals of CMatRenderContext
    "ClassSlot229", "ClassSlot230", "ClassSlot231", "ClassSlot232", "ClassSlot233", "ClassSlot234", "ClassSlot235"
};

inline constexpr const char* kHwcfgPrefix = "HwConfig";
inline constexpr const char* kCcPrefix = "ColorCorrection";
inline constexpr const char* kShsysNames[7] = {
    "GetShaderAPITextureBindHandle", "BindTexture", "BindTexture2", "TakeSnapshot", "DrawSnapshot", "IsUsingGraphics",
    "CanUseEditorMaterials" };
inline constexpr const char* kShdllNames[6] = { "Connect", "Disconnect", "ShaderCount", "GetShader", "Slot4", "Slot5" };

constexpr int slotIndex(const char* const* names, int count, const char* name) {
    for (int i = 0; i < count; ++i) {
        const char* a = names[i];
        const char* b = name;
        while (*a && *a == *b) { ++a; ++b; }
        if (!*a && !*b) return i;
    }
    return -1;
}

constexpr int msSlot(const char* name) { return slotIndex(kMsNames, 147, name); }
constexpr int ctxSlot(const char* name) { return slotIndex(kCtxNames, 236, name); }

// Name of a slot for dumps: a name from the tables, or "<interface prefix><slot>".
inline const char* ifaceName(int iface) {
    static const char* const n[IF_COUNT] = { "ctl", "IMaterialSystem", "IMatRenderContext", "HardwareConfig",
        "ColorCorrection", "ShaderSystem", "ShaderDLL", "Stub", "StubContext", "Factory" };
    return (iface >= 0 && iface < IF_COUNT) ? n[iface] : "?";
}

// ---- argument and result types of the typed slots (mstyped.inc) ----
// Pointer types that tell the recorder what a pointer means. All are plain pointers in the ABI.
struct Mat;     // IMaterial*: recorded as a handle; a returned one also by name
struct Tex;     // ITexture*: recorded as a handle; a returned one also by name and mapping size
struct Mesh;    // IMesh*: a handle
struct Kv;      // KeyValues*: a handle and, when the stock build is known, the tree as text
template <size_t N> struct Bytes { unsigned char b[N]; };   // N bytes the pointer refers to, read after the call
template <class T> struct IsBytes : std::false_type {};
template <size_t N> struct IsBytes<Bytes<N>> : std::true_type {};

using Matrix3x4 = Bytes<48>;
using Matrix4x4 = Bytes<64>;
using Vector3 = Bytes<12>;
using Vector2 = Bytes<8>;
using Int2 = Bytes<8>;
using MaterialConfig = Bytes<0x7C>;       // MaterialSystem_Config_t in GMod
using FlashlightState = Bytes<0x98>;      // FlashlightState_t
using LightDesc = Bytes<88>;              // LightDesc_t
using VideoMode = Bytes<16>;              // MaterialVideoMode_t
using HardwareIdentifier = Bytes<24>;     // MaterialSystemHardwareIdentifier_t
using VertexFormat = uint64_t;            // VertexFormat_t is 64 bits in GMod's x64 build
using Handle16 = uint16_t;                // MaterialHandle_t

} // namespace msc
