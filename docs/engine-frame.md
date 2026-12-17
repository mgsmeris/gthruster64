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

## 5. Round 2: the render-thread wait (option `render_wait_idle`)

Mapped with REA (each query batch after `open_binary` on its target). Sites, all rvas of the Dec 2026 builds:

| Where | What | Proof |
|---|---|---|
| materialsystem.dll 1ACE0 (1792 bytes) | `CMaterialSystem::EndFrame` | VProf scope string "CMaterialSystem::EndFrame" (group "Swap_Buffers") opens the function |
| 1ACE0, queued mode (mode 2) | before it queues the new frame's `ThreadExecuteQueuedContext` job it waits for the previous one: `g_pThreadPool->YieldWait(&job, 1, true, -1)` (vtable slot 0x58), only when the job's status says it is still queued or running; the same call again when the mode changes | decompiled; VProf scope "Mat_ThreadedEndframe" around it |
| vstdlib.dll 37268 | CThreadPool vtable (RTTI `.?AVCThreadPool@@`, complete object locator at offset 0) | read from the file |
| vstdlib.dll 89F0 (188 bytes), slot 0x58 | `YieldWait(CJob**, n, waitAll, timeout)`: copies each job's event (+70h) into an array and calls slot 0x60 (`YieldWait(CThreadEvent**...)`) | decompiled |
| engine.dll 101DC0 | the render frame (the screen update): VCR text, then the client's frame calls, ends in a tail call of slot 0x130 of the material system object, which follows slot 0x128 called with the frame time = `IMaterialSystem::BeginFrame(float)` / `EndFrame()` | decompiled; the order of the two virtuals in imaterialsystem.h |

So the wait is the last thing the render frame does: the game thread waits for the render thread to finish frame N-1 before it hands over frame N.
The hook replaces vtable slot 0x58 of the pool (a data write, no code patched) with a function that acts only for a call whose return address
is inside EndFrame, on the game thread; any other caller goes straight to the original. In EndFrame the wait runs inside `IdleWindow::Around`
with a 4 ms budget: the collector (or any `IdleWork`) runs as a job, `TakeBack` ends it right after the wait, and the loop is back in its own
state before EndFrame continues. This is independent of the frame limiter: it works with no frame limit. It needs `engine_frame=1`
(the window is the frame loop's) and for the collector `gc_worker=1` with `lua_vm=1`. Checks: both functions by hash of all bytes, the pool's
vtable address, the slot's content (so a second hook, ours or foreign, is refused). Other places where the game thread waits:

- `WaitForAsyncServer` (engine 1CC720, listen server with an async server job): `YieldWait` slot 0x58 again, return address in `_Host_RunFrame`;
  not hooked (only a listen server or single player with the async server mode reaches it).
- queue-full waits inside `CMatQueuedRenderContext`: not mapped.

## 6. Round 2: the rest of the `_Host_RunFrame` nest (engine.dll 1CC720)

| Stage | rva | Proof |
|---|---|---|
| `_Host_RunFrame_Input` | 1CD740 | scope string at 3E4468, referenced from it (round 1) |
| `_Host_RunFrame_Server` | 1CD890 | opens the VProf scope "_Host_RunFrame_Server" (group "Game"), counts the "ticks" counter, then calls 166E00 (the server tick) |
| `_Host_RunFrame_Client` | 1CD5B0 | opens "CL_ProcessVoiceData" (group "Networking"), builds a `CLC_VoiceData` message, then runs the client state's packet read and frame (1800B01C0, 1800B2500 on the client state object at 656200). Called per tick unless dedicated, and once more after the loop when no tick ran but the client wants a frame |
| per-tick service | 1FB640 | called between server and client in the loop; not named by a string |
| render setup | 108C80, 108C60, 111A80 | 108C80 is a call of 1C5F30 with `(&DAT_1807E2810, 0, 2)`, the function the `mat_picmip` branch just above also calls: the material system configuration update. 111A80 warns "mat_colorcorrection being forced to 0 due to sv_allow_color_correction=0." |
| 9C120 | the client's time scale: ratio of a client state value to the rounded frame time, clamped to 0..3, written back through a virtual |
| render frame | 101DC0 | see section 5: `BeginFrame` ... `EndFrame` of the material system |
| 9B160 | `CL_DecayLights` | not render submit: walks 32 entries (dlights) and 64 entries (elights), each with a die time and a decay rate, and clears their flags when they are spent (MAX_DLIGHTS 32, MAX_ELIGHTS 64 in the reference) |
| sound | 3A980 inside the scope "_Host_RunFrame_Sound" | scope string (round 1) |
| 7D730 | client frame end | timed with `Plat_FloatTime` before and after |
| "WaitForAsyncServer" | 1C6F80 or the pool wait | scope string, section 5 |

The earlier doc listed 108C80 ... 9B160 as the render submit chain; that was wrong for 9B160 and 108C80/108C60/111A80: the
render frame itself is 101DC0.

## 7. Round 2: bones, particles and view setup as jobs (option `pass_jobs`)

client.dll 1A51B0 (550 bytes) is `ParallelProcess<C_BaseAnimating*>` (template instance; its callbacks' type names appear in the
decompile: `CParallelProcessor<C_BaseAnimating*, CFuncJobItemProcessor<C_BaseAnimating*>>`). The processor object holds the worker
function at +0, begin and end callbacks at +8 and +10h, the claim cursor at +18h and the end of the items at +20h; the engine's own loop is
at 19BB00 (each thread: begin, claim 8 bytes at a time with an interlocked add, work, end). Three call sites, all bone setup:

- 1A7560 `C_BaseAnimating::ThreadedBoneSetup` (string "C_BaseAnimating::ThreadedBoneSetup"), worker 1A6340, which is the one `threaded_bones` hooks;
- 21BD90 `CClientShadowMgr::ComputeShadowTextures` (string), twice: "NPCShadowBoneSetups" and "NonNPCShadowBoneSetups", worker 223400.

`pass_jobs` replaces 1A51B0 (a 5-byte jump to a stub; the original body is never called). The items become frame-priority jobs on the
core scheduler, the game thread takes a share, and the function returns when all are done: results are read after the join, as before.
Begin/end bracket each participating thread's share. No job enters Lua by itself: the work function is the engine's (and the bone
guard of `threaded_bones`), as on the engine's own pool threads. The collector's idle windows are closed before the pass starts (they
exist only inside waits of the game thread), so a pass never overlaps a collector step.

Particles and view setup were mapped and are not moved:
GMod's own Lua hook timing strings are "OnRenderStart->CViewRender::SetUpView", "ParticleMgr()->Simulate" and "CViewRender::SetUpView->OnRenderEnd":
view setup and the particle simulation sit between Lua hook calls (PreRender, CalcView, PostRender, and the callbacks of Lua
particle emitters). Running them as jobs would put Lua on a worker or reorder them against the hooks. The engine already
threads the particle effects' update itself (`CParticleMgr::UpdateNewEffects`, `CParticleMSG::UpdateNewEffects`; the 30 s log
prints its convar). That is a decision for the Lua-hook order, not for this change; nothing was done there.

## 8. Round 2: `fs_report_sync_opens` and whole-function hashes

Step 4 of `CEngine::Frame` (22C1B2 to 22C2C4) runs only when a gate convar is non-zero (a pointer at engine.dll D9D048 to a ConVar; its int
at +58h, a string override at +78h). It then looks up `fs_report_sync_opens`; when that is non-zero it sets it to 0, calls slot 140h
(argument 0) of the file system object at 8AA9C0, and sets it back; when it is zero it only makes that call. The gate's own name was not
determined. Restored by not reproducing it: with the gate on (or an override string, or the pointer not set yet) `EngineFrame` hands the whole
frame to the engine's own function through the trampoline (counted as "frames left to the engine"). Nothing of step 4 is lost; the
limiter, collector job and pacing are idle for those frames only.

The functions the loop calls are now proved by all their bytes (FNV-1a over the whole function, `patch.h`): FilterTime 22BC80 (740 bytes),
the profiler frame end 232E20 (1819), the device call 7D1A0 (25), the profiler mark 232D70 (169) and HostState_Frame 1DCD80 (15), together
with the hash of CEngine::Frame itself. The same for EndFrame (materialsystem), YieldWait (vstdlib) and ParallelProcess (client).
Not covered: functions those call further down (1DC760 onwards).

## 9. Round 2: tests and first checks

`engineframetest` additionally: engine.dll, vstdlib.dll, materialsystem.dll and client.dll read from disk (never loaded): known builds
accepted, changed bytes refused in each hashed function, a wrong pool or slot refused, hooks installed into private copies and removed;
the gate's logic; the fake engine now runs a bone pass and a render-thread wait in every frame: order, every pass joined before its
results are read, the collector's steps never overlapping a pass or the game thread's Lua, the turn back before the next stage;
`RunPass` alone (once each, begin/end per share, helper limit, edge counts). 100% pass in the last run.

First in-game checks: the log lines `render wait: the collector works...` and `pass jobs: ...`; in the 30 s log the counts `render wait: N waits ...
offered` (N equal to the frames, offers equal when the collector is on) and `pass jobs: passes, items, jobs`; frame times of
`render_wait_idle=1` and `pass_jobs=1` against 0 with one change at a time; a crash in bone setup would point at running SetupBones on
a core worker (stack size, thread-local engine state): compare with `pass_jobs=0`.

## 10. Risks of round 2

- `pass_jobs` runs SetupBones on the core's threads, not the engine pool's. The engine takes the model cache lock and uses no
  thread-bound state that the pool sets up (not proved in the binary); the first in-game check is bone setup under load.
- ParallelProcess is replaced for every instance of the folded template (all items are 8-byte pointers and the contract is the same).
- The render wait budget is 4 ms: a longer wait is not used further, and one that ends early costs the collector's take-back
  (at most one step, as in the limiter).
- The vtable write is global: a call from another thread goes through the hook and its return-address test; the module must not
  be unloaded while a thread is inside it.
