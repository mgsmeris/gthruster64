// UpdateConfig and OverrideConfig: the video and material settings of the material system.
//
// UpdateConfig builds a configuration from the console variables and hands it to OverrideConfig, which applies what differs from the
// current one. The stock functions are CMaterialSystem::UpdateConfig (0x250f0) and OverrideConfig (0x1f090) of the game's DLL; both
// start by comparing the whole 0x7C-byte structure, so an unchanged configuration costs nothing.
#include <algorithm>
#include <cstring>

#include "console.h"
#include "diag.h"
#include "material_system.h"

namespace g64ms {

namespace {

// Changing these fields changes how a texture is loaded or sampled, so the textures are reloaded.
bool texturesDiffer(const MaterialSystem_Config_t& a, const MaterialSystem_Config_t& b) {
    return a.skipMipLevels != b.skipMipLevels || a.m_nForceAnisotropicLevel != b.m_nForceAnisotropicLevel ||
           a.bCompressedTextures != b.bCompressedTextures || a.bFilterTextures != b.bFilterTextures ||
           a.bMipMapTextures != b.bMipMapTextures || a.nShowMipLevels != b.nShowMipLevels || a.ForceTrilinear() != b.ForceTrilinear();
}

// Changing these changes which shader variant a material selects, so the materials rebuild their state.
bool materialsDiffer(const MaterialSystem_Config_t& a, const MaterialSystem_Config_t& b) {
    return a.UseSpecular() != b.UseSpecular() || a.UseBumpmapping() != b.UseBumpmapping() || a.ReduceFillrate() != b.ReduceFillrate() ||
           a.HDREnabled() != b.HDREnabled() || a.dxSupportLevel != b.dxSupportLevel || a.m_bFastNoBump != b.m_bFastNoBump ||
           a.bSoftwareLighting != b.bSoftwareLighting || a.proxiesTestMode != b.proxiesTestMode || a.bDrawFlat != b.bDrawFlat ||
           a.nFullbright != b.nFullbright || a.m_bSupportFlashlight != b.m_bSupportFlashlight || a.bShowNormalMap != b.bShowNormalMap;
}

// A different back buffer: the size, the window mode, multisampling and sync need the device to be set up again.
bool videoModeDiffers(const MaterialSystem_Config_t& a, const MaterialSystem_Config_t& b) {
    return a.m_VideoMode.m_Width != b.m_VideoMode.m_Width || a.m_VideoMode.m_Height != b.m_VideoMode.m_Height ||
           a.m_VideoMode.m_RefreshRate != b.m_VideoMode.m_RefreshRate || a.Windowed() != b.Windowed() || a.WaitForVSync() != b.WaitForVSync() ||
           a.m_nAASamples != b.m_nAASamples || a.m_nAAQuality != b.m_nAAQuality || a.Stencil() != b.Stencil();
}

}   // namespace

MaterialSystem_Config_t MaterialSystem::configFromConsole() const {
    // What the console does not own (the size and window mode, set by SetMode, the HDR level and the dx level) stays as it is.
    MaterialSystem_Config_t config = config_;
    config.SetFlag(MATSYS_VIDCFG_FLAGS_NO_WAIT_FOR_VSYNC, consoleInt("mat_vsync", 0) == 0);
    config.SetFlag(MATSYS_VIDCFG_FLAGS_FORCE_TRILINEAR, consoleInt("mat_trilinear", 0) != 0);
    config.SetFlag(MATSYS_VIDCFG_FLAGS_FORCE_HWSYNC, consoleInt("mat_forcehardwaresync", 1) != 0);
    config.SetFlag(MATSYS_VIDCFG_FLAGS_DISABLE_SPECULAR, consoleInt("mat_specular", 1) == 0);
    config.SetFlag(MATSYS_VIDCFG_FLAGS_DISABLE_BUMPMAP, consoleInt("mat_bumpmap", 1) == 0);
    config.SetFlag(MATSYS_VIDCFG_FLAGS_REDUCE_FILLRATE, consoleInt("mat_reducefillrate", 0) != 0);

    config.m_nAASamples = (std::max)(1, consoleInt("mat_antialias", 0));
    config.m_nAAQuality = consoleInt("mat_aaquality", 0);
    config.m_nForceAnisotropicLevel = (std::max)(1, consoleInt("mat_forceaniso", 1));
    config.skipMipLevels = consoleInt("mat_picmip", 0);
    config.proxiesTestMode = static_cast<unsigned char>(consoleInt("mat_proxy", 0));
    config.bCompressedTextures = consoleInt("mat_compressedtextures", 1) != 0;
    config.bFilterLightmaps = consoleInt("mat_filterlightmaps", 1) != 0;
    config.bFilterTextures = consoleInt("mat_filtertextures", 1) != 0;
    config.bMipMapTextures = consoleInt("mat_mipmaptextures", 1) != 0;
    config.bReverseDepth = consoleInt("mat_reversedepth", 0) != 0;
    config.bBufferPrimitives = consoleInt("mat_bufferprimitives", 1) != 0;
    config.bDrawFlat = consoleInt("mat_drawflat", 0) != 0;
    config.bMeasureFillRate = consoleInt("mat_measurefillrate", 0) != 0;
    config.bVisualizeFillRate = consoleInt("mat_fillrate", 0) != 0;
    config.bSoftwareLighting = consoleInt("mat_softwarelighting", 0) != 0;
    config.nShowMipLevels = static_cast<char>(consoleInt("mat_showmiplevels", 0));
    config.bShowLowResImage = consoleInt("mat_showlowresimage", 0) != 0;
    config.bShowNormalMap = consoleInt("mat_normalmaps", 0) != 0;
    config.nFullbright = static_cast<unsigned char>(consoleInt("mat_fullbright", 0));
    config.m_bFastNoBump = consoleInt("mat_fastnobump", 0) != 0;
    config.bShowSpecular = consoleInt("mat_fastspecular", 1) != 0;
    config.bShowDiffuse = consoleInt("mat_diffuse", 1) != 0;
    config.m_SlopeScaleDepthBias_Normal = consoleFloat("mat_slopescaledepthbias_normal", 0.0f);
    config.m_DepthBias_Normal = consoleFloat("mat_depthbias_normal", 0.0f);
    config.m_SlopeScaleDepthBias_Decal = consoleFloat("mat_slopescaledepthbias_decal", -0.5f);
    config.m_DepthBias_Decal = consoleFloat("mat_depthbias_decal", -262144.0f);
    config.m_SlopeScaleDepthBias_ShadowMap = consoleFloat("mat_slopescaledepthbias_shadowmap", 16.0f);
    config.m_DepthBias_ShadowMap = consoleFloat("mat_depthbias_shadowmap", 0.0005f);
    config.m_fMonitorGamma = consoleFloat("mat_monitorgamma", 2.2f);
    config.m_fGammaTVRangeMin = consoleFloat("mat_monitorgamma_tv_range_min", 16.0f);
    config.m_fGammaTVRangeMax = consoleFloat("mat_monitorgamma_tv_range_max", 255.0f);
    config.m_fGammaTVExponent = consoleFloat("mat_monitorgamma_tv_exp", 2.5f);
    config.m_bGammaTVEnabled = consoleInt("mat_monitorgamma_tv_enabled", 0) != 0;
    config.m_bMotionBlur = consoleInt("mat_motion_blur_enabled", 0) != 0;
    config.m_bSupportFlashlight = consoleInt("mat_supportflashlight", 1) != 0;
    return config;
}

bool MaterialSystem::UpdateConfig(bool forceUpdate) {
    if (!backend_) return false;
    return OverrideConfig(configFromConsole(), forceUpdate);
}

bool MaterialSystem::OverrideConfig(const MaterialSystem_Config_t& config, bool forceUpdate) {
    if (!forceUpdate && std::memcmp(&config, &config_, sizeof config) == 0) return true;
    const MaterialSystem_Config_t previous = config_;
    const bool newVideoMode = backend_ && videoModeDiffers(previous, config);
    if (newVideoMode) {
        SetMode(nullptr, config);   // stores the configuration, sets the device up again and calls the mode change callbacks
        return backend_ != nullptr;
    }
    config_ = config;
    if (!backend_) return true;

    const bool reloadTextures = forceUpdate || texturesDiffer(previous, config);
    const bool rebuildMaterials = forceUpdate || materialsDiffer(previous, config);
    if (!reloadTextures && !rebuildMaterials) return true;

    // The recorded frames read textures and material state, so they finish before either changes.
    backend_->drain();
    const MaterialLock_t lock = Lock();
    if (reloadTextures) {
        backend_->textures().setPicmip(config.skipMipLevels);
        ReloadTextures();
    }
    if (rebuildMaterials) {
        UncacheAllMaterials();
        CacheUsedMaterials();
    }
    Unlock(lock);
    return true;
}

}   // namespace g64ms
