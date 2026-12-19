// Internal helpers of g64shaders: combo packing, the program table and what the shader classes
// share (blend evaluation, texture binding, gamma).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <iterator>
#include <new>
#include <span>
#include "g64shaders.h"

namespace g64
{
// A combo key: the axes of a program laid out from bit 0 in table order.
class ComboPacker
{
public:
    explicit ComboPacker(std::span<const ComboAxis> axes, uint64_t key = 0) : m_axes(axes), m_key(key) {}

    void Set(size_t axis, uint32_t value)
    {
        uint64_t mask = (uint64_t(1) << m_axes[axis].bits) - 1;
        m_key = (m_key & ~(mask << Shift(axis))) | ((value & mask) << Shift(axis));
    }
    uint32_t Get(size_t axis) const
    {
        return uint32_t((m_key >> Shift(axis)) & ((uint64_t(1) << m_axes[axis].bits) - 1));
    }
    uint64_t Key() const { return m_key; }

private:
    unsigned Shift(size_t axis) const
    {
        unsigned shift = 0;
        for (size_t i = 0; i < axis; i++)
            shift += m_axes[i].bits;
        return shift;
    }

    std::span<const ComboAxis> m_axes;
    uint64_t m_key;
};

// The bits of a combo that one stage's HLSL reads.
uint64_t StageMask(std::span<const ComboAxis> axes, Stage stage);

struct ProgramInfo
{
    Program program;
    const char* hlslFile;
    std::span<const ComboAxis> axes;
    bool (*isValid)(const ComboPacker& combo);   // the combos worth building
};

std::span<const ProgramInfo> Programs();
const ProgramInfo& GetProgram(Program program);

// Calls `visit` with every valid combo of the program.
void ForEachCombo(const ProgramInfo& program, const std::function<void(uint64_t)>& visit);

// The program tables and shader classes, defined by the shader_*.cpp files.
extern const ProgramInfo SpriteProgram, LightmappedProgram, GenericProgram, WorldFlashlightProgram, SkyProgram, SpriteCardProgram, WorldTwoTextureProgram, WaterProgram, WaterCheapProgram, RefractProgram, EyesProgram, EyeRefractProgram, SkyHdrCompressedProgram, DecalModulateProgram;
const IShader& SpriteShaderInstance();
const IShader& SpriteCardShaderInstance();
const IShader& WorldTwoTextureShaderInstance();
const IShader& SkyShaderInstance();
const IShader& WaterShaderInstance();
const IShader& RefractShaderInstance();
const IShader& EyesShaderInstance();
const IShader& EyeRefractShaderInstance();
const IShader& SkyHdrShaderInstance();
const IShader& DecalModulateShaderInstance();
const IShader& LightmappedGenericInstance();
const IShader& WorldVertexTransitionInstance();
const IShader& UnlitGenericInstance();
const IShader& VertexLitGenericInstance();

const IShader* const* ShaderClasses(size_t& count);

// ---- helpers of the shader classes ----

inline float GammaToLinear(float gamma) { return std::pow(gamma, 2.2f); }

// Source's colour modulation to linear: values above 1 are already linear intensities.
inline float ModulationToLinear(float value) { return value > 1.0f ? value : GammaToLinear(value); }

inline void CopyTransform(float (&rows)[2][4], const ParamValue& transform, float scaleX = 1.0f, float scaleY = 1.0f)
{
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 4; c++)
            rows[r][c] = transform.v[r * 4 + c];
    rows[0][0] *= scaleX; rows[0][1] *= scaleY; rows[0][3] *= scaleX;
    rows[1][0] *= scaleX; rows[1][1] *= scaleY; rows[1][3] *= scaleY;
}

// CBaseShader::EvaluateBlendRequirements and SetBlendingShadowState.
inline BlendMode EvaluateBlend(bool translucent, bool additive)
{
    if (additive)
        return translucent ? BlendMode::AlphaAdd : BlendMode::Add;
    return translucent ? BlendMode::Alpha : BlendMode::None;
}

inline void AddTexture(PreparedPass& pass, uint8_t slot, const ParamValue& texture, uint32_t frame, bool srgbRead, bool cube = false)
{
    TextureBinding& b = pass.textures[pass.textureCount++];
    b.slot = slot;
    b.texture = texture.texture;
    b.frame = frame;
    b.srgbRead = srgbRead;
    b.cube = cube;
}

inline void AddStandardTexture(PreparedPass& pass, uint8_t slot, StandardTexture standard, bool srgbRead)
{
    TextureBinding& b = pass.textures[pass.textureCount++];
    b.slot = slot;
    b.standard = standard;
    b.srgbRead = srgbRead;
}

// Typed access to a pass's constant image.
template <class Material>
Material& InitConstants(PreparedPass& pass)
{
    static_assert(sizeof(Material) <= MaxMaterialConstantBytes);
    pass.constantBytes = sizeof(Material);
    return *new (pass.constants) Material{};
}
}   // namespace g64
