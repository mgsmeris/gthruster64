# Engine frame (A4, option `engine_frame`)

Addresses are rvas in the installed engine.dll (sha256 `f65f5e99a05677b83fa80ded5e6426614ab158f66b5f6a04875467e93df52a1d`),
read with REA (Ghidra image base 180000000, so rva 22BF70 is address 18022BF70). Code: `gthruster64/native/engine/frame.h`,
`frame.cpp`; test: `engine/frametest.cpp` (`obj\engineframetest.exe`).

## 1. The map

### CEngine::Frame, rva 22BF70, 488h bytes (client path)

`this` is the CEngine object. Fields used: +0Ch state, +10h next state, +18h current time (double), +20h previous time (double),
+28h frame time (float), +2Ch minimum frame time (float).

| Step | What | Where |
|---|---|---|
| 1 | First call only (previous time 0): `FilterTime(this, 0)`, previous = Plat_FloatTime() - minFrameTime | 22BFA9 |
| 2 | Limiter loop: current = Plat_FloatTime(); frame time = current - previous (a negative value becomes the double at 8ACFF8); `CEngine::FilterTime` (22BC80) says whether the frame is due | 22BFF0 to 22C02C |
| 3 | Not due, client path: `ms = (int)((min - frameTime) * 1000 - 2.25f)`; below 0 spins, above 200 sleeps 200, above 0 sleeps `ThreadSleep(ms)` (import slot 398C90, the two calls at 22C194 and 22C1A7); the dedicated server uses a convar for the margin | 22C132 to 22C1AD |
| 4 | `fs_report_sync_opens` handling (a diagnostic switch; our loop does not run it) | 22C1B2 to 22C2C4 |
| 5 | `232E20(frameTime)` VProf frame end and spike report | 22C2C9 |
| 6 | Client only: `7D1A0(0)`, which calls slot 35 (+118h) of the object at 611D00 | 22C2D7 |
| 7 | `232D70()` VProf mark; `ETWRenderFrameMark` (import 3989D0) | 22C2DE to 22C2EA |
| 8 | Opens the VProf scope "CEngine::Frame" / "Unaccounted" when the profiler is running (import 398C58 object, depth at +100Ch) | 22C2F0 to 22C31F |
| 9 | State 1, 2 or 3: `1DCD80(frameTime)` = CHostState::FrameUpdate | 22C325 to 22C33E |
| 10 | If next state differs: state = next; for next 2 or 3 call vtable slot 9 (+48h) of the engine with 1 or 2 | 22C346 to 22C36A |
| 11 | Closes the VProf scope; previous time = current time | 22C36D to 22C39E |

### The host frame behind step 9

```
1DCD80  HostState_Frame(frameTime)            -> 1DC760 CHostState::FrameUpdate(&state at 8B0150)
1DC760  state switch: 0 NewGame, 1 LoadGame, 2 ChangeLevelSP, 3 ChangeLevelMP,
        4 Run -> 1DD610, 5 GameShutdown, 6 Shutdown, 7 Restart
1DD610  clamps the frame time while a level change is pending, calls
1CAB50  Host_RunFrame(frameTime)               -> 1CC720 _Host_RunFrame
1CC720  _Host_RunFrame:
          Sleep(host_sleep) / host_timescale bookkeeping, 1C7F10 time setup
          number of simulation ticks from the accumulated time
          loop over ticks:
            1CD740(prevRemainder, finalTick)   _Host_RunFrame_Input   (VProf scope string at 3E4468, xref 1CD77D)
            1CD890(finalTick)                  server tick (scope "_Host_RunFrame_Server", string 3E44B8)
            1FB640()                           per-tick service
            1CD5B0(finalTick)                  client tick (reads packets, client DLL frame)
            slot D8 of the object at 4F5F48    per-tick callback
          post-loop work: 1C5C90, 9B910
          not dedicated: 108C80, 108C60, 111A80, 9C120, 101DC0, 9B160  (render submit)
          4F4350 slot 10h, then the VProf scope "_Host_RunFrame_Sound" around 3A980
          18007D730 (client frame end), frame_end event, 1C8B20, 1CAE00
```

Two of these names are confirmed by VProf strings (`_Host_RunFrame_Input`, `_Host_RunFrame_Sound`); the others follow the SDK's
`_Host_RunFrame` and the call order, and are labelled by role, not by proof. The render submit chain
(108C80 ... 9B160) and the material system's end-of-frame wait (`CMaterialSystem::EndFrame`, materialsystem rva 1ACE0,
waiting for the previous render-thread job) are reached from inside 1CC720; they were not mapped further. REA calls were made
with `open_binary` before each batch; the shared session switched targets under some calls (answers from materialsystem.dll
and studiorender.dll were discarded).

What this means: the work of a frame (input, Lua, simulation, render submit and the wait for the render thread) is one nested
call chain under step 9. There is no single seam in it that separates "game thread work" from "wait for the render thread" that
this change can use without more mapping. The seams CEngine::Frame itself owns are the limiter (steps 2 to 3), the bookkeeping
(5 to 8) and the state change (10).

## 2. Design

### What `engine_frame` replaces

CEngine::Frame at 22BF70 is replaced by a jump to `engineframe::EngineFrame`. The first instruction (5 bytes,
`mov [rsp+20h],rbx`) is the only one overwritten, so the trampoline holds that instruction and jumps to 22BF75. The dedicated server
(flag at 821958) runs the original through the trampoline. On the client the loop is `FrameLoop::Run` (frame.h): steps 1 to 3,
5 to 8 and 9 to 11 above, written out, calling the engine's own functions for FilterTime, the profiler frame end and mark, the
device call, HostState_Frame and the state-change slot. Step 4 is dropped.

### Pieces (frame.h)

- `Clock`: the four timing fields at CEngine+18h.
- `LimiterSleepMs`: the arithmetic of step 3.
- `IdleWindow`: the limiter's wait as a scheduled wait. The game thread offers the idle work, submits it as a frame-priority job
  on the core scheduler, sleeps (a high-resolution waitable timer), takes the offer back, then waits for the job.
- `Pacer`: frames are numbered from 1. The game thread starts frame n only when n minus the last finished render frame is at most
  2 (`MaxFramesAhead`). In normal pipelining the game runs frame N while the render thread draws N-1, so the distance is 2 and
  never more. `Close` wakes a waiting game thread for shutdown.
- `FrameJobs`: jobs the stages submit (bones, particles, view setup); `Join` runs at the end of every frame, so nothing of frame N is
  running in frame N+1.
- `Stages`: everything the loop needs from an engine, so the same loop runs against a fake engine in the test.

### The collector as a job

`gcworker.h` gained `RunTurn` (one turn of the worker, extracted from its thread loop) and `StartAsJob` (no thread of its own).
With `engine_frame=1` and `gc_worker=1` the wiring offers the state with `gcworker::Offer`, submits `gcworker::RunTurn` as a job,
and `gcworker::TakeBack` runs right after the sleep, before anything else. The protocol (Game, Offered, Worker) is unchanged, so
the Lua rule holds: the game thread offers only outside Lua (`gmod_gcoff_ready`), one worker holds the turn, and the game thread
does not leave the wait until the turn is back. A job that starts late finds the offer gone and returns. `gc_worker`'s own sleep
hook is not installed while `engine_frame` is on (they would both want the same sleeps); with `engine_frame=0` nothing changed.

### What is wired and what is not (phase 1)

Done: the takeover of CEngine::Frame, the limiter as a scheduled wait with the collector as a job, the two-frames-ahead gate,
the per-frame job join, shutdown, byte and hash checks, statistics in the 30 s log.

Not done, and why:

- **The collector while the game thread waits for the render thread.** That wait is inside `CMaterialSystem::EndFrame` under the
  host frame, not in CEngine::Frame. `IdleWindow` is ready for it (the same offer, job, take back); a hook in materialsystem's wait
  must call it. It needs the wait mapped (materialsystem 1ACE0 and the thread pool wait at vtable +58h) and is the next step.
  Until then the collector works only in the limiter's sleep, as with `gc_worker`, and not with the limiter off.
- **Bones, particles and view setup as scheduler jobs.** `FrameJobs` and the join are in place; sending the existing work through
  them needs the client.dll dispatch of those passes mapped (today bones use the engine's own job pool, `bones.h`).
- **The pacer sees the render thread only through the engine.** The engine's end-of-frame wait guarantees the previous frame is
  done once the host frame returns, so the loop reports frame n-1 finished after frame n's stages. The gate therefore never
  stalls in the real engine; it is the contract for a render thread of our own (A1 to A3), where `RenderDone` is called by that thread.
- **Frame limiter precision.** Same arithmetic as the engine, so frame pacing is unchanged; only the sleep call differs.
- `jobpool.h` stays until this is on by default.

### Switch and checks

`engine_frame` in `gthruster-options.txt`, default 0. `CheckSites` compares the first 5 bytes and an FNV-1a hash of all 488h bytes
of CEngine::Frame (`488F31EDFDBE8547`), 16 bytes at the start of each of the five engine functions the loop calls, and two
constants in the data (2.25 and 1000.0). Any difference skips the patch and logs why. `Remove` restores the 5 bytes; the stub block
stays allocated, a thread may still be in it.

## 3. Tests (`engineframetest.exe`)

- engine.dll read from disk and laid out in a private block (never loaded or executed): the known build passes, a changed byte at six
  sites is refused, the hook's jump, stub and trampoline are as designed, a second install is refused, `Remove` restores the bytes.
- limiter arithmetic.
- fake engine and scheduler: stage order per frame; jobs finished within their frame; the collector's real handover protocol with a
  step that detects any overlap with the game thread's stages (no overlap in 40 frames); the turn is the game thread's after every
  wait; a clock that ran backwards; two frames ahead (maximum reached, the game thread waited, never exceeded); shutdown while the
  game thread waits for a render thread that never finishes; no stage runs after it.

Not tested offline: the loop inside the running game. The first in-game check is the log line `engine frame: our own CEngine::Frame`,
then frame times against `engine_frame=0` and the `engine frame:` statistics line.

## 4. Risks

- The loop replaces the engine's function: any behaviour of step 4 (`fs_report_sync_opens`) is lost, and a change in a function the
  loop calls (the checks cover their first 16 bytes) would not be seen.
- The VProf scope names passed to `EnterScope` are the engine's own string pointers (3F1758, 3F1748), because the profiler compares
  names by address.
- `Remove` runs on the game thread between frames; the module must not be unloaded while a frame is inside our code.
- The collector's job needs a worker to start within the sleep. With all workers busy the offer is taken back unused (counted as
  missed by `gcworker`); the cost is only that the collector does less.
- `ReadStats` and the pacer are written by the game thread and read from the 30 s log on the same thread; no other thread reads them.
