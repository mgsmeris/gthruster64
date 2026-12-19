// Water: the C++ half of water.cpp (the Source SDK's stdshaders) on the Direct3D 12 types. The stock shader draws up
// to two passes, which are two programs here: the pass with reflection and refraction (water_ps2x.fxc) and the cheap
// pass that blends an environment map over it (WaterCheap_ps2x.fxc).
//
// Not ported (the stock shader draws these): a reflection target without a refraction target unless the material has
// a base texture (the stock pass reads an unbound sampler there), compressed normal maps (the renderer decodes them
// to RGB), the integer HDR scale of the reflection, and what GMod's stdshader_dx9.dll adds to the SDK's water (flow maps,
// lightmapped water fog, $forceenvmap, $waterblendfactor: its water_ps20b has 24 times the SDK's static combos).
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_support.h"

namespace g64
{
namespace
{
enum WaterParam : size_t
{
    RefractTexture, ReflectTexture, RefractAmount, RefractTint, ReflectAmount, ReflectTint, NormalMap, BumpFrame, BumpTransform,
    CheapWaterStartDistance, CheapWaterEndDistance, Envmap, EnvmapFrame, FogColor, ForceCheap, ForceExpensive, FogStart, FogEnd,
    AboveWater, ReflectBlendFactor, NoFresnel, Scroll1, Scroll2, BlurRefract, BaseTexture, Frame,
    // GMod's parameters, not ported: a material that changes one is not prepared
    FlowMap, LightmapWaterFog, ForceEnvmap, WaterBlendFactor,
    // material flags
    NoCull, Translucent, IgnoreZ, Decal,
    WaterParamCount
};

const ParamDesc kParams[] = {
    { "refracttexture", ParamType::Texture, {} },
    { "reflecttexture", ParamType::Texture, {} },
    { "refractamount", ParamType::Float, {} },
    { "refracttint", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "reflectamount", ParamType::Float, { 0.8f, 0, 0, 0 } },
    { "reflecttint", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "normalmap", ParamType::Texture, {} },
    { "bumpframe", ParamType::Int, {} },
    { "bumptransform", ParamType::Transform, {} },
    { "cheapwaterstartdistance", ParamType::Float, { 500, 0, 0, 0 } },
    { "cheapwaterenddistance", ParamType::Float, { 1000, 0, 0, 0 } },
    { "envmap", ParamType::Texture, {} },
    { "envmapframe", ParamType::Int, {} },
    { "fogcolor", ParamType::Vec3, { 1, 0, 0, 0 } },
    { "forcecheap", ParamType::Bool, {} },
    { "forceexpensive", ParamType::Bool, { 1, 0, 0, 0 } },
    { "fogstart", ParamType::Float, {} },
    { "fogend", ParamType::Float, {} },
    { "abovewater", ParamType::Bool, { 1, 0, 0, 0 } },
    { "reflectblendfactor", ParamType::Float, { 1, 0, 0, 0 } },
    { "nofresnel", ParamType::Bool, {} },
    { "scroll1", ParamType::Vec3, {} },
    { "scroll2", ParamType::Vec3, {} },
    { "blurrefract", ParamType::Bool, {} },
    { "basetexture", ParamType::Texture, {} },
    { "frame", ParamType::Int, {} },
    { "flowmap", ParamType::Texture, {} },
    { "lightmapwaterfog", ParamType::Bool, {} },
    { "forceenvmap", ParamType::Bool, {} },
    { "waterblendfactor", ParamType::Float, { 1, 0, 0, 0 } },
    { "nocull", ParamType::Bool, {} },
    { "translucent", ParamType::Bool, {} },
    { "ignorez", ParamType::Bool, {} },
    { "decal", ParamType::Bool, {} },
};
static_assert(std::size(kParams) == WaterParamCount);

enum WaterAxis : size_t { AxisBaseTexture, AxisMultiTexture, AxisReflect, AxisRefract, AxisAboveWater, AxisBlurryRefract };

const ComboAxis kAxes[] = {
    { "BASETEXTURE", 1, 3 },
    { "MULTITEXTURE", 1, 3 },
    { "REFLECT", 1, 2 },
    { "REFRACT", 1, 2 },
    { "ABOVEWATER", 1, 2 },
    { "BLURRY_REFRACT", 1, 2 },
};

// The stock SKIP rule (a scrolling normal map has no base texture), the combos Prepare refuses (see the top of the file)
// and the blur, which only a refraction target has.
bool IsValidCombo(const ComboPacker& c)
{
    const bool base = c.Get(AxisBaseTexture) != 0;
    const bool reflect = c.Get(AxisReflect) != 0;
    const bool refract = c.Get(AxisRefract) != 0;
    if (base && c.Get(AxisMultiTexture) != 0)
        return false;
    if (!refract && !(reflect && base))
        return false;
    return refract || c.Get(AxisBlurryRefract) == 0;
}

enum WaterCheapAxis : size_t { CheapAxisBlend, CheapAxisRefractAlpha, CheapAxisFresnel, CheapAxisMultiTexture, CheapAxisSrgb };

const ComboAxis kCheapAxes[] = {
    { "BLEND", 1, 3 },
    { "REFRACTALPHA", 1, 3 },
    { "FRESNEL", 1, 2 },
    { "MULTITEXTURE", 1, 2 },
    { "SRGB", 1, 2 },
};

// The refraction target only fades a blended pass.
bool IsValidCheapCombo(const ComboPacker& c) { return c.Get(CheapAxisBlend) != 0 || c.Get(CheapAxisRefractAlpha) == 0; }

void SetScroll(float (&scroll)[4], const MaterialParams& p)
{
    scroll[0] = p[Scroll1].v[0];
    scroll[1] = p[Scroll1].v[1];
    scroll[2] = p[Scroll2].v[0];
    scroll[3] = p[Scroll2].v[1];
}

class WaterShader final : public IShader
{
public:
    std::string_view Name() const override { return "Water"; }
    std::span<const ParamDesc> Params() const override { return kParams; }

    bool Prepare(const MaterialParams& p, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        if (!config.srgbWrite || p[NormalMap].texture == 0 || p[FlowMap].texture != 0 || p[LightmapWaterFog].v[0] != 0 ||
            p[ForceEnvmap].v[0] != 0 || p[WaterBlendFactor].v[0] != 1.0f)
            return false;

        // water.cpp SHADER_DRAW: the expensive pass unless the material forces the cheap one, the cheap pass when
        // there is an environment map and no reflection.
        const bool forceCheap = p[ForceCheap].v[0] != 0;
        const bool forceExpensive = !forceCheap && p[ForceExpensive].v[0] != 0;
        const bool refraction = p[RefractTexture].texture != 0;
        const bool reflection = forceExpensive && p[ReflectTexture].texture != 0;
        const bool base = p[BaseTexture].texture != 0;
        const bool expensivePass = !forceCheap && (reflection || refraction);
        const bool cheapPass = !reflection && p[Envmap].texture != 0 && p[Decal].v[0] == 0;
        if (expensivePass && !refraction && !base)
            return false;
        if (!expensivePass && !cheapPass)
            return false;

        out = PreparedMaterial{};
        out.fullyOpaque = expensivePass;
        out.translucent = p[Translucent].v[0] != 0;
        if (expensivePass)
            AddExpensivePass(out, p, config, reflection, refraction, base);
        if (cheapPass)
            AddCheapPass(out, p, config, !forceCheap, refraction);
        return true;
    }

    DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant&) const override
    {
        return { pass.combo, pass.vertexAttributes };
    }

private:
    static PassState State(const MaterialParams& p, bool blend, bool alphaWrite)
    {
        PassState state;
        state.blend = blend ? BlendMode::Alpha : BlendMode::None;
        state.cullBackFaces = p[NoCull].v[0] == 0;
        state.depthTest = p[IgnoreZ].v[0] == 0;
        state.depthWrite = p[IgnoreZ].v[0] == 0 && p[Translucent].v[0] == 0;
        state.alphaWrite = alphaWrite;
        state.fog = FogMode::FogColor;
        return state;
    }

    static void AddExpensivePass(PreparedMaterial& out, const MaterialParams& p, const ShaderConfig& config, bool reflection, bool refraction, bool base)
    {
        const bool multiTexture = std::fabs(p[Scroll1].v[0]) > 0.0f;
        ComboPacker combo(kAxes);
        combo.Set(AxisBaseTexture, base);
        combo.Set(AxisMultiTexture, multiTexture && !base);
        combo.Set(AxisReflect, reflection);
        combo.Set(AxisRefract, refraction);
        combo.Set(AxisAboveWater, p[AboveWater].v[0] != 0);
        combo.Set(AxisBlurryRefract, refraction && p[BlurRefract].v[0] != 0);

        PreparedPass& pass = out.passes[out.passCount++];
        pass.program = Program::Water;
        pass.combo = combo.Key();
        pass.vertexAttributes = VertexPosition | VertexNormal | VertexTexCoord0 | VertexTangentS | VertexTangentT | (base ? VertexTexCoord1 | VertexTexCoord2 : 0);
        pass.state = State(p, false, true);

        WaterMaterial& m = InitConstants<WaterMaterial>(pass);
        for (int c = 0; c < 3; c++)
        {
            (&m.refractTint.x)[c] = GammaToLinear(p[RefractTint].v[c]);
            (&m.reflectTint.x)[c] = GammaToLinear(p[ReflectTint].v[c]);
            (&m.fogColor.x)[c] = GammaToLinear(p[FogColor].v[c]);
        }
        m.refractTint.w = 1.0f;
        m.reflectTint.w = 1.0f;
        m.scales = { p[ReflectAmount].v[0], p[RefractAmount].v[0], p[FogStart].v[0], p[FogEnd].v[0] - p[FogStart].v[0] };
        float rows[2][4];
        CopyTransform(rows, p[BumpTransform]);
        std::memcpy(m.bumpTransform, rows, sizeof(rows));
        float scroll[4];
        SetScroll(scroll, p);
        std::memcpy(&m.scroll, scroll, sizeof(scroll));

        if (refraction)
            AddTexture(pass, G64_WATER_TEXTURE_REFRACT, p[RefractTexture], 0, true);
        if (base)
        {
            AddTexture(pass, G64_WATER_TEXTURE_BASE, p[BaseTexture], uint32_t(p[Frame].v[0]), true);
            AddStandardTexture(pass, G64_WATER_TEXTURE_LIGHTMAP, StandardTexture::Lightmap, !config.hdrEnabled);
        }
        if (reflection)
            AddTexture(pass, G64_WATER_TEXTURE_REFLECT, p[ReflectTexture], 0, true);
        AddTexture(pass, G64_WATER_TEXTURE_NORMALMAP, p[NormalMap], uint32_t(p[BumpFrame].v[0]), false);
    }

    static void AddCheapPass(PreparedMaterial& out, const MaterialParams& p, const ShaderConfig& config, bool blend, bool refraction)
    {
        const bool refractAlpha = blend && refraction;
        ComboPacker combo(kCheapAxes);
        combo.Set(CheapAxisBlend, blend);
        combo.Set(CheapAxisRefractAlpha, refractAlpha);
        combo.Set(CheapAxisFresnel, p[NoFresnel].v[0] == 0);
        combo.Set(CheapAxisMultiTexture, std::fabs(p[Scroll1].v[0]) > 0.0f);
        combo.Set(CheapAxisSrgb, config.hdrEnabled);

        PreparedPass& pass = out.passes[out.passCount++];
        pass.program = Program::WaterCheap;
        pass.combo = combo.Key();
        pass.vertexAttributes = VertexPosition | VertexNormal | VertexTexCoord0 | VertexTangentS | VertexTangentT;
        pass.state = State(p, blend, false);

        WaterCheapMaterial& m = InitConstants<WaterCheapMaterial>(pass);
        m.fogColor = { p[FogColor].v[0], p[FogColor].v[1], p[FogColor].v[2], 0.0f };
        const float start = p[CheapWaterStartDistance].v[0];
        const float delta = p[CheapWaterEndDistance].v[0] - start;
        m.distanceFade = { start, 1.0f / delta, start / delta, 0.0f };
        const float tintScale = config.useSpecular ? 1.0f : 0.0f;
        m.reflectTint = { p[ReflectTint].v[0] * tintScale, p[ReflectTint].v[1] * tintScale, p[ReflectTint].v[2] * tintScale, p[ReflectBlendFactor].v[0] };
        float scroll[4];
        SetScroll(scroll, p);
        std::memcpy(&m.scroll, scroll, sizeof(scroll));

        AddTexture(pass, G64_WATERCHEAP_TEXTURE_ENVMAP, p[Envmap], uint32_t(p[EnvmapFrame].v[0]), false, true);
        AddTexture(pass, G64_WATERCHEAP_TEXTURE_NORMALMAP, p[NormalMap], uint32_t(p[BumpFrame].v[0]), false);
        if (refractAlpha)
            AddTexture(pass, G64_WATERCHEAP_TEXTURE_REFRACT, p[RefractTexture], 0, false);
    }
};

const WaterShader kWater;
}   // namespace

const ProgramInfo WaterProgram{ Program::Water, "hlsl/g64_water.hlsl", kAxes, IsValidCombo };
const ProgramInfo WaterCheapProgram{ Program::WaterCheap, "hlsl/g64_water_cheap.hlsl", kCheapAxes, IsValidCheapCombo };
const IShader& WaterShaderInstance() { return kWater; }
}   // namespace g64
