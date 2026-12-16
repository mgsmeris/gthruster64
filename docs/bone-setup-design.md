# Bone setup: the crash on joining a server, and what may run where

Offsets are for the installed client.dll (PE timestamp 6B11EBA9). "Verified" means read in
that file, in the crash dump, or run offline. The reference is `sdk2013/`.

## Result

- The crash was not caused by background model loading (`async_models`) or by threaded bone setup. It is a bug in
  the game: a model's IK lock list outlives the animation file it was built from.
- The bone workers run the same engine function and have the same weakness.
  `ik_lock_check` (ikguard.h) closes it for both, and `threaded_bones` now also checks the model.
- No further bone setup is moved to workers or skipped: what is left on the game thread is at
  most 0.65 ms of a frame in the profiles so far, and the rest is the part that is hard to move.

## The retired feature

Commit 5c19fd3 retired `async_models`. It called the model cache's `SetAsyncLoad` for mesh data
and animation blocks, so those file reads no longer blocked the game thread. It did not touch
bone setup. It was retired because the first session with it on crashed in bone setup and the
next join of the same server, with it off, did not. The two sessions differed in one more way:

| Session, 2026-12-15 | Before the join | Result |
|---|---|---|
| 16:49 to 16:58, `async_models=1` | Single player on rp_paralake_city_v6 in the same process | Crash about 1 s after the loading screen |
| 17:04, `async_models=0` | Nothing, joined straight from the menu | Fine |

The option stays retired: nobody has measured that it helps. The crash is no argument
against it any more.

## Cause of the crash

Verified in gmod_win64_20261215_165820_1_accessviolation.mdmp and the files on disk:

1. Stack (game thread): `SetupBones` 1A5A60, `StandardBlendingRules` 1A6A40,
   `CalcAutoplaySequences` 187AE0 with `SolveAutoplayLocks` inlined, `SolveLock` 1907B0,
   `Studio_SolveIK` 193DB0, `VectorTransform` 4334F0. No other thread is in bone setup.
2. The bone index is 3FA33376h. That is the float 1.275: the code read something that is no IK chain.
3. The last console line is `Model has IK errors.. 10039/4`. It comes from
   `AddAutoplayLocks` (185710, message at 185A22): a lock names chain 10039 of a model with 4.
   The chain number 2737h (10039) is also on the crashed stack.
4. The server's workshop addon 3749463649 replaces `models/m_anm.mdl`, `f_anm.mdl` and `z_anm.mdl`,
   the files every player model takes its animations from.

   | m_anm.mdl | Animations | Sequences | IK locks | Value where lock 0 is read |
   |---|---|---|---|---|
   | The game's | 1563 | 464 | 4 | 0 to 3 |
   | The addon's | 1 | 1 | 0 | 10039 |

   Among the 20,641 model headers found in the installed content, only these three files give 10039 there. The lock's address in the
   dump ends in 8ECh, which fits the addon's table offset (38CCh).

So a virtual model (the merged list of sequences, animations and locks of a player model and
its includes) built from the game's file was used with the addon's file. It says "lock 0 to 3
of m_anm.mdl"; the new file has none, so the lock is whatever follows.
`AddAutoplayLocks` checks the chain number and gives up. `SolveAutoplayLocks` then walks the
same list with no check (1907CF to 1907EC) and reads a chain 160 KB past the table.

In the reference, loading a header again discards that model's own virtual model
(`UnserializeAllVirtualModelsAndAnimBlocks`), not those of the models that include it.
Not determined: what made the engine read m_anm.mdl again (cache pressure or the addon mount).

It needs a map played before joining a server that replaces these files, in one
game session. `async_models` and `threaded_bones` are not needed for it.

### Reproduced offline

`selftest` runs the installed client.dll's own `CalcAutoplaySequences` on a model laid out
like this. Unpatched, it prints the same line with the same numbers and faults at client+4334F0.

## The fix: ik_lock_check

A hook at the entry of `AddAutoplayLocks` checks the whole list before any lock is added.

| | |
|---|---|
| Reads | The CStudioHdr of the IK context: model header, virtual model lock list, the include's current header, IK chains and links |
| Can change it | A model load or cache eviction. Not during the call: `SetupBones` holds the model cache lock (1A5DBA) around it, and on workers the pass holds it as well |
| Detects | Lock number past the file's locks, chain outside the model's chains, first or second chain bone outside the model's bones |
| Falls back to | No locks added. The solver loops over added locks (187CAA), so it does nothing. A list that passes goes to the engine unchanged |
| Costs | About 21 ns per setup, against about 2,000 ns for the engine's add and solve of 4 locks (offline, noisy machine) |
| Visible effect | Such a model has no autoplay IK locks: hands and feet may drift slightly. The engine's warning, which it would print on every setup, is gone |

Switch `ik_lock_check`, on by default: for sound models the output is bit for bit the same, and
for the others the alternative is a crash or stray data. If the sites differ it is skipped and logged.

### Not covered

- The other lists of a stale virtual model. The reference clamps sequence and animation numbers
  (`pLocalSeqdesc`, `pLocalAnimdesc`), so wrong animations are likely and a crash is not, but
  bone maps between a model and a replaced include are not checked. The full repair is to
  discard the virtual models that include a file when its header is loaded again. That
  belongs in datacache.dll between maps and has not been designed.
- IK locks of sequences (`AddSequenceLocks` 186490, `SolveLock` called at 1855C2) also lack a
  chain check. There the lock and its count come from the same file, so a replaced file cannot cause it;
  a model with fewer chains than its animations expect could. Not seen so far.

## threaded_bones: what can change between listing and use

`SetupBones` lists an entity in frame N; `ThreadedBoneSetup` (1A7560) runs the list in frame N+1.

| Case | What happens | Verified |
|---|---|---|
| Entity deleted in between | The destructor (197630) takes it off the list | Binary |
| Model changed in between | Nothing from listing time is kept but the entity pointer. `OnNewModel` resizes the bone array to the new model (1A34B0 to 1A3531) | Binary |
| Model changed, data not attached | A worker would load the file. Now left to the game thread | Test |
| Bone array of another size than the model | `SetupBones` writes one matrix per model bone. Now left to the game thread | Test |
| Anything changed during the pass | The game thread is inside `ParallelProcess` and runs no Lua or network code; the model cache is locked | Binary, reference |
| Lua bone callback or manipulator added | Checked on the worker, left to the game thread | Test |
| Lua `ShouldCollide` from the IK ground traces | GMod's caller (7BBF0) asks `ThreadInMainThread` first and answers "collides" on a worker | Binary |
| Replaced include | Same crash as on the game thread. Closed by `ik_lock_check` | Test, six threads |

Open: an include evicted from the model cache would be read from disk on the worker. The path
exists in the engine; whether two workers may do that at once was not traced.

## Moving or skipping more: not worth it

Game thread time in `SetupBones` from the module's own 30 s profiles (sum of its profiler
nodes, which counts nested calls twice, so an upper bound):

| Profile | ms per frame | Share | Calls per frame |
|---|---|---|---|
| Public server, 17:05:35 | 0.65 | 4.3% | 72 |
| Public server, 05:48:03 | 0.48 | 3.3% | 139 |
| Public server, 05:47:33 | 0.45 | 3.1% | 139 |
| Public server, 05:46:03 | 0.36 | 2.7% | 101 |
| The other 13 profiles | 0.05 to 0.24 | 0.5 to 3.4% | 2 to 19 |

Many of these calls only return bones that are ready. What still computes on the game thread is what cannot
go to the workers: entities seen for the first time, entities with a move parent (they read
the parent's bones), small models, and Lua callbacks. Skipping a setup instead (reusing last
frame's bones) changes what scripts read through `GetBoneMatrix` and attachments, and no check can
tell whether a script will ask. With under 0.7 ms to win and that risk, no
redesign was built. A profile with more than about 2 ms per frame here would be a reason to look again.
