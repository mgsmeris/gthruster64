// The game thread's waits for another thread's job, offered to the idle work (docs/engine-frame.md, 5 and 12).
//
// The game thread waits for a job of the pool in three places, all through slot 0x58 of the thread
// pool, IThreadPool::YieldWait(CJob**, count, waitAll, timeout) (vstdlib.dll rva 89F0, in the
// CThreadPool vtable at 37268):
//   EndFrame     CMaterialSystem::EndFrame (materialsystem.dll 1ACE0): the render thread's job of the previous frame
//   QueueFlush   materialsystem.dll 1C820, "Render queue too large, flushing!": the same job, when a frame queued too much
//   AsyncServer  _Host_RunFrame (engine.dll 1CC720) scope "WaitForAsyncServer": the listen server's frame job
// That slot is replaced by a function that, for a call coming from one of the enabled places on
// the game thread, runs the wait inside engineframe::IdleWindow::Around, so the collector and any
// other idle work run while the game thread would otherwise sit. Every other call of the slot goes
// straight to the original. The idle work only takes the offer when the Lua state is outside Lua
// (gcworker::Offer), which also covers a flush that a Lua draw call causes.
//
// Not proved: that the wait itself never enters the client's Lua state. While the awaited job is not
// done, YieldWait (vstdlib 87B0, 8844 to 89AF) pops queued pool jobs and runs them on the waiting thread
// unless the pool's "own threads only" flag (+1B8h) is set; a job that reaches the client state from the
// game thread would run while the collector steps it. A lua_pcall into the client state takes the turn
// back first (gcworker::Reclaim, from PcallPre); a raw Lua API call by such a job is not covered. That is
// why every place is behind its own switch, off by default.
#pragma once
#include <windows.h>
#include <cstdint>

namespace renderwait
{
enum Site : unsigned { EndFrame = 1, QueueFlush = 2, AsyncServer = 4 };

struct Stats
{
    uint64_t waits, offers;                 // waits of the game thread in an enabled place; those that took an offer
    uint64_t waitsAt[3], offersAt[3];       // the same per place, in the order EndFrame, QueueFlush, AsyncServer
};

// nullptr when every site the places need is the known build, else why not. pool: the IThreadPool object
// (*g_pThreadPool). sites: a mask of Site; QueueFlush needs materialsystem, AsyncServer needs engine.
const char* CheckSites(const unsigned char* vstdlib, const unsigned char* materialsystem, const unsigned char* engine,
                       const void* pool, unsigned sites);

// Game thread, between frames, after engineframe::Install (the window is the frame loop's).
const char* Install(unsigned char* vstdlib, unsigned char* materialsystem, unsigned char* engine, void* pool, DWORD gameThread, unsigned sites);

// Game thread, between frames.
void Remove();

Stats ReadStats();
}
