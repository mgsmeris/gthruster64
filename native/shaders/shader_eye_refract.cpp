// EyeRefract: the C++ half of eye_refract.cpp and eye_refract_helper.cpp (the Source SDK's stdshaders) on the Direct3D 12
// types. Not ported (the stock shader draws these): the episode one $intro warp, $lightwarptexture, the flashlight pass,
// the cloak pass and the emissive blend pass.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_support.h"

namespace g64
{
namespace
{
enum EyeRefractParam : size_t
{
    Iris, IrisFrame, CorneaTexture, AmbientOcclTexture, Envmap, EyeOrigin, IrisU, IrisV, Dilation, Glossiness, SphereTexKillCombo,
    RaytraceSphere, ParallaxStrength, CorneaBumpStrength, AmbientOcclColor, EyeballRadius, Intro, LightwarpTexture, CloakPassEnabled,
    EmissiveBlendEnabled,
    // material flags
    HalfLambert, NoCull,
    EyeRefractParamCount
};

const ParamDesc kParams[] = {
    { "iris", ParamType::Texture, {} },
    { "irisframe", ParamType::Int, {} },
    { "corneatexture", ParamType::Texture, {} },
    { "ambientoccltexture", ParamType::Texture, {} },
    { "envmap", ParamType::Texture, {} },
    { "eyeorigin", ParamType::Vec3, { 0, 0, 0, 0 } },
    { "irisu", ParamType::Vec4, { 0, 1, 0, 0 } },
    { "irisv", ParamType::Vec4, { 0, 0, 1, 0 } },
    { "dilation", ParamType::Float, {} },
    { "glossiness", ParamType::Float, { 1, 0, 0, 0 } },
    { "spheretexkillcombo", ParamType::Bool, { 1, 0, 0, 0 } },
    { "raytracesphere", ParamType::Bool, { 1, 0, 0, 0 } },
    { "parallaxstrength", ParamType::Float, { 1, 0, 0, 0 } },
    { "corneabumpstrength", ParamType::Float, { 1, 0, 0, 0 } },
    { "ambientocclcolor", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "eyeballradius", ParamType::Float, {} },
    { "intro", ParamType::Bool, {} },
    { "lightwarptexture", ParamType::Texture, {} },
    { "cloakpassenabled", ParamType::Bool, {} },
    { "emissiveblendenabled", ParamType::Bool, {} },
    { "halflambert", ParamType::Bool, {} },
    { "nocull", ParamType::Bool, {} },
};
static_assert(std::size(kParams) == EyeRefractParamCount);

enum EyeRefractAxis : size_t { AxisSphereTexKill, AxisRaytraceSphere, AxisSkinning, AxisDynamicLight, AxisStaticLightVertex };

const ComboAxis kAxes[] = {
    { "SPHERETEXKILLCOMBO", 1, 2 },
    { "RAYTRACESPHERE", 1, 2 },
    { "SKINNING", 1, 1 },
    { "DYNAMIC_LIGHT", 1, 1 },
    { "STATIC_LIGHT_VERTEX", 1, 1 },
};

// The stock shader skips killing pixels without a sphere to cast against.
bool IsValidCombo(const ComboPacker& c)
{
    return c.Get(AxisRaytraceSphere) != 0 || c.Get(AxisSphereTexKill) == 0;
}

class EyeRefractShader final : public IShader
{
public:
    std::string_view Name() const override { return "EyeRefract"; }
    std::span<const ParamDesc> Params() const override { return kParams; }

    bool Prepare(const MaterialParams& p, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        if (!config.srgbWrite || p[Intro].v[0] != 0 || p[LightwarpTexture].texture != 0 || p[CloakPassEnabled].v[0] != 0 ||
            p[EmissiveBlendEnabled].v[0] != 0 || p[Iris].texture == 0 || p[CorneaTexture].texture == 0 ||
            p[AmbientOcclTexture].texture == 0 || p[Envmap].texture == 0)
            return false;

        const bool raytrace = p[RaytraceSphere].v[0] != 0;
        ComboPacker combo(kAxes);
        combo.Set(AxisRaytraceSphere, raytrace);
        combo.Set(AxisSphereTexKill, raytrace && p[SphereTexKillCombo].v[0] != 0);

        out = PreparedMaterial{};
        out.passCount = 1;
        out.fullyOpaque = true;
        PreparedPass& pass = out.passes[0];
        pass.program = Program::EyeRefract;
        pass.combo = combo.Key();
        pass.vertexAttributes = VertexPosition | VertexTexCoord0;

        PassState& state = pass.state;
        state.cullBackFaces = p[NoCull].v[0] == 0;
        state.depthWrite = true;
        state.alphaWrite = false;
        state.fog = FogMode::FogColor;

        EyeRefractMaterial& m = InitConstants<EyeRefractMaterial>(pass);
        m.eyeOrigin = { p[EyeOrigin].v[0], p[EyeOrigin].v[1], p[EyeOrigin].v[2], 0.0f };
        m.irisU = { p[IrisU].v[0], p[IrisU].v[1], p[IrisU].v[2], p[IrisU].v[3] };
        m.irisV = { p[IrisV].v[0], p[IrisV].v[1], p[IrisV].v[2], p[IrisV].v[3] };
        m.ambientOcclusionColor = { p[AmbientOcclColor].v[0], p[AmbientOcclColor].v[1], p[AmbientOcclColor].v[2], 0.0f };
        m.scalars = { p[Dilation].v[0], p[Glossiness].v[0], 0.0f, p[CorneaBumpStrength].v[0] };
        m.eyeball = { p[EyeballRadius].v[0], p[ParallaxStrength].v[0], 0.0f, 0.0f };
        m.eyeScalars = { p[HalfLambert].v[0] != 0 ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f };

        AddTexture(pass, G64_EYEREFRACT_TEXTURE_CORNEA, p[CorneaTexture], 0, false);
        AddTexture(pass, G64_EYEREFRACT_TEXTURE_IRIS, p[Iris], uint32_t(p[IrisFrame].v[0]), true);
        AddTexture(pass, G64_EYEREFRACT_TEXTURE_ENVMAP, p[Envmap], 0, true, true);
        AddTexture(pass, G64_EYEREFRACT_TEXTURE_AMBIENTOCCLUSION, p[AmbientOcclTexture], 0, true);
        return true;
    }

    DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant& draw) const override
    {
        ComboPacker combo(kAxes, pass.combo);
        DrawPlan plan{ pass.combo, pass.vertexAttributes };
        if (draw.skinned)
        {
            combo.Set(AxisSkinning, 1);
            plan.vertexAttributes |= VertexBones;
        }
        if (draw.dynamicLights)
            combo.Set(AxisDynamicLight, 1);
        if (draw.staticVertexLighting)
            combo.Set(AxisStaticLightVertex, 1);
        plan.combo = combo.Key();
        return plan;
    }
};

const EyeRefractShader kEyeRefract;
}   // namespace

const ProgramInfo EyeRefractProgram{ Program::EyeRefract, "hlsl/g64_eye_refract.hlsl", kAxes, IsValidCombo };
const IShader& EyeRefractShaderInstance() { return kEyeRefract; }
}   // namespace g64
