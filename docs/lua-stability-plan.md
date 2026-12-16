# Lua stability plan

Goal: steady frame times first (fewer spikes, better 1% and 0.1% lows), high FPS second, on any
server's addon mix. All work is inside our own VM (LuaJIT 2.1, docs/luajit-swap.md) or native
engine code. No Lua is added or changed, and nothing is a console setting.

## Threading rule (agreed 2026-12-15)

One thread inside a Lua state at a time. Lua work may run on another thread only while the game
thread is provably kept out of that state, and never while the game thread is inside a Lua call.
The 2026-12-08 failure (lua_sethook from our thread while the game thread ran Lua) is what this
rule forbids. Running the collector while the game thread is blocked outside Lua is allowed.

## Where we start (measured, stress test, single player, 30 s window, 15:50 log)

- The collector finishes 94 cycles in 30 s (about 3 per second); the heap is 11 to 22 MB.
- The atomic phase, the one step that cannot be split, averages 0.26 ms but peaks at 5.5 ms.
  Almost all of the peak is "separate udata" (max 5.08 ms), even with 2.08 million userdata
  already moved off that walk.
- The game thread waits 1 to 4 ms per frame in the heavy scenes (profile-0219): time a worker
  could use.
- The pause is 200 and the step multiplier 200: LuaJIT's defaults, never tuned for GMod.

Not measured yet: the incremental steps' total cost per frame (propagate and sweep), and the
same figures on public servers.

## Steps

0. **Measure the collector per frame.** Time each phase (propagate, atomic parts, sweep string,
   sweep, finalize) per frame, and count frames where the collector took more than 2 ms. The
   timers already exist inside the VM; add the missing phases and a per-frame worst case to the
   log. This is the baseline for every step below.

1. **Shrink the atomic peak.** Find out why "separate udata" still reaches 5 ms. Likely
   userdata created since the last move (new Vector and Angle values every frame), which are
   still on the finalizer list when the atomic step runs. Move them when they are created, by
   metatable type, so the atomic step never walks them. Exact: finalizers still run for every
   object that has one.

   **Done (15 Dec 2026), tested offline, not measured in game.** The cause was not new Vector and
   Angle values: the walk's list held 489 objects in the one
   count that session logged (17:04:18). It was the search for userdata
   whose metatable got a `__gc` later. `newproxy(true)` gives a userdata its type's metatable (the
   VM moved it off the walk), then one of its own, and the script then sets `__gc` on that. Each
   time, the next atomic step searched the list moved userdata were on, which is the list of every
   object in the heap (9 such userdata in the 30 s window with the 58.2 ms walk, 220 MB heap).
   - Userdata now have two lists of their own: the walk, and a plain list for those that cannot
     need a finalizer. `lua_setmetatable` puts each one on the right list in O(1).
   - A metatable counts as settled after 8 userdata. Until then its userdata stay on the walk, so
     the `newproxy` pattern never needs a search. A settled metatable that gets a `__gc` costs one
     search of the plain list, not of the heap.
   - The old move also ran finalizers in the wrong order when two or more userdata went back to
     the walk in one cycle. Each userdata now has a creation number and the walk is kept newest
     first, the order Lua defines.
   - Measured offline (1.5 M tables, 200000 live and 400000 dead userdata, one `newproxy` with a
     `__gc` per cycle): walk 13 to 15 ms before, 0.001 ms now, 4 to 5 ms with every userdata on it.
   - 600 random programs and one of 600000 operations finalize the same userdata in the same order
     as the stock `lua_shared.dll` (before: none of the 300 with the move on did). 400 programs on
     incremental steps keep the lists intact; 300 of them also pass on a VM built with LuaJIT's
     assertions (`build-gcassert.cmd`).
   - Switch: `gc_udata_move` (on).

2. **Pace the collector for GMod.** Make the VM's pause and step size adapt to the allocation
   rate so the work comes in many small steps instead of a few large ones. These are the VM's
   own defaults, chosen at run time from measured allocation, not settings. Guard: total
   collector time must not rise, and the heap must stay bounded.

   **Done (15 Dec 2026), tested offline, not measured in game.** How it works (lj_gmod.h has the
   details):
   - A cycle starts where the stock one does (heap at twice the live size). Marking runs at the stock
     rate per allocated byte; the sweep is spread over half the live heap's worth of allocation.
   - A step runs every 4 KB allocated and lasts 0.25 ms at most, plus the object it is on. Tables over
     4096 slots are marked 512 slots at a time (a 300000-slot table was one 4 to 16 ms step).
   - A frame gets 0.3 ms, 1 or 2 ms when the cycle is behind its plan, and no limit from twice the
     plan on. A frame over 16 ms gets a share of the time beyond that on top (1/16, then 1/8 and 1/4
     when the cycle is behind); so does code that runs without frames.
   - **Heap bound:** the stock peak plus at most the bytes planned for the late phase (marking: half
     the marked bytes; sweep: half the live heap).
   - Not covered: the atomic phase cannot be split. The first collection of a state runs as stock.
   - `collectgarbage` works as documented. A script that sets its own pause or step multiplier gets
     the stock rule until it sets 200 again; `"step"` does steps of the stock size.

   Measured offline, stock rule and paced, one run of vmdiff (best of 3), without the atomic phase;
   the collector time is the median of 5 alternating runs, two rounds:

   | Workload | Worst frame, ms | Worst step, ms | Collector time | Peak heap |
   |---|---|---|---|---|
   | Steady small tables | 1.78 to 0.36 | 1.73 to 0.25 | +1%, -2% | +2% |
   | Bursts | 9.43 to 1.19 | 1.70 to 0.32 | -9%, -7% | +7% |
   | Large live heap, little garbage | 13.98 to 0.33 | 13.96 to 0.11 | -14%, -14% | +2% |
   | Growing heap, dropped every 1500 frames | 5.21 to 0.79 | 4.91 to 0.31 | -4%, +2% | -5% |

   The growing heap is the noisy one: single runs went from -4% to +15% on a machine with other work.
   - Also tested: 40 random programs that change, grow, empty and shrink large tables while they are
     marked in parts, the same on the VM with assertions, and the `collectgarbage` calls against the
     stock rule.
   - **Long frames (16 Dec 2026).** Until then a frame over 16 ms had no limit at all. In game
     (06:21:07) a 136 ms Lua call had 33 ms of sweeping in it, and other long frames had 5 to 8 ms.
     The time is in `CallFinish` because the collector runs inside whatever Lua call allocates; the
     other 103 ms were the script's own. Freeing also counts by size now: a step that freed large
     tables looked at the clock too late.
     Measured offline at a high thread priority (350000 tables, 60000 userdata, 8 tables of 100000
     slots, a long call every 97th frame), old pacing and new: collector in the worst long frame 57
     to 84 ms of about 200, now 13 ms of 173; worst step 2.8 to 3.0 ms, now 0.5; peak heap 240 and
     252 MB. The work moves to the frames after the long one, at 1 to 2 ms each (438 of 6000 frames
     over 1 ms, before 127). A call that allocates more than a phase's whole plan still gets a large
     part of the work, or the heap would grow without bound (59 ms, before 170).
     Not ruled out: a step that the system interrupted also counts as long, by 15 to 30 ms at a time
     on a busy machine (seen in the offline runs), and the log cannot tell the two apart.
   - Switch: `gc_pacing` (on). The log says how many steps were put off every 30 s.

3. **Collector steps off the game thread.**
   - Hook the waits where the game thread is blocked outside Lua: the render-thread handoff,
     present, and the frame limiter.
   - At a wait, if the game thread is not inside any Lua call (call depth zero, from the
     lua_pcall hook), a worker runs collector steps until the wait ends.
   - When the wait ends, the game thread lets the worker finish its current small step
     (bounded) before it returns.
   - The atomic phase only starts on the worker when enough of the wait is left. Otherwise it
     stays on the game thread as today.
   - Behind a switch, off by default until it holds on several servers.
   - Test: a stress harness with the game thread and the worker alternating thousands of times
     a second, checked against a single-thread run.

   **Done for the frame limiter only (15 Dec 2026), off by default, tested offline, not run in game.**
   It does something only when the frame rate is at its cap; at an uncapped frame rate there is no
   such sleep. Code: `gcworker.h`, and `gmod_gcoff_*` in lj_gc.c.
   - *The wait.* `CEngine::Frame` (engine 22BF70) sleeps through tier0's `ThreadSleep`, which ends in
     `Sleep`: not alertable, so the game thread runs no message, callback or Lua until it returns. The
     hook acts only on that function's two calls, on the game thread, under the engine's main loop
     (return address checked), so no code above it holds a pointer to a Lua value.
   - *The handover.* Only when the VM is outside all calls, hooks, finalizers and traces, and the
     state uses LuaJIT's own allocator (private to the state; tier0 is not involved). The worker stops
     when the sleep should end; the game thread takes the state back before it does anything else,
     waiting for at most the step in progress. `lua_close` withdraws the state.
   - *The work.* Marking and sweeping. Starting a cycle, the atomic phase, large weak tables, the
     end of the sweep and finalizers stay on the game thread. What the worker does is taken off what
     the pacing would make the game thread do.
   - *Tested.* 200000 calls with about 73000 handovers: same results, same finalizer count, each once,
     as without the worker. The worker did about 90% of the collector's work. Waiting for it took
     0.005 ms on average, 0.25 ms at worst. 60000 calls pass on the VM with assertions, and that run
     fails when the game thread is made not to wait. The hook is tested in a copy of engine.dll.
   - *Left out: the render-thread wait* (`Mat_ThreadedEndframe`, materialsystem 1AF08). The sleep
     itself would be as safe, but the frame's caller chain in engine.dll was not established, so it is
     not proven that no code above the wait holds a Lua string or userdata the worker could free. It
     was 0.17 ms per frame in the 17:06 log, so little is lost there; heavy scenes had 1 to 4 ms.
   - *Left out: present.* The wait is inside Direct3D and the driver, which may run other code.
   - Switch: `gc_worker` (0). Needs `gc_pacing=1`.

4. **Less garbage from the bindings.** Fewer temporary Vector, Angle and table allocations in
   hot C functions (part of the bindings work under way). Less garbage means fewer collector
   cycles.

5. **JIT coverage (in progress).** Fewer trace aborts on GMod's C functions, trace stitching,
   and trace limits sized for large addon sets so traces aren't flushed mid-session.

## How each step is judged

1% and 0.1% lows, the count of frames over 2x the median, and collector time per frame. Checked
in the stress test and on several public servers with different addon sets, never just one.

## After this plan: loading without freezes (queued 2026-12-15)

1. **Shader warm-up at the end of the loading screen.** Once the map and addons are mounted and
   the materials are precached, and before the first frame:
   - load every precached material's shader combos from the disk cache, using all cores;
   - compile any that are missing in parallel;
   - create their pipelines and keep them in an ID3D12PipelineLibrary on disk;
   - hold the loading screen until this is done, with a cap of a few seconds; whatever is left
     carries on in the background.
   Today the combos are only queued at low priority while materials precache. Disk-cache loads
   (14 in one 10 s window at 15:50) and pipeline creation (29 new in one window) happen in the
   map, on first draw, and pipelines are not kept between sessions.
2. **A loading screen that never freezes.** Keep the window responsive and the progress bar
   moving through the long loading steps (BSP, static props, materials, Lua startup), and move
   safe work off the game thread.
