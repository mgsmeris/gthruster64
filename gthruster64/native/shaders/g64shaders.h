// Public interface of g64shaders.dll, which g64render calls natively. No Source shader
// interface appears here: a material's parameters go in as a MaterialParams, and Prepare turns
// them into what a Direct3D 12 draw needs (pipeline key, fixed-function state, one constant
// buffer image, texture slots). docs/g64shaders.md describes the design.
//
// The DLL has one entry point, G64CreateShaderLibrary. Objects are used from one thread at a
// time, except IShaderLibrary::Bytecode and IShader::Prepare, which only read.
#pragma once
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>
#include "abi/g64_abi.h"

namespace g64
{
// What a material variable holds. Names are the VMT's, without the dollar sign.
enum class ParamType : uint8_t { Bool, Int, Float, Vec3, Vec4, Texture, Transform };

struct ParamDesc
{
    const char* name;
    ParamType type;
    float defaultValue[4];   // Bool, Int, Float: [0]; Vec3, Vec4: up to four; Transform: the identity
};

struct ParamValue
{
    float v[8] = {};                // Bool, Int, Float: v[0]; Vec3, Vec4: v[0..3]; Transform: two rows of four
    uint64_t texture = 0;           // g64render's handle; 0 when the material has no such texture
    uint32_t textureFrames = 1;     // animation frames of the texture
    bool textureTranslucent = false;   // the texture has an alpha channel that blends (not an alpha test)
    bool textureFloat = false;      // the texture is a 16 bit float format, which is read without sRGB conversion
    bool textureSsbump = false;     // the texture is a self-shadowed bump map (VTF flag SSBUMP)
    uint32_t textureWidth = 0;      // the texture's actual size (only Sky_HDR_DX9's compressed texture reads it)
    uint32_t textureHeight = 0;
    bool defined = false;           // the material's VMT sets this variable
};

// The parameters of one material for one shader, indexed as the shader's table says.
class MaterialParams
{
public:
    static constexpr size_t NotFound = ~size_t(0);

    explicit MaterialParams(std::span<const ParamDesc> table) : m_table(table), m_values(table.size())
    {
        for (size_t i = 0; i < table.size(); i++)
        {
            ParamValue& value = m_values[i];
            if (table[i].type == ParamType::Transform)
            {
                value.v[0] = 1.0f;
                value.v[5] = 1.0f;
            }
            else
            {
                std::memcpy(value.v, table[i].defaultValue, sizeof(table[i].defaultValue));
            }
        }
    }

    // Case-insensitive.
    size_t Find(std::string_view name) const
    {
        for (size_t i = 0; i < m_table.size(); i++)
        {
            const std::string_view candidate = m_table[i].name;
            if (candidate.size() == name.size() &&
                std::equal(candidate.begin(), candidate.end(), name.begin(), [](char x, char y) { return std::tolower((unsigned char)x) == std::tolower((unsigned char)y); }))
                return i;
        }
        return NotFound;
    }
    ParamValue& operator[](size_t index) { return m_values[index]; }
    const ParamValue& operator[](size_t index) const { return m_values[index]; }
    size_t Count() const { return m_values.size(); }

private:
    std::span<const ParamDesc> m_table;
    std::vector<ParamValue> m_values;
};

// What the renderer decided that the materials do not.
struct ShaderConfig
{
    bool hdrEnabled = false;       // sprites scale their colour by $hdrcolorscale
    bool useSpecular = true;       // mat_specular: off removes environment maps from textured materials
    bool srgbWrite = true;         // the render target is sRGB (the only mode implemented)
    bool bumpMapping = true;       // mat_bumpmap: off draws materials without their normal maps
    bool phong = true;             // the phong shader of models; off draws them without highlights
    bool rimLight = true;          // r_rimlight
};

enum VertexAttribute : uint32_t
{
    VertexPosition = 1u << 0,      // float3 POSITION
    VertexNormal = 1u << 1,        // float3 NORMAL
    VertexColor = 1u << 2,         // float4 COLOR0, unorm
    VertexTexCoord0 = 1u << 3,     // float2 TEXCOORD0
    VertexTexCoord1 = 1u << 4,     // float2 TEXCOORD1: the lightmap, or the detail coordinates
    VertexStaticLight = 1u << 5,   // float3 COLOR1: the baked vertex lighting of a model
    VertexBones = 1u << 6,         // float4 BLENDWEIGHT, uint4 BLENDINDICES
    VertexTangentS = 1u << 7,      // float3 TANGENT
    VertexTangentT = 1u << 8,      // float3 BINORMAL
    VertexTexCoord2 = 1u << 9,     // float2 TEXCOORD2: the step between the three lightmaps of a bumped surface
    VertexParticleCard = 1u << 10, // a particle card corner: float4 TEXCOORD0, TEXCOORD1, TEXCOORD2, float2 TEXCOORD3, float4 TEXCOORD4
    VertexParticleSecondSequence = 1u << 11,   // float4 TEXCOORD5, TEXCOORD6, TEXCOORD7
    VertexWrinkle = 1u << 12,      // float TEXCOORD3: the flexed wrinkle weight (the stock flex stream's w times the model's wrinkle flex scale)
};

enum class BlendMode : uint8_t
{
    None,
    Alpha,            // src alpha, 1 - src alpha
    AlphaAdd,         // src alpha, one
    Add,              // one, one
    InvAlphaAdd,      // 1 - src alpha, one (second pass of kRenderTransAlphaAdd)
    PremultipliedAlpha,   // one, 1 - src alpha
    InverseAlpha,         // 1 - src alpha, src alpha (the masked refraction)
    Modulate2x,           // destination colour, source colour: twice the product, so that 0.5 leaves the target as it is (decals)
};

// Grey fades toward 0.5, the colour that leaves a Modulate2x target unchanged.
enum class FogMode : uint8_t { FogColor, Black, Grey };

// FrameBufferDepth: the frame buffer copy whose alpha channel holds the scene depth (the stock TEXTURE_FRAME_BUFFER_FULL_DEPTH).
// FrameBuffer: the copy of the frame buffer that refractive materials sample (the stock TEXTURE_FRAME_BUFFER_FULL_TEXTURE_0).
enum class StandardTexture : uint8_t { None, White, Black, Lightmap, FlatNormal, Grey, FrameBufferDepth, FrameBuffer };

struct TextureBinding
{
    uint8_t slot = 0;
    uint64_t texture = 0;                       // the material's texture, or 0 when `standard` stands in
    StandardTexture standard = StandardTexture::None;
    uint32_t frame = 0;
    bool cube = false;
    bool srgbRead = false;
};

struct PassState
{
    BlendMode blend = BlendMode::None;
    bool cullBackFaces = true;
    bool depthTest = true;
    bool depthWrite = true;
    bool depthEqual = false;       // the depth test passes only at equal depth (an alpha-tested flashlight pass)
    bool alphaWrite = false;
    bool decalDepthBias = false;   // the stock decal polygon offset: the surface draws in front of the one it lies on
    bool gammaTarget = false;      // the pass writes and blends gamma values: bind the target's non-sRGB view (the stock
                                   // pass turns sRGB writes off, as sa12 does for D3DRS_SRGBWRITEENABLE 0)
    FogMode fog = FogMode::FogColor;
};

enum class Program : uint32_t { Sprite = 1, Lightmapped = 2, Generic = 3, GenericBump = 4, GenericSkin = 5, WorldFlashlight = 6, Sky = 7, SpriteCard = 8, WorldTwoTexture = 9, Water = 10, WaterCheap = 11, Refract = 12, Eyes = 13, EyeRefract = 14, SkyHdrCompressed = 15, DecalModulate = 16 };

// One draw's choices that do not belong to the material.
struct DrawVariant
{
    bool skinned = false;
    bool staticVertexLighting = false;
    bool dynamicLights = false;
};

constexpr size_t MaxMaterialConstantBytes = 512;
constexpr size_t MaxPasses = 2;

struct PreparedPass
{
    Program program = Program::Sprite;
    uint64_t combo = 0;                  // static combos of the material
    uint32_t vertexAttributes = 0;       // VertexAttribute bits the material needs
    PassState state;
    uint8_t constants[MaxMaterialConstantBytes] = {};
    uint32_t constantBytes = 0;
    TextureBinding textures[G64_TEXTURE_SLOTS];
    uint32_t textureCount = 0;
    float alphaTestReference = 0;        // informational: the value in the constants
    bool flashlight = false;             // a flashlight pass: the renderer also sets b5 and the flashlight textures
};

struct PreparedMaterial
{
    PreparedPass passes[MaxPasses];
    uint32_t passCount = 0;
    bool fullyOpaque = false;            // destination alpha is free for depth and water fog
    bool translucent = false;            // sorted with the translucent draws
};

// What a pass needs for one draw: the pipeline key and the vertex attributes.
struct DrawPlan
{
    uint64_t combo = 0;
    uint32_t vertexAttributes = 0;
};

enum class Stage : uint32_t { Vertex = 0, Pixel = 1 };

class IShader
{
public:
    virtual std::string_view Name() const = 0;
    virtual std::span<const ParamDesc> Params() const = 0;

    // Resolves the material into passes. False when the material uses something this shader does
    // not port yet; the renderer then draws it with the stock shader (docs/g64shaders.md).
    virtual bool Prepare(const MaterialParams& params, const ShaderConfig& config, PreparedMaterial& out) const = 0;

    // The pipeline of a pass for one draw (skinning and the vertex lighting change the vertex shader).
    virtual DrawPlan PlanDraw(const PreparedPass& pass, const DrawVariant& draw) const = 0;

    // The pass that adds one flashlight to a draw of the material (a pass with `flashlight` set; one
    // pass, additive, depth writes off). The renderer draws it after the material's own passes once
    // per flashlight that reaches the draw; docs/g64shaders.md section 2.5 lists what it submits. False when the
    // material receives no flashlight or uses something this shader does not port in that pass.
    virtual bool PrepareFlashlight(const MaterialParams& params, const ShaderConfig& config, PreparedMaterial& out) const
    {
        (void)params; (void)config; (void)out;
        return false;
    }

protected:
    ~IShader() = default;
};

class IShaderLibrary
{
public:
    virtual size_t ShaderCount() const = 0;
    virtual const IShader* ShaderAt(size_t index) const = 0;
    virtual const IShader* Find(std::string_view name) const = 0;   // case-insensitive

    // DXIL of one stage for the combo bits that stage uses; empty when the combo was not built.
    virtual std::span<const uint8_t> Bytecode(Program program, Stage stage, uint64_t combo) const = 0;
    virtual std::span<const uint8_t> RootSignature() const = 0;

    virtual void Release() = 0;

protected:
    ~IShaderLibrary() = default;
};

// Combo bookkeeping shared by the library and the build tool. Axis i of a program owns the bits
// after the axes before it; `define` is the HLSL macro the build sets to the axis value.
struct ComboAxis
{
    const char* define;
    uint8_t bits;
    uint8_t stages;   // bit 0: vertex shader uses it, bit 1: pixel shader uses it
};

}   // namespace g64

extern "C" __declspec(dllexport) g64::IShaderLibrary* G64CreateShaderLibrary();
