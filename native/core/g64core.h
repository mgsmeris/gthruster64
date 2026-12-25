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
};

enum G64Patch : uint32_t
{
    G64_PATCH_FAR_VIEW = 1u,    // client.dll's far plane and distance fades are rewritten (farview.h)
};

// Users find it with GetProcAddress(core, "G64CoreGet").
typedef const G64Core* (*G64CoreGetFn)();

}  // extern "C"
