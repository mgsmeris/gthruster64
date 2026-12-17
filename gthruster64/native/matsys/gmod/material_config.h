// MaterialSystem_Config_t as GMod's materialsystem.dll keeps it, handed out through "VMaterialSystemConfig002"
// (a plain struct, no vtable). engine.dll and the game DLLs read it by offset (video mode, flags, gamma, the
// depth biases), so the layout is forced. It is the SDK's layout without m_nVRModeAdapter: 0x7C bytes, every
// other field at the SDK's offset. The defaults below equal the 0x7C bytes the stock DLL holds at RVA 0xDB080
// (sha256 2f26f006...e788, compared byte for byte by p7test).
#pragma once
#include <cstddef>
#include <cstdint>

namespace g64ms {

constexpr const char* kMaterialSystemConfigVersion = "VMaterialSystemConfig002";

enum MaterialConfigFlags : uint32_t {
    kConfigWindowed = 1u << 0,
    kConfigResizing = 1u << 1,
    kConfigNoWaitForVsync = 1u << 3,
    kConfigStencil = 1u << 4,
    kConfigForceTrilinear = 1u << 5,
    kConfigForceHwSync = 1u << 6,
    kConfigDisableSpecular = 1u << 7,
    kConfigDisableBumpmap = 1u << 8,
    kConfigEnableParallaxMapping = 1u << 9,
    kConfigUseZPrefill = 1u << 10,
    kConfigReduceFillrate = 1u << 11,
    kConfigEnableHdr = 1u << 12,
    kConfigLimitWindowedSize = 1u << 13,
    kConfigScaleToOutputResolution = 1u << 14,
    kConfigUsingMultipleWindows = 1u << 15,
    kConfigDisablePhong = 1u << 16,
    kConfigVrMode = 1u << 17,
};

struct MaterialVideoMode {
    int width = 0;
    int height = 0;
    int imageFormat = 0;
    int refreshRate = 0;
};

struct MaterialSystemConfig {
    static constexpr int kDefaultWidth = 640;
    static constexpr int kDefaultHeight = 480;
    static constexpr int kDefaultRefreshRate = 60;
    static constexpr float kDefaultMonitorGamma = 2.2f;
    static constexpr float kDefaultGammaTvRangeMin = 16.0f;
    static constexpr float kDefaultGammaTvRangeMax = 255.0f;
    static constexpr float kDefaultGammaTvExponent = 2.5f;
    static constexpr float kDefaultSlopeScaleDepthBiasDecal = -0.5f;
    static constexpr float kDefaultSlopeScaleDepthBiasShadowMap = 0.5f;
    static constexpr float kDefaultDepthBiasDecal = -262144.0f;
    static constexpr float kDefaultDepthBiasShadowMap = 262144.0f;
    static constexpr unsigned kDefaultWindowedLimitWidth = 1280;
    static constexpr unsigned kDefaultWindowedLimitHeight = 1024;

    MaterialVideoMode videoMode{kDefaultWidth, kDefaultHeight, 0, kDefaultRefreshRate};   // +0x00
    float monitorGamma = kDefaultMonitorGamma;                                             // +0x10
    float gammaTvRangeMin = kDefaultGammaTvRangeMin;
    float gammaTvRangeMax = kDefaultGammaTvRangeMax;
    float gammaTvExponent = kDefaultGammaTvExponent;
    bool gammaTvEnabled = false;                                                           // +0x20
    uint8_t padding0[3] = {};   // written explicitly so a whole-struct copy or compare is deterministic
    int aaSamples = 1;                                                                     // +0x24
    int forceAnisotropicLevel = 0;
    int skipMipLevels = 0;
    int dxSupportLevel = 0;
    uint32_t flags = kConfigNoWaitForVsync | kConfigForceTrilinear | kConfigForceHwSync | kConfigEnableParallaxMapping;   // +0x34
    bool editMode = false;                                                                 // +0x38
    uint8_t proxiesTestMode = 0;     // 0 normal, 1 no proxies, 2 alpha test all, 3 colour mod all
    bool compressedTextures = true;
    bool filterLightmaps = true;
    bool filterTextures = true;                                                            // +0x3C
    bool reverseDepth = false;
    bool bufferPrimitives = true;
    bool drawFlat = false;
    bool measureFillRate = false;                                                          // +0x40
    bool visualizeFillRate = false;
    bool noTransparency = false;
    bool softwareLighting = false;
    bool allowCheats = false;                                                              // +0x44
    char showMipLevels = 0;
    bool showLowResImage = false;
    bool showNormalMap = false;
    bool mipMapTextures = true;                                                            // +0x48
    uint8_t fullbright = 0;
    bool fastNoBump = false;
    bool suppressRendering = false;
    bool showSpecular = true;                                                              // +0x4C
    bool showDiffuse = true;
    uint8_t padding1[2] = {};
    int reserved = 0;                                                                      // +0x50
    float slopeScaleDepthBiasNormal = 0.0f;                                                // +0x54
    float depthBiasNormal = 0.0f;
    float slopeScaleDepthBiasDecal = kDefaultSlopeScaleDepthBiasDecal;
    float depthBiasDecal = kDefaultDepthBiasDecal;
    float slopeScaleDepthBiasShadowMap = kDefaultSlopeScaleDepthBiasShadowMap;
    float depthBiasShadowMap = kDefaultDepthBiasShadowMap;
    unsigned windowedSizeLimitWidth = kDefaultWindowedLimitWidth;                          // +0x6C
    unsigned windowedSizeLimitHeight = kDefaultWindowedLimitHeight;
    int aaQuality = 0;                                                                     // +0x74
    bool shadowDepthTexture = false;                                                       // +0x78
    bool motionBlur = false;
    bool supportFlashlight = true;
    uint8_t padding2 = 0;

    bool windowed() const { return (flags & kConfigWindowed) != 0; }
    bool waitForVSync() const { return (flags & kConfigNoWaitForVsync) == 0; }
    bool hdrEnabled() const { return (flags & kConfigEnableHdr) != 0; }
    void setFlag(uint32_t flag, bool on) { flags = on ? (flags | flag) : (flags & ~flag); }
};

static_assert(sizeof(MaterialSystemConfig) == 0x7C);
static_assert(offsetof(MaterialSystemConfig, monitorGamma) == 0x10);
static_assert(offsetof(MaterialSystemConfig, aaSamples) == 0x24);
static_assert(offsetof(MaterialSystemConfig, flags) == 0x34);
static_assert(offsetof(MaterialSystemConfig, filterTextures) == 0x3C);
static_assert(offsetof(MaterialSystemConfig, allowCheats) == 0x44);
static_assert(offsetof(MaterialSystemConfig, showSpecular) == 0x4C);
static_assert(offsetof(MaterialSystemConfig, slopeScaleDepthBiasNormal) == 0x54);
static_assert(offsetof(MaterialSystemConfig, windowedSizeLimitWidth) == 0x6C);
static_assert(offsetof(MaterialSystemConfig, aaQuality) == 0x74);
static_assert(offsetof(MaterialSystemConfig, shadowDepthTexture) == 0x78);

}   // namespace g64ms
