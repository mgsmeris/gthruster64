# g64physics: design of our own physics engine behind a thin vphysics.dll

Inputs: `gmod-vphysics.md` (what the stock DLL serves and who calls it), `gmod-datacache.md`, `datacache-rewrite.md`, `fs-rewrite.md` (how earlier replacements were
scoped and tested), `native\core\g64core.h` (log, job scheduler, frame profiler). Labels as in the studies: **observed** (from the binaries), **inferred**, and
**claim from memory** for facts about the physics libraries, which were **not downloaded or read from source**: every such claim must be re-checked
against the pinned release before the first line is written (open question Q1).

## 1. Decision summary

* Build `vphysics.dll` as a **thin front** (about 5,500 lines): the three served interfaces and every handle class with the stock slot counts, translating Source units and types to
  an SI C table and back. Build `g64physics.dll` as the **engine** (about 17,000 lines of ours plus the library): no Valve types, no IVP, no `CUtlVector`.
* Physics library: **Jolt Physics (MIT)**. PhysX 5 is the runner-up; Bullet is third. Reasons in section 2.
* **One thread owns each environment** and every call into Valve code happens on it, at two points of the step (before and after). Workers (the g64 scheduler's) only run Jolt jobs and never
  call out. This is forced by the callbacks the game gives us (section 4) and is the main design constraint.
* The step itself runs in parallel on the g64 scheduler with the calling thread helping. It does **not** overlap the game's own work, because the server reads the results
  immediately after `Simulate` (observed, server 3BB216 then 3BB226 and 3BB277). Overlap exists only for work between steps (section 4.5).
* Eleven phases, each with an offline test against the **stock DLL used as an oracle** (it loads outside the game next to the game's `tier0.dll`, as the filesystem and datacache
  rewrites did). Roughly 24,000 new lines in total (section 7). Nothing is downloaded until the user decides (Q1).

## 2. Choosing the engine

### 2.1 What GMod uses (observed, `gmod-vphysics.md` sections 4 and 7)

Rigid bodies of convex pieces (static meshes for the world), fixed timestep, 7 constraint types plus groups and breakable constraints, ragdolls, springs, motion controllers
(`IMotionEvent`, 16 creates and 26 destroys on the server), shadow controllers driven by `UpdateShadow`/`ComputeShadowControl` (player and physgun-held props), a
player controller, fluid/buoyancy controllers, raycast vehicles with game-side traces, a collision solver callback, collision events with friction snapshots, trigger objects,
per-body damping, drag and buoyancy ratio, velocity limits (`Get/SetPerformanceSettings`), save/restore, `TraceBox` against a collide, `TraceCollide`, virtual meshes for
displacements, and 53 or more `IPhysicsObject` slots reachable from Lua.

### 2.2 Comparison (claims from memory; Q1 lists what to verify)

| | Jolt Physics | PhysX 5 | Bullet 3 (Bullet2 core) |
|---|---|---|---|
| License | MIT | BSD-3-Clause for the CPU code; GPU parts need NVIDIA's CUDA runtime under separate terms (not needed) | zlib |
| Size and build | about 100k lines of C++17, one CMake target, minutes to build, static lib of a few MB | about 1M lines, own build tooling that fetches binary dependencies, tens of MB of DLLs | about 300k lines, simple CMake |
| Multithreading | `JobSystem` is an abstract class (create job, queue jobs, barrier); the library has no thread pool of its own that we must accept; island and constraint-batch parallel solve, parallel broadphase and narrowphase | `PxCpuDispatcher` is pluggable, task graph per scene, island parallelism | `btITaskScheduler` pluggable (`btDiscreteDynamicsWorldMt`), only parts parallel (islands, some narrowphase), constraint solve less so |
| Determinism | opt-in cross-platform deterministic build; results independent of worker count; thread-safe event order must be sorted by us | deterministic on one binary and one machine with the same insertion order; enhanced-determinism scene flag; not cross-platform | deterministic single threaded; threaded runs differ |
| Constraints | fixed, point, distance (with spring), hinge, slider, cone, swing-twist, six-DOF, path, gear, rack-and-pinion, pulley | fixed, spherical, revolute, prismatic, distance, D6, gear | point2point, hinge, slider, cone-twist, 6DOF (spring), gear, fixed |
| Ragdolls | `Ragdoll` helper from a skeleton (swing-twist), constraint motors | reduced-coordinate articulations (best quality, heavy API) | `btMultiBody` or plain constraints |
| Vehicles | wheeled, tracked and motorcycle constraints | vehicle SDK (separate, snippet-grade in 5.x) | `btRaycastVehicle` |
| Character / shadow control | `Character`, `CharacterVirtual`, kinematic bodies, `MoveKinematic` | `PxController` | `btKinematicCharacterController` |
| Fluid / buoyancy | `Body::ApplyBuoyancyImpulse` for a plane and fluid velocity, sensors | none for rigid bodies | none |
| Contact callbacks | validate, added, persisted, removed; callbacks run on worker threads and must be thread safe | simulation event callback after the step; filter and contact-modify callbacks inside the step | per-tick and contact-added callbacks, narrowphase callback |
| Per-contact solver data | manifold in callbacks; applied impulses are not in the callback (verify, Q5) | contact pairs report impulses after the step | applied impulse per contact point |
| Concave dynamic bodies | no (static mesh only; dynamic bodies are convex or compound of convex) | no (convex or compound; triangle meshes kinematic or static) | compound of convex; GImpact for concave (slow) |
| Large piles | the strongest of the three in public benchmarks I know of (claim) | strong on CPU, best on GPU | weakest |

### 2.3 Recommendation: Jolt Physics

1. **The scheduler fits.** `JobSystem` is an interface; a subclass whose `QueueJob(s)` calls `G64Core::Submit` with `G64_FRAME` and whose barrier waits with `G64Core::Wait(done, G64_FRAME)` gives
   Jolt exactly the semantics of `g64core.h` (the caller helps with frame jobs, never picks up a streaming job). With PhysX the dispatcher gives the same, with Bullet less of the step is parallel.
2. **Determinism that matters for us.** Tests need bit-identical runs across worker counts to catch our own races; Jolt's cross-platform deterministic build gives that and PhysX does not promise it across thread counts.
   (Netcode is unaffected: GMod's physics is server authoritative.)
3. **Least custom code for the feature list** (table above): hinge/slider/point/swing-twist/pulley/distance map to the seven Source constraints; buoyancy has an API; kinematic bodies cover shadow control as a base.
   What none of the three has, we write ourselves in every case: the shadow-control spring (`ComputeShadowControl`), the vehicle model of `vehicleparams_t`, the player controller, motion controllers, friction snapshots and
   the collision-solver pair decision. Those are 30 to 40 percent of the work regardless of library.
4. **Footprint and risk.** MIT, one library, no GPU or binary dependencies, small enough to read when something misbehaves. A Source-engine replacement of vphysics built on Jolt already exists publicly (listed in
   `scouting-notes.md` as vphysics_jolt/"Volt", needs GMod-specific builds; **not read or evaluated here**), so the mapping is known to be feasible.
5. PhysX loses on build weight and API surface, and its best features (GPU, articulation quality) are ones we will not use. Bullet loses on parallel scaling, which is the whole point.

Jolt's costs, stated plainly: there is no concave dynamic body (not needed: `.phy` solids are already convex pieces); convex hulls carry a convex radius that makes resting contact a few millimetres off the IVP
look unless we set it to zero for hulls (Q3); the API changes between releases (pin one tag and vendor it); contact callbacks come from worker threads (our design forbids them from reaching game code anyway).

## 3. Architecture: thin front, engine behind it

### 3.1 Split (rule: Valve layout only where a binary we do not replace calls us)

```
engine.dll / client.dll / server.dll / datacache(ours) / tools
        |  VPhysics031, VPhysicsCollision007, VPhysicsSurfaceProps001 (stock vtables, stock slot counts)
        v
vphysics.dll  (front, game thread only)        <-- must keep: slot order, struct layouts of arguments, pointers that stay valid
        |  C table `G64Phys` (plain function pointers, u32 handles, SI units, no Valve types)
        v
g64physics.dll (engine)  --> Jolt (static)  --> g64core.dll (log, jobs, profiler)
```

**Must keep Valve-shaped (the callers fix them):** the 13/52/15 slots of the three served interfaces; the vtables of the handle classes the game holds (`IPhysicsEnvironment` 70 slots, `IPhysicsObject`
83, spring 7, constraint 13, group 7, shadow 15, player 17, motion 9, vehicle 18, fluid 7, friction snapshot 14, pair hash 8, collision set 3, `ICollisionQuery` 8, key parser 10; the slot-count
table in `gmod-vphysics.md` section 2 is the contract, including GMod's `GetBuoyancyRatio` at object slot 82 and the unused extras, which we implement as stock does); the SDK x64 layouts of `objectparams_t`,
`fluidparams_t`, `constraint_*params_t`, `vehicleparams_t`, `surfacedata_t` (0x60 bytes at the start of a 0x78-byte record), `vcollide_t`, `trace_t`; the callback interfaces we call (5/10/2/1/1 slots, section 5 of
the stock note); the `.phy` and BSP lump 29 formats on the input side; text formats `surfaceproperties.txt` and the `.phy` key block.

**Free to change (everything below the front):** object and shape storage, allocation, all IVP structures, the save format (`IPhysicsEnvironment::Save/Restore` payload is ours; old saves lose physics state, Q6),
threading, event batching, the broadphase, units, the collision margin, and the internal pair cache. The front is deliberately dumb: each virtual converts arguments and makes one table call. A virtual on a
handle class costs one array index with a generation check (about 5 to 10 ns) plus the table call.

**Tools.** `studiomdl`, `vbsp`, `vrad`, `hammer`, `hlmv`, `bspzip` also load `vphysics.dll` (observed). Our replacement must be loaded only by the game (the distribution design copies files into the game's folder:
the game's `bin\win64` is shared with the tools, so the loader must keep the stock file for non-game launches, Q7). `CollideWrite` and `UnserializeCollide` (0 game callers) only need to exist; tools keep stock.

### 3.2 The engine's C table

Same convention as `G64Core`: `G64PhysGet()` returns `const G64Phys*` with a leading `size`, entries only ever appended. Groups: world (create, destroy, gravity, air density, timestep, `Step`),
body (create from shape, destroy, motion type, position/orientation, velocities, forces and impulses, mass, damping, material, flags, user data, sleep), shape (from points, from planes, from box, from compact
surface bytes, from triangles, from virtual mesh callbacks; volume, area, bounds, mass centre, ortho areas, ray and shape traces), constraint, controller (shadow, player, motion, spring, fluid, vehicle),
pair rules (collision sets, pair hash, per-body filter versions), events (`G64ContactEvent`, `G64WakeEvent`, `G64BreakEvent` arrays drained after a step), save/restore (opaque blob), debug. Handles are
`u32 {index:24, generation:8}`. The engine owns all memory behind them, so objects the game destroys are freed by the DLL that allocated them, as stock (observed).

### 3.3 What lives where

| Component | In | Why |
|---|---|---|
| `IPhysicsCollision`, `IPhysicsSurfaceProps` data classes, key parser, `.phy` reader, hull and mesh cooking | engine, called through the table | offline testable without the front; cooking runs on jobs |
| Unit and type conversion, vtables, `trace_t` fill, `IPhysicsCollisionData` objects, callback dispatch to game interfaces | front | needs Valve headers |
| Pair-decision cache and prefilter, event buffers, controller pre-step | engine | no game calls on workers |
| Calls into `IMotionEvent`, `IPhysicsCollisionSolver`, event interfaces, `IVirtualMeshEvent`, `IConvexInfo`, `IPhysicsGameTrace` | front, at the two sync points on the owner thread | game code is not thread safe (4.1) |

## 4. Threading model

### 4.1 The constraint (observed and inferred)

* Stock vphysics creates no thread (observed). Every game call, including the callbacks into game code, happens on the game thread in call order. The game relies on it: the solver callback
  (`ShouldCollide`, server 3BD490) reads entity virtuals and, through `Entity:SetCustomCollisionCheck`, may run the Lua `ShouldCollide` hook (hook name in `lua_shared.dll`, chain not followed, Q4);
  `IMotionEvent::Simulate` implementations are entity code; event handlers spawn effects and call into Lua. The project's own Lua finding applies: one thread inside a Lua state at a time.
  **No game callback may ever run on a worker.** Jolt's contact and step listeners run on workers, so they may only touch engine data.
* The server steps and reads in one function (observed 3BB070), once per frame; client and server environments are separate objects (observed).

### 4.2 Rules

1. All front entry points are called on the environment's owner thread (the thread of its first `Simulate`; an environment is moved only by `TransferObject`-style explicit calls). Reads from other
   threads (the stock `IPhysicsCollision` is shared: `ThreadContextCreate` returns the same object, observed) go to the engine's shape queries, which take a shared lock; `Step` takes it exclusive.
2. A step is `PreStep` (owner thread) -> `Jolt::Update` (workers + owner helping) -> `PostStep` (owner thread). Workers never wait on game code and game code never waits on a worker except inside `Update`.
3. No lock is held across a game callback. No game callback reads engine state that a worker may be writing (state is quiescent between `Update` calls).
4. Engine-internal parallelism is limited to Jolt jobs and cooking jobs submitted with `G64_FRAME` (step) or `G64_LOAD` (cooking at map load) so the frame wait never picks up long jobs.
5. Event buffers are per worker (Jolt callbacks append lock-free) and merged after `Update` by a total order `(body id A, body id B, subshape ids, kind)`, so the delivered order does not depend on thread timing.

### 4.3 The step (per `Simulate(dt)`, called on the owner thread)

```
accumulate dt (stock semantics: fixed timestep, 0..n substeps, ResetSimulationClock after a hitch)
for each substep:
  PreStep (owner):
    1. run motion controllers: for each controller, for each attached active body: IMotionEvent::Simulate(...) -> accumulate force/torque for this substep
    2. run shadow controllers (ComputeShadowControl math in the engine, params already copied) and player controllers -> target velocities
    3. resolve pair decisions for new candidate pairs (4.4), fluid controllers (buoyancy impulses), vehicle controllers (wheel traces call IPhysicsGameTrace here)
    4. apply queued mutations (collision rule changes, filter version bumps, created/destroyed bodies)
  Update: Jolt::PhysicsSystem::Update(dt, 1, tempAllocator, G64JobSystem)   // game thread helps
  PostStep (owner):
    5. merge event buffers, deliver PreCollision/PostCollision/Friction/StartTouch/EndTouch/Fluid*/ObjectEnterTrigger/LeaveTrigger,
       ObjectWake/Sleep, ConstraintBroken, then PostSimulationFrame (the stock order is inferred, Q8: record it from the oracle)
```
`IsInSimulation` is true from step 1 to the end of step 5. `DestroyObject` during that window is queued (the stock delete queue, `EnableDeleteQueue`, observed in the server setup).

### 4.4 The collision-solver problem and the answer

`IPhysicsCollisionSolver::ShouldCollide(obj0, obj1, gameData0, gameData1)` is called by IVP when a pair is created, on the game thread. Jolt asks `OnContactValidate` on a worker the first time two
bodies' shapes overlap. We cannot call the game there.

Decision: **a pair-decision cache filled on the owner thread before the contact can exist.**
* The cache maps `(bodyA, bodyB)` to `{collide, versionA, versionB}`; entries are invalidated when either body's filter version changes. The stock contract already requires the game to call
  `RecheckCollisionFilter` after changing rules (observed warning EBED0), which bumps the version.
* In step 3 of PreStep, for every active or newly activated body, the engine asks Jolt's broadphase for bodies in the body's AABB grown by `|v|*dt*2 + margin`; each pair without a valid entry is
  passed to the front, which calls `ShouldCollide` once and stores the answer. Jolt's worker-side `OnContactValidate` only reads the cache (lock-free) and, on a miss, returns **"do not collide this substep"** and
  queues the pair so the next PreStep decides it. A miss means a pair that was not within the grown AABB one substep ago, i.e. appeared by teleport; the stock engine would collide it immediately, ours one substep late.
* Pairs flagged by the stock callback flags as not needing the solver (callback flags are per object, `SetCallbackFlags` slot 22) take the native path: collision sets, the object pair hash, collision-group rules
  expressed as data, and `EnableCollisions`. Only flagged objects reach the game.
* `ShouldSolvePenetration`, `AdditionalCollisionChecksThisTick` and `ShouldFreezeObject/Contacts` become PostStep or PreStep checks on flagged bodies (inferred use; measure in the oracle).
Cost: the game's solver callback runs about as often as before (once per new pair), but in a batch, not interleaved with the solve.

### 4.5 Where the parallel speedup comes from, and where it does not

* Inside `Update`: broadphase update, narrowphase, island solving, CCD, sleeping: the library parallelises these over the job system. Gain depends on body count, island sizes, and core count. One capture in
  `scouting-notes.md` shows physics at 1.8 ms of a 29.9 ms game-thread frame, so on a light scene there is little to gain; the target is heavy servers (the stock DLL warns `large friction system (%d objects)` and
  `collision detection getting expensive`, observed strings) and spikes. Gate in phase 2: measure against the oracle at 1k/5k/20k bodies before building the rest (Q9).
* Outside `Update` (gain independent of the step): **shape cooking** (convex hulls, mesh BVH, `ConvertPolysoupToCollide` over a whole map, `.phy` hull rebuild) on `G64_LOAD` jobs, which also shortens map load; **broadphase
  optimisation and temp-arena resets** after the step, on idle workers while the game does other work; **next-frame pair prefilter work that does not call the game** (candidate list building).
* No overlap of the step with game code: not available (4.1). An opt-in deferred mode for client-only effect environments (read results one frame late) is possible and out of scope until measured (Q10).

## 5. Mapping the stock features onto Jolt

| Stock feature | Engine implementation | Notes |
|---|---|---|
| Convex pieces from `.phy` | decode IVP ledges (section 6) to point sets; `ConvexHullShape` per piece with convex radius 0; `StaticCompoundShape` per model; mass properties from our own piece volume integral, not Jolt's | shapes shared between bodies of the same model (refcounted by collide handle) |
| World triangles, virtual meshes | static `MeshShape`; virtual mesh = triangle list from `IVirtualMeshEvent` copied at creation | cooked on jobs |
| Static prop box, `BBoxToCollide` | `BoxShape` | |
| Objects | `Body` with user data = front handle; motion type static/dynamic/kinematic mapped from static/motion-disabled/shadow; `EnableCollisions(false)` -> filter, not removal | `EnableMotion(false)` keeps the body in the broadphase as static |
| Gravity, air density, drag | gravity per body toggled by flag; drag via per-step force from `SetDragCoefficient` and area tables (`dragAxisAreas` from `.phy`, observed in the header) | IVP drag model measured in the oracle (Q3) |
| Damping | per body linear and angular damping; map stock `speed/rot damping` (observed fields `speedDamping`, `rotSpeedDamping` in the save table) through a calibrated function | |
| Velocity limits | `Get/SetPerformanceSettings` (used by both game modules, observed) -> `MaxLinearVelocity`, `MaxAngularVelocity` per body and `MaxCollisionChecksPerTimestep`-style budget | |
| Surface properties | friction, elasticity, density, thickness from `surfacedata_t`; pair mixing rule measured in the oracle, implemented in `OnContactAdded` settings | friction/restitution combine is the biggest feel factor (Q3) |
| Sleep | Jolt island sleep with thresholds calibrated; `Wake`, `Sleep`, `IsAsleep` direct; activation listener -> `ObjectWake/Sleep` events | |
| Constraints | ragdoll -> swing-twist with the limits in `constraint_ragdollparams_t`; hinge -> hinge; fixed -> fixed; sliding -> slider; ballsocket -> point; length -> distance (rigid or min/max); pulley -> pulley; spring -> distance with spring settings. Breaking: read the constraint's accumulated lambda after the step against `strength/forceLimit/torqueLimit`, raise `ConstraintBroken` in PostStep | `GetStress`-style readouts come from lambdas |
| Constraint group | engine object holding iteration hints and a "disable collisions among members" set | |
| Motion controllers | 4.3 step 1; the returned linear and angular are treated as accelerations applied over the substep, per the SDK `simresult_e` | |
| Shadow controller, `ComputeShadowControl` | port of the stock math (pure function of `hlshadowcontrol_params_t`, `secondsToArrival`, `dt`; bit-compare against the oracle); applied as a velocity target on a kinematic-capable body, with `MaxSpeed`, teleport distance, step-up | |
| Player controller | port; `ShouldMoveTo` callback in PreStep | |
| Fluid controller | per step, bodies overlapping the fluid volume get `ApplyBuoyancyImpulse` with plane, density, damping, current velocity from `fluidparams_t`; `FluidStart/EndTouch` from overlap diffs | |
| Vehicles | port of the stock vehicle model (about 5 KB of code at 22110-24AE0) as a pre-step force generator with wheel objects as bodies; wheel traces through `IPhysicsGameTrace` | most work in the controller group |
| Friction snapshots | per body list of this step's contacts from the contact listener (point, normal, materials, relative speed, normal impulse); `MarkContactForDelete` and `RecomputeFriction` act on that list and on per-pair overrides in the next solve | applied impulse availability is Q5 |
| Collision events | contact added/persisted/removed -> buffered `G64ContactEvent`; thresholds and callback flags decide which events are produced | |
| Triggers, fluids as sensors | Jolt sensor bodies | |
| Traces | `TraceBox` (3 overloads), `TraceCollide`, `IsBoxIntersectingCone`: our own queries on shapes, no body needed (stock takes a bare `CPhysCollide`) | thread-safe and read-only |
| Save/restore | engine blob: bodies, constraints, controllers by handle with game data mapped through `ISave`; format private | |

## 6. Data formats the engine must read

1. **`.phy`**: parse `VPHY` header (`modelType` 0), the IVP compact surface (id `IVPS` at +0x2C observed, legacy header-less form, byte-swapped id), the ledge tree and each ledge's triangles and points to
   recover convex pieces; reject `MOPP`-only data as stock does; keep `dragAxisAreas` and the packed axis map; copy the trailing key text to `pKeyValues` (`gmod-vphysics.md` 6.1). The layout past the id is
   inferred from the public IVP description and must be proven by round trip against the oracle on every `.phy` in the install (phase 1).
2. **BSP lump 29** blocks go to the same reader; engine polysoup and virtual mesh paths go to the triangle cooker.
3. **`surfaceproperties*.txt`** and the `.phy` key block: both text KeyValues; the parser must give the same indices, the same string-table order and the same fallbacks (index 0 above 0x7F, 0xF000 shadow) as stock.
4. **Savegame**: ours. The stock save carries `vphysics_save_*` tables; no import (Q6).

## 7. Phases (each is testable offline; sizes are new lines of ours and a rough effort class: S 1-2 days, M 3-5, L 1-2 weeks)

| # | Phase | Contents | Offline test (oracle = stock DLL) | Size |
|---|---|---|---|---|
| 0 | Oracle harness | `physoracle.exe`: loads stock `vphysics.dll` by full path with the game's `tier0.dll`, runs scripted scenarios through the SDK headers, records every call's arguments and results and the per-step state of every body; same driver later runs ours | stock vs stock twice gives identical traces (checks harness and IVP determinism); recording replays | 1,500, S |
| 1 | Data layer and queries | engine skeleton; surface props parser and tables; key parser; `.phy` reader and hull cooking; `CPhysCollide` object (volume, area, AABB, extent, mass centre, ortho areas, index); `ConvexFromVerts/Planes`, `BBoxToConvex/Collide`, `Polysoup*`; `TraceBox/TraceCollide`; front with all three interfaces and every slot present, unimplemented slots report once and return the stock failure value (as `fs-rewrite.md`) | every `.phy` in the game's VPKs: bounds, volume, area, mass centre, piece count within 1e-3 relative of stock; 1M random rays and 100k box traces: fraction and normal within 1e-3; all `surfaceproperties` entries and the whole key text of every model identical | 6,000, L |
| 2 | Environment core and the parallel gate | `G64Phys` world and body API; Jolt integration; `G64JobSystem` on `g64core.h`; fixed-step accumulator; bodies, gravity, damping, velocities, forces, sleep, active lists, material mixing, velocity limits, drag; no callbacks | scenario set (drop, slide, bounce, roll, spin, stack of 10, 500-box pile) against stock with tolerances on final pose, energy and rest time; results identical at 1, 2, 8 workers (deterministic build); **gate**: step time at 1k/5k/20k bodies, 1-8 workers, versus stock | 4,000, L |
| 3 | Callbacks and filtering | pair-decision cache, collision sets, pair hash, solver callbacks at the sync points, event buffers and delivery, friction snapshot, `IPhysicsCollisionData`, wake/sleep events, triggers | recorded event sequences (kind, pair, tick) match stock for the scenarios, order stable across worker counts; a checker asserts no game callback runs off the owner thread | 3,500, L |
| 4 | Constraints and ragdolls | the seven constraint kinds, groups, springs, breakable, `ConstraintBroken`; ragdoll set-up from the `.phy` key block | ragdoll drops from real models' constraint keys: joint angles and final pose within tolerance, no explosion over 60 s; breakable strength thresholds; pendulum and slider traces | 3,000, L |
| 5 | Controllers | motion controllers, shadow controller (`ComputeShadowControl` bit-compare), player controller, fluid/buoyancy, vehicle model | pure-function compare of shadow control; floating objects reach stock equilibrium depth; scripted vehicle drive traces within tolerance | 4,500, XL |
| 6 | World geometry | polysoup to mesh collide, virtual meshes, big static meshes, cooking on jobs | lump 29 and polysoup of real maps in the install: bounds and 100k rays equal stock | 1,500, M |
| 7 | Save/restore | engine blob plus front mapping through `ISave/IRestore` | round trip in one process; state equality after restore | 1,200, M |
| 8 | Performance | arena allocators, island and batch tuning, per-scope profiler ids (`ProfId`/`ProfAdd`), frame-time percentiles, deferred cooking at map load | scale benchmark with percentiles at 1-8 workers; no regression against the gate numbers; identical results across worker counts | 1,500, M |
| 9 | Integration build | `vphysics.dll` with `G64TestedBuilds` export; call replay of the server's recorded setup sequence (4.2 of the stock note) and of `PhysFrame` | a recorded call trace (from the oracle run of a map load and 60 s of play-style calls) replays against our front with every return value in range | 600, S |
| 10 | Behaviour calibration | fit damping, drag, friction/restitution combine, sleep, convex radius, penetration slop against the oracle with per-scenario error budgets (section 8) | all scenario budgets met; report of residuals checked in | 700, M |

Total about 28,000 lines including phase 0; the front is about 5,500 of it. Phases 0-1 need no simulation library except hull and ray code; phase 1 already uses Jolt shapes, so the download decision (Q1) comes before it.

## 8. Behaviour players and addons will notice, and how to keep it small

| Difference | What the player or addon sees | Mitigation | Check |
|---|---|---|---|
| Friction and restitution combine rule, rolling resistance | sliding distance, bounce height, how props stop | measure the stock rule with the oracle (two-material drops and slides), implement it in contact settings | sliding/bounce error budget 5 percent |
| Solver (IVP friction system vs sequential impulse) | stack stability, pile settle time, jitter, how hard props shove each other | tune iterations, slop and Baumgarte against the oracle; per-body mass scaling for large mass ratios | stack-of-10 and pile scenarios |
| Convex radius and collision margin | objects rest slightly apart, visible gap or sink | zero convex radius on hulls, small fixed penetration slop | resting height error under 1 mm |
| Damping and drag model | thrown props slow down differently; `SetDamping`/`SetDragCoefficient` addons feel off | calibrated mapping from stock inputs, drag as per-step force using `dragAxisAreas` | fall-with-drag and spin-down traces |
| Inertia of compound models | spin rates after hits | compute inertia from the pieces as stock does; apply the stock rotational inertia limiting (`rotInertiaLimit`, observed field in `objectparams_t`) | spin scenarios |
| Velocity limits and speed clamps | fast props and CCD tunnelling | set limits from `PerformanceSettings`; linear-cast motion quality for fast small bodies | bullet-through-thin-wall test |
| Pair creation timing | a pair appearing by teleport collides one substep late (4.4) | prefilter margin; invalidate on teleport (`SetPosition(isTeleport)`) so the cache is rebuilt before the step | teleport scenario |
| Event timing and order | collision sounds, damage and `PhysicsCollide` hooks one substep earlier or later; event order differs when objects are created in a different order | deterministic merge order; deliver in PostStep like stock | event-sequence compare |
| Constraint stiffness, ragdoll limits | ragdolls twitch, limbs overstretch, ropes stretchy | match limits and constraint softness per type; limit motors | ragdoll scenarios |
| Shadow controller and player push | physgun-held props, standing on props | exact port of the stock math (bit-compare) | pure-function test |
| Vehicles | suspension, grip, drift | port, not reinterpretation | scripted drive |
| Save games | saved physics state from older builds cannot be restored | document; positions of entities are restored by the game, bodies are rebuilt | Q6 |
| Performance (positive) | fewer frame spikes on big piles; map load faster from parallel cooking | measured in phase 8 | percentile report |

## 9. Risks (ranked) and open questions

**Top risks.**
1. **Game callbacks versus parallel workers.** The solver, motion controllers, events and (possibly) Lua hooks are not thread safe and are invoked synchronously by the stock engine mid-step. The sync-point
   design (4.3, 4.4) is sound, but pairs and controllers become batched and one substep late in edge cases; a wrong decision shows as props passing through or catching on each other.
2. **IVP feel parity across the addon ecosystem.** Thousands of addons are tuned against IVP damping, friction mixing and solver behaviour; any systematic difference is visible and reported as a bug. The oracle and the budgets
   in phase 10 reduce it, they cannot remove it.
3. **`.phy` decoding and shape fidelity.** The collision data is IVP's own structure (observed): a wrong ledge decode gives wrong collision, mass or inertia for a model, and addon models can contain unusual data
   (MOPP, legacy headers, byte-swapped consoles models). Mitigation is a bulk test over every model in the install and a fallback to bounding boxes with a logged warning.

**Other risks.** The payoff may be small on light servers (physics 1.8 ms in one capture); the Lua `ShouldCollide` path is unconfirmed; Jolt API churn; tools loading `vphysics.dll` (3.1).

**Open questions.**
* **Q1 (user decision, needs a download).** Pin a Jolt release (version, vendoring as a git submodule or a source drop, flags: cross-platform deterministic for tests and a fast build, double precision off, profiler and debug renderer off). Re-verify every "claim from memory" in 2.2 against that tag: job system interface, thread-safety of contact callbacks, broadphase queries during `Update`, `ApplyBuoyancyImpulse` signature, hull builder limits, determinism flag and its cost.
* Q2 Layout of the IVP compact surface beyond the id (3 dummy dwords, ledge and triangle records, point offsets): verified by phase 1's round trip.
* Q3 Stock friction/restitution combine, damping, drag, sleep thresholds, penetration handling and the step accumulator: measured with the oracle, not read from code.
* Q4 Does `ShouldCollide` (server 3BD490) reach Lua? Decides whether pair decisions may cost microseconds or milliseconds; follow the call chain.
* Q5 Whether Jolt's contact callback exposes applied impulses (needed for `GetNormalForce` and `GetEnergyAbsorbed` in friction snapshots); else derive from the velocity change across the contact.
* Q6 Policy for saves made with the stock DLL: ignore the physics block or convert.
* Q7 Loader: which process loads our `vphysics.dll` (game only), and what the tools get.
* Q8 Exact stock event order within a step, recorded from the oracle.
* Q9 Go/no-go on measured step cost at scale versus stock (phase 2 gate), including the share of frame time physics takes on the servers the project targets.
* Q10 Whether a deferred (one frame late) result mode is acceptable for client effect environments; only after Q9.
* Q11 The three environment slots 67-69, the vehicle's 18th slot and the five surface-prop extras are unused by the game modules; implemented as stock behaves unless a tool or addon is found that calls them.
* Q12 Allocation and threading of `IPhysicsCollision` queries from threads other than the game thread in GMod (the shared thread-context object suggests there may be some).
