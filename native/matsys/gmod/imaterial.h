// IMaterial and IMaterialInternal as GMod x64's materialsystem.dll lays them out (sa12/gmod-material.md):
// IMaterial is slots 0..57 (the reference's 57 plus one GMod-only slot at 57), IMaterialInternal adds 58..99.
// CMaterial's vtable has 101 entries; the last one is its deleting destructor, which is not part of the interface.
//
// The slot order is the order of the declarations; the comment numbers are the GMod slots. Overloaded
// methods do not occur in these two interfaces, so no renaming is needed.
#pragma once
#include <cstdint>

#include "imaterialvar.h"

namespace g64ms {

class IShader;
class IFileList;
class KeyValues;
struct ShaderRenderState_t;
struct MaterialVec3 { float x, y, z; };

using VertexFormat_t = uint64_t;
using MorphFormat_t = uint64_t;
using VertexCompressionType_t = int;

enum MaterialVarFlags : uint32_t {
    MATERIAL_VAR_DEBUG = 1u << 0,
    MATERIAL_VAR_NO_DEBUG_OVERRIDE = 1u << 1,
    MATERIAL_VAR_NO_DRAW = 1u << 2,
    MATERIAL_VAR_ADDITIVE = 1u << 7,
    MATERIAL_VAR_ALPHATEST = 1u << 8,
    MATERIAL_VAR_ZNEARER = 1u << 10,
    MATERIAL_VAR_MODEL = 1u << 11,
    MATERIAL_VAR_NOCULL = 1u << 13,
    MATERIAL_VAR_NOFOG = 1u << 14,
    MATERIAL_VAR_IGNOREZ = 1u << 15,
    MATERIAL_VAR_DECAL = 1u << 16,
    MATERIAL_VAR_TRANSLUCENT = 1u << 21,
    MATERIAL_VAR_NEEDS_SOFTWARE_SKINNING = 1u << 23,
    MATERIAL_VAR_WIREFRAME = 1u << 28,
};

// The bits of $flags2 this DLL reads or sets (MaterialVarFlags2_t; names and values are stock's).
enum MaterialVarFlags2 : uint32_t {
    MATERIAL_VAR2_LIGHTING_VERTEX_LIT = 1u << 1,
    MATERIAL_VAR2_LIGHTING_LIGHTMAP = 1u << 2,
    MATERIAL_VAR2_LIGHTING_BUMPED_LIGHTMAP = 1u << 3,
    MATERIAL_VAR2_USES_ENV_CUBEMAP = 1u << 5,
    MATERIAL_VAR2_NEEDS_TANGENT_SPACES = 1u << 6,
    MATERIAL_VAR2_NEEDS_SOFTWARE_LIGHTING = 1u << 7,
    MATERIAL_VAR2_BLEND_WITH_LIGHTMAP_ALPHA = 1u << 8,
    MATERIAL_VAR2_USE_FLASHLIGHT = 1u << 10,
    MATERIAL_VAR2_USE_FIXED_FUNCTION_BAKED_LIGHTING = 1u << 11,
    MATERIAL_VAR2_USE_EDITOR = 1u << 13,
    MATERIAL_VAR2_IS_SPRITECARD = 1u << 16,
    MATERIAL_VAR2_USES_VERTEXID = 1u << 17,
    MATERIAL_VAR2_SUPPORTS_HW_SKINNING = 1u << 18,
};

class IMaterial {
public:
    virtual const char* GetName() const = 0;                                                 // 0
    virtual const char* GetTextureGroupName() const = 0;                                     // 1
    virtual int GetPreviewImageProperties(int* width, int* height, int* imageFormat, bool* isTranslucent) const = 0;   // 2
    virtual int GetPreviewImage(unsigned char* data, int width, int height, int imageFormat) const = 0;                // 3
    virtual int GetMappingWidth() = 0;                                                       // 4
    virtual int GetMappingHeight() = 0;                                                      // 5
    virtual int GetNumAnimationFrames() = 0;                                                 // 6
    virtual bool InMaterialPage() = 0;                                                       // 7
    virtual void GetMaterialOffset(float* offset) = 0;                                       // 8
    virtual void GetMaterialScale(float* scale) = 0;                                         // 9
    virtual IMaterial* GetMaterialPage() = 0;                                                // 10
    virtual IMaterialVar* FindVar(const char* name, bool* found, bool complain = true) = 0;  // 11
    virtual void IncrementReferenceCount() = 0;                                              // 12
    virtual void DecrementReferenceCount() = 0;                                              // 13
    virtual int GetEnumerationID() const = 0;                                                // 14
    virtual void GetLowResColorSample(float s, float t, float* color) const = 0;             // 15
    virtual void RecomputeStateSnapshots() = 0;                                              // 16
    virtual bool IsTranslucent() = 0;                                                        // 17
    virtual bool IsAlphaTested() = 0;                                                        // 18
    virtual bool IsVertexLit() = 0;                                                          // 19
    virtual VertexFormat_t GetVertexFormat() const = 0;                                      // 20
    virtual bool HasProxy() const = 0;                                                       // 21
    virtual bool UsesEnvCubemap() = 0;                                                       // 22
    virtual bool NeedsTangentSpace() = 0;                                                    // 23
    virtual bool NeedsPowerOfTwoFrameBufferTexture(bool checkThisFrame = true) = 0;          // 24
    virtual bool NeedsFullFrameBufferTexture(bool checkThisFrame = true) = 0;                // 25
    virtual bool NeedsSoftwareSkinning() = 0;                                                // 26
    virtual void AlphaModulate(float alpha) = 0;                                             // 27
    virtual void ColorModulate(float r, float g, float b) = 0;                               // 28
    virtual void SetMaterialVarFlag(uint32_t flag, bool on) = 0;                             // 29
    virtual bool GetMaterialVarFlag(uint32_t flag) const = 0;                                // 30
    virtual void GetReflectivity(MaterialVec3& reflectivity) = 0;                            // 31
    virtual bool GetPropertyFlag(int type) = 0;                                              // 32
    virtual bool IsTwoSided() = 0;                                                           // 33
    virtual void SetShader(const char* shaderName) = 0;                                      // 34
    virtual int GetNumPasses() = 0;                                                          // 35
    virtual int GetTextureMemoryBytes() = 0;                                                 // 36
    virtual void Refresh() = 0;                                                              // 37
    virtual bool NeedsLightmapBlendAlpha() = 0;                                              // 38
    virtual bool NeedsSoftwareLighting() = 0;                                                // 39
    virtual int ShaderParamCount() const = 0;                                                // 40
    virtual IMaterialVar** GetShaderParams() = 0;                                            // 41
    virtual bool IsErrorMaterial() const = 0;                                                // 42
    virtual void SetUseFixedFunctionBakedLighting(bool enable) = 0;                          // 43
    virtual float GetAlphaModulation() = 0;                                                  // 44
    virtual void GetColorModulation(float* r, float* g, float* b) = 0;                       // 45
    virtual MorphFormat_t GetMorphFormat() const = 0;                                        // 46
    virtual IMaterialVar* FindVarFast(const char* name, unsigned int* token) = 0;            // 47
    virtual void SetShaderAndParams(KeyValues* keyValues) = 0;                               // 48
    virtual const char* GetShaderName() const = 0;                                           // 49
    virtual void DeleteIfUnreferenced() = 0;                                                 // 50
    virtual bool IsSpriteCard() = 0;                                                         // 51
    virtual void CallBindProxy(void* proxyData) = 0;                                         // 52
    virtual IMaterial* CheckProxyReplacement(void* proxyData) = 0;                           // 53
    virtual void RefreshPreservingMaterialVars() = 0;                                        // 54
    virtual bool WasReloadedFromWhitelist() = 0;                                             // 55
    virtual bool IsPrecached() const = 0;                                                    // 56
    // GMod-only. The reference CMaterial body sets the byte at this+8 ("keep the vars of a referenced
    // material across Uncache(false)"); the dummy and sub-rect materials do nothing.
    virtual void KeepVarsWhileReferenced() = 0;                                              // 57
};

class IMaterialInternal : public IMaterial {
public:
    virtual int GetReferenceCount() const = 0;                                               // 58
    virtual void SetEnumerationID(int id) = 0;                                               // 59
    virtual void SetNeedsWhiteLightmap(bool value) = 0;                                      // 60
    virtual bool GetNeedsWhiteLightmap() const = 0;                                          // 61
    virtual void Uncache(bool preserveVars = false) = 0;                                     // 62
    virtual void Precache() = 0;                                                             // 63
    virtual bool PrecacheVars(KeyValues* keyValues = nullptr, KeyValues* patchKeyValues = nullptr,
                              void* includes = nullptr, int varFlags = 0) = 0;               // 64
    virtual void ReloadTextures() = 0;                                                       // 65
    virtual void SetMinLightmapPageID(int pageId) = 0;                                       // 66
    virtual void SetMaxLightmapPageID(int pageId) = 0;                                       // 67
    virtual int GetMinLightmapPageID() const = 0;                                            // 68
    virtual int GetMaxLightmapPageID() const = 0;                                            // 69
    virtual IShader* GetShader() const = 0;                                                  // 70
    virtual bool IsPrecachedVars() const = 0;                                                // 71
    virtual void DrawMesh(VertexCompressionType_t compression) = 0;                          // 72
    virtual VertexFormat_t GetVertexUsage() const = 0;                                       // 73
    virtual bool PerformDebugTrace() = 0;                                                    // 74
    virtual bool NoDebugOverride() const = 0;                                                // 75
    virtual void ToggleSuppression() = 0;                                                    // 76
    virtual bool IsSuppressed() const = 0;                                                   // 77
    virtual void ToggleDebugTrace() = 0;                                                     // 78
    virtual bool UseFog() const = 0;                                                         // 79
    virtual void AddMaterialVar(IMaterialVar* var) = 0;                                      // 80
    virtual ShaderRenderState_t* GetRenderState() = 0;                                       // 81
    virtual bool IsManuallyCreated() const = 0;                                              // 82
    virtual bool NeedsFixedFunctionFlashlight() const = 0;                                   // 83
    virtual bool IsUsingVertexID() const = 0;                                                // 84
    virtual void MarkAsPreloaded(bool set) = 0;                                              // 85
    virtual bool IsPreloaded() const = 0;                                                    // 86
    virtual void ArtificialAddRef() = 0;                                                     // 87
    virtual void ArtificialRelease() = 0;                                                    // 88
    virtual void ReportVarChanged(IMaterialVar* var) = 0;                                    // 89
    virtual uint32_t GetChangeID() const = 0;                                                // 90
    virtual bool IsTranslucentInternal(float alphaModulation) const = 0;                     // 91
    virtual bool IsRealTimeVersion() const = 0;                                              // 92
    virtual void ClearContextData() = 0;                                                     // 93
    virtual IMaterialInternal* GetRealTimeVersion() = 0;                                     // 94
    virtual IMaterialInternal* GetQueueFriendlyVersion() = 0;                                // 95
    virtual void PrecacheMappingDimensions() = 0;                                            // 96
    virtual void FindRepresentativeTexture() = 0;                                            // 97
    virtual void DecideShouldReloadFromWhitelist(IFileList* filesToReload) = 0;              // 98
    virtual void ReloadFromWhitelistIfMarked() = 0;                                          // 99
};

// Slot numbers that other code addresses by index (names in the table above).
constexpr int kSlotGetName = 0;
constexpr int kSlotFindVar = 11;
constexpr int kSlotKeepVarsWhileReferenced = 57;
constexpr int kSlotGetReferenceCount = 58;
constexpr int kSlotReportVarChanged = 89;
constexpr int kMaterialSlotCount = 100;

}   // namespace g64ms
