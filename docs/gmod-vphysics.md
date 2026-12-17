# GMod x64 vphysics.dll: what the stock DLL serves

Binary: `GarrysMod\bin\win64\vphysics.dll`, 1,412,760 bytes, sha256 `598b9681001461b83e11538b59b482d7fc1198e42eed6f56a4e4e46e0e131356`,
PE32+ x64, image base 0x180000000, link time 2025-11-07 22:46 UTC, SizeOfImage 0x166000. All addresses are RVAs (hex) unless written as full VAs.
Sections: .text 1000 (E858F), .rdata EA000, .data 11F000, .pdata 137000 (4,101 unwind entries; leaf functions have none), _RDATA 144000, .reloc 164000.
Build path string (10E938): `C:\buildworker\rel_hl2_win64\build\src\vphysics\Retail\x64\vphysics.pdb`. Source paths inside: `vphysics\physics_environment.cpp`,
and 16 `ivp\...` files (ivp_collision, ivp_controller, ivp_intern, ivp_compact_builder, ivp_utility). It is Valve's x64 Source build with IVP and qhull
linked in (qhull strings at F0B00-F6700), not a GMod rewrite.

Method: a Python PE reader with a disassembler (export directory, `InterfaceReg` chain, vtable discovery by `lea`/`.data` references because RTTI is
stripped, per-slot size and call summaries), a register-taint pass over the three game modules for the call counts, and a search of every module under
`bin\win64` and `garrysmod\bin\win64` for the interface strings. SDK reference: `sdk2013/mp/src/public/vphysics_interface.h`, `vcollide.h`,
`vcollide_parse.h`, `vphysics/*.h`. The SDK slot numbers are the MSVC x64 layout: IAppSystem 0-4 where the class has it, then own virtuals; the three
overloaded `TraceBox` are laid out in reverse declaration order. Companion studies: `gmod-studiorender.md`, `gmod-datacache.md`, `gmod-filesystem.md`.

Labels: **observed** = read from bytes, code or strings, with an RVA. **inferred** = concluded from surrounding evidence.
Nothing was run in the game; no timing was measured. The REA session is shared and its open target switched to another agent's binary while I worked (one decompile returned `materialsystem.dll`, discarded). Every fact in this note comes from the Python disassembly of `vphysics.dll` and the three game modules; the two REA decompiles that did return `vphysics.dll` (12B60, D150) were re-checked against the disassembly (2.1). I did not call `close_binary`.

---

## 1. Exports and served interfaces

### 1.1 Exports (observed, export directory at 11E000, DLL name `vphysics.dll`)

| Ordinal | Name | RVA | Kind |
|---|---|---|---|
| 1 | `CreateInterface` | B8770 | code |
| 2 | `cvar` | 135AE0 | data (never written by this DLL; no vstdlib import) |

Imports (observed): `tier0.dll` 22 (`g_pMemAlloc`, `Msg`, `Warning`, `DevMsg`, `Error`, `WriteMiniDump`, `GetCPUInformation`, `ThreadGetCurrentId`,
`CThreadSpinRWLock` x5, `CThreadFastMutex::Lock`, `CThreadLocalBase` x4, `ThreadInterlockedAssignIf128`, `g_Telemetry`, `Plat_IsInDebugSession`) and
`KERNEL32.dll` 81 (CRT startup, `CreateFileW`/`ReadFile`/`WriteFile` from the CRT, `Tls*`, `Fls*`). **No `vstdlib`, no `filesystem`, no `steam_api`, no
`CreateThread`/thread-pool import:** the DLL starts no threads and does no file I/O of its own (observed).

### 1.2 CreateInterface (observed, B8770)

Standard `InterfaceReg` walk: head pointer at 135B00, node `{ fn (+0), name (+8), next (+0x10) }`, byte-wise name compare, `*pReturnCode = 0` on a hit
and a tail jump to `fn`, `= 1` and null on a miss. Three static initialisers register the nodes (1000, 1050, 1820 jumping to the registrar B8750).

### 1.3 Served interfaces (observed)

Exactly three. `VPhysicsDebugOverlay001` (string EC040) is **not served**: it is requested from a factory (see 4.4).

| Name (string RVA) | Factory | Object (.data, vptr statically initialised) | Vtable | Slots | SDK |
|---|---|---|---|---|---|
| `VPhysics031` (EA670) | 5400 | 11F020 | EA608 | **13** | 13 (5 IAppSystem + 8) |
| `VPhysicsCollision007` (EABE0) | C740 | 11F0D8 | EAA40 | **52** | 52 |
| `VPhysicsSurfaceProps001` (EC448) | 19270 | 120B38 | EC598 | **15** | 10 |

`IPhysics` slots (observed, EA608): 0 Connect 4E10 (returns true, ignores the factory), 1 Disconnect 4E40, 2 QueryInterface 4EA0 (forwards to this DLL's
own `CreateInterface` through B87D0), 3 Init 4E50, 4 Shutdown 4E80, then CreateEnvironment 4EC0 (a `CUtlVector` push of a new environment built by 12CD0
and ctor 114F0), DestroyEnvironment 4FC0, GetActiveEnvironmentByIndex 5040, CreateObjectPairHash 5060, DestroyObjectPairHash 5070 (the shared
"call destructor if non-null" stub, also the body of DestroySpring, DestroyConstraintGroup, DestroyShadowController, DestroyMotionController, DestroyVehicleController and `IPhysicsCollision::DestroyQueryModel`), FindOrCreateCollisionSet 5090 (limit 0x20 elements, observed `cmp ebx,0x20`),
FindCollisionSet 5140 (0x88-byte records), DestroyAllCollisionSets 5180. Identical to the SDK order; no GMod slot.

---

## 2. Every vtable, slot count, and the difference from the SDK

The classes behind the handles callers hold. RTTI is stripped, so classes are identified by what the creating function installs (`lea` of the vtable in the
constructor reached from the `IPhysicsEnvironment::Create*` slot). Counts are exact (the run of code pointers ends at a non-code qword).

| Interface (SDK) | Implementing vtable | Slots | SDK | Verdict |
|---|---|---|---|---|
| IPhysics | EA608 | 13 | 13 | same |
| IPhysicsCollision | EAA40 | 52 | 52 | same order, TraceBox reversed (31 ray+mask+IConvexInfo, 32 ray, 33 vectors) |
| IPhysicsSurfaceProps | EC598 | 15 | 10 | **+5**, section 2.3 |
| IPhysicsEnvironment | EBBD8 | 70 | 67 | **+3 at the end**, section 2.1 |
| IPhysicsObject (CPhysicsObject) | ECBF0 | 83 | 82 | **+1 at the end**, section 2.2 |
| IPhysicsSpring | ED888 | 7 | 7 | same |
| IPhysicsConstraint | EB6A0 (secondary base EB708, 5) | 13 | 13 | same (all seven creators share vtable EB6A0) |
| IPhysicsConstraintGroup | EB420 | 7 | 7 | same |
| IPhysicsShadowController | ED5A0 (second base ED560, 8) | 15 | 15 | same |
| IPhysicsPlayerController | ED4A0 (bases ED460, ED528) | 17 | 17 | same |
| IPhysicsMotionController | EC8A0 (base EC860, 8) | 9 | 9 | same |
| IPhysicsVehicleController | EE0B8 (base EE148, 5) | 18 | 17 | **+1 at the end**: slot 17 at 23C90, 31 bytes, one vcall at +0xE0 |
| IPhysicsFluidController | EC2B0 | 7 | 7 | same |
| IPhysicsFrictionSnapshot | EC3D8 | 14 | 14 | same |
| IPhysicsObjectPairHash | EC130 (base EC118, 3) | 8 | 8 | same |
| IPhysicsCollisionSet | EA698 | 3 | 3 | same (EnableCollisions 5200, DisableCollisions 51D0, ShouldCollide 53F0 = `bt`) |
| ICollisionQuery | EB100 | 8 | 8 | same |
| IVPhysicsKeyParser | EE3C8 | 10 | 10 | same |
| CPhysCollide (the loaded model; opaque to callers) | EAF70 | 15 | n/a | 0x28-byte object built by BCF0 |

A second 83-slot vtable at EC958 has `~dtor` at 1A690 and **all 82 other slots pointing to one trap function C036C** (observed). It is an inert
"dead object" vtable (inferred: installed on a destroyed `CPhysicsObject` so a stale pointer traps instead of corrupting).
The slot-to-name mapping of the 70 environment slots and 83 object slots was checked against the SDK order by function size and body (setters are
5-byte stores, `SetGravity` carries the `Set Gravity %.1f (%.3f tolerance)` string at 150F0, `DestroyObject` carries `Deleted NULL vphysics object` at
13250, `OutputDebugInfo` is the 1,265-byte slot 81 with the `Object: %s` string, and so on). No reordering was found.

### 2.1 IPhysicsEnvironment +3 (observed bodies, inferred meanings)

| Slot | Offset | RVA | Body | Meaning |
|---|---|---|---|---|
| 67 | 0x218 | 12BF0 | `mov rcx,[rcx+8]; jmp D150` | tail-calls the internal creator the SDK slot 16 `CreateHingeConstraint` (12B60) also uses; slot 16 first copies 0x40 bytes of the caller's params into a local and zero-fills the next 0x18, slot 67 passes the caller's pointer through: an overload for a longer hinge parameter struct (inferred) |
| 68 | 0x220 | 15300 | `movzx eax, byte [rcx+0xCC]` | getter for the byte `SetQuickDelete` (slot 44, 152E0) writes: `GetQuickDelete` (name inferred) |
| 69 | 0x228 | 73E0 | `ret 0` | no-op stub (the same stub is TraceRay 56 and SweepCollideable 57) |

**No call site in `engine.dll`, `client.dll` or `server.dll` uses slots 67-69** (taint pass, section 4). Neither `TraceRay` nor `SweepCollideable` does work in the
stock DLL (observed: both are `ret 0`); the game traces physics objects with `IPhysicsCollision::TraceBox` instead.

### 2.2 IPhysicsObject +1 (observed)

Slot 82 (offset 0x290, RVA 1BB60): `movss xmm0,[rcx+0x54]; ret`. `SetBuoyancyRatio` (slot 37, 1DB90) is `movss [rcx+0x54],xmm1; ret`, so slot 82 is
**`GetBuoyancyRatio`**. It is real use: the Lua method `PhysObj:GetBuoyancyRatio` (server.dll 1B3530) calls vtable offset 0x290 (observed, section 7).
Everything else, slots 0-81, is the SDK order (`GetGameData` 17, `GetCollide` 73, `CreateFrictionSnapshot` 79, `OutputDebugInfo` 81).

### 2.3 IPhysicsSurfaceProps +5 (observed bodies)

Slots 0-9 are the SDK order (dtor 17F00, ParseSurfaceData 18740, SurfacePropCount 19260 = `mov eax,[rcx+0x80]`, GetSurfaceIndex 18500 with the string
`$MATERIAL_INDEX_SHADOW`, GetPhysicsProperties 182A0 with `default`, GetSurfaceData 184A0, GetString 18440, GetPropName 18390,
SetWorldMaterialIndexTable 19220, GetPhysicsParameters 18250). The extras are small internal accessors, probably the base-class
`IPhysicsSurfaceProps_Internal` of Valve's source (inferred): 10 = index to record (181D0, record stride **0x78**, base `[this+0x70]`, count `[this+0x80]`, 0xF000
maps to the shadow index `[this+0x1CC]`), 11 = record pointer to index (18210, divide by 0x78), 12 = `lea rax,[rcx+0xB0]` (181C0), 13 = index remap through the
128-entry word table at `[this+0xC8]` (19200), 14 = the shadow-material name for 0xF000 (18420). **No module calls slots 10-14** (section 4).

### 2.4 Implications of the 0x78 stride

`GetSurfaceData` returns a pointer into the record array (184A0 computes `index*0x78 + [this+0x70]`). The SDK `surfacedata_t` is 0x60 bytes (physics 5 floats,
audio 6 floats, 10 name ushorts, game props 12 bytes, 10 handle shorts); the record is 0x18 bytes larger (inferred: name and string-table indices). Callers
read the `surfacedata_t` at record offset 0 and never see the tail, so a replacement must return a stable pointer into an array of at-least-0x60-byte records.

---

## 4. Who calls what

Method: find each module's globals that receive `CreateInterface("VPhysics031"|"VPhysicsCollision007"|"VPhysicsSurfaceProps001")`, then run a linear register
taint (global -> object, `mov r,[obj]` -> vtable, `call [vtable+off]` -> record; spills to `[rsp+x]`/`[rbp+x]` followed; results of `physics->CreateEnvironment`
(slot 5) and `GetActiveEnvironmentByIndex` (slot 7) tag the stored environment global). Counts are **call sites**, a **lower bound**: a pointer copied through memory
or a struct field is not followed. `e/c/s` = engine / client / server.

Globals (observed): engine `physics` D9CD48, `physcollision` 89AF08 and DBD278 (two copies), `physprops` 89AF00; client A32830 (physics), A32838 and A8DED0
(collision), A32848 (surface), A32840 (environment); server E747D8, E747E0 and F05FD8, E747F0, E747E8. Factories at `CreateInterface` sites: engine 18C900-18C91D
(surf, collision) and 22905F, client 2A132B-2A1359, server 3B42C3-3B42FB. **`datacache.dll` also holds the collision interface (6F528):** 2x CollideSize (slot 17),
1x VCollideLoad (36), 2x VCollideUnload (37). `studiorender.dll` and `launcher.dll` hold the pointer and never call it.

Totals of recognised call sites: engine 27, client 195, server 375.

### 4.1 IPhysics (client and server only; engine never calls it)

CreateEnvironment 5 (0/1/1), DestroyEnvironment 6 (0/1/1), CreateObjectPairHash 8 (0/2/2), DestroyObjectPairHash 9 (0/2/2), FindOrCreateCollisionSet 10 (0/2/2),
FindCollisionSet 11 (0/2/2), DestroyAllCollisionSets 12 (0/1/1). Slot 7 never. **Client and server each create their own environment**
(server 3B43C0, client 29FA00); the two never share state.

### 4.2 IPhysicsEnvironment (0/48/181 sites; slot, name, client/server)

1 SetDebugOverlay 0/1; 3 SetGravity 3/3; 4 GetGravity 1/2; 5 SetAirDensity 1/2; 6 GetAirDensity 1/2; 7 CreatePolyObject 3/3; 8 CreatePolyObjectStatic 6/7;
9 CreateSphereObject 1/3; 10 DestroyObject 2/2; 11 CreateFluidController 1/3; 13 CreateSpring 0/3; 14 DestroySpring 0/3; 15 CreateRagdollConstraint 0/2;
16 CreateHingeConstraint 0/2; 17 CreateFixedConstraint 0/12; 18 CreateSlidingConstraint 0/1; 19 CreateBallsocketConstraint 1/3; 20 CreatePulleyConstraint 0/1;
21 CreateLengthConstraint 0/1; 22 DestroyConstraint 1/39; 23 CreateConstraintGroup 0/1; 24 DestroyConstraintGroup 1/2; 27 CreatePlayerController 0/1;
28 DestroyPlayerController 0/3; 29 CreateMotionController 3/16; 30 DestroyMotionController 4/26; 31 CreateVehicleController 0/1; 32 DestroyVehicleController 0/1;
33 SetCollisionSolver 1/1; 34 Simulate 1/3; 35 IsInSimulation 2/6; 36 GetSimulationTimestep 0/2; 37 SetSimulationTimestep 1/1; 38 GetSimulationTime 1/0;
41 SetCollisionEventHandler 1/1; 42 SetObjectEventHandler 0/1; 43 SetConstraintEventHandler 0/1; 45 GetActiveObjectCount 1/3; 46 GetActiveObjects 1/3;
47 GetObjectList 2/2; 49 CleanupDeleteList 0/1; 50 EnableDeleteQueue 0/1; 51 Save 1/1; 52 PreRestore 1/1; 53 Restore 2/2; 54 PostRestore 1/1;
58 GetPerformanceSettings 2/2; 59 SetPerformanceSettings 1/1; 65 EnableConstraintNotify 0/1.
Never called: 0 dtor, 2 GetDebugOverlay, 12 DestroyFluidController (the shared Destroy stub is reached through other slots), 25/26 shadow controller create/destroy
(shadow controllers come from `IPhysicsObject::SetShadow`), 39 ResetSimulationClock (the `Reset physics clock` message is in `PhysFrame`, but the call was not recognised), 40, 44, 48, 55-57, 60-64, 66-69.

The server's one-time setup (server 3B43C0, observed order): `CreateEnvironment`, `SetPerformanceSettings`, `CreateObjectPairHash`, `SetDebugOverlay(engine factory)`,
`EnableDeleteQueue(true)`, `SetCollisionSolver`, `SetCollisionEventHandler`, `SetConstraintEventHandler`, `EnableConstraintNotify(true)`, `SetObjectEventHandler`,
`SetSimulationTimestep`, `SetGravity`. The per-frame step is the server function at 3BB070 (strings `PhysFrame`, `Reset physics clock`): `Simulate` (3BB216) is
followed **immediately** by `GetActiveObjectCount` (3BB226) and `GetActiveObjects` (3BB277) in the same function, i.e. the game reads the results right after the step.

### 4.3 IPhysicsCollision (engine 21, client 60, server 74 sites; e/c/s)

1 ConvexFromVerts 0/4/4; 3 ConvexVolume 0/1/1; 6 ConvexFree 0/1/1; 10 PolysoupCreate 1/1/1; 11 PolysoupDestroy 2/2/2; 12 PolysoupAddTriangle 1/1/1;
13 ConvertPolysoupToCollide 1/0/0; 14 ConvertConvexToCollide 0/4/4; 16 DestroyCollide 1/1/1; 17 CollideSize 1/0/0 (+2 datacache); 20 CollideVolume 0/2/3;
21 CollideSurfaceArea 0/1/1; 22 CollideGetExtent 0/5/8; 23 CollideGetAABB 3/6/7; 24 CollideGetMassCenter 0/0/1; 28 CollideIndex 0/1/1; 29 BBoxToCollide 1/1/1;
31 TraceBox (ray, mask, IConvexInfo) 2/0/0; 32 TraceBox (ray) 0/3/6; 34 TraceCollide 0/0/1; 36 VCollideLoad 1/0/0 (+1 datacache); 37 VCollideUnload 1/0/0 (+2 datacache);
38 VPhysicsKeyParserCreate 1/4/9; 39 VPhysicsKeyParserDestroy 1/7/10; 40 CreateDebugMesh 1/3/1; 41 DestroyDebugMesh 1/3/1; 42 CreateQueryModel 0/3/3;
43 DestroyQueryModel 0/5/5; 46 CreateVirtualMesh 1/0/0; 47 SupportsVirtualMesh 0/1/1; 48 GetBBoxCacheSize 1/0/0.
Engine sites (observed): VCollideLoad inside the BSP load function 18CDEF at 18D428, after it reads **lump 29** (`mov edx,0x1d` at 18D345); VCollideUnload at 18C72F;
the polysoup build 1B74D0 (PolysoupAddTriangle at 1B7873, ConvertPolysoupToCollide at 1B78DC); CreateVirtualMesh at 18F588; TraceBox at 1B86D7 and 1B87B5;
key parser plus BBoxToCollide in the static-prop loader 221CEC (strings `solid`, `Map Error:  Static prop with bogus solid type %d!`); CollideSize/GetBBoxCacheSize in the
memory report 11A5BC/11A6B0. Never called by any of the three: slots 2, 4, 5, 7-9, 15, 18, 19, 25-27, 30, 33, 35, 44, 45, 49-51.

### 4.4 IPhysicsSurfaceProps (engine 6, client 76, server 108 sites; e/c/s)

1 ParseSurfaceData 0/1/1; 2 SurfacePropCount 0/4/4; 3 GetSurfaceIndex 5/26/33; 4 GetPhysicsProperties 0/2/4; 5 GetSurfaceData 1/14/36; 6 GetString 0/24/25;
7 GetPropName 0/4/4; 8 SetWorldMaterialIndexTable 0/1/1. Never: 0, 9-14.

### 4.5 Who is behind the other handle types

The objects, constraints, controllers, springs, fluids and friction snapshots are reached through pointers stored in entities, not through a global, so the taint
pass cannot count them. The Lua slice of `IPhysicsObject` is exact (section 7). Server call-site counts above (12 CreateFixedConstraint, 16 CreateMotionController, 39 DestroyConstraint, 26 DestroyMotionController) show that motion controllers (`IMotionEvent`) and fixed constraints are the most used creation paths (their roles, physgun and welds, are inferred).

---

## 5. What vphysics calls back into the game (interfaces the game implements)

All are SDK interfaces; the server's implementations were measured: the vtable the server passes to
`SetCollisionSolver` is 99E5D8 (**5 slots**, SDK 5), to `SetCollisionEventHandler` 99E578 (**11 slots**, SDK 10; the 11th, 3B5840, is the derived class's scalar
destructor, inferred), to `SetObjectEventHandler` 99E608 (2, SDK 2). So the callback interfaces carry **no GMod additions**.

| Interface | Slots | Notes |
|---|---|---|
| IPhysicsCollisionSolver | 5: ShouldCollide, ShouldSolvePenetration, ShouldFreezeObject, AdditionalCollisionChecksThisTick, ShouldFreezeContacts | server solver slot 0 is 3BD490 (a ~0x5B0-byte routine reading entity virtuals at +0x4E8, +0x568, +0x288, +0x230); slot 3 is 3B5F00 with the strings `VPhysics Collision detection getting expensive`, `VPhysics exceeded collision check limit (%d)!!!`; slot 4 3BDA40 with `Performance Warning: large friction system (%d objects)!!!` |
| IPhysicsCollisionEvent | 10: PreCollision, PostCollision, Friction, StartTouch, EndTouch, FluidStartTouch, FluidEndTouch, PostSimulationFrame, ObjectEnterTrigger, ObjectLeaveTrigger | queued by vphysics, fired after the step (inferred from `PostSimulationFrame` and the setup order) |
| IPhysicsObjectEvent | 2: ObjectWake, ObjectSleep | |
| IPhysicsConstraintEvent | 1: ConstraintBroken | enabled by `EnableConstraintNotify(true)` |
| IMotionEvent | 1: Simulate(controller, object, dt, &linear, &angular) | per attached object per step, game thread |
| IPhysicsPlayerControllerEvent | 1: ShouldMoveTo | |
| IPhysicsGameTrace | 3: VehicleTraceRay, VehicleTraceRayWithWater, VehiclePointInWater | vehicles ask the game to trace |
| IConvexInfo | 1: GetContents | polysoup contents per convex |
| IVirtualMeshEvent | 3: GetVirtualMesh, GetWorldspaceBounds, GetTrianglesInSphere | displacement meshes |
| IVPhysicsDebugOverlay | 9 | **requested by `SetDebugOverlay(CreateInterfaceFn)`**, string `VPhysicsDebugOverlay001` at 150B0 (SetDebugOverlay body); the engine registers it (engine string 3C9CF0, ref D8D0). `server.dll`/`client.dll` do not contain the string |
| IVPhysicsKeyHandler | 2 | unknown-key callback of `ParseSolid` and friends |

---

## 6. The data callers pass in

### 6.1 `.phy` collision models: Valve's file format, but the payload is IVP's internal structure (observed)

`IPhysicsCollision::VCollideLoad(vcollide_t*, int solidCount, const char *pBuffer, int size, bool swap)` is at A100 (545 bytes). Per solid it reads `int size`, then:

| Offset in the solid | Field (datadesc names at EAC00-EAF70: `physcollideheader_t`, `compactsurfaceheader_t`) | Notes |
|---|---|---|
| +0 | `vphysicsID` = `0x59485056` ('VPHY') | if missing the block is the legacy header-less form, below |
| +4 | `version` (short) | |
| +6 | `modelType` (short) | 0 = IVP compact surface; 1 prints `Null physics model` and yields a null solid |
| +8 | `surfaceSize` (int) | |
| +0xC | `dragAxisAreas` (3 floats) | copied into the `CPhysCollide` at +0x10..+0x18 |
| +0x18 | `axisMapSize` (int) | |
| +0x1C | the IVP compact surface | `surfaceSize` bytes |

Legacy form (no VPHY id, at least 0x30 bytes): the dword at **+0x2C of the surface is `0x53505649` ('IVPS')** or its byte-swapped form `0x49565053`; a zero there prints
`Old format .PHY file loaded!!!`; `0x50504F4D` ('MOPP') returns a null solid. So the surface starts with the IVP header (mass center 3 floats, rotation inertia 3
floats, upper limit radius, a packed word of max-deviation:8 and byte-size:24, ledge tree root offset, then 3 dummy dwords whose last is the 'IVPS' id; layout of
the first 0x2C bytes inferred from the id position) followed by IVP's **ledge tree and compact ledges**: `CollisionModel: Compact Surface: %d convex pieces %s outer
hull` (EB070) is what `OutputDebugInfo` prints. The file is **the stock engine's internal collision structure written to disk**; there is no neutral
triangle or hull list to read. A replacement must parse ledges (convex pieces with triangle edges) and rebuild hulls from the points, or fail to load models.
After the solids, the remaining bytes (`size - consumed`, A2D4-A2EC) are copied to `vcollide_t.pKeyValues`: the text block with `solid`, `ragdollconstraint`,
`editparams`, `collisionpair`, `vehicle`, `fluid` keys that `VPhysicsKeyParserCreate` (slot 38, `A440` -> `2E0F0`) walks. The parser is text KeyValues with 10
slots (ParseSolid 2EAF0, ParseFluid 2E3C0 with the string `water`, ParseRagdollConstraint 2E750, ParseSurfaceTable 2EEB0, ParseCustom 2E260, ParseVehicle 2EFD0).
`vcollide_t` is `{ ushort solidCount:15, isPacked:1; ushort descSize; CPhysCollide **solids; char *pKeyValues; void *pUserData }` (A12E-A2E5: zeroing 0x18,
solids array at +8, key text at +0x10).

`CollideWrite` (slot 18, 9CB0) and `UnserializeCollide` (slot 19, `A840` -> `C600`) write and read a bare compact surface; callers in the game never use them
(0 sites); `studiomdl`, `vbsp` and `hlmv` do, and **those tools load this same `vphysics.dll`** (string `vphysics.dll` in studiomdl.exe, vbsp.exe, hammer.exe, hlmv.exe,
bspzip.exe, vrad_dll.dll, vvis_dll.dll, bsppack.dll, launcher.dll, filesystem_stdio.dll).

### 6.2 BSP collision (observed)

* The BSP **physics lump 29** is a sequence of per-model blocks that the engine feeds to `VCollideLoad` (engine 18CDEF; max keyvalue/solid sanity bound 0x2800 at 18D3DB).
  The lump holds the same VPHY/IVPS blobs, so it is Valve's own format and also IVP's structures.
* **Triangles are fed in at map load** for brush entities and world geometry that has no precompiled solid: `PolysoupCreate`, `PolysoupAddTriangle` (material index in
  7 bits), `ConvertPolysoupToCollide` (engine 1B74D0), and displacements through `CreateVirtualMesh` (engine 18F523, `IVirtualMeshEvent` callbacks). Static
  prop collision uses `BBoxToCollide` or the model's own vcollide.
* Model vcollides come through `datacache.dll` (`IMDLCache::GetVCollide`, see `gmod-datacache.md`): VCollideLoad per model, `CollideSize` for the size report.

### 6.3 Surface properties (observed)

`ParseSurfaceData(filename, text)` (18740 -> 18050) takes the **text of `scripts/surfaceproperties*.txt`** (KeyValues; field names at EC610-EC7C0: `thickness density
elasticity maxspeedfactor jumpfactor climbable audioReflectivity audioHardnessFactor audioHardMinVelocity audioRoughnessFactor scrapeRoughThreshold impactHardThreshold
stepleft stepright impactsoft impacthard scrapesmooth scraperough bulletimpact break strain rolling gamematerial dampening`). The DLL has no file system: the game reads the file and
hands in the text (client 1 call, server 1 call). Index 0xF000 is the reserved shadow material, the name `$MATERIAL_INDEX_SHADOW` is built in, indices above 0x7F
other than 0xF000 map to index 0 (observed `cmp edx,0x7f ... xor edx,edx`). `GetSurfaceData` pointers must stay valid across later `ParseSurfaceData` calls (callers cache them; inferred).

### 6.4 Parameter structs (observed for `objectparams_t`, inferred for the rest)

`CreatePolyObject` (1B340) takes `(collide, materialIndex, const Vector &pos, const QAngle &angles, objectparams_t *p)` and reads `p->pName` at **+0x20**, the SDK x64 offset; it
rejects NaN/inf positions (`Invalid initial position on %s`, string ED0F8). The constraint, fluid, vehicle and shadow param structs are used as the SDK x64 layout by
all callers; the only mismatch seen is the hinge copy of 2.1. Save and restore use the private datadesc tables `vphysics_save_*` (EB168-EB2E8 constraints, EC7D0 motion controller,
EC938 object, ED310/ED338 shadow, ED7D0 spring, ED910 vehicle, with field names `isActive`, `gameFlags`, `massCenterOverride`, `shadowParams`, `pObjReference` ...): the saved bytes are
private to the stock DLL (`IPhysicsEnvironment::Save/Restore` with `physsaveparams_t`).

---

## 7. What the Lua physics API reaches (server.dll, observed)

`PhysObj` is a 80-entry method table at server RVA **C91180-C91B80**, stride 0x20 `{ name*, "" , function, 0 }`. Each entry's function calls `ILuaBase` virtuals (+0x190 argument fetch, +0x1B0
type error, +0x2F0 error), gets the userdata with a helper `13A8F0(type, 1)`, checks `IsValid` (EB840), then makes the call below. Slot numbers are IPhysicsObject vtable slots
(taint seeded from the helper's return value; blanks are bodies the taint did not follow).

| Lua method(s) | Slot(s) | | Lua method(s) | Slot(s) |
|---|---|---|---|---|
| Wake / Sleep / IsAsleep | 24 / 25 / 2 | | LocalToWorld / WorldToLocal / ...Vector | 55 / 56 / 57 / 58 |
| GetEntity, SetPos, SetAngles, GetStress | 17 (game data; the entity does the work) | | ApplyForceCenter / ApplyForceOffset / ApplyTorqueCenter | 59 / 60 / 61 |
| SetMass / GetMass / GetInvMass | 28 / 29 / 30 | | CalculateForceOffset / CalculateVelocityOffset | 62 / 63 |
| GetInertia / GetInvInertia / SetInertia | 31 / 32 / 33 | | GetPos / GetAngles / AlignAngles / RotateAroundAxis | 47 |
| SetDamping / GetDamping / GetSpeedDamping / GetRotDamping | 34 / 35 | | GetPositionMatrix | 48 |
| EnableCollisions / EnableGravity / EnableDrag | 12 / 13 / 14 | | SetVelocity / SetAngleVelocity | 49 and 51 |
| EnableMotion | 15 (via tail 1B3130, not followed) | | SetVelocityInstantaneous / SetAngleVelocityInstantaneous | 50 and 51 |
| IsCollisionEnabled / IsGravityEnabled / IsDragEnabled / IsMotionEnabled / IsMoveable | 6 / 7 / 8 / 9 / 10 | | GetVelocity / GetAngleVelocity | 51 |
| SetMaterial / GetMaterial | 39 / 38 | | GetVelocityAtPoint | 53 |
| SetDragCoefficient / SetAngleDragCoefficient | 36 | | AddVelocity / AddAngleVelocity | 52 |
| SetBuoyancyRatio / **GetBuoyancyRatio** | 37 / **82** | | GetShadowPos / GetShadowAngles | 69 |
| GetContents / SetContents | 40 / 41 | | UpdateShadow / ComputeShadowControl | 68 / 72 (not followed) |
| GetMassCenter / GetEnergy | 44 / 43 | | HasGameFlag / IsPenetrating | 19 |
| RecheckCollisionFilter | 26 | | AddGameFlag / ClearGameFlag | 18 + 19 (not followed) |
| GetIndex | 21 | | GetName | 74 |
| GetAABB, GetVolume, GetSurfaceArea, GetMesh, GetMeshConvexes | 73 (`GetCollide`) then `IPhysicsCollision` (20, 21, 23, 42/43) | | GetFrictionSnapshot | 79 (not followed) |
| OutputDebugInfo | 81 | | `__tostring`, `__eq`, `IsValid` | none |

So the Lua surface alone reaches **at least 53 distinct IPhysicsObject slots** (observed: 2, 6-10, 12-15, 17, 19, 21, 24-26, 28-41, 43, 44, 47-53, 55-63, 69, 73, 74, 81, 82; plus 68, 72, 79 inferred).
The remainder (hinge, shadow control, trigger and hinge state, friction snapshots) is reached only by native game code. The server also exposes constraints, ropes, `phys_*`
entities and vehicles through Lua entity methods; those go through the environment slots of 4.2, not through PhysObj.

---

## 8. Behaviour of the stock DLL that a replacement must know

* **Single thread, no worker threads** (observed: no `CreateThread`; `CThreadSpinRWLock` used at 19 sites, `CThreadFastMutex` at 3, TLS at 5). IVP is not thread-safe; the engine calls
  `Simulate` and reads the results on the game thread (4.2). `IPhysicsCollision::ThreadContextCreate` (slot 44, A6E0) is `mov rax,rcx; ret` and `ThreadContextDestroy` (45) is `ret`: the
  per-thread collision contexts are the same object (observed), so the game's trace threads share one `IPhysicsCollision`.
* `Simulate(dt)` accumulates time and runs IVP in fixed steps (`SetSimulationTimestep`, `GetNextFrameTime`, `ResetSimulationClock`); the game calls it once per frame from `PhysFrame` and
  resets the clock after a hitch (`Reset physics clock\n`). The step count per call is therefore 0, 1 or more (inferred from the API; the exact accumulator body was not read).
* Collision events are queued during the step and dispatched through `IPhysicsCollisionEvent` (inferred). `IsInSimulation` (slot 35) reads a byte at `[env+0xCD]` (14070).
* Per-object flags the game relies on: callback flags (`SetCallbackFlags`, slot 22), game flags, content mask, trigger/hinged state; collision rules are rechecked only when the game calls
  `RecheckCollisionFilter` (`Changed collision rules for %s vs. %s without calling recheck!` at EBED0 is the stock warning).
* IVP works in meters; the unit conversion constants were not located as float immediates (searched 0.0254 and 39.37 as f32/f64), so the inch scale is inferred.
* The DLL embeds qhull (convex hull build for `ConvexFromVerts`, `IVP_SurfaceBuilder_Pointsoup::convert_pointsoup_to_template_polygon`, EEC60), the IVP compact builder, and Valve tier1
  containers (`CUtlRBTree`, `CUtlLinkedList`, `datamanager.cpp`).
* Allocation goes through `g_pMemAlloc` (tier0) and the 5480/54C0 helpers, so objects the game frees with the DLL's `delete` stay inside the DLL.

---

## 9. Unknowns

1. IVP compact surface layout beyond the id at +0x2C: ledge record, triangle record and point array offsets are known from the public IVP format description, not read from this binary. Validate by parsing every `.phy` in the game's VPKs and comparing
   `CollideGetAABB`/`CollideVolume`/`GetMassCenter` against the stock DLL (the stock DLL loads offline against the game's `tier0.dll`).
2. Slot 67 (the longer hinge overload), the vehicle's 18th slot (23C90) and the five surface extras: unused by the three game modules; other mods or tools could use them.
3. `IPhysicsObject` slots called from native game code other than Lua: not countable without type recovery; the 53-slot Lua list is a lower bound.
4. Whether the server's `ShouldCollide` (3BD490) reaches a Lua hook: the `ShouldCollide` hook name is in `lua_shared.dll`, `Entity:SetCustomCollisionCheck` strings are in `server.dll`/`client.dll`, but the call chain was not followed.
5. The exact IVP step accumulator, the contact-softening and friction-combining rules (how two `surfacephysicsparams_t` are mixed): not read; must be measured against the oracle (see `g64physics-design.md`).
6. Exact vcall slots on `IVPhysicsDebugOverlay` and `IVPhysicsKeyHandler` used by vphysics: not enumerated.
