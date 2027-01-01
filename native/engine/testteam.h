// For offline tests: the frame helpers of gthruster64_core.dll in the test's own process.
#pragma once
#include "../core/frameteam.h"

namespace testteam
{
inline frameteam::Team g_team;

// A core that has its helpers and nothing else. Call it once from the thread that will run the loops.
inline const G64Core* Start()
{
    static G64Core core = {};
    core.size = sizeof core;
    core.ProfId = [](const char*) { return -1; };
    core.TeamRun = [](const G64Loop* loop) { return g_team.Run(*loop); };
    core.TeamRead = [](G64TeamStats* stats) { g_team.Read(*stats); };
    g_team.Plan([](int, uint64_t) {}, [](const char*) {});
    g_team.StartHelpers();
    g_team.Begin();
    return &core;
}
}
