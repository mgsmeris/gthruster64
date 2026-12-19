// UnlitGeneric and VertexLitGeneric: the C++ half of vertexlitgeneric_dx9_helper.cpp (the Source
// SDK's stdshaders) for materials without bump maps, phong, flashlight, seamless mapping and
// distance alpha, on the Direct3D 12 types. The stock helper serves both shaders, and so does this.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_generic.h"

namespace g64
{
namespace
{
using namespace generic;

const ParamDesc kParams[] = {
    { "color", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "alpha", ParamType::Float, { 1, 0, 0, 0 } },
    { "basetexture", ParamType::Texture, {} },
    { "frame", ParamType::Int, {} },
    { "basetexturetransform", ParamType::Transform, {} },
    { "detail", ParamType::Texture, {} },
    { "detailframe", ParamType::Int, {} },
    { "detailscale", ParamType::Float, { 4, 0, 0, 0 } },
    { "detailblendmode", ParamType::Int, {} },
    { "detailblendfactor", ParamType::Float, { 1, 0, 0, 0 } },
    { "detailtint", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "detailtexturetransform", ParamType::Transform, {} },
    { "envmap", ParamType::Texture, {} },
    { "envmapframe", ParamType::Int, {} },
    { "envmapmask", ParamType::Texture, {} },
    { "envmapmaskframe", ParamType::Int, {} },
    { "envmaptint", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "envmapcontrast", ParamType::Float, {} },
    { "envmapsaturation", ParamType::Float, { 1, 0, 0, 0 } },
    { "selfillumtint", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "selfillummask", ParamType::Texture, {} },
    { "blendtintbybasealpha", ParamType::Bool, {} },
    { "blendtintcoloroverbase", ParamType::Float, {} },   // VertexLitGeneric only; the stock UnlitGeneric has no such parameter
    { "alphatestreference", ParamType::Float, {} },
    { "hdrcolorscale", ParamType::Float, { 1, 0, 0, 0 } },   // UnlitGeneric only
    { "separatedetailuvs", ParamType::Bool, {} },
    { "gammacolorread", ParamType::Bool, {} },   // UnlitGeneric only
    { "translucent", ParamType::Bool, {} },
    { "alphatest", ParamType::Bool, {} },
    { "additive", ParamType::Bool, {} },
    { "nocull", ParamType::Bool, {} },
    { "ignorez", ParamType::Bool, {} },
    { "vertexcolor", ParamType::Bool, {} },
    { "vertexalpha", ParamType::Bool, {} },
    { "selfillum", ParamType::Bool, {} },
    { "basealphaenvmapmask", ParamType::Bool, {} },
    { "halflambert", ParamType::Bool, {} },
    { "bumpmap", ParamType::Texture, {} },
    { "phong", ParamType::Bool, {} },
    { "lightwarptexture", ParamType::Texture, {} },
    { "seamless_base", ParamType::Bool, {} },
    { "seamless_detail", ParamType::Bool, {} },
    { "distancealpha", ParamType::Bool, {} },
    { "depthblend", ParamType::Bool, {} },
    { "selfillum_envmapmask_alpha", ParamType::Float, {} },
    { "selfillumfresnel", ParamType::Bool, {} },
    { "rimlight", ParamType::Bool, {} },
    { "normalmapalphaenvmapmask", ParamType::Bool, {} },
    { "envmapsphere", ParamType::Bool, {} },
    { "emissiveblendenabled", ParamType::Bool, {} },
    { "cloakpassenabled", ParamType::Bool, {} },
    { "sheenpassenabled", ParamType::Bool, {} },
    { "bumpframe", ParamType::Int, {} },
    { "albedo", ParamType::Texture, {} },
    { "selfillumfresnelminmaxexp", ParamType::Vec3, { 0, 1, 1, 0 } },
    { "phongexponent", ParamType::Float, {} },
    { "phongtint", ParamType::Vec3, {} },
    { "phongalbedotint", ParamType::Bool, {} },
    { "phongwarptexture", ParamType::Texture, {} },
    { "phongboost", ParamType::Float, { 1, 0, 0, 0 } },
    { "phongexponenttexture", ParamType::Texture, {} },
    { "phongfresnelranges", ParamType::Vec3, { 1, 0.5f, 1, 0 } },
    { "basemapalphaphongmask", ParamType::Int, {} },
    { "invertphongmask", ParamType::Bool, {} },
    { "rimlightexponent", ParamType::Float, { 4, 0, 0, 0 } },
    { "rimlightboost", ParamType::Float, { 1, 0, 0, 0 } },
    { "rimmask", ParamType::Bool, {} },
    { "envmapfresnel", ParamType::Float, {} },
    { "compress", ParamType::Texture, {} },
    { "stretch", ParamType::Texture, {} },
    { "bumpcompress", ParamType::Texture, {} },
    { "bumpstretch", ParamType::Texture, {} },
    { "linearwrite", ParamType::Int, {} },
    { "vertexalphatest", ParamType::Int, {} },
    { "ambientonly", ParamType::Int, {} },
    { "treesway", ParamType::Int, {} },
    { "envmaplightscale", ParamType::Float, {} },
    { "notint", ParamType::Bool, {} },
    { "allowdiffusemodulation", ParamType::Bool, { 1, 0, 0, 0 } },
    { "phongdisablehalflambert", ParamType::Bool, {} },
    { "phongalbedoboost", ParamType::Float, { 1, 0, 0, 0 } },
    { "envmapfresnelminmaxexp", ParamType::Vec3, { 0, 1, 2, 0 } },
    { "fleshinteriorenabled", ParamType::Bool, {} },
};
static_assert(std::size(kParams) == GenericParamCount);

enum GenericAxis : size_t
{
    // pixel shader (some also read by the vertex shader)
    AxisDiffuseLighting, AxisVertexColor, AxisCubemap, AxisDetail, AxisDetailBlendMode, AxisEnvmapMask, AxisBaseAlphaEnvmapMask,
    AxisSelfIllum, AxisSelfIllumMask, AxisFlashlight,
    // vertex shader
    AxisSeparateDetailUvs, AxisSkinning, AxisDynamicLight, AxisStaticLightVertex
};

const ComboAxis kAxes[] = {
    { "DIFFUSELIGHTING", 1, 2 },
    { "VERTEXCOLOR", 1, 3 },
    { "CUBEMAP", 1, 2 },
    { "DETAILTEXTURE", 1, 2 },
    { "DETAIL_BLEND_MODE", 4, 2 },
    { "ENVMAPMASK", 1, 2 },
    { "BASEALPHAENVMAPMASK", 1, 2 },
    { "SELFILLUM", 1, 2 },
    { "SELFILLUMMASK", 1, 2 },
    { "FLASHLIGHT", 1, 3 },
    { "SEPARATE_DETAIL_UVS", 1, 1 },
    { "SKINNING", 1, 1 },
    { "DYNAMIC_LIGHT", 1, 1 },
    { "STATIC_LIGHT_VERTEX", 1, 1 },
};

// The SKIP rules of vertexlit_and_unlit_generic_ps2x.fxc and _vs20.fxc that apply to the ported features.
bool IsValidCombo(const ComboPacker& c)
{
    const bool lit = c.Get(AxisDiffuseLighting) != 0;
    const bool vertexColor = c.Get(AxisVertexColor) != 0;
    const bool detail = c.Get(AxisDetail) != 0;
    const bool cubemap = c.Get(AxisCubemap) != 0;
    const bool envmapMask = c.Get(AxisEnvmapMask) != 0;
    const bool baseAlphaMask = c.Get(AxisBaseAlphaEnvmapMask) != 0;
    const bool selfIllum = c.Get(AxisSelfIllum) != 0;
    if (lit && vertexColor)
        return false;   // VertexLitGeneric ignores $vertexcolor
    if ((c.Get(AxisDynamicLight) || c.Get(AxisStaticLightVertex)) && !lit)
        return false;
    if (c.Get(AxisSeparateDetailUvs) && !detail)
        return false;
    if (c.Get(AxisDetailBlendMode) > 9 || (!detail && c.Get(AxisDetailBlendMode) != 0))
        return false;
    if (envmapMask && (!cubemap || baseAlphaMask))
        return false;
    if (baseAlphaMask && selfIllum)
        return false;
    if (c.Get(AxisSelfIllumMask) && !selfIllum)
        return false;
    // The flashlight pass of the stock shader: lit by the flashlight alone, no environment map or self-illumination.
    if (c.Get(AxisFlashlight) && (!lit || cubemap || selfIllum || c.Get(AxisDynamicLight) || c.Get(AxisStaticLightVertex)))
        return false;
    return true;
}

class GenericShader final : public IShader
{
public:
    GenericShader(std::string_view name, bool vertexLit) : m_name(name), m_vertexLit(vertexLit) {}

    std::string_view Name() const override { return m_name; }
    std::span<const ParamDesc> Params() const override { return kParams; }

    bool Prepare(const MaterialParams& p, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        if (!config.srgbWrite)
            return false;
        if (m_vertexLit && WantsGenericSkin(p, config))
            return PrepareGenericSkin(p, config, false, out);
        if (m_vertexLit && WantsGenericBump(p, config))
            return PrepareGenericBump(p, config, false, out);
        return PrepareGeneric(p, config, false, out);
    }

    // The stock helper's flashlight pass of VertexLitGeneric: the flashlight alone lights the surface, without
    // environment map or self-illumination, added to the target.
    bool PrepareFlashlight(const MaterialParams& p, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        if (!m_vertexLit || !config.srgbWrite)
            return false;
        if (WantsGenericSkin(p, config))
            return PrepareGenericSkin(p, config, true, out);
        if (WantsGenericBump(p, config))
            return PrepareGenericBump(p, config, true, out);
        return PrepareGeneric(p, config, true, out);
    }

    DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant& draw) const override
    {
        if (pass.program == Program::GenericSkin)
            return PlanGenericSkinDraw(pass, draw);
        if (pass.program == Program::GenericBump)
            return PlanGenericBumpDraw(pass, draw);
        ComboPacker combo(kAxes, pass.combo);
        DrawPlan plan{ pass.combo, pass.vertexAttributes };
        if (draw.skinned)
        {
            combo.Set(AxisSkinning, 1);
            plan.vertexAttributes |= VertexBones;
        }
        const bool lit = combo.Get(AxisDiffuseLighting) != 0 && combo.Get(AxisVertexColor) == 0 && combo.Get(AxisFlashlight) == 0;
        if (lit && draw.dynamicLights)
            combo.Set(AxisDynamicLight, 1);
        if (lit && draw.staticVertexLighting)
        {
            combo.Set(AxisStaticLightVertex, 1);
            plan.vertexAttributes |= VertexStaticLight;
        }
        plan.combo = combo.Key();
        return plan;
    }

private:
    bool PrepareGeneric(const MaterialParams& p, const ShaderConfig& config, bool flashlight, PreparedMaterial& out) const
    {
        if (UsesUnportedFeature(p))
            return false;

        const bool hasBase = p[BaseTexture].texture != 0;
        const bool hasDetail = p[Detail].texture != 0;
        const int detailMode = hasDetail ? int(p[DetailBlendMode].v[0]) : 0;
        if (detailMode < 0 || detailMode > 9)
            return false;
        const bool hasEnvmap = !flashlight && p[Envmap].texture != 0;
        const bool hasEnvmapMask = hasEnvmap && p[EnvmapMask].texture != 0;

        // InitParamsVertexLitGeneric / InitVertexLitGeneric: the alpha channel keeps its other
        // uses only when the base texture has one.
        bool selfIllum = p[SelfIllum].v[0] != 0 && m_vertexLit;
        bool baseAlphaEnvmapMask = p[BaseAlphaEnvmapMask].v[0] != 0;
        const bool hasSelfIllumMask = selfIllum && p[SelfIllumMask].texture != 0;
        if (!hasBase)
        {
            selfIllum = false;
            baseAlphaEnvmapMask = false;
        }
        else if (!p[BaseTexture].textureTranslucent)
        {
            selfIllum = selfIllum && hasSelfIllumMask;
            baseAlphaEnvmapMask = false;
        }
        selfIllum = selfIllum && !flashlight;
        const bool selfIllumMask = selfIllum && hasSelfIllumMask;
        const bool materialAlphaTest = p[AlphaTest].v[0] != 0 && !selfIllum && !baseAlphaEnvmapMask;
        // A flashlight pass does not test alpha: it draws where the first pass drew, at equal depth.
        const bool alphaTest = materialAlphaTest && !flashlight;

        const bool vertexColor = !m_vertexLit && p[VertexColorFlag].v[0] != 0;
        const bool vertexAlpha = !m_vertexLit && p[VertexAlphaFlag].v[0] != 0;
        const bool blendTint = p[BlendTintByBaseAlpha].v[0] != 0 && !selfIllum && !baseAlphaEnvmapMask;
        const bool separateDetailUvs = hasDetail && p[SeparateDetailUvs].v[0] != 0;

        const BlendMode blend = flashlight ? EvaluateFlashlightBlend(p, hasBase) : EvaluateGenericBlend(p, hasBase, blendTint, alphaTest, detailMode);
        const bool fullyOpaque = !flashlight && blend != BlendMode::Alpha && blend != BlendMode::AlphaAdd && !alphaTest;

        out = PreparedMaterial{};
        out.passCount = 1;
        out.fullyOpaque = fullyOpaque;
        out.translucent = p[Translucent].v[0] != 0 || blend != BlendMode::None;
        PreparedPass& pass = out.passes[0];
        pass.program = Program::Generic;
        pass.vertexAttributes = VertexPosition | VertexNormal | VertexTexCoord0 | (separateDetailUvs ? VertexTexCoord1 : 0) |
                                ((vertexColor || vertexAlpha) ? VertexColor : 0);

        ComboPacker combo(kAxes);
        combo.Set(AxisDiffuseLighting, m_vertexLit);
        combo.Set(AxisVertexColor, vertexColor || vertexAlpha);
        combo.Set(AxisCubemap, hasEnvmap);
        combo.Set(AxisDetail, hasDetail);
        combo.Set(AxisDetailBlendMode, detailMode);
        combo.Set(AxisEnvmapMask, hasEnvmapMask);
        combo.Set(AxisBaseAlphaEnvmapMask, baseAlphaEnvmapMask);
        combo.Set(AxisSelfIllum, selfIllum);
        combo.Set(AxisSelfIllumMask, selfIllumMask);
        combo.Set(AxisSeparateDetailUvs, separateDetailUvs);
        combo.Set(AxisFlashlight, flashlight);
        pass.combo = combo.Key();

        FillGenericPassState(p, blend, fullyOpaque, pass);
        if (flashlight)
            MakeFlashlightPass(materialAlphaTest, pass);

        FillConstants(p, config, hasEnvmap, hasDetail, hasSelfIllumMask, vertexAlpha, alphaTest, blendTint, pass);
        BindTextures(p, config, hasBase, hasEnvmap, hasEnvmapMask, hasDetail, detailMode, selfIllumMask, pass);
        return true;
    }

    static bool UsesUnportedFeature(const MaterialParams& p)
    {
        return UsesUnportedStockFeature(p) || p[DiffuseWarp].texture || p[SeamlessBase].v[0] != 0 ||
               p[SeamlessDetail].v[0] != 0 || p[DistanceAlpha].v[0] != 0 || p[DepthBlend].v[0] != 0 ||
               p[SelfIllumEnvmapMaskAlpha].v[0] != 0 || p[SelfIllumFresnel].v[0] != 0 ||
               p[EnvmapSphere].v[0] != 0 || p[EmissiveBlendEnabled].v[0] != 0 ||
               p[CloakPassEnabled].v[0] != 0 || p[SheenPassEnabled].v[0] != 0;
    }

    // The stock VertexLitGeneric reads $halflambert and $blendtintcoloroverbase; the stock UnlitGeneric reads $hdrcolorscale
    // and $gammacolorread instead.
    void FillConstants(const MaterialParams& p, const ShaderConfig& config, bool hasEnvmap, bool hasDetail,
                       bool hasSelfIllumMask, bool vertexAlpha, bool alphaTest, bool blendTint, PreparedPass& pass) const
    {
        GenericMaterial& m = InitConstants<GenericMaterial>(pass);
        const float colorScale = (config.hdrEnabled && !m_vertexLit) ? p[HdrColorScale].v[0] : 1.0f;
        FillMaterialCommon(p, colorScale, alphaTest, m.common, pass);
        m.common.alphaParams.z = (m_vertexLit && p[HalfLambert].v[0] != 0) ? 1.0f : 0.0f;
        m.vertexAlpha.y = blendTint ? 1.0f : 0.0f;

        const float tintReplace = m_vertexLit ? p[TintReplacesBaseColor].v[0] : 0.0f;
        if (hasEnvmap)
            m.envmapTintTintReplace = { ModulationToLinear(p[EnvmapTint].v[0]), ModulationToLinear(p[EnvmapTint].v[1]),
                                        ModulationToLinear(p[EnvmapTint].v[2]), tintReplace };
        else
            m.envmapTintTintReplace = { 1.0f, 1.0f, 1.0f, tintReplace };
        m.envmapContrast.x = p[EnvmapContrast].v[0];
        const float saturation = p[EnvmapSaturation].v[0];
        m.envmapSaturationMask = { saturation, saturation, saturation, hasSelfIllumMask ? 1.0f : 0.0f };
        m.selfIllumTintDetailBlend = { p[SelfIllumTint].v[0], p[SelfIllumTint].v[1], p[SelfIllumTint].v[2], p[DetailBlendFactor].v[0] };
        m.detailTint = { 1.0f, 1.0f, 1.0f, 0.0f };
        if (hasDetail)
            m.detailTint = { ModulationToLinear(p[DetailTint].v[0]), ModulationToLinear(p[DetailTint].v[1]),
                             ModulationToLinear(p[DetailTint].v[2]), 0.0f };
        m.vertexAlpha.x = vertexAlpha ? 1.0f : 0.0f;

        float rows[2][4];
        CopyTransform(rows, p[BaseTextureTransform]);
        std::memcpy(m.baseTransform, rows, sizeof(rows));
        const ParamValue& detailSource = p[DetailTextureTransform].defined ? p[DetailTextureTransform] : p[BaseTextureTransform];
        const float detailScale = p[DetailScale].v[0];
        CopyTransform(rows, detailSource, detailScale, detailScale);
        std::memcpy(m.detailTransform, rows, sizeof(rows));
    }

    void BindTextures(const MaterialParams& p, const ShaderConfig& config, bool hasBase, bool hasEnvmap, bool hasEnvmapMask,
                      bool hasDetail, int detailMode, bool selfIllumMask, PreparedPass& pass) const
    {
        const bool gammaColorRead = !m_vertexLit && p[GammaColorRead].v[0] != 0;
        if (hasBase)
            AddTexture(pass, G64_GENERIC_TEXTURE_BASE, p[BaseTexture], uint32_t(p[Frame].v[0]), !gammaColorRead);
        else
            AddStandardTexture(pass, G64_GENERIC_TEXTURE_BASE, StandardTexture::White, true);
        if (hasEnvmap)
            AddTexture(pass, G64_GENERIC_TEXTURE_ENVMAP, p[Envmap], uint32_t(p[EnvmapFrame].v[0]), !config.hdrEnabled, true);
        if (hasDetail)
            AddTexture(pass, G64_GENERIC_TEXTURE_DETAIL, p[Detail], uint32_t(p[DetailFrame].v[0]), detailMode != 0);
        if (hasEnvmapMask)
            AddTexture(pass, G64_GENERIC_TEXTURE_ENVMAPMASK, p[EnvmapMask], uint32_t(p[EnvmapMaskFrame].v[0]), false);
        if (selfIllumMask)
            AddTexture(pass, G64_GENERIC_TEXTURE_SELFILLUMMASK, p[SelfIllumMask], 0, false);
    }


    std::string_view m_name;
    bool m_vertexLit;
};

const GenericShader kUnlitGeneric("UnlitGeneric", false);
const GenericShader kVertexLitGeneric("VertexLitGeneric", true);
}   // namespace

std::span<const ParamDesc> GenericParamTable() { return kParams; }

BlendMode EvaluateGenericBlend(const MaterialParams& p, bool hasBase, bool blendTint, bool alphaTest, int detailMode)
{
    const ParamValue& alphaTexture = hasBase ? p[BaseTexture] : p[EnvmapMask];
    bool translucent = p[Alpha].v[0] != 1.0f || p[VertexAlphaFlag].v[0] != 0;
    if (!blendTint && alphaTexture.texture != 0 && alphaTexture.textureTranslucent && !alphaTest)
        translucent = true;
    if (!translucent && p[Detail].texture != 0 && (detailMode == 3 || detailMode == 8 || detailMode == 9))
        translucent = p[Detail].textureTranslucent;
    return EvaluateBlend(translucent, p[Additive].v[0] != 0);
}

bool UsesUnportedStockFeature(const MaterialParams& p)
{
    return p[LinearWrite].v[0] != 0 || p[VertexAlphaTest].v[0] != 0 || p[AmbientOnly].v[0] != 0 || p[TreeSway].v[0] != 0 ||
           p[EnvmapLightScale].v[0] != 0 || p[NoTint].v[0] != 0 || p[AllowDiffuseModulation].v[0] == 0 ||
           p[PhongDisableHalfLambert].v[0] != 0 || p[PhongAlbedoBoost].v[0] != 1.0f || p[EnvmapFresnelMinMaxExp].defined ||
           p[FleshInteriorEnabled].v[0] != 0;
}

void FillMaterialCommon(const MaterialParams& p, float colorScale, bool alphaTest, MaterialCommon& common, PreparedPass& pass)
{
    common.tint = { ModulationToLinear(p[Color].v[0]) * colorScale, ModulationToLinear(p[Color].v[1]) * colorScale,
                    ModulationToLinear(p[Color].v[2]) * colorScale, p[Alpha].v[0] };
    const float reference = p[AlphaTestReference].v[0];
    pass.alphaTestReference = alphaTest ? (reference > 0.0f ? reference : 0.7f) : 0.0f;
    common.alphaParams.x = pass.alphaTestReference;
    common.alphaParams.w = alphaTest ? 1.0f : 0.0f;
}

BlendMode EvaluateFlashlightBlend(const MaterialParams& p, bool hasBase)
{
    const bool translucent = p[Alpha].v[0] != 1.0f || (hasBase && p[BaseTexture].textureTranslucent);
    return translucent ? BlendMode::AlphaAdd : BlendMode::Add;
}

void MakeFlashlightPass(bool alphaTested, PreparedPass& pass)
{
    pass.flashlight = true;
    pass.state.depthWrite = false;
    pass.state.depthEqual = alphaTested;
    pass.state.alphaWrite = false;
    pass.state.fog = FogMode::Black;
}

void FillGenericPassState(const MaterialParams& p, BlendMode blend, bool fullyOpaque, PreparedPass& pass)
{
    PassState& state = pass.state;
    state.blend = blend;
    state.cullBackFaces = p[NoCull].v[0] == 0;
    state.depthTest = p[IgnoreZ].v[0] == 0;
    state.depthWrite = p[IgnoreZ].v[0] == 0 && p[Translucent].v[0] == 0 && p[Additive].v[0] == 0;
    state.alphaWrite = fullyOpaque;
    state.fog = p[Additive].v[0] != 0 ? FogMode::Black : FogMode::FogColor;
}
const ProgramInfo GenericProgram{ Program::Generic, "hlsl/g64_generic.hlsl", kAxes, IsValidCombo };
const IShader& UnlitGenericInstance() { return kUnlitGeneric; }
const IShader& VertexLitGenericInstance() { return kVertexLitGeneric; }
}   // namespace g64
