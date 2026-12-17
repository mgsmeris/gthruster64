// The game thread's wait for the render thread, offered to the idle work (docs/engine-frame.md, 5).
//
// At the end of the render frame CMaterialSystem::EndFrame (materialsystem.dll rva 1ACE0) waits
// for the job of the previous frame, which the render thread is running: it calls slot 0x58 of the
// thread pool, IThreadPool::YieldWait(CJob**, count, waitAll, timeout) (vstdlib.dll rva 89F0, in
// the CThreadPool vtable at 37268). That slot is replaced by a function that, for a call coming
// from EndFrame on the game thread, runs the wait inside engineframe::IdleWindow::Around, so the
// collector and any other idle work run while the game thread would otherwise sit. Every other
// call of the slot goes straight to the original.
#pragma once
#include <windows.h>
#include <cstdint>

namespace renderwait
{
struct Stats
{
    uint64_t waits, offers;     // waits of the game thread in EndFrame; those that took an offer
};

// nullptr when every site is the known build, else why not. pool: the IThreadPool object (*g_pThreadPool).
const char* CheckSites(const unsigned char* vstdlib, const unsigned char* materialsystem, const void* pool);

// Game thread, between frames, after engineframe::Install (the window is the frame loop's).
const char* Install(unsigned char* vstdlib, unsigned char* materialsystem, void* pool, DWORD gameThread);

// Game thread, between frames.
void Remove();

Stats ReadStats();
}
