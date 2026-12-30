// UpdateConfig and OverrideConfig: the video and material settings of the material system.
//
// UpdateConfig builds a configuration from the console variables and hands it to OverrideConfig, which applies what differs from the
// current one. The stock functions are CMaterialSystem::UpdateConfig (0x250f0) and OverrideConfig (0x1f090) of the game's DLL; both
// start by comparing the whole 0x7C-byte structure, so an unchanged configuration costs nothing.
#include <algorithm>
#include <chrono>
#include <cstring>

#include "console.h"
#include "diag.h"
#include "material_system.h"
#include "render_backend.h"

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

// `config` with the fields of materialsDiffer as `shaders` has them.
MaterialSystem_Config_t withShaderFieldsOf(MaterialSystem_Config_t config, const MaterialSystem_Config_t& shaders) {
    constexpr unsigned kShaderFlags = MATSYS_VIDCFG_FLAGS_DISABLE_SPECULAR | MATSYS_VIDCFG_FLAGS_DISABLE_BUMPMAP | MATSYS_VIDCFG_FLAGS_REDUCE_FILLRATE |
                                      MATSYS_VIDCFG_FLAGS_ENABLE_HDR;
    config.m_Flags = (config.m_Flags & ~kShaderFlags) | (shaders.m_Flags & kShaderFlags);
    config.dxSupportLevel = shaders.dxSupportLevel;
    config.m_bFastNoBump = shaders.m_bFastNoBump;
    config.bSoftwareLighting = shaders.bSoftwareLighting;
    config.proxiesTestMode = shaders.proxiesTestMode;
    config.bDrawFlat = shaders.bDrawFlat;
    config.nFullbright = shaders.nFullbright;
    config.m_bSupportFlashlight = shaders.m_bSupportFlashlight;
    config.bShowNormalMap = shaders.bShowNormalMap;
    return config;
}

// What a frame gives to a change of the shader configuration, and to freeing the states it replaced.
constexpr std::chrono::milliseconds kRebuildStep{5};
constexpr std::chrono::milliseconds kFreeStep{1};

// A different back buffer, by the stock test (OverrideConfig, 0x1fc1d to 0x1fd45): the size, the refresh rate, multisampling, the
// window mode, the stencil buffer and flag bit 16; the sync only in full screen, where Direct3D 9 needs a device reset for it. A change
// the stock DLL does not count must not count here either: the engine's mode change callbacks reach the client DLL, and the engine
// changes the sync from the console while that DLL is still starting.
bool videoModeDiffers(const MaterialSystem_Config_t& previous, const MaterialSystem_Config_t& next) {
    constexpr unsigned kFlagBit16 = 1u << 16;
    constexpr unsigned kModeFlags = MATSYS_VIDCFG_FLAGS_WINDOWED | MATSYS_VIDCFG_FLAGS_STENCIL | kFlagBit16;
    const unsigned changedFlags = static_cast<unsigned>(previous.m_Flags) ^ static_cast<unsigned>(next.m_Flags);
    return previous.m_VideoMode.m_Width != next.m_VideoMode.m_Width || previous.m_VideoMode.m_Height != next.m_VideoMode.m_Height ||
           previous.m_VideoMode.m_RefreshRate != next.m_VideoMode.m_RefreshRate || previous.m_nAASamples != next.m_nAASamples ||
           previous.m_nAAQuality != next.m_nAAQuality || (changedFlags & kModeFlags) != 0 ||
           (!next.Windowed() && (changedFlags & MATSYS_VIDCFG_FLAGS_NO_WAIT_FOR_VSYNC) != 0);
}

}   // namespace

MaterialSystem_Config_t MaterialSystem::configFromConsole() const {
    // What the console does not own (the size and window mode, set by SetMode, the HDR level and the dx level) stays as it is.
    MaterialSystem_Config_t config = requestedConfig();
    config.SetFlag(MATSYS_VIDCFG_FLAGS_NO_WAIT_FOR_VSYNC, consoleInt("mat_vsync", 0) == 0);
    config.SetFlag(MATSYS_VIDCFG_FLAGS_FORCE_TRILINEAR, consoleInt("mat_trilinear", 0) != 0);
    config.SetFlag(MATSYS_VIDCFG_FLAGS_FORCE_HWSYNC, consoleInt("mat_forcehardwaresync", 1) != 0);
    config.SetFlag(MATSYS_VIDCFG_FLAGS_DISABLE_SPECULAR, consoleInt("mat_specular", 1) == 0);
    config.SetFlag(MATSYS_VIDCFG_FLAGS_DISABLE_BUMPMAP, consoleInt("mat_bumpmap", 1) == 0);
    config.SetFlag(MATSYS_VIDCFG_FLAGS_REDUCE_FILLRATE, consoleInt("mat_reducefillrate", 0) != 0);

    config.m_nAASamples = consoleInt("mat_antialias", 0);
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
    // Stock 0x2140B: the shaders bind a flashlight's shadow depth map only while this is set (g_pConfig->ShadowDepthTexture()).
    config.m_bShadowDepthTexture = consoleInt("r_flashlightdepthtexture", 1) != 0;
    config.m_bSupportFlashlight = consoleInt("mat_supportflashlight", 1) != 0;
    return config;
}

// The reverse of configFromConsole, as the stock WriteConfigIntoConVars (0x25380) that SetMode calls: the engine's configuration goes into
// the console variables, so that the next UpdateConfig reads the same configuration back and changes nothing.
void MaterialSystem::writeConfigToConsole(const MaterialSystem_Config_t& config) {
    const auto set = [this](const char* name, auto value) { setConsole(name, value); };
    set("mat_vsync", static_cast<int>(config.WaitForVSync()));
    set("mat_trilinear", static_cast<int>(config.ForceTrilinear()));
    set("mat_specular", static_cast<int>(config.UseSpecular()));
    set("mat_bumpmap", static_cast<int>(config.UseBumpmapping()));
    set("mat_reducefillrate", static_cast<int>(config.ReduceFillrate()));
    set("mat_forceaniso", config.m_nForceAnisotropicLevel);
    // The level in effect, which is the hardware's: a lower one asked for in `config` is not applied (docs/known-issues.md).
    set("mat_dxlevel", config_.dxSupportLevel);
    set("mat_picmip", config.skipMipLevels);
    set("mat_forcehardwaresync", static_cast<int>(config.ForceHWSync()));
    set("mat_slopescaledepthbias_normal", config.m_SlopeScaleDepthBias_Normal);
    set("mat_depthbias_normal", config.m_DepthBias_Normal);
    set("mat_slopescaledepthbias_decal", config.m_SlopeScaleDepthBias_Decal);
    set("mat_depthbias_decal", config.m_DepthBias_Decal);
    set("mat_slopescaledepthbias_shadowmap", config.m_SlopeScaleDepthBias_ShadowMap);
    set("mat_depthbias_shadowmap", config.m_DepthBias_ShadowMap);
    set("mat_monitorgamma", config.m_fMonitorGamma);
    set("mat_monitorgamma_tv_range_min", config.m_fGammaTVRangeMin);
    set("mat_monitorgamma_tv_range_max", config.m_fGammaTVRangeMax);
    set("mat_monitorgamma_tv_exp", config.m_fGammaTVExponent);
    set("mat_monitorgamma_tv_enabled", static_cast<int>(config.m_bGammaTVEnabled));
    set("mat_antialias", config.m_nAASamples);
    set("mat_aaquality", config.m_nAAQuality);
    set("mat_diffuse", static_cast<int>(config.bShowDiffuse));
    set("mat_normalmaps", static_cast<int>(config.bShowNormalMap));
    set("mat_showlowresimage", static_cast<int>(config.bShowLowResImage));
    set("mat_measurefillrate", static_cast<int>(config.bMeasureFillRate));
    set("mat_fillrate", static_cast<int>(config.bVisualizeFillRate));
    set("mat_filterlightmaps", static_cast<int>(config.bFilterLightmaps));
    set("mat_filtertextures", static_cast<int>(config.bFilterTextures));
    set("mat_mipmaptextures", static_cast<int>(config.bMipMapTextures));
    set("mat_showmiplevels", static_cast<int>(config.nShowMipLevels));
    set("mat_reversedepth", static_cast<int>(config.bReverseDepth));
    set("mat_bufferprimitives", static_cast<int>(config.bBufferPrimitives));
    set("mat_drawflat", static_cast<int>(config.bDrawFlat));
    set("mat_softwarelighting", static_cast<int>(config.bSoftwareLighting));
    set("mat_proxy", static_cast<int>(config.proxiesTestMode));
    set("mat_compressedtextures", static_cast<int>(config.bCompressedTextures));
    set("mat_fastspecular", static_cast<int>(config.bShowSpecular));
    set("mat_fullbright", static_cast<int>(config.nFullbright));
    set("mat_fastnobump", static_cast<int>(config.m_bFastNoBump));
    set("mat_motion_blur_enabled", static_cast<int>(config.m_bMotionBlur));
    set("r_flashlightdepthtexture", static_cast<int>(config.m_bShadowDepthTexture));
    set("mat_supportflashlight", static_cast<int>(config.m_bSupportFlashlight));
}

bool MaterialSystem::UpdateConfig(bool forceUpdate) {
    // As stock (0x25103 to 0x2512E): a console variable the shaders read (the shader DLLs register theirs so) is given its new value here,
    // with no thread drawing.
    if (cvar_ && cvar_->HasQueuedMaterialThreadConVarSets()) {
        if (live()) live()->drain();
        cvar_->ProcessQueuedMaterialThreadConVarSets();
    }
    // Before there is a device as well: the engine reads the console so (0x112359, 0x11275F), and hands the result to SetMode, which writes
    // all of it back into the console. Without it the shadow map bias of the constructor (0.5, 262144) would replace the console's.
    return OverrideConfig(configFromConsole(), forceUpdate);
}

bool MaterialSystem::OverrideConfig(const MaterialSystem_Config_t& requested, bool forceUpdate) {
    // A configuration with no level set (a registry entry of 0) means the hardware's own.
    MaterialSystem_Config_t config = requested;
    if (config.dxSupportLevel <= 0 && hardware_) config.dxSupportLevel = hardware_->GetMaxDXSupportLevel();
    // The result tells the engine to redownload every lightmap (engine.dll 1147A0, asked every frame by 154600 through
    // UpdateConfig). Stock (0x1f090) returns false for an unchanged configuration, forced or not, and true only for a forced
    // change or a change of bAllowCheats; anything else here would rebuild the map's lightmaps every frame.
    const MaterialSystem_Config_t previous = requestedConfig();
    if (std::memcmp(&config, &previous, sizeof config) == 0) return false;
    const MaterialSystem_Config_t drawn = config_;
    // While a change of the shader configuration is under way, the shaders keep the configuration their materials were made for.
    // The renderer's own HDR state (light map scale, tone curve) and shader level switch at once, so the materials do too.
    const bool rebuildAtOnce = !forceUpdate && (config.HDREnabled() != drawn.HDREnabled() || config.dxSupportLevel != drawn.dxSupportLevel);
    const bool spreadRebuild = live() && !forceUpdate && !rebuildAtOnce && (rebuildingConfig_ || materialsDiffer(previous, config));
    showConfig(spreadRebuild ? withShaderFieldsOf(config, drawn) : config);
    if (rebuildingConfig_) rebuildingConfig_ = config;
    const bool redownloadLightmaps = forceUpdate || previous.bAllowCheats != config.bAllowCheats;
    if (!live()) return redownloadLightmaps;
    if (videoModeDiffers(previous, config)) {
        Note("new video mode: %dx%d at %d Hz, flags %X, multisampling %d/%d (was %dx%d at %d Hz, flags %X, multisampling %d/%d)",
             config.m_VideoMode.m_Width, config.m_VideoMode.m_Height, config.m_VideoMode.m_RefreshRate, config.m_Flags, config.m_nAASamples,
             config.m_nAAQuality, previous.m_VideoMode.m_Width, previous.m_VideoMode.m_Height, previous.m_VideoMode.m_RefreshRate,
             previous.m_Flags, previous.m_nAASamples, previous.m_nAAQuality);
        videoModePending_ = true;   // applied at the next SwapBuffers (applyVideoMode)
    } else if (previous.WaitForVSync() != config.WaitForVSync()) {
        // In a window the stock device keeps its sync until the next mode change. Ours changes it with no reset: the device takes the
        // new setting at its next Present, and the back buffer stays as it is.
        api_->ChangeVideoMode(deviceInfo(config));
    }

    const bool reloadTextures = forceUpdate || texturesDiffer(previous, config);
    const bool rebuildMaterials = forceUpdate || rebuildAtOnce || materialsDiffer(previous, config);
    if (!reloadTextures && !rebuildMaterials) return redownloadLightmaps;

    // The recorded frames read textures and material state, so they finish before either changes.
    live()->drain();
    const MaterialLock_t lock = Lock();
    if (reloadTextures) {
        live()->textures().setPicmip(config.skipMipLevels);
        live()->textures().setFiltering(config.ForceTrilinear(), config.m_nForceAnisotropicLevel);
        api_->SetAnisotropicLevel(config.m_nForceAnisotropicLevel);
        live()->textures().releaseUnusedHandles();   // the files are not read again here: setPicmip reads those the detail changes
    }
    if (forceUpdate || rebuildAtOnce) {
        UncacheAllMaterials();
        CacheUsedMaterials();
    } else if (rebuildMaterials) {
        if (materialsDiffer(drawn, config)) {
            rebuildingConfig_ = config;
            materialRebuild_.start();
            stepMaterialRebuild();   // a handful of materials is done at once
        } else {
            rebuildingConfig_.reset();   // back to what the materials were made for
            materialRebuild_.abandon();
        }
    }
    Unlock(lock);
    return redownloadLightmaps;
}

const MaterialSystem_Config_t& MaterialSystem::requestedConfig() const { return rebuildingConfig_ ? *rebuildingConfig_ : config_; }

void MaterialSystem::showConfig(const MaterialSystem_Config_t& config) {
    config_ = config;
    if (backend_) backend_->shaders().setFlashlightSupport(config_.m_bSupportFlashlight);
}

void MaterialSystem::stepMaterialRebuild() {
    if (materialRebuild_.building()) {
        const MaterialSystem_Config_t drawn = config_;
        const MaterialLock_t lock = Lock();
        live()->drain();
        MaterialDict& materials = backend_->materials();
        {
            const auto loadsPaused = materials.loader().pause();
            const auto deadline = MaterialRebuild::Clock::now() + kRebuildStep;   // from here: the waits above are not its work
            showConfig(*rebuildingConfig_);
            if (materialRebuild_.build(materials, deadline)) {
                materialRebuild_.adopt(materials);
                rebuildingConfig_.reset();
            } else {
                showConfig(drawn);
            }
        }
        Unlock(lock);
    } else if (materialRebuild_.freeing()) {
        materialRebuild_.free(backend_->materials(), MaterialRebuild::Clock::now() + kFreeStep);
    }
}

void MaterialSystem::endMaterialRebuild() {
    if (!rebuildingConfig_) return;
    showConfig(*rebuildingConfig_);
    rebuildingConfig_.reset();
    materialRebuild_.abandon();
}

}   // namespace g64ms
