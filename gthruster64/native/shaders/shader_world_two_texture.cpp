// WorldTwoTextureBlend: the C++ half of worldtwotextureblend.cpp (the Source SDK's stdshaders) on the Direct3D 12
// types. Not ported (the stock shader draws these): seamless mapping, the flashlight pass, a material without a
// $detail texture (the stock shader falls back to a texture of its own) and the combos the stock pixel shader skips
// (a normal map without the detail alpha mask, a normal map with vertex colour).
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_support.h"

namespace g64
{
namespace
{
enum WorldTwoTextureParam : size_t
{
    BaseTexture, Frame, BaseTextureTransform, Albedo, SelfIllumTint, Detail, DetailFrame, DetailScale, DetailAlphaMaskBase,
    BumpMap, BumpFrame, NoDiffuseBumpLighting, Alpha, AlphaTestReference, SeamlessScale,
    // material flags
    Translucent, AlphaTest, Additive, NoCull, IgnoreZ, VertexColorFlag, VertexAlphaFlag, SelfIllum, BaseAlphaEnvmapMask,
    WorldTwoTextureParamCount
};

const ParamDesc kParams[] = {
    { "basetexture", ParamType::Texture, {} },
    { "frame", ParamType::Int, {} },
    { "basetexturetransform", ParamType::Transform, {} },
    { "albedo", ParamType::Texture, {} },
    { "selfillumtint", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "detail", ParamType::Texture, {} },
    { "detailframe", ParamType::Int, {} },
    { "detailscale", ParamType::Float, { 4, 0, 0, 0 } },
    { "detail_alpha_mask_base_texture", ParamType::Bool, {} },
    { "bumpmap", ParamType::Texture, {} },
    { "bumpframe", ParamType::Int, {} },
    { "nodiffusebumplighting", ParamType::Bool, {} },
    { "alpha", ParamType::Float, { 1, 0, 0, 0 } },
    { "alphatestreference", ParamType::Float, {} },
    { "seamless_scale", ParamType::Float, {} },
    { "translucent", ParamType::Bool, {} },
    { "alphatest", ParamType::Bool, {} },
    { "additive", ParamType::Bool, {} },
    { "nocull", ParamType::Bool, {} },
    { "ignorez", ParamType::Bool, {} },
    { "vertexcolor", ParamType::Bool, {} },
    { "vertexalpha", ParamType::Bool, {} },
    { "selfillum", ParamType::Bool, {} },
    { "basealphaenvmapmask", ParamType::Bool, {} },
};
static_assert(std::size(kParams) == WorldTwoTextureParamCount);

enum WorldTwoTextureAxis : size_t { AxisDetailAlphaMask, AxisBumpMap, AxisDiffuseBumpMap, AxisVertexColor, AxisSelfIllum };

const ComboAxis kAxes[] = {
    { "DETAIL_ALPHA_MASK_BASE_TEXTURE", 1, 2 },
    { "BUMPMAP", 1, 3 },
    { "DIFFUSEBUMPMAP", 1, 3 },
    { "VERTEXCOLOR", 1, 3 },
    { "SELFILLUM", 1, 2 },
};

// The stock SKIP rules, with the detail texture always present: a normal map needs the detail alpha mask and no vertex colour.
bool IsValidCombo(const ComboPacker& c)
{
    const bool bump = c.Get(AxisBumpMap) != 0;
    if (!bump)
        return c.Get(AxisDiffuseBumpMap) == 0;
    return c.Get(AxisDetailAlphaMask) != 0 && c.Get(AxisVertexColor) == 0;
}

constexpr float DefaultAlphaTestReference = 0.7f;

class WorldTwoTextureShader final : public IShader
{
public:
    std::string_view Name() const override { return "WorldTwoTextureBlend"; }
    std::span<const ParamDesc> Params() const override { return kParams; }

    bool Prepare(const MaterialParams& p, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        const bool bump = config.bumpMapping && p[BumpMap].texture != 0;
        const bool diffuseBump = bump && p[NoDiffuseBumpLighting].v[0] == 0;
        const bool base = p[BaseTexture].texture != 0;
        const bool detailAlphaMask = p[DetailAlphaMaskBase].v[0] != 0;
        const bool vertexColor = p[VertexColorFlag].v[0] != 0;
        if (!config.srgbWrite || p[Detail].texture == 0 || p[SeamlessScale].v[0] != 0 || (bump && (!detailAlphaMask || vertexColor)))
            return false;

        // The alpha channel only means something to self-illumination when the texture has one, and an alpha test is not
        // made on a channel that is used for something else.
        const bool translucentBase = base && p[BaseTexture].textureTranslucent;
        const bool selfIllum = p[SelfIllum].v[0] != 0 && translucentBase;
        const bool baseAlphaEnvmapMask = p[BaseAlphaEnvmapMask].v[0] != 0 && translucentBase;
        const bool alphaTest = p[AlphaTest].v[0] != 0 && !selfIllum && !baseAlphaEnvmapMask;

        const bool translucent = p[Alpha].v[0] != 1.0f || p[VertexAlphaFlag].v[0] != 0 || (translucentBase && !alphaTest);
        const BlendMode blend = EvaluateBlend(translucent, p[Additive].v[0] != 0);
        const bool fullyOpaque = blend != BlendMode::Alpha && blend != BlendMode::AlphaAdd && !alphaTest;

        ComboPacker combo(kAxes);
        combo.Set(AxisDetailAlphaMask, detailAlphaMask);
        combo.Set(AxisBumpMap, bump);
        combo.Set(AxisDiffuseBumpMap, diffuseBump);
        combo.Set(AxisVertexColor, vertexColor);
        combo.Set(AxisSelfIllum, selfIllum);

        out = PreparedMaterial{};
        out.passCount = 1;
        out.fullyOpaque = fullyOpaque;
        out.translucent = p[Translucent].v[0] != 0 || blend != BlendMode::None;
        PreparedPass& pass = out.passes[0];
        pass.program = Program::WorldTwoTexture;
        pass.combo = combo.Key();
        pass.vertexAttributes = VertexPosition | VertexTexCoord0 | VertexTexCoord1 | (vertexColor ? VertexColor : 0) | (diffuseBump ? VertexTexCoord2 : 0);

        PassState& state = pass.state;
        state.blend = blend;
        state.cullBackFaces = p[NoCull].v[0] == 0;
        state.depthTest = p[IgnoreZ].v[0] == 0;
        state.depthWrite = p[IgnoreZ].v[0] == 0 && p[Translucent].v[0] == 0 && p[Additive].v[0] == 0;
        state.alphaWrite = fullyOpaque;
        state.fog = p[Additive].v[0] != 0 ? FogMode::Black : FogMode::FogColor;

        WorldTwoTextureMaterial& m = InitConstants<WorldTwoTextureMaterial>(pass);
        m.common.tint = { 1.0f, 1.0f, 1.0f, p[Alpha].v[0] };
        const float reference = p[AlphaTestReference].v[0];
        pass.alphaTestReference = alphaTest ? (reference > 0.0f ? reference : DefaultAlphaTestReference) : 0.0f;
        m.common.alphaParams.x = pass.alphaTestReference;
        m.common.alphaParams.w = alphaTest ? 1.0f : 0.0f;
        for (int c = 0; c < 3; c++)
            (&m.selfIllumTint.x)[c] = GammaToLinear(p[SelfIllumTint].v[c]);
        float rows[2][4];
        CopyTransform(rows, p[BaseTextureTransform]);
        std::memcpy(m.baseTransform, rows, sizeof(rows));
        const float detailScale = p[DetailScale].v[0];
        CopyTransform(rows, p[BaseTextureTransform], detailScale, detailScale);
        std::memcpy(m.detailTransform, rows, sizeof(rows));

        // Normal-mapped lighting replaces $basetexture with $albedo, the texture the lightmaps were baked with.
        const ParamValue& baseTexture = (diffuseBump && p[Albedo].texture != 0 && base) ? p[Albedo] : p[BaseTexture];
        if (base)
            AddTexture(pass, G64_WORLDTWO_TEXTURE_BASE, baseTexture, uint32_t(p[Frame].v[0]), true);
        else
            AddStandardTexture(pass, G64_WORLDTWO_TEXTURE_BASE, StandardTexture::White, true);
        AddStandardTexture(pass, G64_WORLDTWO_TEXTURE_LIGHTMAP, StandardTexture::Lightmap, !config.hdrEnabled);
        AddTexture(pass, G64_WORLDTWO_TEXTURE_DETAIL, p[Detail], uint32_t(p[DetailFrame].v[0]), false);
        if (bump)
            AddTexture(pass, G64_WORLDTWO_TEXTURE_BUMPMAP, p[BumpMap], uint32_t(p[BumpFrame].v[0]), false);
        return true;
    }

    DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant&) const override
    {
        return { pass.combo, pass.vertexAttributes };
    }
};

const WorldTwoTextureShader kWorldTwoTexture;
}   // namespace

const ProgramInfo WorldTwoTextureProgram{ Program::WorldTwoTexture, "hlsl/g64_world_two_texture.hlsl", kAxes, IsValidCombo };
const IShader& WorldTwoTextureShaderInstance() { return kWorldTwoTexture; }
}   // namespace g64
