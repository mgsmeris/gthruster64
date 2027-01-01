// gthruster64_core.dll: what every part of gThruster64 shares in one process (the in-game module and
// each replacement DLL): one log, one job scheduler, one frame profiler.
//
// The DLL exports a single function, G64CoreGet, that returns a table of plain C function pointers.
// A user loads the DLL by its full path (it sits next to gthruster64-ingame.dll, not in the game's
// folder) and keeps the table. The table only ever grows at its end; `size` tells a newer user which
// entries an older core has.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdarg>
#include <type_traits>

extern "C" {

enum G64Priority : int
{
    G64_FRAME = 0,      // needed for the frame being made: run before anything else
    G64_LOAD = 1,       // a load the player is waiting for
    G64_STREAM = 2,     // ahead-of-time work (streaming, prefetch)
    G64_PRIORITIES = 3
};

// A group of jobs to wait for. Zero-initialise; Submit adds one, a finished job takes one away.
struct G64Counter { volatile long pending; };

typedef void (*G64JobFn)(void* ctx);

// What the game thread itself read from files (a frame stands still meanwhile). Totals; ticks of QueryPerformanceCounter.
struct G64FileReads { uint64_t reads, bytes, ticks; };

// A loop over 0..count inside a frame, shared with the frame helpers (TeamRun). Every thread takes pieces of `step` items until
// none is left. thread: 0 is the caller, helpers are 1 to threads - 1, each number once per loop (for memory of its own).
// enter and leave, null if not needed, run once on every thread that takes part, around its pieces.
// The functions must not throw, call Lua or wait for the game thread; a helper has the caller's floating-point mode.
struct G64Loop
{
    void (*body)(void* ctx, uint32_t from, uint32_t to, int thread);
    void (*enter)(void* ctx, int thread);
    void (*leave)(void* ctx, int thread);
    void* ctx;
    uint32_t count, step;
    int threads;                // at most this many, the caller among them
    int profId;                 // the scope the helpers' time is counted under (ProfId); -1: none
};

struct G64TeamStats
{
    int helpers, asleep;        // threads there are, and how many of them sleep now
    bool haltingWait;           // the processor can halt until a loop is announced; otherwise helpers that are awake spin
    uint64_t loops, helped;     // loops offered to the helpers, and those at least one helper joined
    uint64_t wakes;
};

struct G64Core
{
    uint32_t size;                                        // sizeof(G64Core) of the core that filled it

    // ---- log: one line per call, timestamped when called, written by the core's writer thread
    bool (*LogOpen)(const wchar_t* path);                 // first call wins; true once the log has a file
    void (*Log)(const char* fmt, ...);
    void (*LogV)(const char* fmt, va_list ap);
    void (*LogFlush)();                                   // returns when every line logged so far is on disk

    // ---- jobs
    int  (*Workers)();                                    // worker threads (logical processors - 2, at least 1)
    void (*Submit)(G64JobFn fn, void* ctx, G64Priority prio, G64Counter* done);
    // Waits until done->pending is 0. While waiting, the caller runs queued jobs of priority
    // `help` or more urgent (G64_FRAME only for a frame wait), so a wait never sits idle on work it
    // is waiting for, and a frame wait never picks up a long streaming job.
    void (*Wait)(G64Counter* done, G64Priority help);

    // ---- frame profiler
    int  (*ProfId)(const char* name);                     // a scope name's id (same name, same id); -1 when full
    void (*ProfAdd)(int id, uint64_t ticks);              // ticks (QueryPerformanceCounter) of one scope on this thread
    void (*ProfNameThread)(const char* name);             // how this thread appears in slow-frame reports (first name stays)
    // The game thread calls this once per frame with the frame's time. A frame of `slowMs` or more
    // logs every thread's scopes since the previous mark, largest first.
    void (*ProfFrame)(double frameMs, double slowMs);

    // Writes every queued line without taking the writer's lock. Only for process exit, when every
    // other thread is gone (DLL_PROCESS_DETACH with a non-null reserved).
    void (*LogExitDrain)();

    // ---- patches in effect: what the in-game module has actually installed in the game's own DLLs, for a
    // replacement DLL whose behaviour must follow it (an option switched on whose patch was refused is not set).
    void (*SetPatchState)(uint32_t bit, bool installed);
    uint32_t (*PatchState)();                            // the G64Patch bits set now; any thread

    // ---- file reads of the game thread, for the session recorder. The module names the thread; nothing counts before that.
    void (*SetGameThread)(unsigned long threadId);
    bool (*OnGameThread)();
    void (*CountGameRead)(uint64_t bytes, uint64_t ticks);   // game thread
    void (*GameReads)(G64FileReads* totals);                 // game thread

    // ---- frame helpers (frameteam.h): one short loop of the game thread shared with a few threads, without the cost of Submit.
    // The caller works along and waits only for helpers that have begun. From another thread than the game thread, from
    // inside a loop and on computers with fewer than five cores the caller runs the loop alone, in the same pieces.
    int  (*TeamThreads)();                                // most threads a loop can have, the caller among them. Starts the helpers
    int  (*TeamRun)(const G64Loop* loop);                 // returns how many helpers took part
    // Game thread. Between begin and end of a frame helpers wait awake if one of the last frames used them; otherwise they sleep,
    // and a loop wakes them once it proves long enough. At rest (menu, load, window in the background) no frame keeps them awake.
    void (*TeamFrameBegin)();
    void (*TeamFrameEnd)();
    void (*TeamRest)(bool rest);
    void (*TeamPlace)();                                  // after the game thread was given CPU sets: the helpers take other cores
    void (*TeamRead)(G64TeamStats* stats);                // any thread
};

enum G64Patch : uint32_t
{
    G64_PATCH_FAR_VIEW = 1u,    // client.dll's far plane and distance fades are rewritten (farview.h)
};

// Users find it with GetProcAddress(core, "G64CoreGet").
typedef const G64Core* (*G64CoreGetFn)();

}  // extern "C"

inline bool G64HasTeam(const G64Core* core)
{
    return core && core->size >= offsetof(G64Core, TeamRead) + sizeof core->TeamRead;
}

// body(from, to, thread) for 0..count; alone where the core has no team.
template <class Body>
void G64ShareLoop(const G64Core* core, uint32_t count, uint32_t step, int threads, int profId, Body&& body)
{
    using BodyType = std::remove_reference_t<Body>;
    const G64Loop loop{ [](void* ctx, uint32_t from, uint32_t to, int thread) { (*static_cast<BodyType*>(ctx))(from, to, thread); },
                        nullptr, nullptr, const_cast<std::remove_const_t<BodyType>*>(&body), count, step, threads, profId };
    if (G64HasTeam(core)) core->TeamRun(&loop);
    else if (count) body(0u, count, 0);
}
