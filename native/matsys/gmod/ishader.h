// The interfaces between the material system and a shader DLL (stdshader_dx9.dll, game_shader_generic_garrysmod.dll).
// A shader DLL is a binary we do not replace, so these layouts are forced by it:
//   IShader           the 2013 SDK's 16 slots (public/materialsystem/IShader.h); the test checks the names and
//                     parameter lists of a loaded DLL against them
//   IShaderDllInternal ShaderDLL004: Connect, Disconnect, ShaderCount, GetShader (materialsystem.dll 0xB9910)
//   IShaderInit       three slots the shader's InitShaderInstance calls (3.6 of docs/materialsystem-rewrite.md)
//   IShaderSystem     ShaderSystem002, seven slots (materialsystem.dll 0xB85D8; the two BindTexture overloads are in
//                     reverse declaration order, MSVC's layout: slot 1 takes two samplers, 0x480E0, slot 2 one, 0x48110)
// The shadow and dynamic API objects the shaders receive are sa12's IShaderShadow and IShaderDynamicAPI; they are only
// passed through here, so they are forward declared and cast at the one place that holds the SDK headers.
#pragma once
#include <cstdint>

#include "imaterialvar.h"

class IShaderShadow;
class IShaderDynamicAPI;
// The base of the per-material draw caches the shader DLLs keep (BaseShader.h). The shader allocates the object in its
// DrawElements and keeps the pointer in the material's snapshot group; the virtual destructor in slot 0 is how the
// owner releases it (the deleting destructor frees the memory with the DLL's own allocator).
class CBasePerMaterialContextData {
public:
    uint32_t m_nVarChangeID = 0xFFFFFFFF;
    bool m_bMaterialVarsChanged = true;   // set when the material's variables change; the shader clears it
    virtual ~CBasePerMaterialContextData() = default;
};

namespace g64ms {

using ShaderApiTextureHandle = intptr_t;   // GMod x64 declares ShaderAPITextureHandle_t as intp
using CreateInterfaceFn = void* (*)(const char* name, int* returnCode);

class IShaderInit {
public:
    virtual void LoadTexture(IMaterialVar* textureVar, const char* textureGroup, int additionalCreationFlags = 0) = 0;   // 0
    virtual void LoadBumpMap(IMaterialVar* textureVar, const char* textureGroup) = 0;                                      // 1
    virtual void LoadCubeMap(IMaterialVar** params, IMaterialVar* textureVar, int additionalCreationFlags = 0) = 0;       // 2
};

class IShader {
public:
    virtual const char* GetName() const = 0;                                                                              // 0
    virtual const char* GetFallbackShader(IMaterialVar** params) const = 0;                                               // 1
    virtual int GetNumParams() const = 0;                                                                                 // 2
    virtual void InitShaderParams(IMaterialVar** params, const char* materialName) = 0;                                   // 3
    virtual void InitShaderInstance(IMaterialVar** params, IShaderInit* init, const char* materialName,
                                    const char* textureGroup) = 0;                                                        // 4
    virtual void DrawElements(IMaterialVar** params, int modulationFlags, IShaderShadow* shadow,
                              IShaderDynamicAPI* dynamicApi, int vertexCompression,
                              CBasePerMaterialContextData** contextData) = 0;                                             // 5
    virtual const char* GetParamName(int index) const = 0;                                                                // 6
    virtual const char* GetParamHelp(int index) const = 0;                                                                // 7
    virtual int GetParamType(int index) const = 0;                                                                        // 8
    virtual const char* GetParamDefault(int index) const = 0;                                                             // 9
    virtual int ComputeModulationFlags(IMaterialVar** params, IShaderDynamicAPI* dynamicApi) = 0;                         // 10
    virtual bool NeedsPowerOfTwoFrameBufferTexture(IMaterialVar** params, bool checkThisFrame = true) const = 0;          // 11
    virtual bool NeedsFullFrameBufferTexture(IMaterialVar** params, bool checkThisFrame) const = 0;                       // 12
    virtual bool IsTranslucent(IMaterialVar** params) const = 0;                                                          // 13
    virtual int GetParamFlags(int index) const = 0;                                                                       // 14
    virtual int GetFlags() const = 0;                                                                                     // 15
};

class IShaderDllInternal {
public:
    virtual bool Connect(CreateInterfaceFn factory, bool isMaterialSystem) = 0;   // 0
    virtual void Disconnect(bool isMaterialSystem) = 0;                           // 1
    virtual int ShaderCount() const = 0;                                          // 2
    virtual IShader* GetShader(int index) = 0;                                    // 3
};

class IShaderSystem {
public:
    virtual ShaderApiTextureHandle GetShaderAPITextureBindHandle(ITexture* texture, int frame, int channel = 0) = 0;      // 0
    virtual void BindTextureTwoSamplers(int sampler1, int sampler2, ITexture* texture, int frame = 0) = 0;                // 1
    virtual void BindTexture(int sampler, ITexture* texture, int frame = 0) = 0;                                           // 2
    virtual void TakeSnapshot() = 0;                                                                                       // 3
    virtual void DrawSnapshot(bool makeActualDrawCall = true) = 0;                                                         // 4
    virtual bool IsUsingGraphics() const = 0;                                                                              // 5
    virtual bool CanUseEditorMaterials() const = 0;                                                                        // 6
};

}   // namespace g64ms
