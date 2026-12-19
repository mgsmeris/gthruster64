// The program tables and the shader classes in one place.
#include "shader_generic.h"

namespace g64
{
std::span<const ProgramInfo> Programs()
{
    static const ProgramInfo programs[] = { SpriteProgram, LightmappedProgram, GenericProgram, GenericBumpProgram, GenericSkinProgram, WorldFlashlightProgram, SkyProgram, SpriteCardProgram, WorldTwoTextureProgram, WaterProgram, WaterCheapProgram, RefractProgram, EyesProgram, EyeRefractProgram, SkyHdrCompressedProgram, DecalModulateProgram };
    return programs;
}

const ProgramInfo& GetProgram(Program program)
{
    for (const ProgramInfo& info : Programs())
        if (info.program == program)
            return info;
    return Programs()[0];
}

uint64_t StageMask(std::span<const ComboAxis> axes, Stage stage)
{
    uint64_t mask = 0;
    unsigned shift = 0;
    for (const ComboAxis& axis : axes)
    {
        if (axis.stages & (1u << unsigned(stage)))
            mask |= ((uint64_t(1) << axis.bits) - 1) << shift;
        shift += axis.bits;
    }
    return mask;
}

void ForEachCombo(const ProgramInfo& program, const std::function<void(uint64_t)>& visit)
{
    unsigned totalBits = 0;
    for (const ComboAxis& axis : program.axes)
        totalBits += axis.bits;
    for (uint64_t key = 0; key < (uint64_t(1) << totalBits); key++)
        if (program.isValid(ComboPacker(program.axes, key)))
            visit(key);
}

const IShader* const* ShaderClasses(size_t& count)
{
    static const IShader* const shaders[] = {
        &SpriteShaderInstance(), &LightmappedGenericInstance(), &WorldVertexTransitionInstance(),
        &UnlitGenericInstance(), &VertexLitGenericInstance(), &SkyShaderInstance(), &SpriteCardShaderInstance(), &WorldTwoTextureShaderInstance(), &WaterShaderInstance(), &RefractShaderInstance(), &EyesShaderInstance(), &EyeRefractShaderInstance(), &SkyHdrShaderInstance(), &DecalModulateShaderInstance(),
    };
    count = std::size(shaders);
    return shaders;
}
}   // namespace g64
