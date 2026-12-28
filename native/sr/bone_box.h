// The box that holds an animated model in any pose, for the test against the occluders (StudioRenderFront::entityHiddenByOccluders).
//
// A bone puts a vertex within its reach of the bone's origin: the reach in the pose of the model file (model_data.h), longer by what the
// flexes can add, times the most the bone's matrix lengthens a vector. Asked for every animated model in view, so four bones at a time.
#pragma once
#include "bone_matrix.h"

#include <cfloat>
#include <cstddef>
#include <cstring>
#include <emmintrin.h>
#include <span>

namespace sr {

// The largest magnitude among `weights`, at least `least`. A weight that is not a number does not count.
inline float largestMagnitude(std::span<const float> weights, float least) {
    const __m128 magnitude = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    __m128 largest = _mm_set1_ps(least);
    size_t i = 0;
    // The operand order matters: MAXPS answers its second one when either is not a number.
    for (; i + 4 <= weights.size(); i += 4) largest = _mm_max_ps(_mm_and_ps(_mm_loadu_ps(weights.data() + i), magnitude), largest);
    for (; i < weights.size(); ++i) largest = _mm_max_ps(_mm_and_ps(_mm_set1_ps(weights[i]), magnitude), largest);
    largest = _mm_max_ps(largest, _mm_movehl_ps(largest, largest));
    return _mm_cvtss_f32(_mm_max_ss(largest, _mm_shuffle_ps(largest, largest, 1)));
}

struct BoneBox {
    float low[3], high[3];
};

namespace bonebox {

struct Sides {
    __m128 low[3], high[3];
};

inline __m128 choose(__m128 mask, __m128 yes, __m128 no) { return _mm_or_ps(_mm_and_ps(mask, yes), _mm_andnot_ps(mask, no)); }

// The most each of four matrices lengthens any vector: its longest column when the columns are square to each other (a turn and a scale),
// else the root of the sum of their squares, which is never less. Not a number for a matrix that holds one. `m[row][column]`.
inline __m128 largestStretch(const __m128 (&m)[3][4]) {
    const auto product = [&](int a, int b) {
        return _mm_add_ps(_mm_add_ps(_mm_mul_ps(m[0][a], m[0][b]), _mm_mul_ps(m[1][a], m[1][b])), _mm_mul_ps(m[2][a], m[2][b]));
    };
    const __m128 magnitude = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    const auto skew = [&](int a, int b) { return _mm_and_ps(product(a, b), magnitude); };
    const __m128 kSquare = _mm_set1_ps(1e-3f), kRounding = _mm_set1_ps(1.002f);
    const __m128 x = product(0, 0), y = product(1, 1), z = product(2, 2);
    const __m128 largest = _mm_max_ps(z, _mm_max_ps(y, x));
    const __m128 most = _mm_max_ps(skew(1, 2), _mm_max_ps(skew(0, 2), skew(0, 1)));
    const __m128 sum = _mm_add_ps(_mm_add_ps(x, y), z);
    const __m128 square = _mm_and_ps(_mm_cmple_ps(most, _mm_mul_ps(kSquare, largest)), _mm_cmpord_ps(sum, sum));
    return _mm_sqrt_ps(choose(square, _mm_mul_ps(largest, kRounding), sum));
}

// Widens `sides` by four bones. False when one that moves a vertex is not finite.
inline bool widen(const BoneMatrix* bones, const float* reach, const float* flexReach, __m128 flex, Sides* sides) {
    __m128 m[3][4];
    for (int row = 0; row < 3; ++row) {
        for (int bone = 0; bone < 4; ++bone) m[row][bone] = _mm_loadu_ps(bones[bone].m[row]);
        _MM_TRANSPOSE4_PS(m[row][0], m[row][1], m[row][2], m[row][3]);
    }
    const __m128 ownReach = _mm_loadu_ps(reach);
    const __m128 movesVertices = _mm_cmpnlt_ps(ownReach, _mm_setzero_ps());
    const __m128 length = _mm_mul_ps(_mm_add_ps(ownReach, _mm_mul_ps(flex, _mm_loadu_ps(flexReach))), largestStretch(m));

    const __m128 magnitude = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)), most = _mm_set1_ps(FLT_MAX);
    const auto isFinite = [&](__m128 value) { return _mm_cmple_ps(_mm_and_ps(value, magnitude), most); };
    const __m128 finite = _mm_and_ps(_mm_and_ps(isFinite(length), isFinite(m[0][3])), _mm_and_ps(isFinite(m[1][3]), isFinite(m[2][3])));
    if (_mm_movemask_ps(_mm_andnot_ps(finite, movesVertices))) return false;

    const __m128 least = _mm_set1_ps(-FLT_MAX);
    for (int axis = 0; axis < 3; ++axis) {
        sides->low[axis] = _mm_min_ps(choose(movesVertices, _mm_sub_ps(m[axis][3], length), most), sides->low[axis]);
        sides->high[axis] = _mm_max_ps(choose(movesVertices, _mm_add_ps(m[axis][3], length), least), sides->high[axis]);
    }
    return true;
}

}   // namespace bonebox

// `reach` and `flexReach` by bone, the first below 0 for a bone that moves no vertex: that one may hold anything. `flex` is the largest
// weight of the draw's flexes. False when there is no such box: no bone moves a vertex, or one that does is not finite.
inline bool boxOfBones(const BoneMatrix* bones, std::span<const float> reach, std::span<const float> flexReach, float flex, BoneBox* box) {
    bonebox::Sides sides;
    for (__m128& side : sides.low) side = _mm_set1_ps(FLT_MAX);
    for (__m128& side : sides.high) side = _mm_set1_ps(-FLT_MAX);
    const __m128 flexes = _mm_set1_ps(flex);
    const size_t whole = reach.size() & ~size_t{3}, rest = reach.size() - whole;
    for (size_t i = 0; i < whole; i += 4)
        if (!bonebox::widen(bones + i, reach.data() + i, flexReach.data() + i, flexes, &sides)) return false;
    if (rest) {
        BoneMatrix lastBones[4] = {};
        float lastReach[4] = {-1.0f, -1.0f, -1.0f, -1.0f}, lastFlexReach[4] = {};
        std::memcpy(lastBones, bones + whole, rest * sizeof(BoneMatrix));
        std::memcpy(lastReach, reach.data() + whole, rest * sizeof(float));
        std::memcpy(lastFlexReach, flexReach.data() + whole, rest * sizeof(float));
        if (!bonebox::widen(lastBones, lastReach, lastFlexReach, flexes, &sides)) return false;
    }
    for (int axis = 0; axis < 3; ++axis) {
        alignas(16) float low[4], high[4];
        _mm_store_ps(low, sides.low[axis]);
        _mm_store_ps(high, sides.high[axis]);
        box->low[axis] = low[0];
        box->high[axis] = high[0];
        for (int bone = 1; bone < 4; ++bone) {
            if (low[bone] < box->low[axis]) box->low[axis] = low[bone];
            if (box->high[axis] < high[bone]) box->high[axis] = high[bone];
        }
    }
    return box->low[0] <= box->high[0];
}

}   // namespace sr
