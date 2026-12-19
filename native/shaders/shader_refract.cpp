// Refract: the C++ half of refract.cpp and refract_dx9_helper.cpp (the Source SDK's stdshaders) on the Direct3D 12
// types. Not ported (the stock shader draws these): $alphatest, a masked pass with blur (the stock pixel shader skips
// that combo) and compressed normal maps (the renderer decodes them to RGB).
//
// The stock parameter table gives several textures a default (the secondary normal map, the environment map, the
// refraction tint texture); g64render has to supply them for a material that does not set them, as the stock
// engine does: docs/g64shaders.md lists them.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_support.h"

namespace g64
{
namespace
{
enum RefractParam : size_t
{
    RefractAmount, RefractTint, NormalMap, NormalMap2, BumpFrame, BumpFrame2, BumpTransform, BumpTransform2, BlurAmount, FadeOutOnSilhouette,
    Envmap, EnvmapFrame, EnvmapTint, EnvmapContrast, EnvmapSaturation, RefractTintTexture, RefractTintTextureFrame, NoWriteZ, Masked,
    VertexColorModulate, ForceAlphaWrite, BaseTexture, Frame, Alpha,
    LocalRefract,   // GMod's local refraction, not ported: a material that sets it is not prepared
    // material flags
    AlphaTest, VertexAlphaFlag, Additive, NoCull, IgnoreZ, Model,
    RefractParamCount
};

const ParamDesc kParams[] = {
    { "refractamount", ParamType::Float, { 2, 0, 0, 0 } },
    { "refracttint", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "normalmap", ParamType::Texture, {} },
    { "normalmap2", ParamType::Texture, {} },
    { "bumpframe", ParamType::Int, {} },
    { "bumpframe2", ParamType::Int, {} },
    { "bumptransform", ParamType::Transform, {} },
    { "bumptransform2", ParamType::Transform, {} },
    { "bluramount", ParamType::Int, { 1, 0, 0, 0 } },
    { "fadeoutonsilhouette", ParamType::Bool, { 1, 0, 0, 0 } },
    { "envmap", ParamType::Texture, {} },
    { "envmapframe", ParamType::Int, {} },
    { "envmaptint", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "envmapcontrast", ParamType::Float, {} },
    { "envmapsaturation", ParamType::Float, { 1, 0, 0, 0 } },
    { "refracttinttexture", ParamType::Texture, {} },
    { "refracttinttextureframe", ParamType::Int, {} },
    { "nowritez", ParamType::Bool, {} },
    { "masked", ParamType::Bool, {} },
    { "vertexcolormodulate", ParamType::Bool, {} },
    { "forcealphawrite", ParamType::Bool, {} },
    { "basetexture", ParamType::Texture, {} },
    { "frame", ParamType::Int, {} },
    { "alpha", ParamType::Float, { 1, 0, 0, 0 } },
    { "localrefract", ParamType::Bool, {} },
    { "alphatest", ParamType::Bool, {} },
    { "vertexalpha", ParamType::Bool, {} },
    { "additive", ParamType::Bool, {} },
    { "nocull", ParamType::Bool, {} },
    { "ignorez", ParamType::Bool, {} },
    { "model", ParamType::Bool, {} },
};
static_assert(std::size(kParams) == RefractParamCount);

enum RefractAxis : size_t
{
    // pixel shader
    AxisBlur, AxisFadeOutOnSilhouette, AxisCubemap, AxisRefractTintTexture, AxisMasked, AxisSecondaryNormal,
    // vertex and pixel shader
    AxisColorModulate,
    // vertex shader
    AxisModel, AxisSkinning
};

const ComboAxis kAxes[] = {
    { "BLUR", 1, 2 },
    { "FADEOUTONSILHOUETTE", 1, 2 },
    { "CUBEMAP", 1, 2 },
    { "REFRACTTINTTEXTURE", 1, 2 },
    { "MASKED", 1, 2 },
    { "SECONDARY_NORMAL", 1, 2 },
    { "COLORMODULATE", 1, 3 },
    { "MODEL", 1, 1 },
    { "SKINNING", 1, 1 },
};

// The stock SKIP rule, and bones only skin a model.
bool IsValidCombo(const ComboPacker& c)
{
    if (c.Get(AxisMasked) != 0 && c.Get(AxisBlur) != 0)
        return false;
    return c.Get(AxisSkinning) == 0 || c.Get(AxisModel) != 0;
}

constexpr int MaxBlur = 1;

class RefractShader final : public IShader
{
public:
    std::string_view Name() const override { return "Refract"; }
    std::span<const ParamDesc> Params() const override { return kParams; }

    bool Prepare(const MaterialParams& p, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        const bool masked = p[Masked].v[0] != 0;
        const int blur = std::clamp(int(p[BlurAmount].v[0]), 0, MaxBlur);
        if (!config.srgbWrite || p[NormalMap].texture == 0 || p[AlphaTest].v[0] != 0 || (masked && blur != 0) || p[LocalRefract].v[0] != 0)
            return false;

        const bool envmap = p[Envmap].texture != 0;
        const bool secondaryNormal = p[NormalMap2].texture != 0;
        const bool tintTexture = p[RefractTintTexture].texture != 0;
        const bool colorModulate = p[VertexColorModulate].v[0] != 0;
        const bool model = p[Model].v[0] != 0;
        const bool writeZ = p[NoWriteZ].v[0] == 0;
        const bool additive = p[Additive].v[0] != 0;

        // refract_dx9_helper.cpp: the blend type of the base texture decides whether the destination alpha is free; the
        // normal map's alpha (the translucency when there is no environment map) blends the pass.
        const bool alphaModulated = p[Alpha].v[0] != 1.0f || p[VertexAlphaFlag].v[0] != 0;
        const bool baseTranslucent = alphaModulated || (p[BaseTexture].texture != 0 && p[BaseTexture].textureTranslucent);
        const bool normalTranslucent = p[NormalMap].textureTranslucent;
        const bool fullyOpaque = !baseTranslucent && !masked && !normalTranslucent;

        ComboPacker combo(kAxes);
        combo.Set(AxisBlur, blur);
        combo.Set(AxisFadeOutOnSilhouette, p[FadeOutOnSilhouette].v[0] != 0);
        combo.Set(AxisCubemap, envmap);
        combo.Set(AxisRefractTintTexture, tintTexture);
        combo.Set(AxisMasked, masked);
        combo.Set(AxisSecondaryNormal, secondaryNormal);
        combo.Set(AxisColorModulate, colorModulate);
        combo.Set(AxisModel, model);

        out = PreparedMaterial{};
        out.passCount = 1;
        out.translucent = true;      // InitParamsRefract_DX9 sets MATERIAL_VAR_TRANSLUCENT
        out.fullyOpaque = fullyOpaque && writeZ;
        PreparedPass& pass = out.passes[0];
        pass.program = Program::Refract;
        pass.combo = combo.Key();
        pass.vertexAttributes = VertexPosition | VertexNormal | VertexTexCoord0 | VertexTangentS | VertexTangentT | (colorModulate ? VertexColor : 0);

        PassState& state = pass.state;
        if (masked)
            state.blend = BlendMode::InverseAlpha;
        else if (!envmap)
            state.blend = EvaluateBlend(normalTranslucent || alphaModulated, additive);
        state.cullBackFaces = p[NoCull].v[0] == 0;
        state.depthTest = p[IgnoreZ].v[0] == 0;
        state.depthWrite = writeZ && p[IgnoreZ].v[0] == 0;
        state.alphaWrite = fullyOpaque || p[ForceAlphaWrite].v[0] != 0;
        state.fog = additive ? FogMode::Black : FogMode::FogColor;

        RefractMaterial& m = InitConstants<RefractMaterial>(pass);
        for (int c = 0; c < 3; c++)
        {
            (&m.refractTint.x)[c] = GammaToLinear(p[RefractTint].v[c]);
            (&m.envmapTint.x)[c] = GammaToLinear(p[EnvmapTint].v[c]);
        }
        m.controls = { p[EnvmapContrast].v[0], p[EnvmapSaturation].v[0], p[RefractAmount].v[0], 0.0f };
        float rows[2][4];
        CopyTransform(rows, p[BumpTransform]);
        std::memcpy(m.bumpTransform, rows, sizeof(rows));
        CopyTransform(rows, p[BumpTransform2]);
        std::memcpy(m.bumpTransform2, rows, sizeof(rows));

        if (p[BaseTexture].texture != 0)
            AddTexture(pass, G64_REFRACT_TEXTURE_SOURCE, p[BaseTexture], uint32_t(p[Frame].v[0]), true);
        else
            AddStandardTexture(pass, G64_REFRACT_TEXTURE_SOURCE, StandardTexture::FrameBuffer, true);
        AddTexture(pass, G64_REFRACT_TEXTURE_NORMALMAP, p[NormalMap], uint32_t(p[BumpFrame].v[0]), false);
        if (secondaryNormal)
            AddTexture(pass, G64_REFRACT_TEXTURE_NORMALMAP2, p[NormalMap2], uint32_t(p[BumpFrame2].v[0]), false);
        if (envmap)
            AddTexture(pass, G64_REFRACT_TEXTURE_ENVMAP, p[Envmap], uint32_t(p[EnvmapFrame].v[0]), true, true);
        if (tintTexture)
            AddTexture(pass, G64_REFRACT_TEXTURE_TINT, p[RefractTintTexture], uint32_t(p[RefractTintTextureFrame].v[0]), true);
        return true;
    }

    DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant& draw) const override
    {
        DrawPlan plan{ pass.combo, pass.vertexAttributes };
        ComboPacker combo(kAxes, pass.combo);
        if (draw.skinned && combo.Get(AxisModel) != 0)
        {
            combo.Set(AxisSkinning, 1);
            plan.combo = combo.Key();
            plan.vertexAttributes |= VertexBones;
        }
        return plan;
    }
};

const RefractShader kRefract;
}   // namespace

const ProgramInfo RefractProgram{ Program::Refract, "hlsl/g64_refract.hlsl", kAxes, IsValidCombo };
const IShader& RefractShaderInstance() { return kRefract; }
}   // namespace g64
