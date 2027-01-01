// The lightmap blocks of dynamic lights and changing light styles (R_BuildLightMap, engine.dll E5020). For every surface a
// light reaches the engine adds up its block again each frame, one number at a time: the styles' samples (E3480 with the
// three bump directions), then each light (E3910, and E4020 on bumped surfaces).
//
// The same sums with four texels at a time. Every number is made by the same operations in the same order as in the engine,
// so each one comes out with the same bits, as do the comparisons with a NaN. On a bumped surface the engine takes the
// direction to the light from the start of the texel's row, so what follows from it is worked out once per row, not per texel.
//
// The sums go to whichever blocks the caller names: the engine's own here, a surface's own in lightmapteam.h, which makes many
// surfaces at once on several threads.
#pragma once
#include "detour.h"
#include "lightmarks.h"

#include <emmintrin.h>
#include <bit>
#include <cmath>

namespace lightblocks
{
using enginepatch::At;
using enginepatch::FunctionSite;

constexpr FunctionSite AddStyle = { 0xE3480, 0x32C, 0xeb2a5eea9335686aull };       // the four images of a style
constexpr FunctionSite AddLight = { 0xE3910, 0x70F, 0x7cececf786f6234full };
constexpr FunctionSite AddBumpedLight = { 0xE4020, 0x780, 0x27de4200a25a433eull };
constexpr size_t AddLightMoved = 10, AddBumpedLightMoved = 6;                       // bytes of whole instructions at the entries

constexpr size_t RvaBlocks = 0x6DFC80, BlockBytes = 0x40000;    // blocklights: the plain image, then the three bump images
constexpr size_t RvaExponents = 0x4F7A80;                       // what a signed exponent byte stands for, by 255
constexpr size_t RvaStyleValues = 0x7E3D50;                     // d_lightstylevalue
constexpr size_t RvaLeastLight = 0x4F5318, RvaNormalize = 0x4F7838;   // a float; a pointer to VectorNormalize
constexpr int Images = 4, BumpImages = 3;
constexpr uint32_t StyleCount = 128;

// dlight_t, further than lightmarks::light
constexpr size_t LightColour = 0x14, LightExponent = 0x17, LightLeast = 0x24, LightStyle = 0x2C, LightDirection = 0x30, LightOuterAngle = 0x40;
constexpr size_t UnitsPerLuxel = 0x44;   // in a texinfo

constexpr float StyleScale = 0x1.f07c2p-9f;       // 1 / 264
constexpr float MostLight = 2.0f, HalfTurn = 180.0f, GrazingLight = 0.001f;
constexpr double SmallestCosine = 0.001, UnitLengthError = 0.001;

using AddStyleFn = void(const uint8_t* samples, int texels, float scale);
using AddLightFn = bool(const char* light, const char* surface, const float* origin, float distanceSquared, float radiusSquared);
using AddBumpedLightFn = void(const char* light, const char* surface, const float* origin, float distanceSquared, float radiusSquared, const float* bumps,
                              const float* blockStart);
using NormalizeFn = float(float* vector);

inline char* g_engine;
inline AddLightFn* g_shippedAddLight;
inline AddBumpedLightFn* g_shippedAddBumpedLight;

// Where the numbers of a surface go: its plain image and, behind it, the three bump images. Four floats to a texel.
struct Blocks
{
    float* plain;
    size_t apart;       // floats from one image to the next

    float* Image(int image) const { return plain + static_cast<size_t>(image) * apart; }
};
inline Blocks EngineBlocks() { return { reinterpret_cast<float*>(g_engine + RvaBlocks), BlockBytes / sizeof(float) }; }

// A dot product added up as the engine does: y, x, z.
inline float Dot(const float* a, const float* b) { return a[1] * b[1] + a[0] * b[0] + a[2] * b[2]; }

// The surface's lighting record and texinfo; no texinfo where the engine stops the game.
struct Lightmap
{
    const char* texinfo = nullptr;
    int width, height;
    float minimum[2];

    explicit Lightmap(const char* surface)
    {
        const char* const world = At<const char*>(g_engine, lightmarks::RvaWorld);
        const uint32_t index = At<uint16_t>(surface, lightmarks::surface::Texinfo) >> 1;
        if (static_cast<int>(index) >= At<int>(world, lightmarks::world::TexinfoCount)) return;
        texinfo = At<const char*>(world, lightmarks::world::Texinfos) + index * lightmarks::texinfo::Size;
        const ptrdiff_t at = (surface - At<const char*>(world, lightmarks::world::Surfaces)) / static_cast<ptrdiff_t>(lightmarks::surface::Size);
        const char* const record = At<const char*>(world, lightmarks::world::Lighting) + at * static_cast<ptrdiff_t>(lightmarks::lighting::Size);
        width = At<int16_t>(record, lightmarks::lighting::Extent) + 1;
        height = At<int16_t>(record, lightmarks::lighting::Extent + 2) + 1;
        for (int axis = 0; axis < 2; axis++) minimum[axis] = At<int16_t[2]>(record, lightmarks::lighting::Minimum)[axis];
    }
    float UnitsPerTexel() const { return At<float>(texinfo, UnitsPerLuxel); }
    const float* Axis(int axis) const { return &At<float>(texinfo, lightmarks::texinfo::LightmapVectors) + axis * 4; }
    // The light's column or row in the block.
    float PositionOf(const float* origin, int axis) const
    {
        const float* const vector = Axis(axis);
        return origin[1] * vector[1] + origin[0] * vector[0] + (origin[2] * vector[2] + vector[3]) - minimum[axis];
    }
};

// How much of the light four texels of a row get.
class Falloff
{
public:
    Falloff(const char* light, const Lightmap& map, const float* origin, float distanceSquared, float radiusSquared)
        : column_(_mm_set1_ps(map.PositionOf(origin, 0))), units_(_mm_set1_ps(map.UnitsPerTexel())), distanceSquared_(_mm_set1_ps(distanceSquared)),
          radiusSquared_(_mm_set1_ps(radiusSquared)), byRadius_(_mm_set1_ps(1.0f / radiusSquared)), row_(map.PositionOf(origin, 1)), unitsPerTexel_(map.UnitsPerTexel())
    {
        // The larger of the two; the second when one is a NaN.
        const __m128 least = _mm_max_ss(_mm_set_ss(At<float>(light, LightLeast)), _mm_set_ss(At<float>(g_engine, RvaLeastLight)));
        least_ = _mm_set1_ps(_mm_cvtss_f32(least) * radiusSquared);
        columnsKnown_ = std::isfinite(_mm_cvtss_f32(column_)) && std::isfinite(unitsPerTexel_);
    }
    // false when no texel of the row is in reach.
    bool StartRow(int row)
    {
        const float across = (row_ - static_cast<float>(row)) * unitsPerTexel_;
        rowSquared_ = _mm_set1_ps(across * across);
        // A texel's column only adds to its distance, unless that is a NaN.
        return !columnsKnown_ || !(across * across + _mm_cvtss_f32(distanceSquared_) >= _mm_cvtss_f32(radiusSquared_));
    }
    // The light of the texels from `column` on; the lanes of those in reach, one bit each.
    int At4(int column, __m128& light) const
    {
        const __m128 one = _mm_set1_ps(1.0f);
        const __m128 columns = _mm_cvtepi32_ps(_mm_add_epi32(_mm_set1_epi32(column), _mm_setr_epi32(0, 1, 2, 3)));
        const __m128 along = _mm_mul_ps(_mm_sub_ps(column_, columns), units_);
        const __m128 squared = _mm_add_ps(_mm_add_ps(_mm_mul_ps(along, along), rowSquared_), distanceSquared_);
        const int reached = _mm_movemask_ps(_mm_cmpnge_ps(squared, radiusSquared_));
        if (!reached) return 0;
        const __m128 atLight = _mm_or_ps(_mm_cmpeq_ps(squared, _mm_setzero_ps()), _mm_cmpunord_ps(squared, squared));
        const __m128 scale = _mm_or_ps(_mm_and_ps(atLight, one), _mm_andnot_ps(atLight, _mm_div_ps(least_, squared)));
        light = _mm_min_ps(_mm_mul_ps(_mm_sub_ps(one, _mm_mul_ps(squared, byRadius_)), scale), _mm_set1_ps(MostLight));
        return reached;
    }

private:
    __m128 column_, units_, distanceSquared_, radiusSquared_, byRadius_, least_, rowSquared_ = {};
    float row_, unitsPerTexel_;
    bool columnsKnown_;
};

// The light's colour in its style's present brightness; the fourth number is not used.
inline __m128 ColourOf(const char* light)
{
    const uint32_t style = At<uint32_t>(light, LightStyle);
    const float brightness = style < StyleCount ? static_cast<float>((&At<int>(g_engine, RvaStyleValues))[style]) * StyleScale : 1.0f;
    const float exponent = (&At<float>(g_engine, RvaExponents))[At<int8_t>(light, LightExponent)];
    const uint8_t* const colour = &At<uint8_t>(light, LightColour);
    const auto part = [&](int i) { return static_cast<float>(colour[i]) * exponent * brightness; };
    return _mm_setr_ps(part(0), part(1), part(2), 0.0f);
}

// Adds to the three colours of a texel and leaves its fourth number alone.
inline void AddToTexel(float* texel, __m128 colour)
{
    const __m128 colours = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
    const __m128 before = _mm_load_ps(texel);
    _mm_store_ps(texel, _mm_or_ps(_mm_and_ps(colours, _mm_add_ps(colour, before)), _mm_andnot_ps(colours, before)));
}

// Adds amounts[lane] of the colour to the texels of the lanes in `reached`.
inline void AddToTexels(float* texels, int reached, __m128 colour, __m128 amounts)
{
    if (reached == 0xF)
    {
        AddToTexel(texels, _mm_mul_ps(colour, _mm_shuffle_ps(amounts, amounts, _MM_SHUFFLE(0, 0, 0, 0))));
        AddToTexel(texels + 4, _mm_mul_ps(colour, _mm_shuffle_ps(amounts, amounts, _MM_SHUFFLE(1, 1, 1, 1))));
        AddToTexel(texels + 8, _mm_mul_ps(colour, _mm_shuffle_ps(amounts, amounts, _MM_SHUFFLE(2, 2, 2, 2))));
        AddToTexel(texels + 12, _mm_mul_ps(colour, _mm_shuffle_ps(amounts, amounts, _MM_SHUFFLE(3, 3, 3, 3))));
        return;
    }
    alignas(16) float amount[4];
    _mm_store_ps(amount, amounts);
    for (; reached; reached &= reached - 1)
    {
        const int lane = std::countr_zero(static_cast<uint32_t>(reached));
        AddToTexel(texels + lane * 4, _mm_mul_ps(colour, _mm_set1_ps(amount[lane])));
    }
}

// Calls visit(first texel, lanes in reach, their light) for the texels of a row that the light reaches.
template <class Visit>
void ForReachedTexels(const Falloff& falloff, int rowStart, int width, Visit&& visit)
{
    for (int column = 0; column < width; column += 4)
    {
        __m128 light;
        const int inRow = width - column >= 4 ? 0xF : (1 << (width - column)) - 1;
        if (const int reached = falloff.At4(column, light) & inRow) visit(rowStart + column, reached, light);
    }
}

// The samples of one style for the first `images` images.
inline void AddStyleTo(const Blocks& blocks, int images, const uint8_t* samples, int texels, float scale)
{
    const float* const exponents = &At<float>(g_engine, RvaExponents);
    const __m128 brightness = _mm_set1_ps(scale);
    const __m128i zero = _mm_setzero_si128();
    for (int image = 0; image < images; image++)
    {
        float* texel = blocks.Image(image);
        for (int i = 0; i < texels; i++, samples += 4, texel += 4)
        {
            int packed;
            memcpy(&packed, samples, sizeof packed);
            const __m128i bytes = _mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(packed), zero), zero);
            const __m128 exponent = _mm_set1_ps(exponents[static_cast<int8_t>(samples[3])]);
            AddToTexel(texel, _mm_mul_ps(_mm_mul_ps(_mm_cvtepi32_ps(bytes), exponent), brightness));
        }
    }
}

// The engine's function at E3480.
inline void AddStyleRewritten(const uint8_t* samples, int texels, float scale) { AddStyleTo(EngineBlocks(), Images, samples, texels, scale); }

// false: the light is a spot light that points away from the surface.
inline bool AddLightTo(const Blocks& blocks, const Lightmap& map, const char* light, const char* surface, const float* origin, float distanceSquared,
                       float radiusSquared)
{
    const float outerAngle = At<float>(light, LightOuterAngle);
    const float* const normal = At<const float*>(surface, lightmarks::surface::Plane);
    const bool spot = (outerAngle < 0.0f || outerAngle > 0.0f) && !(outerAngle >= HalfTurn);
    if (spot && Dot(&At<float>(light, LightDirection), normal) >= 0.0f) return false;

    Falloff falloff(light, map, origin, distanceSquared, radiusSquared);
    const __m128 colour = ColourOf(light);
    float* const block = blocks.Image(0);
    for (int row = 0; row < map.height; row++)
    {
        if (!falloff.StartRow(row)) continue;
        ForReachedTexels(falloff, row * map.width, map.width,
                         [&](int texel, int reached, __m128 amount) { AddToTexels(block + texel * 4, reached, colour, amount); });
    }
    return true;
}

// The engine's function at E3910.
inline bool AddLightRewritten(const char* light, const char* surface, const float* origin, float distanceSquared, float radiusSquared)
{
    const Lightmap map(surface);
    if (!map.texinfo) return g_shippedAddLight(light, surface, origin, distanceSquared, radiusSquared);
    return AddLightTo(EngineBlocks(), map, light, surface, origin, distanceSquared, radiusSquared);
}

// What a bumped surface's texels get of the light that falls on their row: the part along the surface's normal, and that of
// each bump direction after it.
struct RowShares
{
    __m128 normal;
    __m128 bump[BumpImages];
    bool lit[BumpImages];

    RowShares(const float* toLight, const float* surfaceNormal, const float* bumps)
    {
        const float along = Dot(toLight, surfaceNormal);
        normal = _mm_set1_ps(static_cast<double>(along) >= SmallestCosine ? along : GrazingLight);
        for (int i = 0; i < BumpImages; i++)
        {
            const float share = Dot(toLight, bumps + 3 * i);
            lit[i] = share > 0.0f;
            bump[i] = _mm_set1_ps(share);
        }
    }
};

inline void AddBumpedLightTo(const Blocks& blocks, const Lightmap& map, const char* light, const char* surface, const float* origin, float distanceSquared,
                             float radiusSquared, const float* bumps, const float* blockStart)
{
    // A spot light with a direction of length 1 shines along it everywhere.
    const float outerAngle = At<float>(light, LightOuterAngle);
    const float* const direction = &At<float>(light, LightDirection);
    const float lengthError = std::fabs(direction[0] * direction[0] + direction[1] * direction[1] + direction[2] * direction[2] - 1.0f);
    const bool oneDirection = (outerAngle < 0.0f || outerAngle > 0.0f) && !(static_cast<double>(lengthError) >= UnitLengthError);

    Falloff falloff(light, map, origin, distanceSquared, radiusSquared);
    const __m128 colour = ColourOf(light);
    const float* const normal = At<const float*>(surface, lightmarks::surface::Plane);
    const float* const down = map.Axis(1);
    const float unitsSquared = map.UnitsPerTexel() * map.UnitsPerTexel();
    NormalizeFn* const normalize = At<NormalizeFn*>(g_engine, RvaNormalize);
    const auto sharesOf = [&](int row)
    {
        float toLight[3];
        const float step = static_cast<float>(row) * unitsSquared;
        for (int axis = 0; axis < 3; axis++) toLight[axis] = oneDirection ? -direction[axis] : origin[axis] - (step * down[axis] + blockStart[axis]);
        if (!oneDirection) normalize(toLight);
        return RowShares(toLight, normal, bumps);
    };
    for (int row = 0; row < map.height; row++)
    {
        if (!falloff.StartRow(row)) continue;
        const RowShares shares = sharesOf(row);
        ForReachedTexels(falloff, row * map.width, map.width, [&](int texel, int reached, __m128 amount)
        {
            AddToTexels(blocks.Image(0) + texel * 4, reached, colour, amount);
            const __m128 onSurface = _mm_mul_ps(amount, shares.normal);
            for (int i = 0; i < BumpImages; i++)
                if (shares.lit[i]) AddToTexels(blocks.Image(1 + i) + texel * 4, reached, colour, _mm_mul_ps(shares.bump[i], onSurface));
        });
    }
}

// The engine's function at E4020.
inline void AddBumpedLightRewritten(const char* light, const char* surface, const float* origin, float distanceSquared, float radiusSquared, const float* bumps,
                                    const float* blockStart)
{
    const Lightmap map(surface);
    if (map.texinfo) AddBumpedLightTo(EngineBlocks(), map, light, surface, origin, distanceSquared, radiusSquared, bumps, blockStart);
    else g_shippedAddBumpedLight(light, surface, origin, distanceSquared, radiusSquared, bumps, blockStart);
}

inline enginepatch::Detour g_lightPatch, g_bumpedLightPatch;
inline enginepatch::Replacement g_stylePatch;

// Game thread, between frames: no block is being made.
inline const char* Remove()
{
    const char* why = nullptr;
    for (const char* const failed : { g_lightPatch.Remove(), g_bumpedLightPatch.Remove(), g_stylePatch.Remove() })
        if (failed) why = failed;
    return why;
}

// Game thread, between frames. nullptr when installed, else why not.
inline const char* Install(unsigned char* engine)
{
    g_engine = reinterpret_cast<char*>(engine);
    const char* why = g_lightPatch.Install(engine, AddLight, AddLightMoved, &AddLightRewritten, g_shippedAddLight);
    if (!why) why = g_bumpedLightPatch.Install(engine, AddBumpedLight, AddBumpedLightMoved, &AddBumpedLightRewritten, g_shippedAddBumpedLight);
    if (!why) why = g_stylePatch.Install(engine, AddStyle, reinterpret_cast<const void*>(&AddStyleRewritten));
    if (why) Remove();
    return why;
}
}
