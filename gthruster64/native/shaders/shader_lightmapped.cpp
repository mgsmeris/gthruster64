// LightmappedGeneric and WorldVertexTransition: the C++ half of lightmappedgeneric_dx9_helper.cpp
// (the Source SDK's stdshaders) for materials without bump maps, on the Direct3D 12 types.
// WorldVertexTransition is the same helper with $basetexture2 as its reason to exist.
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
    // material flags
    Translucent, AlphaTest, Additive, NoCull, IgnoreZ, VertexColorFlag, VertexAlphaFlag, SelfIllum, BaseAlphaEnvmapMask,
    NormalMapAlphaEnvmapMask,
    // parameters of features that are not ported: a material that sets one is not prepared
    BumpMap, BumpMap2, BumpMask, LightWarpTexture, BlendModulateTexture, SeamlessScale, Outline, SoftEdges, MaskedBlending,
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
    { "bumpmap", ParamType::Texture, {} },
    { "bumpmap2", ParamType::Texture, {} },
    { "bumpmask", ParamType::Texture, {} },
    { "lightwarptexture", ParamType::Texture, {} },
    { "blendmodulatetexture", ParamType::Texture, {} },
    { "seamless_scale", ParamType::Float, {} },
    { "outline", ParamType::Bool, {} },
    { "softedges", ParamType::Bool, {} },
    { "maskedblending", ParamType::Int, {} },
};
static_assert(std::size(kParams) == LightmappedParamCount);

enum LightmappedAxis : size_t
{
    AxisBaseTexture2, AxisDetail, AxisDetailBlendMode, AxisCubemap, AxisEnvmapMask, AxisBaseAlphaEnvmapMask, AxisSelfIllum,
    AxisVertexColor, AxisAlphaTest
};

const ComboAxis kAxes[] = {
    { "BASETEXTURE2", 1, 3 },
    { "DETAILTEXTURE", 1, 2 },
    { "DETAIL_BLEND_MODE", 4, 2 },
    { "CUBEMAP", 1, 2 },
    { "ENVMAPMASK", 1, 3 },
    { "BASEALPHAENVMAPMASK", 1, 2 },
    { "SELFILLUM", 1, 2 },
    { "VERTEXCOLOR", 1, 1 },
    { "ALPHATEST", 1, 2 },
};

// The combos the stock shader builds (its SKIP rules) that Prepare can reach. The detail modes
// above 1 are skipped by lightmappedgeneric_ps2x.fxc itself.
bool IsValidCombo(const ComboPacker& c)
{
    const bool detail = c.Get(AxisDetail) != 0;
    const bool cubemap = c.Get(AxisCubemap) != 0;
    const bool envmapMask = c.Get(AxisEnvmapMask) != 0;
    const bool baseAlphaMask = c.Get(AxisBaseAlphaEnvmapMask) != 0;
    const bool selfIllum = c.Get(AxisSelfIllum) != 0;
    if (c.Get(AxisDetailBlendMode) > 1 || (!detail && c.Get(AxisDetailBlendMode) != 0))
        return false;
    if (envmapMask && (!cubemap || baseAlphaMask))
        return false;
    if (baseAlphaMask && selfIllum)
        return false;
    if (c.Get(AxisAlphaTest) && (selfIllum || baseAlphaMask))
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

class LightmappedShader final : public IShader
{
public:
    explicit LightmappedShader(std::string_view name) : m_name(name) {}

    std::string_view Name() const override { return m_name; }
    std::span<const ParamDesc> Params() const override { return kParams; }

    bool Prepare(const MaterialParams& params, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        if (!config.srgbWrite || UsesUnportedFeature(params))
            return false;

        const bool hasBase = params[BaseTexture].texture != 0;
        bool selfIllum = params[SelfIllum].v[0] != 0;
        bool baseAlphaEnvmapMask = params[BaseAlphaEnvmapMask].v[0] != 0;
        if (!hasBase || !params[BaseTexture].textureTranslucent)
        {
            selfIllum = false;
            baseAlphaEnvmapMask = false;
        }
        const bool alphaTest = params[AlphaTest].v[0] != 0 && !selfIllum && !baseAlphaEnvmapMask;

        const bool hasEnvmap = params[Envmap].texture != 0 && (config.useSpecular || !hasBase);
        const bool hasEnvmapMask = hasEnvmap && params[EnvmapMask].texture != 0;
        const bool hasBase2 = hasBase && params[BaseTexture2].texture != 0;
        const bool hasDetail = params[Detail].texture != 0;
        const int detailMode = hasDetail ? int(params[DetailBlendMode].v[0]) : 0;
        if (detailMode < 0 || detailMode > 1)
            return false;
        const bool vertexColor = params[VertexColorFlag].v[0] != 0;

        const ParamValue& alphaChannelTexture = hasBase ? params[BaseTexture] : params[EnvmapMask];
        const bool translucentTexture = alphaChannelTexture.texture != 0 && alphaChannelTexture.textureTranslucent && !alphaTest;
        const bool translucent = params[Alpha].v[0] != 1.0f || params[VertexAlphaFlag].v[0] != 0 || translucentTexture;
        const BlendMode blend = EvaluateBlend(translucent, params[Additive].v[0] != 0);
        const bool fullyOpaque = blend != BlendMode::Alpha && blend != BlendMode::AlphaAdd && !alphaTest;

        out = PreparedMaterial{};
        out.passCount = 1;
        out.fullyOpaque = fullyOpaque;
        out.translucent = params[Translucent].v[0] != 0 || blend != BlendMode::None;
        PreparedPass& pass = out.passes[0];
        pass.program = Program::Lightmapped;
        pass.vertexAttributes = VertexPosition | VertexNormal | VertexTexCoord0 | VertexTexCoord1 |
                                ((vertexColor || hasBase2) ? VertexColor : 0);

        ComboPacker combo(kAxes);
        combo.Set(AxisBaseTexture2, hasBase2);
        combo.Set(AxisDetail, hasDetail);
        combo.Set(AxisDetailBlendMode, detailMode);
        combo.Set(AxisCubemap, hasEnvmap);
        combo.Set(AxisEnvmapMask, hasEnvmapMask);
        combo.Set(AxisBaseAlphaEnvmapMask, baseAlphaEnvmapMask);
        combo.Set(AxisSelfIllum, selfIllum);
        combo.Set(AxisVertexColor, vertexColor);
        combo.Set(AxisAlphaTest, alphaTest);
        pass.combo = combo.Key();

        PassState& state = pass.state;
        state.blend = blend;
        state.cullBackFaces = params[NoCull].v[0] == 0;
        state.depthTest = params[IgnoreZ].v[0] == 0;
        state.depthWrite = params[IgnoreZ].v[0] == 0 && params[Translucent].v[0] == 0 && params[Additive].v[0] == 0;
        state.alphaWrite = fullyOpaque;
        state.fog = params[Additive].v[0] != 0 ? FogMode::Black : FogMode::FogColor;

        FillConstants(params, hasEnvmap, hasDetail, selfIllum, alphaTest, pass);
        BindTextures(params, config, hasBase, hasEnvmap, hasEnvmapMask, hasBase2, hasDetail, detailMode, pass);
        return true;
    }

    DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant&) const override
    {
        return { pass.combo, pass.vertexAttributes };
    }

private:
    static bool UsesUnportedFeature(const MaterialParams& p)
    {
        return p[BumpMap].texture || p[BumpMap2].texture || p[BumpMask].texture || p[LightWarpTexture].texture ||
               p[BlendModulateTexture].texture || p[SeamlessScale].v[0] != 0 || p[Outline].v[0] != 0 ||
               p[SoftEdges].v[0] != 0 || p[NormalMapAlphaEnvmapMask].v[0] != 0 || p[MaskedBlending].v[0] != 0;
    }

    static void FillConstants(const MaterialParams& p, bool hasEnvmap, bool hasDetail, bool selfIllum, bool alphaTest, PreparedPass& pass)
    {
        LightmappedMaterial& m = InitConstants<LightmappedMaterial>(pass);
        m.common.tint = { p[Color].v[0], p[Color].v[1], p[Color].v[2], p[Alpha].v[0] };
        const float alpha2 = p[Alpha2].v[0];
        m.common.alphaParams.y = p[Alpha].v[0] * (alpha2 > 0.0f ? alpha2 : 1.0f);
        const float reference = p[AlphaTestReference].v[0];
        pass.alphaTestReference = alphaTest ? (reference > 0.0f ? reference : DefaultAlphaTestReference) : 0.0f;
        m.common.alphaParams.x = pass.alphaTestReference;

        m.envmapTint = { p[EnvmapTint].v[0], p[EnvmapTint].v[1], p[EnvmapTint].v[2], 1.0f };

        // The stock pixel shader has a fast path for materials whose envmap, fresnel and
        // self-illumination settings are the defaults. Its constants are what the general path
        // computes with those settings, so one shader serves both once they are filled in here.
        const float contrast = p[EnvmapContrast].v[0];
        const float saturation = p[EnvmapSaturation].v[0];
        const float fresnel = p[FresnelReflection].v[0];
        const bool selfIllumTinted = selfIllum && (p[SelfIllumTint].v[0] != 1.0f || p[SelfIllumTint].v[1] != 1.0f || p[SelfIllumTint].v[2] != 1.0f);
        const bool usingContrast = hasEnvmap && contrast != 0.0f && contrast != 1.0f && saturation != 1.0f;
        const bool usingFresnel = hasEnvmap && fresnel != 1.0f;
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
        if (hasDetail)
            m.detailTintBlend = { p[DetailTint].v[0], p[DetailTint].v[1], p[DetailTint].v[2], p[DetailBlendFactor].v[0] };

        float rows[2][4];
        CopyTransform(rows, p[BaseTextureTransform]);
        std::memcpy(m.baseTransform, rows, sizeof(rows));
        const float detailScale = p[DetailScale].v[0];
        CopyTransform(rows, p[BaseTextureTransform], detailScale, detailScale);
        std::memcpy(m.detailTransform, rows, sizeof(rows));
        CopyTransform(rows, p[EnvmapMaskTransform]);
        std::memcpy(m.envmapMaskTransform, rows, sizeof(rows));

        const bool hasTextureTransform = !(IsDefaultTransform(p[BaseTextureTransform]) && IsDefaultTransform(p[BumpTransform]) &&
                                           IsDefaultTransform(p[BumpTransform2]) && IsDefaultTransform(p[EnvmapMaskTransform]));
        m.vertexState.x = (hasTextureTransform || hasDetail) ? 0.0f : 1.0f;
    }

    static void BindTextures(const MaterialParams& p, const ShaderConfig& config, bool hasBase, bool hasEnvmap, bool hasEnvmapMask,
                             bool hasBase2, bool hasDetail, int detailMode, PreparedPass& pass)
    {
        if (hasBase)
            AddTexture(pass, G64_LMG_TEXTURE_BASE, p[BaseTexture], uint32_t(p[Frame].v[0]), true);
        else
            AddStandardTexture(pass, G64_LMG_TEXTURE_BASE, hasEnvmap ? StandardTexture::Black : StandardTexture::White, true);
        AddStandardTexture(pass, G64_LMG_TEXTURE_LIGHTMAP, StandardTexture::Lightmap, !config.hdrEnabled);
        if (hasEnvmap)
            AddTexture(pass, G64_LMG_TEXTURE_ENVMAP, p[Envmap], uint32_t(p[EnvmapFrame].v[0]), !config.hdrEnabled, true);
        if (hasBase2)
            AddTexture(pass, G64_LMG_TEXTURE_BASE2, p[BaseTexture2], uint32_t(p[Frame2].v[0]), true);
        if (hasDetail)
            AddTexture(pass, G64_LMG_TEXTURE_DETAIL, p[Detail], uint32_t(p[DetailFrame].v[0]), detailMode == 1);
        if (hasEnvmapMask)
            AddTexture(pass, G64_LMG_TEXTURE_ENVMAPMASK, p[EnvmapMask], uint32_t(p[EnvmapMaskFrame].v[0]), false);
    }

    std::string_view m_name;
};

const LightmappedShader kLightmappedGeneric("LightmappedGeneric");
const LightmappedShader kWorldVertexTransition("WorldVertexTransition");
}   // namespace

const ProgramInfo LightmappedProgram{ Program::Lightmapped, "hlsl/g64_lightmapped.hlsl", kAxes, IsValidCombo };
const IShader& LightmappedGenericInstance() { return kLightmappedGeneric; }
const IShader& WorldVertexTransitionInstance() { return kWorldVertexTransition; }
}   // namespace g64
