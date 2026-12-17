// Sky: the C++ half of sky_dx9.cpp (the Source SDK's stdshaders), on the Direct3D 12 types.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_support.h"

namespace g64
{
namespace
{
enum SkyParam : size_t { Color, BaseTexture, Frame, BaseTextureTransform, SkyParamCount };

const ParamDesc kParams[] = {
    { "color", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "basetexture", ParamType::Texture, {} },
    { "frame", ParamType::Int, {} },
    { "basetexturetransform", ParamType::Transform, {} },
};
static_assert(std::size(kParams) == SkyParamCount);

// The sky has no combos: one program draws every sky box face.
const ComboAxis kNoAxes[] = { { "SKY", 1, 3 } };

bool OnlyBaseCombo(const ComboPacker& c) { return c.Key() == 0; }

class SkyShader final : public IShader
{
public:
    std::string_view Name() const override { return "Sky"; }
    std::span<const ParamDesc> Params() const override { return kParams; }

    bool Prepare(const MaterialParams& params, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        if (!config.srgbWrite || !params[BaseTexture].defined)
            return false;

        out = PreparedMaterial{};
        out.passCount = 1;
        PreparedPass& pass = out.passes[0];
        pass.program = Program::Sky;
        pass.combo = 0;
        pass.vertexAttributes = VertexPosition | VertexTexCoord0;

        // MATERIAL_VAR_IGNOREZ and MATERIAL_VAR_NOFOG: the sky is drawn first, behind everything, and is never fogged.
        PassState& state = pass.state;
        state.blend = BlendMode::None;
        state.cullBackFaces = true;
        state.depthTest = false;
        state.depthWrite = false;
        state.alphaWrite = true;
        state.fog = FogMode::FogColor;

        SkyMaterial& material = InitConstants<SkyMaterial>(pass);
        material.color = { params[Color].v[0], params[Color].v[1], params[Color].v[2], 1.0f };
        float rows[2][4];
        CopyTransform(rows, params[BaseTextureTransform]);
        std::memcpy(material.baseTransform, rows, sizeof(rows));
        AddTexture(pass, G64_SKY_TEXTURE_BASE, params[BaseTexture], uint32_t(params[Frame].v[0]), !params[BaseTexture].textureFloat);
        return true;
    }

    DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant&) const override
    {
        return { pass.combo, pass.vertexAttributes };
    }
};

const SkyShader kSky;
}   // namespace

const ProgramInfo SkyProgram{ Program::Sky, "hlsl/g64_sky.hlsl", kNoAxes, OnlyBaseCombo };
const IShader& SkyShaderInstance() { return kSky; }
}   // namespace g64
