// VStudioRender025 as GMod x64 serves it: 53 vtable slots (docs/gmod-studiorender.md 2).
//   0-4    IAppSystem
//   5-46   the SDK's IStudioRender, in header order
//   47-51  five GMod-only methods that client.dll calls
//   52     the scalar deleting destructor
// The overloaded SetAmbientLightColors pair is two differently named methods here, in the order stock lays them out
// (slot 16 takes const Vector*, slot 17 takes const Vector4D*), so no overload-ordering rule of the compiler is relied on.
#pragma once
#include "studio_gmod.h"

namespace sr {

// Objects of other DLLs, only ever held by pointer.
struct Material;
struct Mesh;
struct MaterialSystem;
struct Texture;
struct FlashlightState;
struct MdlCacheHandle;
struct UtlBuffer;
struct GetTrianglesOutput;
struct StudioArrayInfo;
struct Matrix4x4 { float m[4][4]; };
static_assert(sizeof(Matrix4x4) == 64, "VMatrix");

using CreateInterfaceFn = void* (*)(const char* name, int* returnCode);
using MdlHandle = uint16_t;
using DecalHandle = void*;
using ProxyData = void*;

// One byte: the client and the engine pass it in r8b and leave the rest of the register as it was (client 0x309C10), and stock keeps a byte (0x61BC7).
enum class OverrideType : uint8_t { Normal = 0, BuildShadows, DepthWrite, SsaoDepthWrite };

constexpr int kAddDecalToAllLods = -1;
constexpr int kStudioRenderSlotCount = 53;

class IStudioRenderGMod {
public:
    // IAppSystem
    virtual bool Connect(CreateInterfaceFn factory) = 0;                                  // 0
    virtual void Disconnect() = 0;                                                        // 1
    virtual void* QueryInterface(const char* interfaceName) = 0;                          // 2
    virtual int Init() = 0;                                                               // 3
    virtual void Shutdown() = 0;                                                          // 4
    // IStudioRender
    virtual void BeginFrame() = 0;                                                        // 5
    virtual void EndFrame() = 0;                                                          // 6
    virtual void MatStub(MaterialSystem* materialSystem) = 0;                             // 7
    virtual void UpdateConfig(const StudioRenderConfig& config) = 0;                      // 8
    virtual void GetCurrentConfig(StudioRenderConfig& config) = 0;                        // 9
    virtual bool LoadModel(void* studioHdr, void* vtxData, StudioHardwareData* hardwareData) = 0;   // 10
    virtual void UnloadModel(StudioHardwareData* hardwareData) = 0;                       // 11
    virtual void RefreshStudioHdr(void* studioHdr, StudioHardwareData* hardwareData) = 0; // 12
    virtual void SetEyeViewTarget(const void* studioHdr, int bodyIndex, const Vec3& worldPosition) = 0;   // 13
    virtual int GetNumAmbientLightSamples() = 0;                                          // 14
    virtual const Vec3* GetAmbientLightDirections() = 0;                                  // 15
    virtual void SetAmbientLightColorsVec3(const Vec3* colors) = 0;                       // 16
    virtual void SetAmbientLightColorsVec4(const Vec4* colors) = 0;                       // 17
    virtual void SetLocalLights(int numLights, const LightDesc* lights) = 0;              // 18
    virtual void SetViewState(const Vec3& origin, const Vec3& right, const Vec3& up, const Vec3& planeNormal) = 0;   // 19
    virtual void LockFlexWeights(int weightCount, float** flexWeights, float** flexDelayedWeights) = 0;   // 20
    virtual void UnlockFlexWeights() = 0;                                                 // 21
    virtual Matrix3x4* LockBoneMatrices(int boneCount) = 0;                               // 22
    virtual void UnlockBoneMatrices() = 0;                                                // 23
    virtual int GetNumLods(const StudioHardwareData& hardwareData) const = 0;             // 24
    virtual float GetLodSwitchValue(const StudioHardwareData& hardwareData, int lod) const = 0;   // 25
    virtual void SetLodSwitchValue(StudioHardwareData& hardwareData, int lod, float switchValue) = 0;   // 26
    virtual void SetColorModulation(const float* color) = 0;                              // 27
    virtual void SetAlphaModulation(float alpha) = 0;                                     // 28
    virtual void DrawModel(DrawModelResults* results, const DrawModelInfo& info, Matrix3x4* boneToWorld,
                           float* flexWeights, float* flexDelayedWeights, const Vec3& modelOrigin, int flags) = 0;   // 29
    virtual void DrawModelStaticProp(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags) = 0;      // 30
    virtual void DrawStaticPropDecals(const DrawModelInfo& info, const Matrix3x4& modelToWorld) = 0;                // 31
    virtual void DrawStaticPropShadows(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags) = 0;    // 32
    virtual void ForcedMaterialOverride(Material* material, OverrideType type) = 0;       // 33
    virtual DecalHandle CreateDecalList(StudioHardwareData* hardwareData) = 0;            // 34
    virtual void DestroyDecalList(DecalHandle handle) = 0;                                // 35
    virtual void AddDecal(DecalHandle handle, void* studioHdr, Matrix3x4* boneToWorld, const void* ray, const Vec3& decalUp,
                          Material* decalMaterial, float radius, int body, bool noPokethru, int maxLodToDecal,
                          float scaleX, float scaleY) = 0;  // 36
    virtual void ComputeLighting(const Vec3* ambient, int lightCount, LightDesc* lights, const Vec3& point,
                                 const Vec3& normal, Vec3& lighting) = 0;                 // 37
    virtual void ComputeLightingConstDirectional(const Vec3* ambient, int lightCount, LightDesc* lights, const Vec3& point,
                                                 const Vec3& normal, Vec3& lighting, float directionalAmount) = 0;  // 38
    virtual void AddShadow(Material* material, ProxyData proxyData, FlashlightState* flashlightState,
                           Matrix4x4* worldToTexture, Texture* flashlightDepthTexture) = 0;   // 39
    virtual void ClearAllShadows() = 0;                                                   // 40
    virtual int ComputeModelLod(StudioHardwareData* hardwareData, float unitSphereSize, float* metric) = 0;   // 41
    virtual void GetPerfStats(DrawModelResults* results, const DrawModelInfo& info, UtlBuffer* spewBuffer) const = 0;   // 42
    virtual void GetTriangles(const DrawModelInfo& info, Matrix3x4* boneToWorld, GetTrianglesOutput& out) = 0;   // 43
    virtual int GetMaterialList(void* studioHdr, int count, Material** materials) = 0;    // 44
    virtual int GetMaterialListFromBodyAndSkin(MdlHandle studio, int skin, int body, int count, Material** materials) = 0;   // 45
    virtual void DrawModelArray(const DrawModelInfo& info, int arrayCount, ModelArrayInstance* instances,
                                int instanceStride, int flags) = 0;                       // 46
    // GMod only. Names are inferred from the bodies (docs/gmod-studiorender.md 2.3).
    virtual void SetModelMaterialOverride(Material* material) = 0;                        // 47
    virtual void ForcedMaterialOverrideByIndex(int index, Material* material, bool flag) = 0;   // 48
    virtual void ResetMaterialOverridesByIndex() = 0;                                     // 49
    virtual void SetRenderMeshCount(int count) = 0;                                       // 50
    virtual void SetRenderMesh(int index, Mesh* mesh, Material* material, const Matrix4x4& matrix) = 0;   // 51
    virtual ~IStudioRenderGMod() = default;                                               // 52
};

// Slot numbers by name, the contract between the header, the recording shim and the replay.
enum StudioSlot : int {
    S_Connect = 0, S_Disconnect, S_QueryInterface, S_Init, S_Shutdown,
    S_BeginFrame, S_EndFrame, S_MatStub, S_UpdateConfig, S_GetCurrentConfig, S_LoadModel, S_UnloadModel,
    S_RefreshStudioHdr, S_SetEyeViewTarget, S_GetNumAmbientLightSamples, S_GetAmbientLightDirections,
    S_SetAmbientLightColorsVec3, S_SetAmbientLightColorsVec4, S_SetLocalLights, S_SetViewState,
    S_LockFlexWeights, S_UnlockFlexWeights, S_LockBoneMatrices, S_UnlockBoneMatrices, S_GetNumLods,
    S_GetLodSwitchValue, S_SetLodSwitchValue, S_SetColorModulation, S_SetAlphaModulation, S_DrawModel,
    S_DrawModelStaticProp, S_DrawStaticPropDecals, S_DrawStaticPropShadows, S_ForcedMaterialOverride,
    S_CreateDecalList, S_DestroyDecalList, S_AddDecal, S_ComputeLighting, S_ComputeLightingConstDirectional,
    S_AddShadow, S_ClearAllShadows, S_ComputeModelLod, S_GetPerfStats, S_GetTriangles, S_GetMaterialList,
    S_GetMaterialListFromBodyAndSkin, S_DrawModelArray,
    S_SetModelMaterialOverride, S_ForcedMaterialOverrideByIndex, S_ResetMaterialOverridesByIndex,
    S_SetRenderMeshCount, S_SetRenderMesh,
    S_Destructor,
    S_Count
};
static_assert(S_Count == kStudioRenderSlotCount, "VStudioRender025 has 53 slots");
static_assert(S_SetEyeViewTarget == 13 && S_SetAmbientLightColorsVec3 == 16 && S_DrawModel == 29 &&
              S_ForcedMaterialOverride == 33 && S_DrawModelArray == 46 && S_SetModelMaterialOverride == 47 &&
              S_SetRenderMesh == 51 && S_Destructor == 52, "anchors of docs/gmod-studiorender.md 2.2 and 2.3");

enum class SlotOrigin : uint8_t { AppSystem, Sdk, GmodOnly, Destructor };

constexpr SlotOrigin slotOrigin(int slot) {
    return slot < S_BeginFrame ? SlotOrigin::AppSystem
         : slot < S_SetModelMaterialOverride ? SlotOrigin::Sdk
         : slot < S_Destructor ? SlotOrigin::GmodOnly
         : SlotOrigin::Destructor;
}

inline const char* slotName(int slot) {
    static const char* const names[kStudioRenderSlotCount] = {
        "Connect", "Disconnect", "QueryInterface", "Init", "Shutdown",
        "BeginFrame", "EndFrame", "Mat_Stub", "UpdateConfig", "GetCurrentConfig", "LoadModel", "UnloadModel",
        "RefreshStudioHdr", "SetEyeViewTarget", "GetNumAmbientLightSamples", "GetAmbientLightDirections",
        "SetAmbientLightColors(Vector*)", "SetAmbientLightColors(Vector4D*)", "SetLocalLights", "SetViewState",
        "LockFlexWeights", "UnlockFlexWeights", "LockBoneMatrices", "UnlockBoneMatrices", "GetNumLODs",
        "GetLODSwitchValue", "SetLODSwitchValue", "SetColorModulation", "SetAlphaModulation", "DrawModel",
        "DrawModelStaticProp", "DrawStaticPropDecals", "DrawStaticPropShadows", "ForcedMaterialOverride",
        "CreateDecalList", "DestroyDecalList", "AddDecal", "ComputeLighting", "ComputeLightingConstDirectional",
        "AddShadow", "ClearAllShadows", "ComputeModelLod", "GetPerfStats", "GetTriangles", "GetMaterialList",
        "GetMaterialListFromBodyAndSkin", "DrawModelArray",
        "SetModelMaterialOverride", "ForcedMaterialOverrideByIndex", "ResetMaterialOverridesByIndex",
        "SetRenderMeshCount", "SetRenderMesh",
        "~CStudioRenderContext",
    };
    return (slot >= 0 && slot < kStudioRenderSlotCount) ? names[slot] : "?";
}

}   // namespace sr
