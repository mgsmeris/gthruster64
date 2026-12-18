// Image-quality options of the D3D12 shader API (gthruster-options.txt: gfx_aniso, gfx_aa,
// gfx_mip_bias, gfx_shadow_res, gfx_ssao, gfx_soft_shadows, gfx_hdr_tonemap, gfx_reversed_z). With all of them off
// nothing here runs and the renderer draws as the reference does. Included by draw.h; the settings
// are applied by texture.h (samplers), aa.h, ssao.h and tonemap.h (passes over the finished scene),
// sm3hlsl.h (shadow filtering), depth.h (depth convention) and shaderapi12.cpp (shadow map size).
#pragma once
#include <cstddef>
#include <cstdint>

namespace sa12
{
struct ImageQuality
{
    bool aniso = false;         // gfx_aniso: material textures with mips are filtered anisotropically
    bool antiAlias = false;     // gfx_aa: edge smoothing of the scene, before the interface (aa.h)
    bool mipBias = false;       // gfx_mip_bias: a sharper mip choice for material textures
    bool shadowRes = false;     // gfx_shadow_res: larger flashlight and projected texture shadow maps
    bool ssao = false;          // gfx_ssao: ambient occlusion from the scene's depth (ssao.h)
    bool softShadows = false;   // gfx_soft_shadows: filtered shadow map compares (sm3hlsl.h)
    bool hdrTonemap = false;    // gfx_hdr_tonemap: a filmic curve on HDR maps (tonemap.h)
    bool reversedZ = false;     // gfx_reversed_z: float depth buffers with 1 at the near plane (depth.h); read when the device is made

    // Whether a pass runs over the scene before the interface is drawn (shaderapi12.cpp: FinishScene).
    bool ScenePasses() const { return antiAlias || ssao || hdrTonemap; }
};

// The anisotropy level of gfx_aniso (the highest Direct3D 12 allows).
constexpr uint32_t ForcedAnisotropy = 16;
// gfx_mip_bias, in mip levels. A negative bias samples a larger mip and gains sharpness at the cost
// of aliasing on fine, high-contrast textures. Anisotropic filtering takes more samples along the
// long axis, which keeps the finer mip from shimmering, so it can bear more bias than trilinear.
constexpr float MipBiasAnisotropic = -0.5f;
constexpr float MipBiasTrilinear = -0.25f;
// gfx_shadow_res: the side of the flashlight depth textures. The client asks for r_flashlightdepthres
// (1024 by default) and keeps whatever size the texture came out with (clientshadowmgr.cpp:
// InitDepthTextureShadows), so the size is raised through that ConVar and not in the texture
// alone: a larger texture the client does not know about would be filled in its corner only.
constexpr int ShadowMapSize = 2048;

// Offsets in GMod's x64 ConVar (qms.h): the parent (the ConVar that holds the value) and its
// float and int values.
constexpr size_t ConVarParentOffset = 0x38, ConVarFloatOffset = 0x54, ConVarIntOffset = 0x58;

// Raises a ConVar's value to at least `size`; true when it changed it. The client reads the value
// again every frame (clientshadowmgr.cpp, the depth texture resolution check) and makes the shadow
// textures again when it differs. The string value is left as it was, so a saved config keeps the
// player's own setting.
inline bool RaiseConVarInt(void* conVar, int size)
{
    char* var = static_cast<char*>(conVar);
    if (void* parent = *reinterpret_cast<void**>(var + ConVarParentOffset)) var = static_cast<char*>(parent);
    int& value = *reinterpret_cast<int*>(var + ConVarIntOffset);
    if (value >= size) return false;
    value = size;
    *reinterpret_cast<float*>(var + ConVarFloatOffset) = float(size);
    return true;
}
}
