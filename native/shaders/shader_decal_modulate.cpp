// DecalModulate: the C++ half of the stock decal shader on the Direct3D 12 types. The Source SDK does not ship it: the
// parameters and the state below are our reading of how the engine draws it (docs/g64shaders.md section 2.3). The whole
// pass stays in gamma space, texture read, colours and blend: a modulate texel of 0.5 must leave the target as it is,
// which twice the destination times the source only does in gamma space.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_support.h"

namespace g64
{
namespace
{
enum DecalParam : size_t { BaseTexture, Frame, Color, Alpha, VertexColor, DecalParamCount };

const ParamDesc kParams[] = {
    { "basetexture", ParamType::Texture, {} },
    { "frame", ParamType::Float, {} },
    { "color", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "alpha", ParamType::Float, { 1, 0, 0, 0 } },
    { "vertexcolor", ParamType::Bool, {} },
};
static_assert(std::size(kParams) == DecalParamCount);

enum DecalAxis : size_t { AxisVertexColor };

const ComboAxis kAxes[] = {
    { "VERTEXCOLOR", 1, 3 },
};

bool AllCombosValid(const ComboPacker&) { return true; }

class DecalModulateShader final : public IShader
{
public:
    std::string_view Name() const override { return "DecalModulate"; }
    std::span<const ParamDesc> Params() const override { return kParams; }

    bool Prepare(const MaterialParams& params, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        if (!config.srgbWrite || params[BaseTexture].texture == 0)
            return false;
        const bool vertexColor = params[VertexColor].v[0] != 0;

        out = PreparedMaterial{};
        out.passCount = 1;
        out.translucent = true;
        PreparedPass& pass = out.passes[0];
        pass.program = Program::DecalModulate;
        pass.vertexAttributes = VertexPosition | VertexTexCoord0 | (vertexColor ? VertexColor : 0);
        ComboPacker combo(kAxes);
        combo.Set(AxisVertexColor, vertexColor);
        pass.combo = combo.Key();

        PassState& state = pass.state;
        state.blend = BlendMode::Modulate2x;
        state.cullBackFaces = false;
        state.depthWrite = false;
        state.decalDepthBias = true;
        state.gammaTarget = true;
        state.fog = FogMode::Grey;

        DecalModulateMaterial& material = InitConstants<DecalModulateMaterial>(pass);
        material.common.tint = { params[Color].v[0], params[Color].v[1], params[Color].v[2], params[Alpha].v[0] };
        AddTexture(pass, G64_DECAL_MODULATE_TEXTURE_BASE, params[BaseTexture], uint32_t(params[Frame].v[0]), false);
        return true;
    }

    DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant&) const override
    {
        return { pass.combo, pass.vertexAttributes };
    }
};

const DecalModulateShader kDecalModulate;
}   // namespace

const ProgramInfo DecalModulateProgram{ Program::DecalModulate, "hlsl/g64_decal_modulate.hlsl", kAxes, AllCombosValid };
const IShader& DecalModulateShaderInstance() { return kDecalModulate; }
}   // namespace g64
