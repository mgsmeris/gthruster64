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
of CEngine::Frame (`488F31EDFDBE8547`), the whole-function hashes of every engine function the loop calls or sits above (sections 8
and 14), the two constants in the data (2.25 and 1000.0) and the gate convar's name. Any difference skips the patch and logs why. `Remove`
restores the 5 bytes; the stub block stays allocated, a thread may still be in it. `Install` builds a new pacer each time, so a hook
put back after a `Remove` (whose `Close` ends the old pacer for good) runs frames again.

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

- The loop replaces the engine's function. Step 4 (`fs_report_sync_opens`) is not lost: with its gate on the frame goes to the engine's
  own function (section 8). The functions the loop calls are proved by hashes of all their bytes (sections 8 and 14).
- `Remove` is reached from the task runner inside a Lua call, so in practice during a host frame of our loop, not between frames: the
  hook is restored, the pacer closed, and the frame in progress still ends normally (its stages, then the job join).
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

The wait is not only a wait (vstdlib 87B0, read in this review): it calls `ThreadWaitForEvents` with a zero timeout and, on each timeout,
unless the pool's "execute on pool threads only" byte (`this+1B8h`) is set, pops a job from the pool's three priority queues (`this+A0h`,
stepping -40h) and runs it on the calling thread (`CJob::Execute`, A610). So while the game thread sits in any hooked wait it can run any
queued pool job of the engine. Two consequences, both handled or flagged:
- such a job could reach another hooked wait: `IdleWindow::Around` offers nothing inside an open window (`open_`);
- such a job could enter the client's Lua state from the game thread while the collector steps it. A `lua_pcall` into the client state
  calls `gcworker::Reclaim` from `PcallPre` first, which takes the turn back (waiting at most one collector step) before Lua runs. A job
  that uses the Lua API without a `lua_pcall` is not covered. No pool job that does either is known; stock pool jobs run on pool threads
  concurrently with the game thread's Lua, so one that touched the client state would already race in the stock game, except a job that
  first asks `ThreadInMainThread`. This is why `render_wait_idle`, `render_queue_idle` and `async_server_idle` stay off by default.
The hook replaces vtable slot 0x58 of the pool (a data write, no code patched) with a function that acts only for a call whose return address
is inside EndFrame, on the game thread; any other caller goes straight to the original. In EndFrame the wait runs inside `IdleWindow::Around`
with a 4 ms budget: the collector (or any `IdleWork`) runs as a job, `TakeBack` ends it right after the wait, and the loop is back in its own
state before EndFrame continues. This is independent of the frame limiter: it works with no frame limit. It needs `engine_frame=1`
(the window is the frame loop's) and for the collector `gc_worker=1` with `lua_vm=1`. Checks: both functions by hash of all bytes, the pool's
vtable address, the slot's content (so a second hook, ours or foreign, is refused). Other places where the game thread waits:

- `WaitForAsyncServer` (engine 1CC720, listen server with an async server job): `YieldWait` slot 0x58 again, return address in `_Host_RunFrame`;
  hooked in round 3 behind `async_server_idle` (section 12).
- queue-full waits inside `CMatQueuedRenderContext`: mapped in round 3 (section 12), hooked behind `render_queue_idle`.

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
(argument 0) of the file system object at 8AA9C0, and sets it back; when it is zero it only makes that call. The gate is the convar `async_serialize` (named in round 3, section 11). Restored by not reproducing it: with the gate on (or an override string, or the pointer not set yet) `EngineFrame` hands the whole
frame to the engine's own function through the trampoline (counted as "frames left to the engine"). Nothing of step 4 is lost; the
limiter, collector job and pacing are idle for those frames only.

The functions the loop calls are now proved by all their bytes (FNV-1a over the whole function, `patch.h`): FilterTime 22BC80 (740 bytes),
the profiler frame end 232E20 (1819), the device call 7D1A0 (25), the profiler mark 232D70 (169) and HostState_Frame 1DCD80 (15), together
with the hash of CEngine::Frame itself. The same for EndFrame (materialsystem), YieldWait (vstdlib) and ParallelProcess (client).
Round 3 extended this down to 1DC760, 1DD610, 1CAB50 and 1CC720 (section 14).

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

## 11. Round 3: the gate convar is `async_serialize`

engine.dll D9D048 is read once, at 22C1B2 (`mov rax,[rip+...]`), and written by no code. It is the `m_pParent` field (offset 38h) of a static
`ConVar` at D9D010: its constructor call is in 19CE0 (`ConVar::ConVar(this, name, default, flags, help)` = 2AB7F0 with rdx = 3F1620
"async_serialize", r8 = 39DA28 "0", r9d = 0, help 3F15F0 "Force async reads to serialize for profiling"), and 2AB7F0 stores
`m_pParent = this` (`mov [rcx+38h],rcx`, 2AB84D). So D9D048 is null until the static initialiser has run and afterwards equals
engine+D9D010; the code reads the parent's int (+58h) or string override (+78h). Step 4 therefore runs only when `async_serialize` is
non-zero, a profiling convar nobody sets in play; `fs_report_sync_opens` is looked up by step 4 itself (D9D190, string at 3F1730).
The fallback stays as it was: with the gate on, with an override string, or with the pointer null, the whole frame goes to the engine's own
function through the trampoline. New checks: the name at 3F1620 must read `async_serialize`, and at install the pointer must be null
or point to D9D010. Test: bytes of the name flipped are refused; a pointer to elsewhere is refused; a pointer to the convar is accepted.

## 12. Round 3: the other waits of the game thread

Both are calls of the same pool slot 0x58 (`YieldWait(CJob**, 1, true, -1)`), so `renderwait` serves them with a table of places
(the caller's return address inside a function, the game thread only) instead of one range.

- `materialsystem.dll` 1C820 (236 bytes; a `CMaterialSystem` method, no direct callers, reached through a vtable): reads the current queued
  context through a thread local (+24C8h), and when the queue is over its limit (`context vtable +718h` returns the queue, `+720h` asks "too large")
  prints `Render queue too large, flushing! (This is super slow you shouldn't render so much stuff.)` (string B15F0), waits for the job at
  `this+2003000h` (`YieldWait`, call at 1C8E6) and flushes (15C50, context `+618h`). This is the queue-full wait; the other string, "CMatQueuedRenderContext::AllocVertices
  failed" (2F915), is a fatal `Error`, not a wait. A draw call from Lua can end here, so the wait can be inside Lua: the idle work is offered
  only when `gcworker::Offer` finds the state outside Lua (`gmod_gcoff_ready`), which refuses it in that case. Test: a fake wait inside the Lua section offers nothing and never
  overlaps the game thread's Lua.
- `engine.dll` 1CC720 (`_Host_RunFrame`, 3715 bytes), scope "WaitForAsyncServer" (string 3E45F8, opened at 1CD296): `if (a mode flag) 1C6F80(job) else
  { if job status is not final: YieldWait(job) }` (call at 1CD30A), then the job is released. Only a listen server with the async server job reaches it.
  **Not proved safe** (reviewed again in round 4). What holds: the collector only ever steps the client's main state. `gcworker::Offer` takes the
  state from `gmod_gcoff_getstate`, which only `PcallPre` sets, and only for `g_L`, the client state (`L != main` returns before it);
  `gmod_gcoff_ready` also requires `L == mainthread(g)`. So the server's state, which the server job runs on its pool thread, is never offered,
  and the collector never steps a state the server thread is inside. The collector's step (`gmod_gcoff_step`) marks and sweeps only: no
  finalizer, no Lua code, no engine object (finalizers are the `GCSfinalize` phase, which `gcoff_haswork` never takes). What is not proved:
  1. that the server job never enters the client state (on a listen server both DLLs live in one process; no such path was found, none was ruled out);
  2. the inline pool jobs of section 5: here the job the game thread waits for is the server frame itself, and while it is still queued
     `YieldWait` can run the whole server frame on the game thread;
  3. one process-wide variable of our LuaJIT build is shared by the two states: `gmod_gcoff_busy` (lj_gc.c) is set by the collector while it
     steps the client state and read by `gc_traverse_thread` of any state, so the server's own collector skips `lj_state_shrinkstack` meanwhile.
     Harmless in effect, but a data race between the two threads; it should become a field of the global state.
  So it has its own switch, `async_server_idle`, default 0, apart from `render_queue_idle` and `render_wait_idle`; the first check is a listen server
  with Lua on both sides.

All three places check the functions by hash (1ACE0 and 1C820 in materialsystem, 1CC720 in engine, and now also vstdlib 87B0, the wait that slot 0x58 calls).

## 13. Round 3: particles and view setup

Decision: no part of `ParticleMgr()->Simulate` runs as a job; nothing was implemented. Evidence (client.dll):

- The scope string "ParticleMgr()->Simulate" (6C65B8) opens at 208C09 in the function at 208A00, which is the render-start path: it takes the model
  cache lock (`vtable +D0h` of the global at A8DEB8), runs "OnRenderStart->CViewRender::SetUpView" (Lua hook timing), "Client SimulateEntities", `ThreadedBoneSetup` (1A7560),
  then `ParticleMgr()` (2967A0) and `CParticleMgr::Simulate(frametime)` (297EB0, which jumps to 298A60), then the end lock (`+D8h`).
- 298A60 walks the effect list (array at +38h, head at +48h) and for each effect calls its virtual `Update(dt)` (`[effect+98h]` vtable +8) and
  `SimulateParticles` (297ED0, vtable +28h), then recomputes bounds. What it calls is an open set: the RTTI shows the effect classes
  (`CSimpleEmitter`, `CSmokeEmitter`, `CEmberEmitter`, `CFireParticle`, the trails, decals, rain and splash classes, `C_BaseParticleEntity` derived entities
  and `CLuaEmitter`). `CLuaEmitter` (vtable 67F388) belongs to GMod's Lua `ParticleEmitter` with `CLuaParticle` think and collide callbacks (strings
  "SetThinkFunction", "SetCollideCallback", "SetNextThink" at 67F2B0..67F2E0); those callbacks run in the simulate step, in Lua.
  A job for the loop would run Lua on a worker while the game thread goes on, or reorder it against the hooks around: forbidden by the Lua rule. Splitting the effects
  by class is not possible from the list: the class is a virtual; native effects use the random streams, the trace interface and the particle pools, none of which
  is proved thread safe.
- The only pure part is the bounding box recomputation (298C20..298D0C): a min and max over the particles' positions, per effect, read once per frame for effects that
  are flagged; it is a few hundred nanoseconds and is followed by the effect's own `Update`.
- The new particle system (`CParticleCollection::Simulate`, `particle_sim_alt_cores`, `CParticleMgr::UpdateNewEffects`, string 6DEC68, `CParticleMSG`) is already
  threaded by the engine itself.
- View setup sits between Lua hooks (`CalcView`, `PreRender`, `PostRender`).

## 14. Round 3: whole-function hashes of the callees

`CheckSites` of the frame loop now also hashes `CHostState::FrameUpdate` 1DC760 (1484 bytes), the state-4 function 1DD610 (473), `Host_RunFrame` 1CAB50 (471)
and `_Host_RunFrame` 1CC720 (3715), under the five already proved. Together with section 12 this covers every function the engine-frame
and render-wait hooks call or sit inside. For `pass_jobs` section 15. In the unit test each hashed function gets bytes flipped at its first, middle
and last positions and is refused.

## 15. Round 3: is `pass_jobs` safe (client.dll, datacache.dll, vstdlib.dll)

The question is what the engine's own pool threads have that our scheduler's threads do not, when they run the items of `ParallelProcess`.

1. **The processors.** The three callers (1A762B, 21C210, 21C282; found by scanning every `E8` in the module) build a `CParallelProcessor`
   on the stack (+0 work, +8 begin, +10h end, +18h cursor, +20h end) and call 1A51B0. `ThreadedBoneSetup` (1A7560): work 1A6340 (the one `threaded_bones` hooks),
   begin 1A4390, end 1A41F0, and the global byte at 93D845 set to 1 around the call (`g_bInThreadedBoneSetup`, written by the game thread, a global, not a thread local).
   The two shadow passes (21BD90): work **223400**, begin and end **null**.
2. **The shadow worker 223400** (55 bytes): `ent = *item; (ent+8)->vtable[+80h](NULL, -1, -1, curtime)`, curtime read from the globals at 8818F8+10h:
   `IClientRenderable::SetupBones(NULL, -1, -1, curtime)`. No check, no thread-bound state of its own. Same as the threaded pass's tail (1A6376..1A639A) without the move-parent test.
3. **begin / end** are `IMDLCache::BeginLock` / `EndLock` (1A4390 is `mov rcx,[A8DEB8]; mov rax,[rcx]; jmp [rax+D0h]`, 1A41F0 uses +D8h; datacache.dll CMDLCache vtable at 47238, slots 26 and 27 = B130 and BFB0).
   They call `BeginFrameLocking` / `EndFrameLocking` (slot 15 and 18, 6200 and 6AA0) of two `CDataCacheSection`s (model and mesh). That is the per-thread setup the engine's pool threads do:
   a **thread-local record** (`CThreadLocalBase::Get/Set` at section+18h, the record's count at +10h) taken from a lock-free free list. Works on any thread: `Get` returns null on a thread that never set it and the
   record is taken from the list; a nested call on the same thread only counts. `EndFrameLocking` (last end) unlocks what that thread frame-locked, under the section's mutex (a `CThreadFastMutex` keyed by thread id), and returns the record.
   **The list has four records** (constructor, datacache.dll 5468 to 5594: `cmp esi,4` loop); a fifth thread inside `BeginFrameLocking` finds the list empty and `ThreadSleep(1)`s until another thread ends
   (6200: the free list at section+70h, the sleep and retry at 62B8). The records are per section and shared by every thread of the process. The engine's own
   loop has this limit too, and overruns it: stock `ParallelProcess` asks for min(items - 1, limit, pool threads) helpers. Repair 1: **a pass uses four threads at most, the caller among them** (it was 32 helpers);
   `RunPass` enforces it by submitting at most three helper jobs, and passes run one at a time on the game thread. The game thread already holds a record during the threaded pass
   (client 208A18 `BeginLock`, 208B61 `ThreadedBoneSetup`, 208C87 `EndLock`), so its own begin only counts. A record held by any other thread still makes one helper wait in 1 ms steps; the game thread then waits for it in the join.
4. **The order of the engine's loop** (19BB00, 118 bytes): `if (cursor < end) { begin(); while ((item = claim()) < end) work(item); end(); }`. Ours claimed an item and then called begin, so a thread held in
   begin (a record wait, 1 ms and more) sat on an item that the others could not take. Repair 2: begin first, then claim. Test: no item runs on a thread before its begin.
5. **What the engine's pool threads do themselves** (vstdlib.dll `CJobThread` vtable 37348, Run = AC70 to B0AA, read in full): wait on the thread's events, take a job, `CJob::Execute` (A610: lock, `DoExecute`, set the event). No FPU or MXCSR setup, no
   thread-local setup, no name or priority call, no COM, no hook of any kind. A thread's stack is the exe's default of 1 MB (gmod.exe, `SizeOfStackReserve` 100000h); the scheduler's threads use the default as well (`CreateThread(..., 0, ...)`).
6. **What SetupBones reaches by direct calls** (a crawl of 186 functions below 1A5A60, six deep): `CThreadFastMutex::Lock` (keyed by `ThreadGetCurrentId`, any thread), `CVProfile::EnterScope/ExitScope`
   (ignored off the main thread), `DevWarning/Warning/Error`, the CRT. The only `gs:` accesses are the stack probe and the CRT's own (20AD90, 5D8F00, 5D8F60, 5D9080). No `TlsGetValue` of ours. The identity test that the earlier work found
   (`ThreadInMainThread` before a Lua `ShouldCollide`, docs/bone-setup-design.md) answers "not the main thread" for the engine's pool threads and for ours alike.
7. **Not thread bound, the same on both:** the game thread takes a share as well; the model cache is locked by the callers' begin/end only in the threaded pass (the shadow passes run with no frame lock on
   any thread in the stock engine, and nothing moves while the game thread waits in the pass).
8. **Concurrent users of the scheduler:** the only other frame-priority jobs are the collector's turn, which only exists inside an idle window of the game thread (closed before a pass), and the frame's own jobs.

Verdict: `pass_jobs` is safe for all three callers with the two repairs; no caller needs to be left out. New whole-function checks: 19BB00, 1A4390, 1A41F0, 223400, and the `E8` of the three call sites.
Unit test: bytes of each flipped and refused; a scheduler with twelve workers submits three helper jobs.

## 16. Round 3: tests and first checks

`engineframetest` additionally: the new hashed functions (each at its start, middle, end) in engine.dll, vstdlib.dll, materialsystem.dll and client.dll; the gate's name and pointer; each wait place
required and hashed only when enabled; the fake engine now has a wait inside the Lua section (refused, no overlap) and one outside it (offered), in each of 40 frames; passes with begin-before-claim and
the four-thread limit. Last run: all passed.

First in-game checks: `render_queue_idle=1` with a map that overfills the render queue (many props with `mat_queue_mode 2`): the log line `render wait: ... full render queue offered/waits` and
no crash in `FlushQueue`; `async_server_idle=1` only on a listen server (`maxplayers` over 1) with Lua scripts on both sides; `pass_jobs=1` with 100+ animated entities and shadows: frame time, then any stall of 1 ms
steps in the pass (the record wait in `BeginFrameLocking`).

## 17. Risks of round 3

- `BeginFrameLocking` also runs on the render thread or other threads in the stock engine when they take the lock (not seen in the code read); with them holding records, a pass of four threads could
  wait 1 ms. Counted, not proved: `pass jobs:` time per pass in the log would show it.
- The shadow passes take no frame lock on any thread; the entities' model data are held by the cache's own reference counts, as in the stock engine.
- `async_server_idle` is the only place where the collector steps the client state while another thread (the server job) runs Lua in its own state;
  section 12 lists what is not proved. The switch is separate and off for that reason.
- The call-site and function hashes prove the known build only; any other client.dll skips `pass_jobs` and logs why.
