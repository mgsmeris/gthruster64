// What a session is put together from. Each source works or fails on its own; the recorder says of every one, in the log and in the
// file, whether anything came from it, and if not why, so that a missing figure is never read as zero.
#pragma once
#include <cstddef>
#include <cstdint>

namespace session
{
enum class Source : uint8_t
{
    Stages, RenderWait, LimiterWait, Presents, GpuTime, GpuPasses, Network, EntityUpdates, EntityCounts, Place, TickRate, MenuState,
    LuaRows, LuaMemory, Collector, FileReads, Stacks, MarkerKey,
    Count
};
constexpr size_t SourceCount = size_t(Source::Count);

// In the file: the state a source was in when it was looked at.
enum class SourceState : uint8_t { Working = 1, Empty = 2, Refused = 3 };
inline const char* NameOf(SourceState s) { return s == SourceState::Working ? "working" : s == SourceState::Empty ? "empty" : "refused"; }

struct SourceText
{
    const char* name;           // in the file
    const char* label;          // in the log and the report
    const char* whyEmpty;       // what it means that nothing came
};
inline const SourceText& TextOf(Source s)
{
    static constexpr SourceText texts[] = {
        { "stages", "stages of the frame (engine profiler)", "no frame came with its scopes" },
        { "wait_render", "game thread's wait for the render thread", "the game thread never waited for it" },
        { "wait_limiter", "frame limiter's wait", "the limiter held no frame back" },
        { "presents", "render thread's record per frame", "the renderer handed over no frame" },
        { "gpu_time", "graphics card's time per frame", "no frame came back with a time" },
        { "gpu_passes", "graphics card's time per kind of work", "no frame was timed in detail" },
        { "network", "network traffic", "no bytes: a game of one's own, or not connected" },
        { "entity_updates", "entity updates from the server", "the server sent none" },
        { "entity_counts", "players, entities, NPCs and props", "none were counted" },
        { "place", "the player's place", "it was the map's origin, or there is no player" },
        { "tick_rate", "the server's tick rate", "the client had no clock" },
        { "menu_state", "whether the menu is open", "" },
        { "lua_rows", "Lua by hook, file and function", "no Lua was seen running" },
        { "lua_memory", "memory Lua asks for", "Lua asked for none" },
        { "collector", "Lua's garbage collection", "it did not run" },
        { "files", "files read on the game thread", "none were read" },
        { "stacks", "stacks of the game thread", "none could be taken" },
        { "marker_key", "marker key F9", "" } };
    static_assert(sizeof texts / sizeof *texts == SourceCount);
    return texts[size_t(s)];
}
}
