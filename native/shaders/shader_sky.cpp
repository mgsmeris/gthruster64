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

// Sky_HDR_DX9: sky_hdr_dx9.cpp. With a compressed texture (method A) the sky blends the texels by hand; with a plain HDR
// texture it is the sky of sky_dx9.cpp. Method B (three exposure textures) is not ported: its stock pixel shader is a debug
// version that writes solid red, which the stock renderer keeps drawing.
enum SkyHdrParam : size_t { HdrBaseTexture, HdrCompressedTexture, HdrCompressedTexture0, HdrColor, HdrFrame, HdrBaseTextureTransform, SkyHdrParamCount };

const ParamDesc kHdrParams[] = {
    { "hdrbasetexture", ParamType::Texture, {} },
    { "hdrcompressedtexture", ParamType::Texture, {} },
    { "hdrcompressedtexture0", ParamType::Texture, {} },
    { "color", ParamType::Vec3, { 1, 1, 1, 0 } },
    { "frame", ParamType::Int, {} },
    { "basetexturetransform", ParamType::Transform, {} },
};
static_assert(std::size(kHdrParams) == SkyHdrParamCount);

class SkyHdrShader final : public IShader
{
public:
    std::string_view Name() const override { return "Sky_HDR_DX9"; }
    std::span<const ParamDesc> Params() const override { return kHdrParams; }

    bool Prepare(const MaterialParams& params, const ShaderConfig& config, PreparedMaterial& out) const override
    {
        // The stock shader falls back to Sky_DX9 without HDR.
        if (!config.srgbWrite || !config.hdrEnabled)
            return false;
        const bool compressed = params[HdrCompressedTexture].defined;
        if (!compressed && (params[HdrCompressedTexture0].defined || !params[HdrBaseTexture].defined))
            return false;

        out = PreparedMaterial{};
        out.passCount = 1;
        PreparedPass& pass = out.passes[0];
        pass.program = compressed ? Program::SkyHdrCompressed : Program::Sky;
        pass.combo = 0;
        pass.vertexAttributes = VertexPosition | VertexTexCoord0;

        PassState& state = pass.state;
        state.blend = BlendMode::None;
        state.cullBackFaces = true;
        state.depthTest = false;
        state.depthWrite = false;
        state.alphaWrite = true;
        state.fog = FogMode::FogColor;

        float rows[2][4];
        CopyTransform(rows, params[HdrBaseTextureTransform]);
        if (compressed)
        {
            const ParamValue& texture = params[HdrCompressedTexture];
            const float width = float(texture.textureWidth), height = float(texture.textureHeight);
            const float fudge = 0.01f / std::max(width, height);
            SkyHdrCompressedMaterial& material = InitConstants<SkyHdrCompressedMaterial>(pass);
            // The stock shader multiplies $color by 8: the exposure scale the compressed texture is stored with.
            material.inputScale = { params[HdrColor].v[0] * 8.0f, params[HdrColor].v[1] * 8.0f, params[HdrColor].v[2] * 8.0f, 1.0f };
            std::memcpy(material.baseTransform, rows, sizeof(rows));
            material.textureSizeInfo = { 0.5f / width - fudge, 0.5f / height - fudge, width, height };
            AddTexture(pass, G64_SKY_TEXTURE_BASE, texture, uint32_t(params[HdrFrame].v[0]), false);
        }
        else
        {
            const ParamValue& texture = params[HdrBaseTexture];
            SkyMaterial& material = InitConstants<SkyMaterial>(pass);
            material.color = { params[HdrColor].v[0], params[HdrColor].v[1], params[HdrColor].v[2], 1.0f };
            std::memcpy(material.baseTransform, rows, sizeof(rows));
            AddTexture(pass, G64_SKY_TEXTURE_BASE, texture, uint32_t(params[HdrFrame].v[0]), !texture.textureFloat);
        }
        return true;
    }

    DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant&) const override
    {
        return { pass.combo, pass.vertexAttributes };
    }
};

const SkyHdrShader kSkyHdr;
}   // namespace

const ProgramInfo SkyProgram{ Program::Sky, "hlsl/g64_sky.hlsl", kNoAxes, OnlyBaseCombo };
const ProgramInfo SkyHdrCompressedProgram{ Program::SkyHdrCompressed, "hlsl/g64_sky_hdr_compressed.hlsl", kNoAxes, OnlyBaseCombo };
const IShader& SkyShaderInstance() { return kSky; }
const IShader& SkyHdrShaderInstance() { return kSkyHdr; }
}   // namespace g64
