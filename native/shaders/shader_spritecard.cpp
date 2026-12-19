// SpriteCard: the C++ half of spritecard.cpp (the Source SDK's stdshaders), on the Direct3D 12 types.
// The spline card (SPLINETYPE) is not ported: splinecard_vs20.fxc is not in the SDK, so those materials fall back. So do
// orientations 3 and 4 and $aimatcamera, which GMod's stdshader_dx9.dll adds (its spritecard_vs20 has five orientations).
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "shader_support.h"

namespace g64
{
namespace
{
enum SpriteCardParam : size_t
{
    BaseTexture, Frame, DepthBlend, DepthBlendScale, Orientation, AddBaseTexture2, OverbrightFactor, DualSequence, SequenceBlendMode,
    MaxLumFrameBlend1, MaxLumFrameBlend2, RampTexture, ZoomAnimateSeq2, ExtractGreenAlpha, AddOverBlend, AddSelf, BlendFrames,
    MinSize, StartFadeSize, EndFadeSize, MaxSize, SplineType, MaxDistance, FarFadeInterval, Additive, AimAtCamera,
    SpriteCardParamCount
};

// Defaults are the stock SHADER_INIT_PARAMS values. $depthblend defaults to 1 (soft particles on); the renderer
// sets it to 0 when the user turned soft particles off.
const ParamDesc kParams[] = {
    { "basetexture", ParamType::Texture, {} },
    { "frame", ParamType::Int, {} },
    { "depthblend", ParamType::Int, { 1, 0, 0, 0 } },
    { "depthblendscale", ParamType::Float, { 50, 0, 0, 0 } },
    { "orientation", ParamType::Int, {} },
    { "addbasetexture2", ParamType::Float, {} },
    { "overbrightfactor", ParamType::Float, { 1, 0, 0, 0 } },
    { "dualsequence", ParamType::Int, {} },
    { "sequence_blend_mode", ParamType::Int, {} },
    { "maxlumframeblend1", ParamType::Int, {} },
    { "maxlumframeblend2", ParamType::Int, {} },
    { "ramptexture", ParamType::Texture, {} },
    { "zoomanimateseq2", ParamType::Float, {} },
    { "extractgreenalpha", ParamType::Int, {} },
    { "addoverblend", ParamType::Int, {} },
    { "addself", ParamType::Float, {} },
    { "blendframes", ParamType::Bool, { 1, 0, 0, 0 } },
    { "minsize", ParamType::Float, {} },
    { "startfadesize", ParamType::Float, { 10, 0, 0, 0 } },
    { "endfadesize", ParamType::Float, { 20, 0, 0, 0 } },
    { "maxsize", ParamType::Float, { 20, 0, 0, 0 } },
    { "splinetype", ParamType::Int, {} },
    { "maxdistance", ParamType::Float, { 100000, 0, 0, 0 } },
    { "farfadeinterval", ParamType::Float, { 400, 0, 0, 0 } },
    { "additive", ParamType::Bool, {} },
    { "aimatcamera", ParamType::Bool, {} },
};
static_assert(std::size(kParams) == SpriteCardParamCount);

enum SpriteCardAxis : size_t { AxisDualSequence, AxisExtractGreenAlpha, AxisZoom, AxisOrientation, AxisBlendMode, AxisColorRamp, AxisDepthBlend };

const ComboAxis kAxes[] = {
    { "DUALSEQUENCE", 1, 3 },
    { "EXTRACTGREENALPHA", 1, 3 },
    { "ZOOM_ANIMATE_SEQ2", 1, 1 },
    { "ORIENTATION", 2, 1 },
    { "SEQUENCE_BLEND_MODE", 2, 2 },
    { "COLORRAMP", 1, 2 },
    { "DEPTHBLEND", 1, 2 },
};

// Zoom and a blend mode only mean something with a second sequence; the stock blend modes are 0 to 2 and the orientations 0 to 2.
bool ValidCombo(const ComboPacker& c)
{
    const bool dual = c.Get(AxisDualSequence) != 0;
    return c.Get(AxisBlendMode) <= 2 && c.Get(AxisOrientation) <= 2 && (dual || (c.Get(AxisZoom) == 0 && c.Get(AxisBlendMode) == 0));
}

constexpr float kAlphaTestReference = 0.01f;
constexpr int MaxOrientation = 2;   // the SDK's three; GMod's 3 and 4 fall back

class SpriteCardShader final : public IShader
{
public:
    std::string_view Name() const override { return "SpriteCard"; }
    std::span<const ParamDesc> Params() const override { return kParams; }

    bool Prepare(const MaterialParams& params, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        const bool dual = params[DualSequence].v[0] != 0;
        const int blendMode = dual ? int(params[SequenceBlendMode].v[0]) : 0;
        const int orientation = int(params[Orientation].v[0]);
        if (!config.srgbWrite || !params[BaseTexture].defined || params[SplineType].v[0] != 0 || blendMode < 0 || blendMode > 2 ||
            orientation < 0 || orientation > MaxOrientation || params[AimAtCamera].v[0] != 0)
            return false;

        const bool addBaseTexture2 = params[AddBaseTexture2].v[0] != 0;
        const bool addSelf = params[AddSelf].v[0] != 0;
        const bool extractGreenAlpha = params[ExtractGreenAlpha].v[0] != 0;
        const bool colorRamp = params[RampTexture].defined;
        const bool depthBlend = params[DepthBlend].v[0] != 0;
        const bool zoom = dual && params[ZoomAnimateSeq2].v[0] > 1.0f;

        out = PreparedMaterial{};
        out.passCount = 1;
        out.translucent = true;
        PreparedPass& pass = out.passes[0];
        pass.program = Program::SpriteCard;
        pass.vertexAttributes = VertexPosition | VertexColor | VertexParticleCard | (dual ? VertexParticleSecondSequence : 0);

        ComboPacker combo(kAxes);
        combo.Set(AxisDualSequence, dual);
        combo.Set(AxisExtractGreenAlpha, extractGreenAlpha);
        combo.Set(AxisZoom, zoom);
        combo.Set(AxisOrientation, orientation);
        combo.Set(AxisBlendMode, blendMode);
        combo.Set(AxisColorRamp, colorRamp);
        combo.Set(AxisDepthBlend, depthBlend);
        pass.combo = combo.Key();

        // Cards are drawn from both sides (they spin in yaw), blend, and write neither depth nor destination alpha.
        PassState& state = pass.state;
        state.cullBackFaces = false;
        state.depthWrite = false;
        if (addBaseTexture2 || params[AddOverBlend].v[0] != 0 || addSelf)
            state.blend = BlendMode::PremultipliedAlpha;
        else
            state.blend = params[Additive].v[0] != 0 ? BlendMode::AlphaAdd : BlendMode::Alpha;

        SpriteCardMaterial& material = InitConstants<SpriteCardMaterial>(pass);
        const bool alphaTest = !addBaseTexture2 && !addSelf;
        pass.alphaTestReference = alphaTest ? kAlphaTestReference : 0.0f;
        material.common.alphaParams.x = pass.alphaTestReference;
        material.common.alphaParams.w = alphaTest ? 1.0f : 0.0f;
        material.weights = { params[AddBaseTexture2].v[0], params[OverbrightFactor].v[0], params[AddSelf].v[0], params[BlendFrames].v[0] != 0 ? 1.0f : 0.0f };
        material.sizeLimits = { params[MinSize].v[0], params[MaxSize].v[0], params[StartFadeSize].v[0], params[EndFadeSize].v[0] };
        const float maxDistance = params[MaxDistance].v[0];
        const float farFadeStart = std::max(1.0f, maxDistance - params[FarFadeInterval].v[0]);
        material.distanceFade = { farFadeStart, 1.0f / (maxDistance - farFadeStart), params[DepthBlendScale].v[0], 0.0f };
        if (zoom)
        {
            const float scale = 1.0f / params[ZoomAnimateSeq2].v[0];
            material.zoom = { 0.5f * (1.0f + scale), scale, 0.0f, 0.0f };
        }
        // The stock shader takes the second sequence's luminance blend from $maxlumframeblend1 (MAXLUMFRAMEBLEND2 is set from it).
        const float luminanceBlend1 = params[MaxLumFrameBlend1].v[0] != 0 ? 1.0f : 0.0f;
        material.luminanceBlend = { luminanceBlend1, dual ? luminanceBlend1 : 0.0f, 0.0f, 0.0f };

        const uint32_t frame = uint32_t(params[Frame].v[0]);
        AddTexture(pass, G64_SPRITECARD_TEXTURE_BASE, params[BaseTexture], frame, !extractGreenAlpha);
        if (colorRamp)
            AddTexture(pass, G64_SPRITECARD_TEXTURE_RAMP, params[RampTexture], frame, true);
        if (depthBlend)
            AddStandardTexture(pass, G64_SPRITECARD_TEXTURE_DEPTH, StandardTexture::FrameBufferDepth, false);
        return true;
    }

    DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant&) const override
    {
        return { pass.combo, pass.vertexAttributes };
    }
};

const SpriteCardShader kSpriteCard;
}   // namespace

const ProgramInfo SpriteCardProgram{ Program::SpriteCard, "hlsl/g64_spritecard.hlsl", kAxes, ValidCombo };
const IShader& SpriteCardShaderInstance() { return kSpriteCard; }
}   // namespace g64
