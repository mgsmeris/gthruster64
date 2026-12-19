// Sprite: the C++ half of sprite_dx9.cpp (the Source SDK's stdshaders), on the Direct3D 12 types.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_support.h"

namespace g64
{
namespace
{
enum SpriteParam : size_t
{
    Color, Alpha, BaseTexture, Frame, SpriteOrigin, SpriteOrientation, SpriteRenderMode, IgnoreVertexColors, NoSrgb, HdrColorScale,
    SpriteParamCount
};

const ParamDesc kParams[] = {
    { "color", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "alpha", ParamType::Float, { 1, 0, 0, 0 } },
    { "basetexture", ParamType::Texture, {} },
    { "frame", ParamType::Float, {} },
    { "spriteorigin", ParamType::Vec3, {} },
    { "spriteorientation", ParamType::Int, {} },
    { "spriterendermode", ParamType::Int, {} },
    { "ignorevertexcolors", ParamType::Bool, { 1, 0, 0, 0 } },
    { "nosrgb", ParamType::Bool, { 1, 0, 0, 0 } },
    { "hdrcolorscale", ParamType::Float, { 1, 0, 0, 0 } },
};
static_assert(std::size(kParams) == SpriteParamCount);

enum SpriteAxis : size_t { AxisVertexColor, AxisConstantColor, AxisSrgb };

const ComboAxis kAxes[] = {
    { "VERTEXCOLOR", 1, 3 },
    { "CONSTANTCOLOR", 1, 2 },
    { "SRGB", 1, 3 },
};

bool AllCombosValid(const ComboPacker&) { return true; }

// const.h render modes
enum RenderMode { kRenderNormal, kRenderTransColor, kRenderTransTexture, kRenderGlow, kRenderTransAlpha, kRenderTransAdd,
                  kRenderEnvironmental, kRenderTransAddFrameBlend, kRenderTransAlphaAdd, kRenderWorldGlow };

class SpriteShader final : public IShader
{
public:
    std::string_view Name() const override { return "Sprite"; }
    std::span<const ParamDesc> Params() const override { return kParams; }

    bool Prepare(const MaterialParams& params, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        if (!config.srgbWrite)
            return false;
        const bool srgb = params[NoSrgb].v[0] == 0;
        const float frame = params[Frame].v[0];
        const float fade = params[Alpha].v[0];
        const bool vertexColorAllowed = params[IgnoreVertexColors].v[0] == 0;

        out = PreparedMaterial{};
        switch (int(params[SpriteRenderMode].v[0]))
        {
        case kRenderNormal:
            AddPass(out, params, config, srgb, 0, State(BlendMode::None, true, true, FogMode::FogColor), uint32_t(frame));
            break;
        case kRenderTransColor:
        case kRenderTransTexture:
        case kRenderTransAlpha:
            AddPass(out, params, config, srgb, UseVertexColor, State(BlendMode::Alpha, false, true, FogMode::FogColor), uint32_t(frame));
            break;
        case kRenderGlow:
        case kRenderWorldGlow:
            AddPass(out, params, config, srgb, UseVertexColor, State(BlendMode::AlphaAdd, false, false, FogMode::Black), uint32_t(frame));
            break;
        case kRenderTransAlphaAdd:
            AddPass(out, params, config, srgb, UseVertexColor, State(BlendMode::Alpha, false, true, FogMode::FogColor), uint32_t(frame));
            AddPass(out, params, config, srgb, UseVertexColor, State(BlendMode::InvAlphaAdd, false, true, FogMode::Black), uint32_t(frame));
            break;
        case kRenderTransAdd:
            AddPass(out, params, config, srgb, UseConstantColor | (vertexColorAllowed ? UseVertexColor : 0),
                    State(BlendMode::AlphaAdd, false, true, FogMode::Black), uint32_t(frame));
            break;
        case kRenderTransAddFrameBlend:
            AddFrameBlendPasses(out, params, config, srgb, frame, fade, vertexColorAllowed);
            break;
        default:
            return false;
        }
        out.translucent = out.passes[0].state.blend != BlendMode::None;
        return true;
    }

    DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant&) const override
    {
        return { pass.combo, pass.vertexAttributes };
    }

private:
    static constexpr uint32_t UseVertexColor = 1;
    static constexpr uint32_t UseConstantColor = 2;

    static PassState State(BlendMode blend, bool depthWrite, bool depthTest, FogMode fog)
    {
        PassState state;
        state.blend = blend;
        state.depthWrite = depthWrite;
        state.depthTest = depthTest;
        state.cullBackFaces = false;
        state.fog = fog;
        return state;
    }

    static float LinearOrRaw(float value, bool srgb) { return srgb ? ModulationToLinear(value) : value; }

    // The constant colour of a pass: $color and $alpha, converted when the sprite works in sRGB.
    static void SetColor(SpriteMaterial& material, const MaterialParams& params, bool srgb)
    {
        for (int c = 0; c < 3; c++)
            (&material.common.tint.x)[c] = LinearOrRaw(params[Color].v[c], srgb);
        material.common.tint.w = params[Alpha].v[0];
    }

    static void AddPass(PreparedMaterial& out, const MaterialParams& params, const ShaderConfig& config, bool srgb,
                        uint32_t flags, const PassState& state, uint32_t frame)
    {
        PreparedPass& pass = BeginPass(out, srgb, flags, state);
        SpriteMaterial& material = InitConstants<SpriteMaterial>(pass);
        if (flags & UseConstantColor)
            SetColor(material, params, srgb);
        material.hdrColorScale.x = config.hdrEnabled ? LinearOrRaw(params[HdrColorScale].v[0], srgb) : 1.0f;
        AddTexture(pass, G64_SPRITE_TEXTURE_BASE, params[BaseTexture], frame, srgb);
    }

    // kRenderTransAddFrameBlend draws the current frame and the next one, weighted by the
    // fractional part of $frame, with the weights in the constant colour.
    static void AddFrameBlendPasses(PreparedMaterial& out, const MaterialParams& params, const ShaderConfig& config, bool srgb,
                                    float frame, float fade, bool vertexColorAllowed)
    {
        const uint32_t flags = UseConstantColor | (vertexColorAllowed ? UseVertexColor : 0);
        const PassState state = State(BlendMode::AlphaAdd, false, true, FogMode::Black);
        const uint32_t frameCount = std::max<uint32_t>(params[BaseTexture].textureFrames, 1);
        const float blend = frame - float(int(frame));
        for (int half = 0; half < 2; half++)
        {
            PreparedPass& pass = BeginPass(out, srgb, flags, state);
            SpriteMaterial& material = InitConstants<SpriteMaterial>(pass);
            const float weight = fade * (half == 0 ? 1.0f - blend : blend);
            const float shade = srgb ? GammaToLinear(weight) : weight;
            material.common.tint = { shade, shade, shade, 1.0f };
            material.hdrColorScale.x = config.hdrEnabled ? LinearOrRaw(params[HdrColorScale].v[0], srgb) : 1.0f;
            const uint32_t textureFrame = half == 0 ? uint32_t(frame) : (uint32_t(frame) + 1) % frameCount;
            AddTexture(pass, G64_SPRITE_TEXTURE_BASE, params[BaseTexture], textureFrame, srgb);
        }
    }

    static PreparedPass& BeginPass(PreparedMaterial& out, bool srgb, uint32_t flags, const PassState& state)
    {
        PreparedPass& pass = out.passes[out.passCount++];
        pass.program = Program::Sprite;
        pass.state = state;
        pass.vertexAttributes = VertexPosition | VertexTexCoord0 | ((flags & UseVertexColor) ? VertexColor : 0);
        ComboPacker combo(kAxes);
        combo.Set(AxisVertexColor, (flags & UseVertexColor) ? 1 : 0);
        combo.Set(AxisConstantColor, (flags & UseConstantColor) ? 1 : 0);
        combo.Set(AxisSrgb, srgb ? 1 : 0);
        pass.combo = combo.Key();
        return pass;
    }
};

const SpriteShader kSprite;
}   // namespace

const ProgramInfo SpriteProgram{ Program::Sprite, "hlsl/g64_sprite.hlsl", kAxes, AllCombosValid };
const IShader& SpriteShaderInstance() { return kSprite; }
}   // namespace g64
