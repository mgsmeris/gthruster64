// The normalisation cube maps the shaders bind as TEXTURE_NORMALIZATION_CUBEMAP and TEXTURE_NORMALIZATION_CUBEMAP_SIGNED.
// Stock materialsystem.dll makes them in CTextureManager's standard texture set up (0x18004E9F0): "normalize", a 32x32
// BGRX8888 cube map, and "normalizesigned", a 32x32 UVWQ8888 one, each texel holding the unit direction through its
// centre. Shaders look a vector up in them to normalise it (flashlight_ps20b's light vector: an unbound map reads zero,
// which turns the vector into (-1, -1, -1) and leaves a bump-mapped surface unlit).
#pragma once
#include <cmath>
#include <cstdint>

namespace sa12
{

constexpr int NormalizationCubeSize = 32;

// The direction a cube lookup takes to texel coordinates (s, t) in [-1, 1] of `face`, in Direct3D's face order and
// orientation: +X, -X, +Y, -Y, +Z, -Z, s to the right and t down.
inline void CubeFaceDirection(int face, float s, float t, float (&out)[3])
{
    switch (face)
    {
    case 0: out[0] = 1;  out[1] = -t; out[2] = -s; break;
    case 1: out[0] = -1; out[1] = -t; out[2] = s;  break;
    case 2: out[0] = s;  out[1] = 1;  out[2] = t;  break;
    case 3: out[0] = s;  out[1] = -1; out[2] = -t; break;
    case 4: out[0] = s;  out[1] = -t; out[2] = 1;  break;
    default: out[0] = -s; out[1] = -t; out[2] = -1; break;
    }
}

// One face of a normalisation cube map of `size` texels a side, 4 bytes a texel. Unsigned (BGRX8888): B, G, R hold
// z, y, x as n * 0.5 + 0.5, X is 255. Signed (UVWQ8888): U, V, W hold x, y, z as signed bytes n * 127, Q is 0.
inline void FillNormalizationCubeFace(int face, int size, bool isSigned, uint8_t* texels)
{
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++)
        {
            float d[3];
            CubeFaceDirection(face, 2.0f * (x + 0.5f) / size - 1.0f, 2.0f * (y + 0.5f) / size - 1.0f, d);
            const float inverseLength = 1.0f / std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            uint8_t* texel = texels + (size_t(y) * size + x) * 4;
            for (int c = 0; c < 3; c++)
            {
                const float n = d[c] * inverseLength;
                if (isSigned) texel[c] = uint8_t(int8_t(std::lround(n * 127.0f)));
                else texel[2 - c] = uint8_t(std::lround((n * 0.5f + 0.5f) * 255.0f));
            }
            texel[3] = isSigned ? 0 : 255;
        }
}

}  // namespace sa12
