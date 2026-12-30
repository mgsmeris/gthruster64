// Records every session of play: from the moment a map is loaded or a server joined until it is left, one file (session/format.h)
// in the `sessions` folder, one row per frame, with nothing for the player to do. Option session_recording.
//
//   game thread    EndOfFrame, once per frame, from the engine profiler's frame mark: copies running totals into a ring
//   profiler's     TreeOfFrame: the frame's time per stage, and the scopes of a frame that was slow (vprofrec.h's worker thread,
//   worker         which rebuilds the scopes anyway)
//   render thread  one record per Present, in g64render.dll (render/frame_records.h)
//   sampler        stacks of the game's threads while a frame runs long, and of the game thread now and then (session/sampler.h)
//   worker         puts the parts of a frame together, finds the slow ones, writes the file
//
// Every source of figures works or fails on its own (session/sources.h): the file and the log say which did, and why not.
//
// The game and the render thread never wait, allocate or touch a file here; a full ring loses an entry, and the file says how many.
// Nothing is sent anywhere, and the file holds no names of players, no SteamIDs, no chat and no server name or address (a salted hash
// of the address tells two sessions on one server apart from two servers).
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include "../luacost_rows.h"
#include "../render/frame_records.h"
#include "sources.h"
#include "stages.h"

namespace session
{
// Running totals and states the game thread reads at the end of a frame. Totals only ever grow; the recorder takes differences.
struct FrameTotals
{
    uint64_t gcStep, gcFull, gcMark, gcSweep, gcFinalize;   // __rdtsc ticks
    uint64_t luaBytes;
    uint64_t fileOps, fileBytes, fileTicks;                 // QueryPerformanceCounter ticks
    uint64_t netIn, netOut;
    uint64_t entityPackets, entityUpdates;
    uint64_t queueFrames;           // frames our render queue has closed
    unsigned long renderThread;     // 0: none
    uint64_t waitedForRender, waitedForLimiter;             // __rdtsc ticks, measured apart from the profiler's scopes
    bool limiterKnown;              // the limiter's wait would be seen if there were one
    bool queueKnown;                // our material system draws
    bool menuOpen;
};

enum class PlayState : uint8_t { Unknown, Menu, Loading, Playing };

// What changes slowly; asked for once a second, and at once when the state or the map changes.
struct Surroundings
{
    PlayState state;
    char map[64];
    char address[64];               // of the server, for the hash only: never written. "" on a local game
    uint32_t tickRate, pingMs, players, maxPlayers, entities, npcs, props;
    int32_t place[3];               // in steps of PlaceStep units
    uint64_t luaHeapBytes;
};

// The game, as the recorder sees it. EndOfFrame calls all of them on the game thread, between frames; none may block.
struct GameSource
{
    void (*totals)(FrameTotals& out);
    PlayState (*state)(char (&map)[64]);
    void (*surroundings)(Surroundings& out);        // state and map are filled in already
};

// The Lua cost recorder (luacost.h); null members: there is none.
struct LuaSource
{
    void (*endFrame)();
    uint32_t (*frameRows)(luacost::Row* out, uint32_t capacity);
    uint32_t (*snapshot)(luacost::Row* out, uint32_t capacity, bool resetWorst);
    uint32_t (*generation)();
    void (*rest)(bool resting);     // game thread: no session can take its samples for now (the menu), or it can again; may be null
};

struct RenderSource
{
    G64RenderTakeFramesFn takeFrames;               // null: another renderer draws
    G64RenderGpuPassesFn gpuPasses;
};

struct Settings
{
    std::wstring folder;            // with a closing backslash; made when it is missing
    std::wstring gameRoot;          // module paths are written relative to it
    std::string info;               // "key=value" lines for every file: version, build, options in use
    double ticksPerMs = 0;          // __rdtsc
    GameSource game{};
    LuaSource lua{};                // all null: no Lua rows
    bool (*inFront)() = nullptr;    // worker: whether the game's window has the focus
    // Sampler: up to `capacity` return addresses of a thread, innermost first, stopping it only while its stack is copied.
    // `stoppedTicks`: how long it stood still, from before it was suspended until after it was resumed.
    int (*stackOf)(void* thread, uint64_t* out, int capacity, uint64_t* stoppedTicks) = nullptr;
    void (*log)(const char* fmt, ...) = nullptr;
    uint64_t folderLimit = 1ull << 30;
};

class Recorder;
struct DeleteRecorder { void operator()(Recorder* r) const; };
using RecorderPtr = std::unique_ptr<Recorder, DeleteRecorder>;

// Any thread. Starts the worker; the first file is made with the first frame of a map.
RecorderPtr StartRecorder(const Settings& settings);

// Game thread, at the end of frame `number`, which ended at `time` (__rdtsc).
void EndOfFrame(Recorder& r, uint32_t number, uint64_t time);

// One scope of a frame, for TreeOfFrame.
struct ScopeTime
{
    const char* name;               // stays valid for the process
    int32_t parent;                 // place among the scopes, -1: the frame
    Stage stage;
    uint32_t calls;
    uint64_t ticks;
};
struct StageTimes
{
    uint32_t number;
    uint32_t scopes;                // opened in the frame
    int64_t ticks[StageCount];
    uint32_t counted[CountedCount];
};
// The profiler's worker, once per frame, in order. SlowFrom: a frame of that many ticks or more wants its scopes too.
void TreeOfFrame(Recorder& r, const StageTimes& times);
uint64_t SlowFromTicks(const Recorder& r);
constexpr size_t MaxScopesOfFrame = 1024;
void ScopesOfFrame(Recorder& r, uint32_t number, const ScopeTime* scopes, size_t count);

// Any thread: why nothing will come from a source; null: nothing stands in its way. `reason` is kept, not copied.
void Refuse(Recorder& r, Source source, const char* reason);

// The profiler's worker: the next moment of which the game thread's innermost scope is wanted, ~0: none; and the answer
// (UnknownStage: it cannot be told). `name` stays valid for the process.
uint64_t NextMoment(Recorder& r);
void ScopeAt(Recorder& r, uint64_t moment, const char* name, uint8_t stage);

// Any thread, once: the renderer to ask for its frames.
void SetRenderer(Recorder& r, const RenderSource& source);

// Any thread: the player pressed the marker key.
void Mark(Recorder& r);
// Any thread, also from an exception handler: writes what there is soon, for a game that may be about to end.
void HurryUp(Recorder& r);
// How long the sampler has kept the game thread stopped so far, __rdtsc ticks. Any thread.
uint64_t StoppedTicks(const Recorder& r);
// Whether a file is open. Any thread.
bool Recording(const Recorder& r);
// Whether a file could not be made or written: nothing more is recorded for this start of the game. Any thread.
bool Failed(const Recorder& r);
// DLL_PROCESS_DETACH at process exit, when every other thread is gone: writes the rest, unless the worker was stopped in the middle.
void FinishAtExit(Recorder& r);
}
