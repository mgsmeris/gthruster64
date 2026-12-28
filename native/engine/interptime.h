// The interpolation time (client.dll 2060E0): every entity asks for it when it enters or leaves the view, and often between.
// It is the larger of cl_interp and cl_interp_ratio / cl_updaterate, and both variables are limited by the server's
// sv_client_min_interp_ratio and sv_client_max_interp_ratio in GetFloat functions of their own (205DD0, 205BA0). These
// variables hold their value as text, so one question ran the CRT's atof up to eleven times.
//
// The same reads and calculations with packets.h's ParseFloat, which gives atof's number. Nothing is kept: a variable
// that changes counts from the next question on, as before.
// The first question of all looks the variables up by name; until that has happened the shipped functions run.
#pragma once
#include "detour.h"
#include "packets.h"

namespace interptime
{
using enginepatch::FunctionSite;
using packets::At;

constexpr FunctionSite InterpTime = { 0x2060E0, 0x180, 0x1d154699af6d3b47ull };
constexpr FunctionSite InterpRatio = { 0x205BA0, 0x221, 0x0eb9401ee7b0e81full };   // cl_interp_ratio's GetFloat
constexpr FunctionSite InterpMinimum = { 0x205DD0, 0x2AA, 0xe1b27965b83b78a7ull };  // cl_interp's GetFloat
constexpr size_t InterpTimeMoved = 13, InterpRatioMoved = 6, InterpMinimumMoved = 6;

// Where each function keeps the variables it has looked up.
constexpr size_t RvaTimeUpdateRate = 0x9543E0;
constexpr size_t RvaRatioLowest = 0x954220, RvaRatioHighest = 0x954230;
constexpr size_t RvaMinimumUpdateRate = 0x954240, RvaMinimumRatio = 0x954250;
constexpr size_t RvaInterpVar = 0x8818E8, RvaInterpRatioVar = 0x8818F0;   // cl_interp and cl_interp_ratio
constexpr size_t SlotGetFloat = 0x90;

constexpr float NoLimit = -1;   // sv_client_min_interp_ratio: the client's settings count as they are

using TimeFn = float();
using GetFloatFn = float(const char* variable);
inline TimeFn* g_shippedTime;
inline GetFloatFn* g_shippedRatio;
inline GetFloatFn* g_shippedMinimum;

inline const char* Variable(size_t rva) { return At<const char*>(packets::g_client, rva); }

// ConVar::GetFloat of a variable without limits.
inline float Value(const char* variable)
{
    const char* const parent = At<const char*>(variable, packets::ConVarParent);
    const char* const text = packets::TextValue(parent);
    return text ? packets::ParseFloat(text) : At<float>(parent, packets::ConVarFloat);
}

// What a variable with a GetFloat of its own answers.
inline float LimitedValue(size_t rva)
{
    const char* const variable = Variable(rva);
    const auto functions = At<const char*>(variable, 0);
    return At<GetFloatFn*>(functions, SlotGetFloat)(variable);
}

// Comparisons with a NaN take the branch the shipped ones take: it counts as no limit, and never as the larger one.
inline bool Limits(float lowestRatio) { return lowestRatio < NoLimit || lowestRatio > NoLimit; }
inline float Larger(float setting, float other) { return setting > other ? setting : other; }

inline float Ratio(const char* variable)
{
    const char* const lowest = Variable(RvaRatioLowest);
    const char* const highest = Variable(RvaRatioHighest);
    if (!lowest || !highest) return g_shippedRatio(variable);
    const float smallest = Value(lowest);
    if (!Limits(smallest)) return Value(variable);
    const float largest = Value(highest);
    const float ratio = Larger(Value(variable), smallest);
    return ratio < largest ? ratio : largest;
}

inline float Minimum(const char* variable)
{
    const char* const updateRate = Variable(RvaMinimumUpdateRate);
    const char* const lowest = Variable(RvaMinimumRatio);
    if (!updateRate || !lowest) return g_shippedMinimum(variable);
    const float smallest = Value(lowest);
    if (!Limits(smallest)) return Value(variable);
    return Larger(Value(variable), smallest / Value(updateRate));
}

inline float Time()
{
    const char* const updateRate = Variable(RvaTimeUpdateRate);
    if (!updateRate) return g_shippedTime();
    const float interp = LimitedValue(RvaInterpVar);
    return Larger(interp, LimitedValue(RvaInterpRatioVar) / Value(updateRate));
}

inline enginepatch::Detour g_timePatch, g_ratioPatch, g_minimumPatch;

inline const char* Remove()
{
    const char* why = nullptr;
    for (enginepatch::Detour* patch : { &g_timePatch, &g_ratioPatch, &g_minimumPatch })
        if (const char* failed = patch->Remove()) why = failed;
    return why;
}

// All three or none.
inline const char* Install(unsigned char* client)
{
    if (const char* why = packets::BindNumbers(client)) return why;
    const char* why = g_timePatch.Install(client, InterpTime, InterpTimeMoved, &Time, g_shippedTime);
    if (!why) why = g_ratioPatch.Install(client, InterpRatio, InterpRatioMoved, &Ratio, g_shippedRatio);
    if (!why) why = g_minimumPatch.Install(client, InterpMinimum, InterpMinimumMoved, &Minimum, g_shippedMinimum);
    if (why) Remove();
    return why;
}
}
