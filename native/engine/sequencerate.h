// How fast a sequence plays, in cycles per second (client.dll 190E40, Studio_CPS). Every animated entity asks for it every frame
// when its animation is advanced (19DB10).
//
// A sequence is a grid of animations, and two pose parameters choose the four that are blended (192AC0). The shipped code works out
// both parameters and looks up all four animations, although a sequence with one animation has no parameter and an animation of
// weight 0 does not count. The rewrite asks for the parameters a sequence has and for the animations that count, each one once. The
// weights and the sum are worked out in the shipped order, so the rate is the same to the last bit. Nothing is kept between two
// calls: a model can be loaded again at any time. Bone setup on workers calls this too.
//
// Not reproduced: a damaged model that names an animation it does not have gets the engine's warning only when that one counts.
#pragma once
#include "detour.h"

namespace sequencerate
{
using enginepatch::At;
using enginepatch::FunctionSite;

constexpr FunctionSite RateSite = { 0x190E40, 0xEF, 0xedd02a2f4c729eb3ull };
constexpr FunctionSite Inlined[] = {
    { 0x192AC0, 0x2D3, 0x5e05ee3c9ce72c56ull },   // the four animations and their weights
    { 0x2DFC10, 0x17, 0x0294bf00aeee49cfull },    // the number of sequences
    { 0x2DFC60, 0x8A, 0x42d69f644ab4e958ull },    // a sequence's own number of a parameter to the model's: NoParameter stays that
};
constexpr FunctionSite PoseSetting = { 0x191E00, 0x2F6, 0xef684ff580b956f9ull };         // where a pose parameter lies on one axis of the grid
constexpr FunctionSite SharedAnimation = { 0x2E1590, 0xE0, 0xe1c6b1286ebba551ull };      // a sequence's own number of an animation to the model's
constexpr FunctionSite AnimationAt = { 0x2E1BD0, 0xB9, 0x7eb036e96c8e14b9ull };

struct Model;   // CStudioHdr
constexpr size_t ModelHeader = 0x00, ModelShared = 0x08;       // studiohdr_t, and the merged list of a model that includes others
constexpr size_t HeaderSequenceCount = 0xBC, SharedSequenceCount = 0x20;

constexpr int Axes = 2, NoParameter = -1, NoAnimation = -1;
namespace sequence   // mstudioseqdesc_t
{
constexpr size_t Animations = 0x3C, GridSize = 0x44, Parameters = 0x4C;
}
namespace animation   // mstudioanimdesc_t
{
constexpr size_t FramesPerSecond = 0x08, FrameCount = 0x10;
}

using PoseSettingFn = void(const Model*, const float* parameters, const char* sequence, int sequenceIndex, int axis, float* setting, int* cell);
using SharedAnimationFn = int(const Model*, int sequenceIndex, int animation);
using AnimationAtFn = const char*(const Model*, int animation);

inline unsigned char* g_client;

inline int SequenceCount(const Model* model)
{
    const char* const shared = At<const char*>(model, ModelShared);
    return shared ? At<int>(shared, SharedSequenceCount) : At<int>(At<const char*>(model, ModelHeader), HeaderSequenceCount);
}

inline float RateOf(const Model* model, int sequenceIndex, int animationOfSequence)
{
    const int index = reinterpret_cast<SharedAnimationFn*>(g_client + SharedAnimation.rva)(model, sequenceIndex, animationOfSequence);
    const char* const description = reinterpret_cast<AnimationAtFn*>(g_client + AnimationAt.rva)(model, index);
    const int frames = At<int>(description, animation::FrameCount);
    return frames > 1 ? At<float>(description, animation::FramesPerSecond) / static_cast<float>(frames - 1) : 0.0f;
}

inline float Rate(const Model* model, const char* description, int sequenceIndex, const float* parameters)
{
    if (!model || sequenceIndex < 0 || sequenceIndex >= SequenceCount(model)) return 0.0f;
    const int* const size = &At<int>(description, sequence::GridSize);
    float setting[Axes] = {};
    int cell[Axes] = {};
    for (int axis = 0; axis < Axes; axis++)
        if (At<int>(description, sequence::Parameters + axis * sizeof(int)) != NoParameter)
            reinterpret_cast<PoseSettingFn*>(g_client + PoseSetting.rva)(model, parameters, description, sequenceIndex, axis, &setting[axis], &cell[axis]);

    const float rest[Axes] = { 1.0f - setting[0], 1.0f - setting[1] };
    const float weights[] = { rest[0] * rest[1], rest[1] * setting[0], rest[0] * setting[1], setting[1] * setting[0] };
    const short* const animations = &At<short>(description, At<int>(description, sequence::Animations));
    float total = 0.0f, rate = 0.0f;
    int rated = NoAnimation;   // the animation `rate` belongs to
    for (int corner = 0; corner < 4; corner++)
    {
        if (!(weights[corner] > 0)) continue;
        const int column = cell[0] + (corner & 1), row = cell[1] + (corner >> 1);
        const int animationOfSequence = animations[(row < size[1] ? row : size[1] - 1) * size[0] + (column < size[0] ? column : size[0] - 1)];
        if (animationOfSequence != rated || rated == NoAnimation) rate = RateOf(model, sequenceIndex, animationOfSequence);
        rated = animationOfSequence;
        total += rate * weights[corner];
    }
    return total;
}

inline enginepatch::Replacement g_patch;

// Game thread, between frames: no thread sets up bones. nullptr when installed, else why not.
inline const char* Install(unsigned char* client)
{
    if (g_patch.Installed()) return "already installed";
    for (const FunctionSite& site : Inlined)
        if (!enginepatch::MatchesBuild(client, site)) return "a function it stands for differs from the known build";
    for (const FunctionSite& site : { PoseSetting, SharedAnimation, AnimationAt })
        if (!enginepatch::MatchesBuild(client, site)) return "a function it calls differs from the known build";
    g_client = client;
    return g_patch.Install(client, RateSite, reinterpret_cast<const void*>(&Rate));
}
}
