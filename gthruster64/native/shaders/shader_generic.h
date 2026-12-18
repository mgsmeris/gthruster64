// The material parameters and the pieces that the plain, the normal-mapped and the phong
// programs of VertexLitGeneric / UnlitGeneric share.
#pragma once
#include "shader_support.h"

namespace g64
{
namespace generic
{
enum GenericParam : size_t
{
    Color, Alpha, BaseTexture, Frame, BaseTextureTransform, Detail, DetailFrame, DetailScale, DetailBlendMode,
    DetailBlendFactor, DetailTint, DetailTextureTransform, Envmap, EnvmapFrame, EnvmapMask, EnvmapMaskFrame, EnvmapTint,
    EnvmapContrast, EnvmapSaturation, SelfIllumTint, SelfIllumMask, BlendTintByBaseAlpha, TintReplacesBaseColor,
    AlphaTestReference, HdrColorScale, SeparateDetailUvs, GammaColorRead,
    // material flags
    Translucent, AlphaTest, Additive, NoCull, IgnoreZ, VertexColorFlag, VertexAlphaFlag, SelfIllum, BaseAlphaEnvmapMask, HalfLambert,
    // parameters of features that are not ported: a material that sets one is not prepared
    BumpMap, Phong, DiffuseWarp, SeamlessBase, SeamlessDetail, DistanceAlpha, DepthBlend, SelfIllumEnvmapMaskAlpha,
    SelfIllumFresnel, RimLight, NormalMapAlphaEnvmapMask, EnvmapSphere, EmissiveBlendEnabled, CloakPassEnabled, SheenPassEnabled,
    BumpFrame, Albedo, SelfIllumFresnelMinMaxExp,
    // the phong shader's parameters
    PhongExponent, PhongTint, PhongAlbedoTint, PhongWarpTexture, PhongBoost, PhongExponentTexture,
    PhongFresnelRanges, BaseMapAlphaPhongMask, InvertPhongMask, RimLightExponent, RimLightBoost, RimMask, EnvmapFresnel,
    Wrinkle, Stretch, NormalWrinkle, NormalStretch,
    // parameters of GMod's stdshader_dx9.dll (and SDK ones) whose effect is not ported: a material that changes one is not prepared
    LinearWrite, VertexAlphaTest, AmbientOnly, TreeSway, EnvmapLightScale, NoTint, AllowDiffuseModulation, PhongDisableHalfLambert,
    PhongAlbedoBoost, EnvmapFresnelMinMaxExp, FleshInteriorEnabled,
    GenericParamCount
};
}   // namespace generic

std::span<const ParamDesc> GenericParamTable();

// CBaseVSShader::EvaluateBlendRequirements with the detail texture of modes 3, 8 and 9.
BlendMode EvaluateGenericBlend(const MaterialParams& p, bool hasBase, bool blendTint, bool alphaTest, int detailMode);

// The parameters of the stock VertexLitGeneric / UnlitGeneric that change the drawing in a way no program here ports.
bool UsesUnportedStockFeature(const MaterialParams& p);

// The alpha test reference and the colour modulation every program of the shader writes first. `colorScale` is
// $hdrcolorscale where the stock shader reads it (UnlitGeneric with HDR), else 1.
void FillMaterialCommon(const MaterialParams& p, float colorScale, bool alphaTest, MaterialCommon& common, PreparedPass& pass);

// CBaseShader::SetAdditiveBlendingShadowState for a flashlight pass: the light adds to the target, weighted by the
// alpha of the surface when the material or its base texture has one.
BlendMode EvaluateFlashlightBlend(const MaterialParams& p, bool hasBase);

// The state every flashlight pass shares: additive blend toward black fog, no depth or alpha writes, and at equal
// depth for an alpha-tested material (the pass does not test alpha, it redraws what the first pass kept).
void MakeFlashlightPass(bool alphaTested, PreparedPass& pass);

// Pass state shared by the lit programs: cull, depth, additive fog, blend.
void FillGenericPassState(const MaterialParams& p, BlendMode blend, bool fullyOpaque, PreparedPass& pass);

// The bump program (vertexlit_and_unlit_generic_bump): a normal map or a light warp on a vertex-lit material.
extern const ProgramInfo GenericBumpProgram;
bool WantsGenericBump(const MaterialParams& p, const ShaderConfig& config);
bool PrepareGenericBump(const MaterialParams& p, const ShaderConfig& config, bool flashlight, PreparedMaterial& out);
DrawPlan PlanGenericBumpDraw(const PreparedPass& pass, const DrawVariant& draw);

// The skin program (skin_ps20b): phong and rim light on a vertex-lit material.
extern const ProgramInfo GenericSkinProgram;
bool WantsGenericSkin(const MaterialParams& p, const ShaderConfig& config);
bool PrepareGenericSkin(const MaterialParams& p, const ShaderConfig& config, bool flashlight, PreparedMaterial& out);
DrawPlan PlanGenericSkinDraw(const PreparedPass& pass, const DrawVariant& draw);
}   // namespace g64
