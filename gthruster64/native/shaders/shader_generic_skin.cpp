// VertexLitGeneric with phong: the C++ half of skin_dx9_helper.cpp (the Source SDK's stdshaders) on the
// Direct3D 12 types, for the pass without the flashlight. The stock helper sends every material with
// $phong (and a normal map or a light warp) to the skin shader; so does this. Not ported (the stock
// shader draws these): morph targets.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_generic.h"

namespace g64
{
using namespace generic;

namespace
{
enum SkinAxis : size_t
{
    // pixel shader
    AxisCubemap, AxisSelfIllum, AxisSelfIllumFresnel, AxisLightWarp, AxisPhongWarp, AxisDetail, AxisRimLight,
    AxisFastPathNoBump, AxisExponentFactor, AxisFlashlight,
    // vertex and pixel shader
    AxisWrinkleMap,
    // vertex shader
    AxisSkinning
};

const ComboAxis kSkinAxes[] = {
    { "CUBEMAP", 1, 2 },
    { "SELFILLUM", 1, 2 },
    { "SELFILLUMFRESNEL", 1, 2 },
    { "LIGHTWARPTEXTURE", 1, 2 },
    { "PHONGWARPTEXTURE", 1, 2 },
    { "DETAILTEXTURE", 1, 2 },
    { "RIMLIGHT", 1, 2 },
    { "FASTPATH_NOBUMP", 1, 2 },
    { "PHONG_USE_EXPONENT_FACTOR", 1, 2 },
    { "FLASHLIGHT", 1, 3 },
    { "WRINKLEMAP", 1, 3 },
    { "SKINNING", 1, 1 },
};

constexpr int MaxSkinDetailMode = 6;
constexpr float DefaultRimExponent = 4.0f;

// The SKIP rules of skin_ps20b.fxc, and no combo for what the flashlight pass leaves out.
bool IsValidSkinCombo(const ComboPacker& c)
{
    const bool selfIllum = c.Get(AxisSelfIllum) != 0;
    if (c.Get(AxisSelfIllumFresnel) && !selfIllum)
        return false;
    if (c.Get(AxisFastPathNoBump) && (c.Get(AxisRimLight) || c.Get(AxisDetail) || c.Get(AxisPhongWarp) || selfIllum))
        return false;
    if (c.Get(AxisFlashlight) && (selfIllum || c.Get(AxisCubemap) || c.Get(AxisRimLight) || c.Get(AxisLightWarp)))
        return false;
    return true;
}
}   // namespace

const ProgramInfo GenericSkinProgram{ Program::GenericSkin, "hlsl/g64_skin.hlsl", kSkinAxes, IsValidSkinCombo };

// WantsSkinShader of vertexlitgeneric_dx9_helper.cpp, when the renderer allows the shader.
bool WantsGenericSkin(const MaterialParams& p, const ShaderConfig& config)
{
    if (!config.bumpMapping || !config.phong || p[Phong].v[0] == 0)
        return false;
    if (p[DiffuseWarp].texture != 0)
        return true;
    return p[BaseMapAlphaPhongMask].v[0] == 1.0f || p[BumpMap].texture != 0;
}

bool PrepareGenericSkin(const MaterialParams& p, const ShaderConfig& config, bool flashlight, PreparedMaterial& out)
{
    if (p[EmissiveBlendEnabled].v[0] != 0 || p[CloakPassEnabled].v[0] != 0 || p[SheenPassEnabled].v[0] != 0)
        return false;

    const bool hasBump = p[BumpMap].texture != 0;
    const bool hasDetail = p[Detail].texture != 0;
    const int detailMode = hasDetail ? int(p[DetailBlendMode].v[0]) : 0;
    if (detailMode < 0 || detailMode > MaxSkinDetailMode)
        return false;

    // $albedo replaces $basetexture when there is a normal map (InitParamsSkin_DX9).
    const ParamValue& base = (hasBump && p[Albedo].texture != 0 && p[BaseTexture].texture != 0) ? p[Albedo] : p[BaseTexture];
    const bool hasBase = base.texture != 0;

    // A wrinkle map needs a compressed and a stretched texture; a bumped one blends the base texture with itself when
    // only the normal map wrinkles, and the normal map with itself when only the base texture does.
    const bool baseWrinkle = hasBase && p[Wrinkle].texture != 0 && p[Stretch].texture != 0;
    const bool bumpWrinkle = hasBump && p[NormalWrinkle].texture != 0 && p[NormalStretch].texture != 0;
    const bool wrinkleMap = baseWrinkle || bumpWrinkle;

    // InitSkin_DX9: the alpha channel keeps its self-illumination uses only through a fresnel or a mask.
    bool selfIllum = p[SelfIllum].v[0] != 0;
    const bool hasSelfIllumMask = selfIllum && p[SelfIllumMask].texture != 0;
    const bool selfIllumFresnel = selfIllum && p[SelfIllumFresnel].v[0] != 0;
    if (!(hasBase && base.textureTranslucent) && !selfIllumFresnel && !hasSelfIllumMask)
        selfIllum = false;
    const bool fresnel = selfIllum && selfIllumFresnel;

    const bool hasEnvmap = p[Envmap].texture != 0;
    const bool hasExponentTexture = p[PhongExponentTexture].texture != 0;
    const bool hasPhongWarp = p[PhongWarpTexture].texture != 0;
    const bool phongTintMap = hasExponentTexture && p[PhongAlbedoTint].v[0] != 0;
    const bool rimLight = config.rimLight && p[RimLight].v[0] != 0;
    const bool rimMaskMap = hasExponentTexture && rimLight && p[RimMask].v[0] != 0;
    const bool blendTint = p[BlendTintByBaseAlpha].v[0] != 0 && !selfIllum;
    const bool alphaTest = p[AlphaTest].v[0] != 0;
    const bool baseAlphaPhongMask = p[BaseMapAlphaPhongMask].v[0] != 0;
    const float exponentFactor = p[PhongExponentFactor].v[0];

    // The shader's fast path: no normal map and none of what needs the exponent map.
    const bool fastPath = !hasBump && !hasExponentTexture && !phongTintMap && !hasPhongWarp && !rimLight && !hasDetail &&
                          (baseAlphaPhongMask || !(hasBase && base.textureTranslucent)) && !selfIllum && !blendTint;

    // A flashlight pass lights with the flashlight alone, adds to the target and does not test alpha: it draws where the first
    // pass drew, at equal depth. The fast path and the blend tint come from the material, as they do in the stock helper.
    const bool lit = !flashlight;
    const bool shaderAlphaTest = alphaTest && lit;
    const BlendMode blend = flashlight ? EvaluateFlashlightBlend(p, hasBase) : EvaluateGenericBlend(p, hasBase, blendTint, alphaTest, 0);
    const bool fullyOpaque = lit && blend != BlendMode::Alpha && blend != BlendMode::AlphaAdd && !alphaTest;

    out = PreparedMaterial{};
    out.passCount = 1;
    out.fullyOpaque = fullyOpaque;
    out.translucent = p[Translucent].v[0] != 0 || blend != BlendMode::None;
    PreparedPass& pass = out.passes[0];
    pass.program = Program::GenericSkin;
    pass.vertexAttributes = VertexPosition | VertexNormal | VertexTexCoord0 | VertexTangentS | VertexTangentT | (wrinkleMap ? VertexWrinkle : 0);

    ComboPacker combo(kSkinAxes);
    combo.Set(AxisCubemap, hasEnvmap && lit);
    combo.Set(AxisSelfIllum, selfIllum && lit);
    combo.Set(AxisSelfIllumFresnel, fresnel && lit);
    combo.Set(AxisLightWarp, p[DiffuseWarp].texture != 0 && lit);
    combo.Set(AxisPhongWarp, hasPhongWarp);
    combo.Set(AxisDetail, hasDetail);
    combo.Set(AxisRimLight, rimLight && lit);
    combo.Set(AxisFastPathNoBump, fastPath);
    combo.Set(AxisExponentFactor, exponentFactor != 0.0f);
    combo.Set(AxisFlashlight, flashlight);
    combo.Set(AxisWrinkleMap, wrinkleMap);
    pass.combo = combo.Key();

    FillGenericPassState(p, blend, fullyOpaque, pass);
    if (flashlight)
        MakeFlashlightPass(alphaTest, pass);

    // The skin shader modulates with the plain colour: $hdrcolorscale does not apply.
    ShaderConfig unscaled = config;
    unscaled.hdrEnabled = false;
    GenericSkinMaterial& m = InitConstants<GenericSkinMaterial>(pass);
    FillMaterialCommon(p, unscaled, shaderAlphaTest, m.common, pass);
    m.selfIllumTintDetailBlend = { p[SelfIllumTint].v[0], p[SelfIllumTint].v[1], p[SelfIllumTint].v[2], p[DetailBlendFactor].v[0] };

    // The envmap tint reaches this shader as the material wrote it, not converted to linear.
    m.envmapTintMaskControl = { 1.0f, 1.0f, 1.0f, p[NormalMapAlphaEnvmapMask].v[0] != 0 ? 1.0f : 0.0f };
    if (hasEnvmap && p[EnvmapTint].defined)
    {
        m.envmapTintMaskControl.x = p[EnvmapTint].v[0];
        m.envmapTintMaskControl.y = p[EnvmapTint].v[1];
        m.envmapTintMaskControl.z = p[EnvmapTint].v[2];
    }
    m.envmapFresnelSelfIllumMask = { hasEnvmap && p[EnvmapFresnel].defined ? p[EnvmapFresnel].v[0] : 0.0f, 0.0f, 0.0f,
                                     selfIllum && hasSelfIllumMask ? 1.0f : 0.0f };

    // The fresnel term is scale * f^exponent + bias, brightness in w.
    const float fresnelMin = p[SelfIllumFresnelMinMaxExp].defined ? p[SelfIllumFresnelMinMaxExp].v[0] : 0.0f;
    const float fresnelMax = p[SelfIllumFresnelMinMaxExp].defined ? p[SelfIllumFresnelMinMaxExp].v[1] : 1.0f;
    const float fresnelExponent = p[SelfIllumFresnelMinMaxExp].defined ? p[SelfIllumFresnelMinMaxExp].v[2] : 1.0f;
    const float bias = fresnelMax != 0.0f ? fresnelMin / fresnelMax : 0.0f;
    m.selfIllumFresnel = { 1.0f - bias, bias, fresnelExponent, fresnelMax };

    // A phong exponent factor multiplies the exponent map; otherwise the material's exponent wins when it
    // is positive, and the map's channel is the exponent when it is not.
    float exponent = -1.0f;
    if (exponentFactor != 0.0f)
        exponent = exponentFactor;
    else if (p[PhongExponent].defined && p[PhongExponent].v[0] > 0.0f)
        exponent = p[PhongExponent].v[0];
    m.specularExponent = { exponent, float(detailMode), 0.0f, 0.0f };

    // Fresnel ranges are stored as ((mid - min) * 2, mid, (max - mid) * 2) to save math.
    float ranges[3] = { 1.0f, 0.5f, 1.0f };
    if (p[PhongFresnelRanges].defined)
    {
        const float* v = p[PhongFresnelRanges].v;
        ranges[0] = (v[1] - v[0]) * 2.0f;
        ranges[1] = v[1];
        ranges[2] = (v[2] - v[1]) * 2.0f;
    }
    m.fresnelRangesSpecularBoost = { ranges[0], ranges[1], ranges[2], p[PhongBoost].defined ? p[PhongBoost].v[0] : 1.0f };

    float tint[3] = { 1.0f, 1.0f, 1.0f };
    if (p[PhongTint].defined)
        std::memcpy(tint, p[PhongTint].v, sizeof(tint));
    if (tint[0] == 0.0f && tint[1] == 0.0f && tint[2] == 0.0f)
    {
        // No constant tint: tint with the albedo through the exponent map's channel when there is one.
        tint[0] = phongTintMap ? -1.0f : 1.0f;
        tint[1] = tint[2] = 1.0f;
    }
    float rimExponent = DefaultRimExponent;
    if (rimLight && p[RimLightExponent].defined)
        rimExponent = std::max(p[RimLightExponent].v[0], 1.0f);
    m.specularTintRimExponent = { tint[0], tint[1], tint[2], rimExponent };
    m.rimControl = { rimMaskMap ? p[RimMask].v[0] : 0.0f, rimLight && p[RimLightBoost].defined ? p[RimLightBoost].v[0] : 1.0f, 0.0f, 0.0f };
    m.shaderControls = { baseAlphaPhongMask ? 1.0f : 0.0f, blendTint ? 1.0f : 0.0f, p[TintReplacesBaseColor].v[0], p[InvertPhongMask].v[0] != 0 ? 1.0f : 0.0f };

    float rows[2][4];
    CopyTransform(rows, p[BaseTextureTransform]);
    std::memcpy(m.baseTransform, rows, sizeof(rows));
    const ParamValue& detailSource = p[DetailTextureTransform].defined ? p[DetailTextureTransform] : p[BaseTextureTransform];
    const float detailScale = p[DetailScale].v[0];
    CopyTransform(rows, detailSource, detailScale, detailScale);
    std::memcpy(m.detailTransform, rows, sizeof(rows));

    if (hasBase)
        AddTexture(pass, G64_SKIN_TEXTURE_BASE, base, uint32_t(p[Frame].v[0]), true);
    else
        AddStandardTexture(pass, G64_SKIN_TEXTURE_BASE, StandardTexture::White, true);
    if (wrinkleMap)
    {
        const uint32_t baseFrame = uint32_t(p[Frame].v[0]);
        const uint32_t bumpFrame = uint32_t(p[BumpFrame].v[0]);
        const ParamValue& compressed = baseWrinkle ? p[Wrinkle] : base;
        const ParamValue& stretched = baseWrinkle ? p[Stretch] : base;
        AddTexture(pass, G64_SKIN_TEXTURE_WRINKLE, compressed, baseFrame, true);
        AddTexture(pass, G64_SKIN_TEXTURE_STRETCH, stretched, baseFrame, true);
        if (bumpWrinkle)
        {
            AddTexture(pass, G64_SKIN_TEXTURE_NORMALWRINKLE, p[NormalWrinkle], bumpFrame, false);
            AddTexture(pass, G64_SKIN_TEXTURE_NORMALSTRETCH, p[NormalStretch], bumpFrame, false);
        }
        else if (hasBump)
        {
            AddTexture(pass, G64_SKIN_TEXTURE_NORMALWRINKLE, p[BumpMap], bumpFrame, false);
            AddTexture(pass, G64_SKIN_TEXTURE_NORMALSTRETCH, p[BumpMap], bumpFrame, false);
        }
        else
        {
            AddStandardTexture(pass, G64_SKIN_TEXTURE_NORMALWRINKLE, StandardTexture::FlatNormal, false);
            AddStandardTexture(pass, G64_SKIN_TEXTURE_NORMALSTRETCH, StandardTexture::FlatNormal, false);
        }
    }
    if (hasPhongWarp)
        AddTexture(pass, G64_SKIN_TEXTURE_SPECWARP, p[PhongWarpTexture], 0, false);
    if (p[DiffuseWarp].texture != 0 && lit)
        AddTexture(pass, G64_SKIN_TEXTURE_DIFFUSEWARP, p[DiffuseWarp], 0, false);
    if (hasBump)
        AddTexture(pass, G64_SKIN_TEXTURE_BUMPMAP, p[BumpMap], uint32_t(p[BumpFrame].v[0]), false);
    else
        AddStandardTexture(pass, G64_SKIN_TEXTURE_BUMPMAP, StandardTexture::FlatNormal, false);
    if (!fastPath)
    {
        if (hasExponentTexture)
            AddTexture(pass, G64_SKIN_TEXTURE_SPECEXPONENT, p[PhongExponentTexture], 0, false);
        else
            AddStandardTexture(pass, G64_SKIN_TEXTURE_SPECEXPONENT, StandardTexture::White, false);
    }
    if (hasEnvmap && lit)
        AddTexture(pass, G64_SKIN_TEXTURE_ENVMAP, p[Envmap], uint32_t(p[EnvmapFrame].v[0]), !config.hdrEnabled, true);
    if (hasDetail)
        AddTexture(pass, G64_SKIN_TEXTURE_DETAIL, p[Detail], uint32_t(p[DetailFrame].v[0]), detailMode != 0);
    if (selfIllum && !fresnel && lit)
    {
        if (hasSelfIllumMask)
            AddTexture(pass, G64_SKIN_TEXTURE_SELFILLUMMASK, p[SelfIllumMask], 0, false);
        else
            AddStandardTexture(pass, G64_SKIN_TEXTURE_SELFILLUMMASK, StandardTexture::Black, false);
    }
    return true;
}

DrawPlan PlanGenericSkinDraw(const PreparedPass& pass, const DrawVariant& draw)
{
    DrawPlan plan{ pass.combo, pass.vertexAttributes };
    if (draw.skinned)
    {
        ComboPacker combo(kSkinAxes, pass.combo);
        combo.Set(AxisSkinning, 1);
        plan.combo = combo.Key();
        plan.vertexAttributes |= VertexBones;
    }
    return plan;
}
}   // namespace g64
