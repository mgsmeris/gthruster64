// Eyes: the C++ half of eyes.cpp and eyes_dx8_dx9_helper.cpp (the Source SDK's stdshaders) on the Direct3D 12 types.
// Not ported (the stock shader draws these): the episode one $intro warp, the flashlight pass and the cloak pass.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_support.h"

namespace g64
{
namespace
{
enum EyesParam : size_t
{
    BaseTexture, Iris, IrisFrame, Glint, EyeOrigin, EyeUp, IrisU, IrisV, GlintU, GlintV, Dilation, Intro, Frame, CloakPassEnabled,
    // material flags
    HalfLambert, NoCull,
    EyesParamCount
};

const ParamDesc kParams[] = {
    { "basetexture", ParamType::Texture, {} },
    { "iris", ParamType::Texture, {} },
    { "irisframe", ParamType::Int, {} },
    { "glint", ParamType::Texture, {} },
    { "eyeorigin", ParamType::Vec3, { 0, 0, 0, 0 } },
    { "eyeup", ParamType::Vec3, { 0, 0, 1, 0 } },
    { "irisu", ParamType::Vec4, { 0, 1, 0, 0 } },
    { "irisv", ParamType::Vec4, { 0, 0, 1, 0 } },
    { "glintu", ParamType::Vec4, { 0, 1, 0, 0 } },
    { "glintv", ParamType::Vec4, { 0, 0, 1, 0 } },
    { "dilation", ParamType::Float, {} },
    { "intro", ParamType::Bool, {} },
    { "frame", ParamType::Int, {} },
    { "cloakpassenabled", ParamType::Bool, {} },
    { "halflambert", ParamType::Bool, {} },
    { "nocull", ParamType::Bool, {} },
};
static_assert(std::size(kParams) == EyesParamCount);

enum EyesAxis : size_t { AxisSkinning, AxisDynamicLight, AxisStaticLightVertex };

const ComboAxis kAxes[] = {
    { "SKINNING", 1, 1 },
    { "DYNAMIC_LIGHT", 1, 1 },
    { "STATIC_LIGHT_VERTEX", 1, 1 },
};

bool AllCombosValid(const ComboPacker&) { return true; }

class EyesShader final : public IShader
{
public:
    std::string_view Name() const override { return "Eyes"; }
    std::span<const ParamDesc> Params() const override { return kParams; }

    bool Prepare(const MaterialParams& p, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        if (!config.srgbWrite || p[Intro].v[0] != 0 || p[CloakPassEnabled].v[0] != 0 || p[Iris].texture == 0 || p[Glint].texture == 0)
            return false;

        out = PreparedMaterial{};
        out.passCount = 1;
        out.fullyOpaque = true;
        PreparedPass& pass = out.passes[0];
        pass.program = Program::Eyes;
        pass.combo = ComboPacker(kAxes).Key();
        pass.vertexAttributes = VertexPosition | VertexTexCoord0;

        PassState& state = pass.state;
        state.cullBackFaces = p[NoCull].v[0] == 0;
        state.depthWrite = true;
        state.alphaWrite = true;
        state.fog = FogMode::FogColor;

        EyesMaterial& m = InitConstants<EyesMaterial>(pass);
        m.eyeOrigin = { p[EyeOrigin].v[0], p[EyeOrigin].v[1], p[EyeOrigin].v[2], 0.0f };
        m.eyeUp = { p[EyeUp].v[0], p[EyeUp].v[1], p[EyeUp].v[2], 0.0f };
        m.irisU = { p[IrisU].v[0], p[IrisU].v[1], p[IrisU].v[2], p[IrisU].v[3] };
        m.irisV = { p[IrisV].v[0], p[IrisV].v[1], p[IrisV].v[2], p[IrisV].v[3] };
        m.glintU = { p[GlintU].v[0], p[GlintU].v[1], p[GlintU].v[2], p[GlintU].v[3] };
        m.glintV = { p[GlintV].v[0], p[GlintV].v[1], p[GlintV].v[2], p[GlintV].v[3] };
        m.eyeScalars = { p[Dilation].v[0], p[HalfLambert].v[0] != 0 ? 1.0f : 0.0f, 0.0f, 0.0f };

        if (p[BaseTexture].texture != 0)
            AddTexture(pass, G64_EYES_TEXTURE_BASE, p[BaseTexture], uint32_t(p[Frame].v[0]), true);
        else
            AddStandardTexture(pass, G64_EYES_TEXTURE_BASE, StandardTexture::White, true);
        AddTexture(pass, G64_EYES_TEXTURE_IRIS, p[Iris], uint32_t(p[IrisFrame].v[0]), true);
        AddTexture(pass, G64_EYES_TEXTURE_GLINT, p[Glint], 0, false);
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
            combo.Set(AxisStaticLightVertex, 1);   // the stock vertex shader ignores the baked colour itself
        plan.combo = combo.Key();
        return plan;
    }
};

const EyesShader kEyes;
}   // namespace

const ProgramInfo EyesProgram{ Program::Eyes, "hlsl/g64_eyes.hlsl", kAxes, AllCombosValid };
const IShader& EyesShaderInstance() { return kEyes; }
}   // namespace g64
