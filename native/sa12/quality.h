// Image-quality options of the D3D12 shader API (gthruster-options.txt: gfx_aa,
// gfx_mip_bias, gfx_shadow_res, gfx_ssao, gfx_soft_shadows, gfx_hdr_tonemap, gfx_reversed_z, gfx_render_scale, gfx_frame_generation; the
// anti-aliasing method also from the game's settings through Sa12SetAaMethod). With all of them off
// nothing here runs and the renderer draws as the reference does. Included by draw.h; the settings
// are applied by texture.h (samplers), aa.h, msaa.h, taa.h, sharpen.h, ssao.h and tonemap.h (passes
// over the finished scene), sm3hlsl.h (shadow filtering), depth.h (depth convention),
// render_scale.h (the scene's resolution) and
// shaderapi12.cpp (shadow map size).
#pragma once
#include <cstddef>
#include <cstdint>

namespace sa12
{
// The anti-aliasing methods, in the order the settings list them. The numbers are the C API's
// (Sa12AaMethodName and the others), so a method keeps its number once it has one.
enum class AaMethod : int
{
    None,
    Msaa2x, Msaa4x, Msaa8x,     // the scene drawn into a multisampled target, resolved before the interface (msaa.h)
    Smaa,                       // morphological edge smoothing of the finished scene (aa.h): gfx_aa
    Taa,                        // temporal accumulation of jittered frames (taa.h)
    Sharpen,                    // contrast-adaptive sharpening of the finished scene (sharpen.h)
    Dlaa,                       // NVIDIA DLAA through a module loaded at run time (aa_module.h)
    Fsr,                        // AMD FSR at the native resolution, through a module too
    Count
};

struct AaMethodInfo
{
    const char* name;
    int cost;           // on the graphics card: 0 light, 1 moderate, 2 heavy, 3 very heavy (sa12test SA12_BENCH)
    uint32_t samples;   // samples per pixel of the scene's target: above 1 for the multisampled methods
};
inline const AaMethodInfo& InfoOf(AaMethod m)
{
    static constexpr AaMethodInfo methods[int(AaMethod::Count)] = {
        { "None", 0, 1 },
        { "MSAA 2x", 1, 2 }, { "MSAA 4x", 2, 4 }, { "MSAA 8x", 3, 8 },
        { "SMAA", 0, 1 },
        { "TAA", 1, 1 },
        { "Sharpen (CAS)", 0, 1 },
        { "DLAA", 2, 1 },
        { "FSR", 2, 1 },
    };
    return methods[int(m) >= 0 && m < AaMethod::Count ? int(m) : 0];
}
inline bool IsMultisampled(AaMethod m) { return InfoOf(m).samples > 1; }
// The methods that accumulate frames rendered with a sub-pixel offset of the scene's projection.
inline bool IsTemporal(AaMethod m) { return m == AaMethod::Taa || m == AaMethod::Dlaa || m == AaMethod::Fsr; }

struct ImageQuality
{
    AaMethod aa = AaMethod::None;   // anti-aliasing of the scene, before the interface (gfx_aa: SMAA)
    bool mipBias = false;       // gfx_mip_bias: a sharper mip choice for material textures
    bool shadowRes = false;     // gfx_shadow_res: larger flashlight and projected texture shadow maps
    bool ssao = false;          // gfx_ssao: ambient occlusion from the scene's depth (ssao.h)
    bool softShadows = false;   // gfx_soft_shadows: filtered shadow map compares (sm3hlsl.h)
    bool hdrTonemap = false;    // gfx_hdr_tonemap: a filmic curve on HDR maps (tonemap.h)
    bool reversedZ = false;     // gfx_reversed_z: float depth buffers with 1 at the near plane (depth.h); read when the device is made
    int renderScale = 100;      // gfx_render_scale: per cent of the back buffer's width and height the scene is drawn at (render_scale.h); 100 off
    bool frameGeneration = false;   // gfx_frame_generation, once the window has AMD's swap chain: generated frames (frame_generation.h)

    // Whether a pass runs over the scene before the interface is drawn (shaderapi12.cpp: FinishScene).
    bool ScenePasses() const { return aa != AaMethod::None || ssao || hdrTonemap || Scales() || frameGeneration; }
    // Whether the scene's depth buffer must be readable by a shader.
    bool ReadsDepth() const { return ssao || IsTemporal(aa) || Scales() || frameGeneration; }
    // Whether the scene may be drawn at a lower resolution. The multisampled methods draw it at full size.
    bool Scales() const { return renderScale < 100 && !IsMultisampled(aa); }
};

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
