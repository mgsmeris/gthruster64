// VertexLitGeneric with a normal map or a light warp: the C++ half of the bump branch of
// vertexlitgeneric_dx9_helper.cpp (the Source SDK's stdshaders) on the Direct3D 12 types. The stock
// helper sends such materials to vertexlit_and_unlit_generic_bump; so does this, for the pass without and the pass
// with the flashlight. Not ported (the stock shader draws these): the phong shader's materials.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_generic.h"

namespace g64
{
using namespace generic;

namespace
{
enum BumpAxis : size_t
{
    // pixel shader
    AxisCubemap, AxisLightWarp, AxisSelfIllum, AxisSelfIllumFresnel, AxisNormalMapAlphaEnvmapMask,
    AxisDetail, AxisFlashlight,
    // vertex shader
    AxisSkinning
};

const ComboAxis kBumpAxes[] = {
    { "CUBEMAP", 1, 2 },
    { "LIGHTWARPTEXTURE", 1, 2 },
    { "SELFILLUM", 1, 2 },
    { "SELFILLUMFRESNEL", 1, 2 },
    { "NORMALMAPALPHAENVMAPMASK", 1, 2 },
    { "DETAILTEXTURE", 1, 2 },
    { "FLASHLIGHT", 1, 3 },
    { "SKINNING", 1, 1 },
};

constexpr int MaxBumpDetailMode = 6;   // the stock static combo is 0..6

// The SKIP rules of vertexlit_and_unlit_generic_bump_ps2x.fxc.
bool IsValidBumpCombo(const ComboPacker& c)
{
    const bool selfIllum = c.Get(AxisSelfIllum) != 0;
    const bool fresnel = c.Get(AxisSelfIllumFresnel) != 0;
    if (fresnel && (!selfIllum || c.Get(AxisLightWarp) || c.Get(AxisDetail) || c.Get(AxisNormalMapAlphaEnvmapMask)))
        return false;
    if (c.Get(AxisNormalMapAlphaEnvmapMask) && !c.Get(AxisCubemap))
        return false;
    if (c.Get(AxisFlashlight) && (c.Get(AxisCubemap) || selfIllum || c.Get(AxisLightWarp)))
        return false;
    return true;
}

bool HasBumpMap(const MaterialParams& p, const ShaderConfig& config) { return config.bumpMapping && p[BumpMap].texture != 0; }
}   // namespace

const ProgramInfo GenericBumpProgram{ Program::GenericBump, "hlsl/g64_generic_bump.hlsl", kBumpAxes, IsValidBumpCombo };

// vertexlitgeneric_dx9_helper.cpp: a normal map, or a light warp (which brings a flat normal map with it).
bool WantsGenericBump(const MaterialParams& p, const ShaderConfig& config)
{
    return HasBumpMap(p, config) || (config.bumpMapping && p[DiffuseWarp].texture != 0);
}

bool PrepareGenericBump(const MaterialParams& p, const ShaderConfig& config, bool flashlight, PreparedMaterial& out)
{
    // Not ported.
    if (UsesUnportedStockFeature(p) || p[SeamlessBase].v[0] != 0 || p[SeamlessDetail].v[0] != 0 || p[DistanceAlpha].v[0] != 0 ||
        p[DepthBlend].v[0] != 0 || p[SelfIllumEnvmapMaskAlpha].v[0] != 0 || p[EnvmapSphere].v[0] != 0 ||
        p[EmissiveBlendEnabled].v[0] != 0 || p[CloakPassEnabled].v[0] != 0 || p[SheenPassEnabled].v[0] != 0)
        return false;

    const bool hasBump = HasBumpMap(p, config);
    const bool hasDetail = p[Detail].texture != 0;
    const int detailMode = hasDetail ? int(p[DetailBlendMode].v[0]) : 0;
    if (detailMode < 0 || detailMode > MaxBumpDetailMode)
        return false;

    // $albedo replaces $basetexture when there is a normal map (InitParamsVertexLitGeneric_DX9).
    const ParamValue& base = (hasBump && p[Albedo].texture != 0 && p[BaseTexture].texture != 0) ? p[Albedo] : p[BaseTexture];
    const bool hasBase = base.texture != 0;

    // The normal map's alpha is the envmap mask; every other mask is dropped, and an envmap whose mask
    // cannot be honoured is dropped with it.
    const bool normalAlphaMask = p[NormalMapAlphaEnvmapMask].v[0] != 0;
    bool hasEnvmap = p[Envmap].texture != 0 && !flashlight;
    if (hasBump && !normalAlphaMask && (p[BaseAlphaEnvmapMask].v[0] != 0 || p[EnvmapMask].texture != 0))
        hasEnvmap = false;

    // InitVertexLitGeneric_DX9: the alpha channel keeps its uses only when the base texture has one.
    bool selfIllum = p[SelfIllum].v[0] != 0 && !flashlight;
    const bool hasSelfIllumMask = selfIllum && p[SelfIllumMask].texture != 0;
    bool fresnelRequested = selfIllum && p[SelfIllumFresnel].v[0] != 0;
    if (!hasBase)
        selfIllum = false;
    else if (!base.textureTranslucent && !fresnelRequested && !hasSelfIllumMask)
        selfIllum = false;
    const bool selfIllumFresnel = !hasDetail && selfIllum && p[SelfIllumFresnel].v[0] != 0;
    const bool normalAlphaEnvmapMask = normalAlphaMask && hasEnvmap && !selfIllumFresnel;
    const bool lightWarp = p[DiffuseWarp].texture != 0 && !selfIllumFresnel && !flashlight;
    const bool baseAlphaEnvmapMask = p[BaseAlphaEnvmapMask].v[0] != 0 && !normalAlphaMask && hasBase && base.textureTranslucent;
    const bool materialAlphaTest = p[AlphaTest].v[0] != 0 && !selfIllum && !baseAlphaEnvmapMask;
    // A flashlight pass does not test alpha: it draws where the first pass drew, at equal depth.
    const bool alphaTest = materialAlphaTest && !flashlight;
    const bool blendTint = p[BlendTintByBaseAlpha].v[0] != 0 && !selfIllum;

    const BlendMode blend = flashlight ? EvaluateFlashlightBlend(p, hasBase) : EvaluateGenericBlend(p, hasBase, blendTint, alphaTest, detailMode);
    const bool fullyOpaque = !flashlight && blend != BlendMode::Alpha && blend != BlendMode::AlphaAdd && !alphaTest;

    out = PreparedMaterial{};
    out.passCount = 1;
    out.fullyOpaque = fullyOpaque;
    out.translucent = p[Translucent].v[0] != 0 || blend != BlendMode::None;
    PreparedPass& pass = out.passes[0];
    pass.program = Program::GenericBump;
    pass.vertexAttributes = VertexPosition | VertexNormal | VertexTexCoord0 | VertexTangentS | VertexTangentT;

    ComboPacker combo(kBumpAxes);
    combo.Set(AxisCubemap, hasEnvmap);
    combo.Set(AxisLightWarp, lightWarp);
    combo.Set(AxisSelfIllum, selfIllum);
    combo.Set(AxisSelfIllumFresnel, selfIllumFresnel);
    combo.Set(AxisNormalMapAlphaEnvmapMask, normalAlphaEnvmapMask);
    combo.Set(AxisDetail, hasDetail);
    combo.Set(AxisFlashlight, flashlight);
    pass.combo = combo.Key();

    FillGenericPassState(p, blend, fullyOpaque, pass);
    if (flashlight)
        MakeFlashlightPass(materialAlphaTest, pass);

    GenericBumpMaterial& m = InitConstants<GenericBumpMaterial>(pass);
    FillMaterialCommon(p, 1.0f, alphaTest, m.common, pass);   // VertexLitGeneric has no $hdrcolorscale
    const float saturation = p[EnvmapSaturation].v[0];
    m.envmapTintTintReplace = { 1.0f, 1.0f, 1.0f, p[TintReplacesBaseColor].v[0] };
    if (hasEnvmap)
    {
        m.envmapTintTintReplace.x = ModulationToLinear(p[EnvmapTint].v[0]);
        m.envmapTintTintReplace.y = ModulationToLinear(p[EnvmapTint].v[1]);
        m.envmapTintTintReplace.z = ModulationToLinear(p[EnvmapTint].v[2]);
    }
    m.envmapContrast = { p[EnvmapContrast].v[0], float(detailMode), blendTint ? 1.0f : 0.0f, 0.0f };
    m.common.alphaParams.z = p[HalfLambert].v[0] != 0 ? 1.0f : 0.0f;
    m.envmapSaturation = { saturation, saturation, saturation, 0.0f };
    m.selfIllumTintDetailBlend = { p[SelfIllumTint].v[0], p[SelfIllumTint].v[1], p[SelfIllumTint].v[2], p[DetailBlendFactor].v[0] };

    // The fresnel term is scale * f^exponent + bias, brightness in w (vertexlitgeneric_dx9_helper.cpp).
    const float fresnelMin = p[SelfIllumFresnelMinMaxExp].v[0], fresnelMax = p[SelfIllumFresnelMinMaxExp].v[1];
    const float bias = fresnelMax != 0.0f ? fresnelMin / fresnelMax : 0.0f;
    m.selfIllumFresnel = { 1.0f - bias, bias, p[SelfIllumFresnelMinMaxExp].v[2], fresnelMax };

    float rows[2][4];
    CopyTransform(rows, p[BaseTextureTransform]);
    std::memcpy(m.baseTransform, rows, sizeof(rows));
    const ParamValue& detailSource = p[DetailTextureTransform].defined ? p[DetailTextureTransform] : p[BaseTextureTransform];
    const float detailScale = p[DetailScale].v[0];
    CopyTransform(rows, detailSource, detailScale, detailScale);
    std::memcpy(m.detailTransform, rows, sizeof(rows));   // the stock bump shader has no detail tint

    if (hasBase)
        AddTexture(pass, G64_BUMP_TEXTURE_BASE, base, uint32_t(p[Frame].v[0]), true);
    else
        AddStandardTexture(pass, G64_BUMP_TEXTURE_BASE, StandardTexture::White, true);
    if (hasEnvmap)
        AddTexture(pass, G64_BUMP_TEXTURE_ENVMAP, p[Envmap], uint32_t(p[EnvmapFrame].v[0]), !config.hdrEnabled, true);
    if (hasDetail)
        AddTexture(pass, G64_BUMP_TEXTURE_DETAIL, p[Detail], uint32_t(p[DetailFrame].v[0]), detailMode != 0);
    if (hasBump)
        AddTexture(pass, G64_BUMP_TEXTURE_BUMPMAP, p[BumpMap], uint32_t(p[BumpFrame].v[0]), false);
    else
        AddStandardTexture(pass, G64_BUMP_TEXTURE_BUMPMAP, StandardTexture::FlatNormal, false);
    if (lightWarp)
        AddTexture(pass, G64_BUMP_TEXTURE_LIGHTWARP, p[DiffuseWarp], 0, false);
    return true;
}

DrawPlan PlanGenericBumpDraw(const PreparedPass& pass, const DrawVariant& draw)
{
    DrawPlan plan{ pass.combo, pass.vertexAttributes };
    if (draw.skinned)
    {
        ComboPacker combo(kBumpAxes, pass.combo);
        combo.Set(AxisSkinning, 1);
        plan.combo = combo.Key();
        plan.vertexAttributes |= VertexBones;
    }
    return plan;
}
}   // namespace g64
