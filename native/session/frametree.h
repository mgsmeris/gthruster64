// One frame of the engine profiler's tree (vprofrec.h) as the recorder wants it: the time of each stage, and for slow frames the
// scopes themselves. Runs on the profiler's worker.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include "../vprofrec.h"
#include "format.h"
#include "recorder.h"
#include "stages.h"

namespace session
{
// vprofrec::Observer::classify
inline void ClassifyScope(const char* name, uint8_t around, uint8_t& stage, uint8_t& counted)
{
    const ScopeKind kind = KindOf(name, Stage(around));
    stage = uint8_t(kind.stage);
    counted = uint8_t(kind.counted);
}

// The scope around `n` that was used in the frame too; the root at last.
inline const vprofrec::Node* ScopeAround(const vprofrec::Node* n, uint32_t frame)
{
    const vprofrec::Node* p = n->parent;
    while (p->parent && p->frame != frame) p = p->parent;
    return p;
}
inline bool InFrame(const vprofrec::Node* n, uint32_t frame) { return n->parent && n->frame == frame; }

// Every scope's time counts for its own stage and is taken from the one around it, so the stages add up to the frame.
inline StageTimes StagesOf(uint32_t number, uint64_t ticks, const vprofrec::Node* lastUsed)
{
    StageTimes t{};
    t.number = number;
    t.ticks[size_t(Stage::Unnamed)] = int64_t(ticks);
    for (const vprofrec::Node* s = lastUsed; s; s = s->usedBefore)
    {
        if (!InFrame(s, number)) continue;
        t.ticks[s->stage] += int64_t(s->ticks);
        t.ticks[ScopeAround(s, number)->stage] -= int64_t(s->ticks);
        t.scopes += s->calls;
        t.counted[s->counted] += s->calls;
    }
    return t;
}

// vprofrec::Observer::scopeAt: a scope of no stage of its own goes by the nearest one around it that was named.
struct OpenScope
{
    const char* name;
    uint8_t stage;
};
inline OpenScope OpenScopeOf(const vprofrec::Node* open)
{
    if (!open) return { "", UnknownStage };
    return { open->name, open->parent ? open->stage : uint8_t(Stage::Unnamed) };
}

// The frame's scopes of at least a thousandth of it, each after the one around it. Returns how many.
inline size_t ScopesOf(uint32_t number, uint64_t ticks, const vprofrec::Node* lastUsed, ScopeTime (&out)[MaxScopesOfFrame])
{
    constexpr uint64_t LeastShare = 1000;
    static const vprofrec::Node* used[MaxScopesOfFrame];        // the worker's
    size_t n = 0;
    for (const vprofrec::Node* s = lastUsed; s && n < MaxScopesOfFrame; s = s->usedBefore)
        if (InFrame(s, number) && s->ticks * LeastShare >= ticks) used[n++] = s;
    std::reverse(used, used + n);       // first used first: a scope is entered after the one around it
    for (size_t i = 0; i < n; i++)
    {
        const auto at = std::find(used, used + i, ScopeAround(used[i], number));
        out[i] = { used[i]->name, at == used + i ? -1 : int32_t(at - used), Stage(used[i]->stage), used[i]->calls, used[i]->ticks };
    }
    return n;
}
}
