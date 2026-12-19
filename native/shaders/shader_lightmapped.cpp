// LightmappedGeneric and WorldVertexTransition: the C++ half of lightmappedgeneric_dx9_helper.cpp
// (the Source SDK's stdshaders) on the Direct3D 12 types. WorldVertexTransition is the same helper
// with $basetexture2 as its reason to exist. Not ported (the stock shader draws these): seamless
// mapping, outline and soft edges, blend modulation, masked blending; the flashlight pass is ported for plain, normal-mapped
// and two-texture surfaces (not for self-shadowed or two normal maps, which the stock shader draws).
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_support.h"

namespace g64
{
namespace
{
enum LightmappedParam : size_t
{
    Color, Alpha, Alpha2, BaseTexture, Frame, BaseTextureTransform, BaseTexture2, Frame2,
    SelfIllumTint, Detail, DetailFrame, DetailScale, DetailBlendMode, DetailBlendFactor, DetailTint,
    Envmap, EnvmapFrame, EnvmapMask, EnvmapMaskFrame, EnvmapMaskTransform, EnvmapTint, EnvmapContrast,
    EnvmapSaturation, FresnelReflection, AlphaTestReference, BumpTransform, BumpTransform2,
    BumpMap, BumpMap2, BumpMask, BumpFrame, BumpFrame2, Albedo, SsBump, NoDiffuseBumpLighting,
    BaseTextureNoEnvmap, BaseTexture2NoEnvmap, LightWarpTexture,
    // material flags
    Translucent, AlphaTest, Additive, NoCull, IgnoreZ, VertexColorFlag, VertexAlphaFlag, SelfIllum, BaseAlphaEnvmapMask,
    NormalMapAlphaEnvmapMask,
    // parameters of features that are not ported: a material that sets one is not prepared (the last three exist only in
    // GMod's stdshader_dx9.dll)
    BlendModulateTexture, SeamlessScale, Outline, SoftEdges, MaskedBlending, EnvmapLightScale, AddBumpMaps, PointSampleMagFilter,
    LightmappedParamCount
};

const ParamDesc kParams[] = {
    { "color", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "alpha", ParamType::Float, { 1, 0, 0, 0 } },
    { "alpha2", ParamType::Float, { 1, 0, 0, 0 } },
    { "basetexture", ParamType::Texture, {} },
    { "frame", ParamType::Int, {} },
    { "basetexturetransform", ParamType::Transform, {} },
    { "basetexture2", ParamType::Texture, {} },
    { "frame2", ParamType::Int, {} },
    { "selfillumtint", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "detail", ParamType::Texture, {} },
    { "detailframe", ParamType::Int, {} },
    { "detailscale", ParamType::Float, { 4, 0, 0, 0 } },
    { "detailblendmode", ParamType::Int, {} },
    { "detailblendfactor", ParamType::Float, { 1, 0, 0, 0 } },
    { "detailtint", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "envmap", ParamType::Texture, {} },
    { "envmapframe", ParamType::Int, {} },
    { "envmapmask", ParamType::Texture, {} },
    { "envmapmaskframe", ParamType::Int, {} },
    { "envmapmasktransform", ParamType::Transform, {} },
    { "envmaptint", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "envmapcontrast", ParamType::Float, {} },
    { "envmapsaturation", ParamType::Float, { 1, 0, 0, 0 } },
    { "fresnelreflection", ParamType::Float, { 1, 0, 0, 0 } },
    { "alphatestreference", ParamType::Float, {} },
    { "bumptransform", ParamType::Transform, {} },
    { "bumptransform2", ParamType::Transform, {} },
    { "bumpmap", ParamType::Texture, {} },
    { "bumpmap2", ParamType::Texture, {} },
    { "bumpmask", ParamType::Texture, {} },
    { "bumpframe", ParamType::Int, {} },
    { "bumpframe2", ParamType::Int, {} },
    { "albedo", ParamType::Texture, {} },
    { "ssbump", ParamType::Bool, {} },
    { "nodiffusebumplighting", ParamType::Bool, {} },
    { "basetexturenoenvmap", ParamType::Bool, {} },
    { "basetexture2noenvmap", ParamType::Bool, {} },
    { "lightwarptexture", ParamType::Texture, {} },
    { "translucent", ParamType::Bool, {} },
    { "alphatest", ParamType::Bool, {} },
    { "additive", ParamType::Bool, {} },
    { "nocull", ParamType::Bool, {} },
    { "ignorez", ParamType::Bool, {} },
    { "vertexcolor", ParamType::Bool, {} },
    { "vertexalpha", ParamType::Bool, {} },
    { "selfillum", ParamType::Bool, {} },
    { "basealphaenvmapmask", ParamType::Bool, {} },
    { "normalmapalphaenvmapmask", ParamType::Bool, {} },
    { "blendmodulatetexture", ParamType::Texture, {} },
    { "seamless_scale", ParamType::Float, {} },
    { "outline", ParamType::Bool, {} },
    { "softedges", ParamType::Bool, {} },
    { "maskedblending", ParamType::Int, {} },
    { "envmaplightscale", ParamType::Float, {} },
    { "addbumpmaps", ParamType::Bool, {} },
    { "pointsamplemagfilter", ParamType::Bool, {} },
};
static_assert(std::size(kParams) == LightmappedParamCount);

enum LightmappedAxis : size_t
{
    AxisBaseTexture2, AxisDetail, AxisDetailBlendMode, AxisCubemap, AxisEnvmapMask, AxisBaseAlphaEnvmapMask, AxisSelfIllum,
    AxisVertexColor, AxisBumpMap, AxisBumpMap2, AxisBumpMask, AxisDiffuseBumpMap, AxisNormalMapAlphaEnvmapMask,
    AxisWarpLighting
};

const ComboAxis kAxes[] = {
    { "BASETEXTURE2", 1, 3 },
    { "DETAILTEXTURE", 1, 2 },
    { "DETAIL_BLEND_MODE", 4, 2 },
    { "CUBEMAP", 1, 3 },
    { "ENVMAPMASK", 1, 3 },
    { "BASEALPHAENVMAPMASK", 1, 2 },
    { "SELFILLUM", 1, 2 },
    { "VERTEXCOLOR", 1, 1 },
    { "BUMPMAP", 2, 3 },
    { "BUMPMAP2", 1, 3 },
    { "BUMPMASK", 1, 2 },
    { "DIFFUSEBUMPMAP", 1, 3 },
    { "NORMALMAPALPHAENVMAPMASK", 1, 3 },
    { "WARPLIGHTING", 1, 2 },
};

// The flashlight pass has a program of its own, like the stock engine's flashlight shader.
enum WorldFlashlightAxis : size_t { FlashlightAxisNormalMap, FlashlightAxisBaseTexture2, FlashlightAxisDetail, FlashlightAxisDetailBlendMode };

const ComboAxis kWorldFlashlightAxes[] = {
    { "NORMALMAP", 1, 3 },
    { "WORLDVERTEXTRANSITION", 1, 3 },
    { "DETAILTEXTURE", 1, 3 },
    { "DETAIL_BLEND_MODE", 1, 2 },
};

bool IsValidWorldFlashlightCombo(const ComboPacker& c)
{
    return c.Get(FlashlightAxisDetail) != 0 || c.Get(FlashlightAxisDetailBlendMode) == 0;
}

// The detail blend modes of the stock shader: 0 and 1, and 10 and 11 for a detail texture that is
// a self-shadowed bump map, with and without a normal map. Modes 2 to 9 are skipped by
// lightmappedgeneric_ps2x.fxc itself.
constexpr int SsbumpDetailWithBump = 10;
constexpr int SsbumpDetailWithoutBump = 11;

// The combos the stock shader builds (its SKIP rules) that Prepare can reach.
bool IsValidCombo(const ComboPacker& c)
{
    const bool detail = c.Get(AxisDetail) != 0;
    const bool cubemap = c.Get(AxisCubemap) != 0;
    const bool envmapMask = c.Get(AxisEnvmapMask) != 0;
    const bool baseAlphaMask = c.Get(AxisBaseAlphaEnvmapMask) != 0;
    const bool selfIllum = c.Get(AxisSelfIllum) != 0;
    const uint32_t bump = c.Get(AxisBumpMap);
    const uint32_t mode = c.Get(AxisDetailBlendMode);
    if (!detail && mode != 0)
        return false;
    if (mode > 1 && !(mode == SsbumpDetailWithBump && bump != 0) && !(mode == SsbumpDetailWithoutBump && bump == 0))
        return false;
    if (bump == 3 || (bump == 0 && (c.Get(AxisBumpMap2) || c.Get(AxisBumpMask) || c.Get(AxisDiffuseBumpMap))))
        return false;
    if (c.Get(AxisBumpMask) && !c.Get(AxisBumpMap2))
        return false;
    // The normal map alpha only masks the reflection, and the self-shadowed bump map only means something to lightmap lighting.
    if (c.Get(AxisNormalMapAlphaEnvmapMask) && (!cubemap || bump == 0))
        return false;
    if (bump == 2 && !c.Get(AxisDiffuseBumpMap))
        return false;
    // Rare mixes the pack leaves out: the material is drawn by the stock shader.
    if (c.Get(AxisBumpMap2) && detail)
        return false;
    if (c.Get(AxisWarpLighting) && (detail || c.Get(AxisBumpMap2) || c.Get(AxisBaseTexture2)))
        return false;
    if (envmapMask && (!cubemap || baseAlphaMask))
        return false;
    if (baseAlphaMask && selfIllum)
        return false;
    return true;
}

bool IsDefaultTransform(const ParamValue& t)
{
    static const float identity[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };
    return std::memcmp(t.v, identity, sizeof(identity)) == 0;
}

// BaseShader's default alpha test reference, used when $alphatestreference is not set.
constexpr float DefaultAlphaTestReference = 0.7f;

// What a material's variables decide before any state or constant is written: the stock helper's
// local booleans.
struct LightmappedFeatures
{
    bool base, selfIllum, baseAlphaEnvmapMask, alphaTest;
    bool envmap, envmapMask, base2, detail, vertexColor;
    bool bump, ssbump, bump2, bumpMask, diffuseBump, normalMapAlphaEnvmapMask, lightWarp;
    int detailMode;
};

class LightmappedShader final : public IShader
{
public:
    // The stock WorldVertexTransition has no $alpha2 and no $alphatestreference (its alpha test keeps the default reference).
    LightmappedShader(std::string_view name, bool worldVertexTransition) : m_name(name), m_worldVertexTransition(worldVertexTransition) {}

    std::string_view Name() const override { return m_name; }
    std::span<const ParamDesc> Params() const override { return kParams; }

    bool Prepare(const MaterialParams& params, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        if (!config.srgbWrite || UsesUnportedFeature(params))
            return false;
        LightmappedFeatures f;
        if (!ResolveFeatures(params, config, f))
            return false;

        const ParamValue& alphaChannelTexture = f.base ? params[BaseTexture] : params[EnvmapMask];
        const bool translucentTexture = alphaChannelTexture.texture != 0 && alphaChannelTexture.textureTranslucent && !f.alphaTest;
        const bool translucent = params[Alpha].v[0] != 1.0f || params[VertexAlphaFlag].v[0] != 0 || translucentTexture;
        const BlendMode blend = EvaluateBlend(translucent, params[Additive].v[0] != 0);
        const bool fullyOpaque = blend != BlendMode::Alpha && blend != BlendMode::AlphaAdd && !f.alphaTest;

        ComboPacker combo(kAxes);
        combo.Set(AxisBaseTexture2, f.base2);
        combo.Set(AxisDetail, f.detail);
        combo.Set(AxisDetailBlendMode, f.detailMode);
        combo.Set(AxisCubemap, f.envmap);
        combo.Set(AxisEnvmapMask, f.envmapMask);
        combo.Set(AxisBaseAlphaEnvmapMask, f.baseAlphaEnvmapMask);
        combo.Set(AxisSelfIllum, f.selfIllum);
        combo.Set(AxisVertexColor, f.vertexColor);
        combo.Set(AxisBumpMap, f.ssbump ? 2 : f.bump ? 1 : 0);
        combo.Set(AxisBumpMap2, f.bump2);
        combo.Set(AxisBumpMask, f.bumpMask);
        combo.Set(AxisDiffuseBumpMap, f.diffuseBump);
        combo.Set(AxisNormalMapAlphaEnvmapMask, f.normalMapAlphaEnvmapMask);
        combo.Set(AxisWarpLighting, f.lightWarp);
        if (!IsValidCombo(combo))
            return false;

        out = PreparedMaterial{};
        out.passCount = 1;
        out.fullyOpaque = fullyOpaque;
        out.translucent = params[Translucent].v[0] != 0 || blend != BlendMode::None;
        PreparedPass& pass = out.passes[0];
        pass.program = Program::Lightmapped;
        pass.combo = combo.Key();
        pass.vertexAttributes = VertexPosition | VertexNormal | VertexTexCoord0 | VertexTexCoord1 |
                                ((f.vertexColor || f.base2 || f.bump2) ? VertexColor : 0) |
                                ((f.envmap && (f.bump || f.normalMapAlphaEnvmapMask)) ? (VertexTangentS | VertexTangentT) : 0) |
                                ((f.bump && f.diffuseBump) ? VertexTexCoord2 : 0);

        PassState& state = pass.state;
        state.blend = blend;
        state.cullBackFaces = params[NoCull].v[0] == 0;
        state.depthTest = params[IgnoreZ].v[0] == 0;
        state.depthWrite = params[IgnoreZ].v[0] == 0 && params[Translucent].v[0] == 0 && params[Additive].v[0] == 0;
        state.alphaWrite = fullyOpaque;
        state.fog = params[Additive].v[0] != 0 ? FogMode::Black : FogMode::FogColor;

        FillConstants(params, f, pass);
        BindTextures(params, config, f, pass);
        return true;
    }

    DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant&) const override
    {
        return { pass.combo, pass.vertexAttributes };
    }

    // CBaseVSShader::DrawFlashlight_dx90 for a lightmapped material: the flashlight adds to what the first pass drew.
    bool PrepareFlashlight(const MaterialParams& p, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        if (!config.srgbWrite || UsesUnportedFeature(p))
            return false;
        LightmappedFeatures f;
        if (!ResolveFeatures(p, config, f) || f.ssbump || f.bump2)
            return false;

        const int detailMode = f.detail ? std::clamp(int(p[DetailBlendMode].v[0]), 0, 1) : 0;
        ComboPacker combo(kWorldFlashlightAxes);
        combo.Set(FlashlightAxisNormalMap, f.bump);
        combo.Set(FlashlightAxisBaseTexture2, f.base2);
        combo.Set(FlashlightAxisDetail, f.detail);
        combo.Set(FlashlightAxisDetailBlendMode, detailMode);

        out = PreparedMaterial{};
        out.passCount = 1;
        PreparedPass& pass = out.passes[0];
        pass.program = Program::WorldFlashlight;
        pass.combo = combo.Key();
        pass.vertexAttributes = VertexPosition | VertexNormal | VertexTexCoord0 | (f.base2 ? VertexColor : 0) |
                                (f.bump ? (VertexTangentS | VertexTangentT) : 0);

        const bool translucent = p[Alpha].v[0] != 1.0f || (f.base && p[BaseTexture].textureTranslucent);
        out.translucent = translucent;
        PassState& state = pass.state;
        state.blend = translucent ? BlendMode::AlphaAdd : BlendMode::Add;
        state.cullBackFaces = p[NoCull].v[0] == 0;
        state.depthTest = p[IgnoreZ].v[0] == 0;
        state.depthWrite = false;
        state.alphaWrite = false;
        state.fog = FogMode::Black;
        pass.flashlight = true;

        WorldFlashlightMaterial& m = InitConstants<WorldFlashlightMaterial>(pass);
        const bool alphaTest = p[AlphaTest].v[0] != 0;
        pass.alphaTestReference = alphaTest ? AlphaTestReferenceOf(p) : 0.0f;
        m.common.tint = { 1.0f, 1.0f, 1.0f, p[Alpha].v[0] };
        m.common.alphaParams = { pass.alphaTestReference, 0.0f, 0.0f, alphaTest ? 1.0f : 0.0f };
        m.detailTintBlend = { p[DetailTint].v[0], p[DetailTint].v[1], p[DetailTint].v[2], p[DetailBlendFactor].v[0] };
        float rows[2][4];
        CopyTransform(rows, p[BaseTextureTransform]);
        std::memcpy(m.baseTransform, rows, sizeof(rows));
        const float detailScale = p[DetailScale].v[0];
        CopyTransform(rows, p[BaseTextureTransform], detailScale, detailScale);
        std::memcpy(m.detailTransform, rows, sizeof(rows));
        CopyTransform(rows, p[BumpTransform]);
        std::memcpy(m.bumpTransform, rows, sizeof(rows));

        if (f.base)
            AddTexture(pass, G64_WORLDFLASH_TEXTURE_BASE, p[BaseTexture], uint32_t(p[Frame].v[0]), true);
        else
            AddStandardTexture(pass, G64_WORLDFLASH_TEXTURE_BASE, StandardTexture::Grey, true);
        if (f.detail)
            AddTexture(pass, G64_WORLDFLASH_TEXTURE_DETAIL, p[Detail], uint32_t(p[DetailFrame].v[0]), detailMode != 0);
        if (f.base2)
            AddTexture(pass, G64_WORLDFLASH_TEXTURE_BASE2, p[BaseTexture2], uint32_t(p[Frame2].v[0]), true);
        if (f.bump)
            AddTexture(pass, G64_WORLDFLASH_TEXTURE_BUMPMAP, p[BumpMap], uint32_t(p[BumpFrame].v[0]), false);
        return true;
    }

private:
    static bool UsesUnportedFeature(const MaterialParams& p)
    {
        return p[BlendModulateTexture].texture || p[SeamlessScale].v[0] != 0 || p[Outline].v[0] != 0 ||
               p[SoftEdges].v[0] != 0 || p[MaskedBlending].v[0] != 0 || p[EnvmapLightScale].v[0] != 0 ||
               p[AddBumpMaps].v[0] != 0 || p[PointSampleMagFilter].v[0] != 0;
    }

    float AlphaTestReferenceOf(const MaterialParams& p) const
    {
        const float reference = m_worldVertexTransition ? 0.0f : p[AlphaTestReference].v[0];
        return reference > 0.0f ? reference : DefaultAlphaTestReference;
    }

    // InitParamsLightmappedGeneric_DX9 and the booleans at the top of DrawLightmappedGeneric_DX9_Internal.
    static bool ResolveFeatures(const MaterialParams& p, const ShaderConfig& config, LightmappedFeatures& f)
    {
        f.bump = config.bumpMapping && p[BumpMap].texture != 0;
        f.ssbump = f.bump && p[SsBump].v[0] != 0;
        f.diffuseBump = f.bump && p[NoDiffuseBumpLighting].v[0] == 0;
        f.base = p[BaseTexture].texture != 0;
        f.selfIllum = p[SelfIllum].v[0] != 0;
        f.baseAlphaEnvmapMask = p[BaseAlphaEnvmapMask].v[0] != 0;
        if (!f.base || !p[BaseTexture].textureTranslucent)
        {
            f.selfIllum = false;
            f.baseAlphaEnvmapMask = false;
        }
        f.alphaTest = p[AlphaTest].v[0] != 0 && !f.selfIllum && !f.baseAlphaEnvmapMask;

        f.envmap = p[Envmap].texture != 0 && (config.useSpecular || !f.base);
        f.envmapMask = f.envmap && p[EnvmapMask].texture != 0;
        f.base2 = f.base && p[BaseTexture2].texture != 0;
        f.detail = p[Detail].texture != 0;
        f.bump2 = f.bump && p[BumpMap2].texture != 0;
        f.envmapMask = f.envmapMask && !f.bump2;   // the second normal map takes the envmap mask's sampler
        f.bumpMask = f.bump && f.bump2 && p[BumpMask].texture != 0 && !f.selfIllum && !f.detail && !f.base2 &&
                     p[BaseTextureNoEnvmap].v[0] == 0;
        f.vertexColor = p[VertexColorFlag].v[0] != 0;
        // the normal map alpha only masks the reflection
        f.normalMapAlphaEnvmapMask = p[NormalMapAlphaEnvmapMask].v[0] != 0 && f.envmap && f.bump;
        f.lightWarp = p[LightWarpTexture].texture != 0;

        f.detailMode = 0;
        if (f.detail)
        {
            f.detailMode = int(p[DetailBlendMode].v[0]);
            if (p[Detail].textureSsbump)
                f.detailMode = f.bump ? SsbumpDetailWithBump : SsbumpDetailWithoutBump;
            if (f.detailMode < 0 || (f.detailMode > 1 && f.detailMode < SsbumpDetailWithBump) || f.detailMode > SsbumpDetailWithoutBump)
                return false;
        }
        return true;
    }

    // Normal-mapped lighting replaces $basetexture with $albedo: the base texture of such a material is the texture the
    // lightmaps were baked with.
    static const ParamValue& BaseTextureOf(const MaterialParams& p, const LightmappedFeatures& f)
    {
        return (f.diffuseBump && p[Albedo].texture != 0 && p[BaseTexture].texture != 0) ? p[Albedo] : p[BaseTexture];
    }

    void FillConstants(const MaterialParams& p, const LightmappedFeatures& f, PreparedPass& pass) const
    {
        LightmappedMaterial& m = InitConstants<LightmappedMaterial>(pass);
        m.common.tint = { p[Color].v[0], p[Color].v[1], p[Color].v[2], p[Alpha].v[0] };
        const float alpha2 = m_worldVertexTransition ? 0.0f : p[Alpha2].v[0];
        m.common.alphaParams.y = p[Alpha].v[0] * (alpha2 > 0.0f ? alpha2 : 1.0f);
        pass.alphaTestReference = f.alphaTest ? AlphaTestReferenceOf(p) : 0.0f;
        m.common.alphaParams.x = pass.alphaTestReference;
        m.common.alphaParams.w = f.alphaTest ? 1.0f : 0.0f;

        m.envmapTint = { p[EnvmapTint].v[0], p[EnvmapTint].v[1], p[EnvmapTint].v[2], 1.0f };

        // The stock pixel shader has a fast path for materials whose envmap, fresnel and
        // self-illumination settings are the defaults. Its constants are what the general path
        // computes with those settings, so one shader serves both once they are filled in here.
        const float contrast = p[EnvmapContrast].v[0];
        const float saturation = p[EnvmapSaturation].v[0];
        const float fresnel = p[FresnelReflection].v[0];
        const bool selfIllumTinted = f.selfIllum && (p[SelfIllumTint].v[0] != 1.0f || p[SelfIllumTint].v[1] != 1.0f || p[SelfIllumTint].v[2] != 1.0f);
        const bool usingContrast = f.envmap && contrast != 0.0f && contrast != 1.0f && saturation != 1.0f;
        const bool usingFresnel = f.envmap && fresnel != 1.0f;
        const bool pixelFastPath = !(usingContrast || usingFresnel || selfIllumTinted);
        if (pixelFastPath)
        {
            m.envmapParams = { contrast == 1.0f ? 1.0f : 0.0f, 1.0f, 1.0f, 0.0f };
            m.selfIllumTint = { 1.0f, 1.0f, 1.0f, 1.0f };
        }
        else
        {
            m.envmapParams = { contrast, saturation, fresnel, 1.0f - fresnel };
            m.selfIllumTint = { p[SelfIllumTint].v[0], p[SelfIllumTint].v[1], p[SelfIllumTint].v[2], 1.0f };
        }

        m.detailTintBlend = { 1.0f, 1.0f, 1.0f, p[DetailBlendFactor].v[0] };
        if (f.detail)
            m.detailTintBlend = { p[DetailTint].v[0], p[DetailTint].v[1], p[DetailTint].v[2], p[DetailBlendFactor].v[0] };

        float rows[2][4];
        CopyTransform(rows, p[BaseTextureTransform]);
        std::memcpy(m.baseTransform, rows, sizeof(rows));
        const float detailScale = p[DetailScale].v[0];
        CopyTransform(rows, p[BaseTextureTransform], detailScale, detailScale);
        std::memcpy(m.detailTransform, rows, sizeof(rows));

        // The vertex shader has one slot for the envmap mask and one for a bump mask's second normal map.
        CopyTransform(rows, p[EnvmapMask].texture != 0 ? p[EnvmapMaskTransform] : p[BumpTransform2]);
        std::memcpy(m.envmapMaskTransform, rows, sizeof(rows));
        CopyTransform(rows, f.detail ? p[BaseTextureTransform] : p[BumpTransform]);
        std::memcpy(m.bumpTransform, rows, sizeof(rows));

        const bool hasTextureTransform = !(IsDefaultTransform(p[BaseTextureTransform]) && IsDefaultTransform(p[BumpTransform]) &&
                                           IsDefaultTransform(p[BumpTransform2]) && IsDefaultTransform(p[EnvmapMaskTransform]));
        m.vertexState.x = (hasTextureTransform || f.detail) ? 0.0f : 1.0f;
        m.bumpState.x = p[BaseTextureNoEnvmap].v[0] != 0 ? 1.0f : 0.0f;
        m.bumpState.y = p[BaseTexture2NoEnvmap].v[0] != 0 ? 1.0f : 0.0f;
    }

    static void BindTextures(const MaterialParams& p, const ShaderConfig& config, const LightmappedFeatures& f, PreparedPass& pass)
    {
        if (f.base)
            AddTexture(pass, G64_LMG_TEXTURE_BASE, BaseTextureOf(p, f), uint32_t(p[Frame].v[0]), true);
        else
            AddStandardTexture(pass, G64_LMG_TEXTURE_BASE, f.envmap ? StandardTexture::Black : StandardTexture::White, true);
        AddStandardTexture(pass, G64_LMG_TEXTURE_LIGHTMAP, StandardTexture::Lightmap, !config.hdrEnabled);
        if (f.envmap)
            AddTexture(pass, G64_LMG_TEXTURE_ENVMAP, p[Envmap], uint32_t(p[EnvmapFrame].v[0]), !config.hdrEnabled, true);
        if (f.base2)
            AddTexture(pass, G64_LMG_TEXTURE_BASE2, p[BaseTexture2], uint32_t(p[Frame2].v[0]), true);
        if (f.detail)
            AddTexture(pass, G64_LMG_TEXTURE_DETAIL, p[Detail], uint32_t(p[DetailFrame].v[0]), f.detailMode == 1);
        if (f.envmapMask)
            AddTexture(pass, G64_LMG_TEXTURE_ENVMAPMASK, p[EnvmapMask], uint32_t(p[EnvmapMaskFrame].v[0]), false);
        if (f.bump || f.normalMapAlphaEnvmapMask)
            AddTexture(pass, G64_LMG_TEXTURE_BUMPMAP, p[BumpMap], uint32_t(p[BumpFrame].v[0]), false);
        if (f.bump2)
            AddTexture(pass, G64_LMG_TEXTURE_BUMPMAP2, p[BumpMap2], uint32_t(p[BumpFrame2].v[0]), false);
        if (f.bumpMask)
            AddTexture(pass, G64_LMG_TEXTURE_BUMPMASK, p[BumpMask], 0, false);
        if (f.lightWarp)
            AddTexture(pass, G64_LMG_TEXTURE_LIGHTWARP, p[LightWarpTexture], 0, false);
    }

    std::string_view m_name;
    bool m_worldVertexTransition;
};

const LightmappedShader kLightmappedGeneric("LightmappedGeneric", false);
const LightmappedShader kWorldVertexTransition("WorldVertexTransition", true);
}   // namespace

const ProgramInfo LightmappedProgram{ Program::Lightmapped, "hlsl/g64_lightmapped.hlsl", kAxes, IsValidCombo };
const ProgramInfo WorldFlashlightProgram{ Program::WorldFlashlight, "hlsl/g64_world_flashlight.hlsl", kWorldFlashlightAxes, IsValidWorldFlashlightCombo };
const IShader& LightmappedGenericInstance() { return kLightmappedGeneric; }
const IShader& WorldVertexTransitionInstance() { return kWorldVertexTransition; }
}   // namespace g64
