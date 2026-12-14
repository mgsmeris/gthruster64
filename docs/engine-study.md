# Engine study, phase 1 (13 Dec 2026)

Scope of this pass: current repository state, every binary location the module relies
on, and the first built-in levers found in the installed binaries. Static analysis only;
the game was not started. All RVAs are for the build installed on 5 Dec 2026.

## Installed build

| Module | PE timestamp | SHA-256 (first 16) | Size |
|---|---|---|---|
| engine.dll | 6B11EB99 | f65f5e99a05677b8 | 5,713,744 |
| client.dll | 6B11EBA9 | 405619a25797b2b7 | 10,167,632 |
| materialsystem.dll | 6B11BAC8 | 2f26f00671e6706a | 1,121,968 |
| shaderapidx9.dll | 6B11BA79 | 81d05be4dba509ad | 837,808 |
| studiorender.dll | 6B11EB84 | f9fd6eb4792ca28a | 864,592 |
| datacache.dll | 6B11EB70 | 1beacf16104b5d86 | 483,664 |
| filesystem_stdio.dll | 6B11BAAA | 18d53be8edaab3f1 | 965,456 |
| vstdlib.dll | 6B11BA3D | 3992a7fded6ab2f9 | 345,936 |
| tier0.dll | 6B11BA36 | b5a30e0b44f87472 | 385,360 |
| lua_shared.dll | 6B11EB86 | 4c7f9eb43a3a83b5 | 788,296 |

Every file is dated 5 Dec 2026, the same build all earlier notes were written against.

## Verification of what the module relies on

Checked by reading the files on disk (mapped by section, vtable entries rebased).

| Component | Location | Expected | Found | Risk |
|---|---|---|---|---|
| lookup_cache | fs vtable B3BD0 (FS_fopen) | 28C50 | 28C50 | low: pointer compared before swap |
| lookup_cache | fs vtable B3C38 (FS_stat) | 29A20 | 29A20 | low |
| lookup_cache | fs vtable B3868 (RenameFile) | 227F0 | 227F0 | low |
| lookup_cache | fs vtable B3870 (CreateDirHierarchy) | 13FB0 | 13FB0 | low |
| file-open log | fs vtable B3C80 (Open) | 1EEE0 | 1EEE0 | low |
| async-load option | datacache vtable 47238+108 | 133D0 + 16-byte prologue | match | low (option off) |
| texture_lowres | materialsystem call at 3EFAA | E8 -> 3C370 | match | low |
| texture_lowres | 3C370 prologue (17 bytes) | as coded | match | low |
| texture_lowres | CTexture vtable B6338 slots 10/11/13/30 | 3E600/3D3B0/3D440/3C0E0 | match | low |
| model_staging | studiorender 63AC9 | FF 90 90 00 00 00 (lock) | match | medium: not yet run in game |
| model_staging | studiorender 63ED2 | FF 90 A8 00 00 00 (unlock) | match | medium |
| thread-pool report | vstdlib 85C0 | mov eax,[rcx+148h]; ret | match | none (read only) |
| pcall entry hook | lua_shared lua_pcall (export rva 18960) | 48 89 5C 24 08 | match | low |
| large_block_allocator | tier0 g_pMemAlloc (export 51970) vtable | checked at run time | not re-read statically | low |

Call shape at the model_staging sites, read in the disassembly: lock is
`(mesh=rcx, vertexCount=edx, indexCount=r8d, desc=r9)`, unlock is
`(mesh, vertexCount, indexCount, desc)` with the same descriptor at [rsp+50h]. The hooks'
fifth parameter is unused stack and harmless. VertexDesc_t offsets used by meshstage.h
(sizes 0x00, actual size 0x48, pointers 0x58) agree with the public SDK 2013 header layout.

Build and offline self-test of the current HEAD (0297bd8): build OK, selftest PASS.
model_staging has still not run in game (no "staged" lines in the last log, 04:58).

## Findings

### 1. The 3-worker job pool limit is a default with a supported override
vstdlib `CThreadPool::Start` (rva 7B80), disassembly:
- requested count `[params+0]` < 0 means automatic: logical processors (halved when the
  CPU-info hyper-threading bit is set) minus one; above 3 it prints
  "Defaulting to limit of 3 worker threads, use -threads on command line if want more"
  and sets 3 (7BE0-7BF2).
- if bit 0 of `[params+114h]` is set, the logical count is used with no cap.
- a requested count >= 0 skips the cap entirely; the result is then clamped to
  `[params+4]` (max threads) when that is non-negative.

So the cap is deliberate and already configurable with `-threads N`. No patch is needed to
test more workers. What the pool's jobs cost per frame is still unmeasured; test first
with the launch option (single player), compare the hitch and VProf output, then decide
whether a native default is worth having.

### 2. Model spawn stutter: the per-vertex writer is a mesh-builder writing straight to WC memory
studiorender 5E500 (called per vertex from the strip-group build 63990) writes position,
normal (via C590/C6E0), texture coordinates and a constant colour word through the vertex
builder's current pointers (builder +260h, +270h, +2B0h), with a bone-weight sum per
vertex. All of these stores land in the locked buffer; the earlier probe showed that
buffer is write-combined (protect 0x404). This is consistent with the 655 ms / 1,570
strip-group builds measured on 13 Dec. model_staging targets exactly this; the next
in-game run decides whether it works.

### 3. Built-in threading switches present in this build
From the string tables (convar names; defaults and safety not yet read):
- client.dll: `cl_threaded_bone_setup`, `r_threaded_particles`, `r_queued_ropes`,
  `r_queued_post_processing`, `host_thread_mode`, `mat_queue_mode`
- engine.dll: `r_queued_decals`, `threadpool_affinity`, `r_staticprop_lod`,
  `r_drawstaticprops`, `r_occlusion`, `r_fastzreject`, `mod_load_showstall`
- studiorender.dll: `studio_queue_mode`

Not present: the later-branch threaded leaf system, threaded shadow manager and
static-prop fast-path switches. Static props (5.1 ms per frame measured) therefore go
through the older per-prop path; reading that path in engine.dll is the next FPS item.

Bone setup and particles in the job pool interact with finding 1: with 3 workers,
turning them on competes for the same small pool.

### 4. Static props take the batched "fast pipeline" path (reference + binary)
Reference: `engine/staticpropmgr.cpp` `CStaticPropMgr::DrawStaticProps` picks Slow (debug
modes), FastPipeline (`pipeline_static_props` on, DX level >= 80, hardware config
SupportsColorOnSecondStream and SupportsStaticPlusDynamicLighting) or Fast.
Binary: engine 2228C7 is the same dispatch (VProf "CStaticPropMgr::DrawStaticProps",
budget group Static_Prop_Rendering): DX level via hardware config vtable +100h compared
with 50h, then +148h and +150h, then FastPipeline 222E10, else Fast 222B50; the slow
per-prop loop calls 2224D0. `pipeline_static_props` (engine ConVar ctor 196F0) defaults
to "1". GMod adds a thread check at 222950-222976 that the reference does not have.

What the fast pipeline does per call (reference `engine/l_studio.cpp`
`CModelRender::DrawStaticPropArrayFast`): for every prop a linear search of the
unique-model list (`FindModel`, marked "UNDONE: This is a perf hit in some scenes! Use a
hash?"), so props x unique models compares; per object LOD from screen size; a sort by
model and LOD; per object colour-mesh cache lookup, light-cache lookup, shadow and decal
checks; then studiorender draws. Which of these dominates the 5.1 ms is not known yet:
a CPU sample capture (gthruster64 `record`) during play attributes it without per-prop
timers. The props x models search is the cheapest candidate to rule in or out first.

### 5. Threading switch defaults (read from the ConVar constructors)
| ConVar | Module | Default here | Reference default |
|---|---|---|---|
| cl_threaded_bone_setup | client | 0 | 0 |
| r_threaded_particles | client | 1 | 1 |
| r_queued_ropes | client | 1 | 1 |
| pipeline_static_props | engine | 1 | 1 |
| threadpool_affinity | engine | 1 | 1 |
| r_queued_decals | engine | 0 | not in reference (GMod addition) |

### 6. Threaded bone setup and Lua (traced in client.dll with REA/Ghidra)
Correction: the earlier note here guessed that `cl_threaded_bone_setup 1` would run Lua on
workers. The binary shows GMod guards the direct route.
- **Lua is reached from bone setup.** `C_BaseAnimating::BuildTransformations` (client
  180198960, main vtable 180692F78 slot +680h) ends with a loop over the entity's
  callback list (count at entity+167Ch): for each live entry it pushes the callback
  (CLuaObject slot +108h, Push), the entity (180129DD0) and the bone count (client Lua
  interface DAT_1808F96B0 +F0h), then calls it (+3B0h). The callback names table at
  180870F78 is { "OnAngleChange", "BuildBonePositions", ... }: this is
  `Entity:AddCallback("BuildBonePositions")`.
- **The threaded list excludes those entities.** `C_BaseAnimating::SetupBones` (client
  1801A5A60) adds an entity to the threaded list (180057330 into 18093D950) only when:
  threading is on (18093D846, from `cl_threaded_bone_setup`), it is not already inside a
  threaded pass (18093D845), the callback count is 0, it has no bone manipulator
  (vtable +800h), it has more than 15 bones, and it has no move parent.
- **Worker item** (1801A6340) re-checks only the move parent, then calls SetupBones.
  `ThreadedBoneSetup` (1801A7560) runs the list through ParallelProcess (1801A51B0) with
  the MDL cache lock as begin/end, as in the reference.

Remaining risk, not resolved: the callback count is checked when the entity is listed
(frame N) and not again on the worker (frame N+1), so a callback added in between would
run on a worker; and Lua reached through other paths inside StandardBlendingRules
(slot +6F0h, 1801A6A40) was not traced. Verdict: deliberately supported by GMod with a
guard; worth measuring, and the gap above should be closed natively (re-check the
count in the worker item) before shipping it on by default.

## Tooling
- PE code analysis needs
  Ghidra 12.2+ with a 64-bit JDK 25+ (`GHIDRA_INSTALL_DIR`).
- `sdk2013/` is used as the reference source; every detail a patch depends on is
  confirmed in the installed binaries.

## Not done in this pass
- Per-module maps of client, server, engine, vphysics, GameUI are not done.
- Static-prop, skybox and VGUI paint paths in engine/client are not yet read.

## Next steps, in order
1. In-game run of model_staging (spawn session as on 13 Dec): compare the
   "mesh group (create+fill)" totals against 655 ms / 1,570 calls.
2. Same session with `-threads 8`: thread-pool report line, frame times, hitch counts.
3. CPU sample capture during play to split the 5.1 ms of static props between list
   building, lighting lookups and studiorender draws; then decide on a native fix.
4. Measure `cl_threaded_bone_setup 1` together with `-threads` (single player), then
   trace StandardBlendingRules for other Lua entry points.

## Frame pipeline and JIT, 13-14 Dec 2026

In the module, each switchable in `gthruster64/dist/gthruster-options.txt`:

- `render_thread`: GMod's EndFrame keeps the queued material system off behind its own switch (`gmod_mcore_test`). The module rewrites that one decision in memory, and the engine's own fallbacks stay. Verified in game: mode 2, and the render thread owns the device.
- `worker_pool`: the job pool grows from 3 to logical cores minus 2. Verified: 3 -> 6 workers.
- `threaded_bones`: bone setup runs on workers. The worker re-checks GMod's Lua callback count and bone manipulator, and leaves those entities to the game thread. Verified: 1200-5290 setups per 30 s on workers.
- `diag_jit`: a read-only monitor of LuaJIT's jit_State (trace count, limits, penalty cache with abort reason, chunk and line).

Measured in single player (rp map, window focused, 30 s windows):
- 81-170 fps. Every flat 20.0 fps window is the engine's unfocused-window throttle, not load.
- Particle updates (`CParticleMSG::UpdateNewEffects`) cost 0.2-2.5 ms per frame, depending on the scene; the 20 ms hitches show up only in heavy scenes. `r_threaded_particles` is 1, so the time is mostly the game thread waiting for the worker simulation.
- The 3D skybox's displacement chain spends 0.54-0.86 ms per frame in `CShadowMgr::RenderShadows`, more than the whole main-view world (0.2 ms). Timers on `RenderShadowList` (engine `150120`) and its steps are in place, not yet measured.
- The 60 ms hitches come from the spawn menu loading model icons (model hardware build about 24 ms, file reads about 9 ms).

JIT, single player:
- 829-842 traces alive. maxtrace is raised to 20000 by the module, so a trace-limit flush is unlikely; flushes are now counted.
- Of the 31 penalised positions, most are "NYI bytecode" at the entry of functions that loop with `pairs()`: `table.Merge`, `table.Copy`, the notification Think hook, halos, player options. Verified offline in the self-test: a `pairs` loop in this lua_shared aborts with NYIBC. This LuaJIT build does not compile `pairs`/`next` traversal, so every function built around one stays interpreted. That holds for every server, not only one.
- Fixing it natively means teaching this lua_shared's trace recorder to compile ITERN/`next`. Newer LuaJIT 2.1 does this with a new IR instruction and backend code. That is a large reverse-engineering job, not a patch, and it is not started.

Lookup cache: it now installs after the hand-over. Before, it stayed off after every takeover. VProf: the first report after start no longer includes totals from before the start (it showed up to 2311 ms per frame).

## Render thread in game: where the frame goes now (14 Dec 2026)
Measured from the second new-VM run (`dist/gthruster64-dll.log`, single player, rp_paralake_city_v6). The render thread was on, in queued mode 2 from 16:00:49.

**Game thread, 30 s VProf windows:**
- idle play: 8.97 ms/frame (111.5 fps);
- while spawning: 11.63 ms/frame (86 fps).

**Is the render thread the limit? No, on average.**
- EndFrame waits for the previous render-thread frame (`g_pThreadPool` vtable +58 on the job, `materialsystem` 1ACE0). That wait is VProf scope `Mat_ThreadedEndframe`.
- It stays under 0.5% of the window, so the render thread finishes before the game thread needs it.
- It shows up only in hitch frames, at 5–25 ms.
- So a faster D3D backend (D3D12) would not raise the average frame rate now: the game thread sets it.

**What is left on the game thread:**
- `CViewRender::Render`: 4.0–5.4 ms. It now records draws into the queue instead of executing them.
- 3D skybox: 1.5–1.9 ms, of which `CShadowMgr::RenderShadows` in the skybox displacement chain is 0.73–0.95 ms.
- `CMaterialSystem::Lock` (1E590), timed as "material lock (render-thread wait)": 0.8–1.8 s per 30 s window, max 130 ms. Every texture download on the game thread:
  - waits for the running render-thread job (vtable +58 at 1E653);
  - takes the global material mutex;
  - switches to the immediate context and runs the queued calls built so far (queued context vtable +718, then 24580).

  In queued mode, each first-use texture load is therefore a full sync with the render thread.
