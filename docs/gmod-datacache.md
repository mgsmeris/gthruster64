# GMod x64 datacache.dll: reference for a drop-in replacement

Binary: `GarrysMod\bin\win64\datacache.dll`, 483,664 bytes, sha256 `1beacf16104b5d867085eba5b2611a382fdc18078c319770baf192fa4814a112`,
PE32+ x64, image base 0x180000000, link time 2026-12-03 22:21 UTC. All addresses below are RVAs (hex, no prefix) unless written as full VAs.
Sections: .text 1000 (44A6C), .rdata 46000, .data 5C000, .pdata 71000. Build path string (0x5713C):
`...\garrysmod.main\prerelease\src\datacache\obj\datacache\win64\Release\datacache.pdb`.

Method: Python PE reader and disassembler (RTTI walk for vtables, rip-relative string and global tracking, a small register-taint pass
over the vtable calls through each connected global), plus a string scan of every module under `bin\win64` and `garrysmod\bin\win64`.
Reference: `sdk2013/mp/src/public/datacache/imdlcache.h`, `idatacache.h`, `istudiorender.h` (IStudioDataCache), `appframework/IAppSystem.h`,
`filesystem/IQueuedLoader.h`, `vphysics_interface.h`. Slot numbers are the MSVC x64 layout of those headers: IAppSystem 0-4, own virtuals
from 5; overloaded virtuals are laid out in reverse declaration order (so the two `Flush` overloads are swapped relative to the header text).
Filesystem slot numbers are those of `docs/gmod-filesystem.md` (main vtable `VFileSystem022` unless marked "secondary").

Labels: **observed** = read directly from bytes, code or strings, with an RVA. **inferred** = concluded from surrounding evidence.
Nothing was run in the game; no timing was measured. No REA session was opened for this note (Python/capstone only), so none needs closing.

Earlier notes: `docs/loading-pipeline.md` (see its correction box) and `docs/scouting-notes.md` (model-build). The function names used there
(`10DC0` ProcessPendingAsync, `10130` ProcessDataIntoCache, `B5E0` BuildHardwareData, `B280` BuildVertexData, `F000` LoadHardwareData,
`F480` LoadVertexData, `13180` bookkeeping) agree with the observations here; call-site RVAs below were re-read from this binary.

---

## 1. Exports and served interfaces

### 1.1 Exports (observed, PE export directory)

| Ordinal | Name | RVA | Kind |
|---|---|---|---|
| 1 | `CreateInterface` | 1AF80 | code |
| 2 | `cvar` | 6F398 | data, 8 bytes in .data (the `ICvar*`, see 1.4) |

No other exports, no forwarders. Imports: only `tier0.dll` (20 functions) and `KERNEL32.dll` (80, CRT startup and heap). **No vstdlib.dll,
no filesystem, no steam_api import.** tier0 imports (observed): `g_pMemAlloc`, `CommandLine_Tier0`, `ThreadInMainThread`, `Plat_MSTime`,
`ThreadGetCurrentId`, `ThreadSleep`, `ThreadInterlockedAssignIf64/AssignIf128/Exchange64`, `CThreadFastMutex::Lock`, `CThreadLocalBase`
(ctor, dtor, Get, Set), `Msg`, `Warning`, `DevMsg`, `DevWarning`, `Error`. The DLL creates no threads (no `CreateThread`, no thread-pool import).

### 1.2 CreateInterface (observed, 1AF80)

Standard `InterfaceReg` list walk: head pointer at 6F158 (`s_pInterfaceRegs`), node = `{ fn (+0), name (+8), next (+0x10) }`.
Name compare is a call to 36440. On a match it stores 0 to `*pReturnCode` and tail-jumps to `fn`; on no match it stores 1 (IFACE_FAILED) and returns 0.
The registration helper is at 1AF60 (`InterfaceReg(fn=rdx, name=r8)` into the node at rcx). `1B000` is `lea rax,[1AF80]; ret` (returns this DLL's own `CreateInterface`).

### 1.3 Served interfaces (observed: three static `InterfaceReg` initialisers at 1060, 1260, 1280)

Exactly three names. **`VPrecacheSystem001` is not served and the string does not exist in datacache.dll or in any other module of the install**
(string scan of 40 DLL/EXE files, bin and bin\win64 and garrysmod\bin\win64). No `MDLCache003`/`VDataCache002`/`VStudioDataCache004` either.

| Name (string RVA) | Factory fn | Returns | Vtable RVA | Slots | Class (RTTI) |
|---|---|---|---|---|---|
| `VDataCache003` (466F0) | A7A0 (`lea rax,[5C000]; ret`) | global object 5C000 | **46B78** | **15** | `CDataCache` (`IDataCache`, `CDataManager<...>` at +0x10) |
| `MDLCache004` (47130) | 15740 (`lea rax,[5C100]; ret`) | global object 5C100 | **47238** | **46** | `CMDLCache` |
| `VStudioDataCache005` (47140) | 15750 (`lea rax,[5C110]; ret`) | 5C100 + 0x10 | **473B0** | **7** | `CMDLCache` secondary base `IStudioDataCache` (COL offset 16) |

`CMDLCache` has a third base at object offset 24 (COL offset 24): vtable **473F0**, 2 slots, `IDataCacheClient` (`HandleCacheNotification` E1D0,
`GetItemName` D490). It is not served by `CreateInterface`; the cache passes it to `IDataCache::AddSection` as the client for its three sections.
`CMDLCache` is constructed at runtime (the objects at 5C000/5C100 are zero in the file apart from the vptr slots written at startup).
A replacement must return the same pointer for `MDLCache004` and (pointer + 16) for `VStudioDataCache005`, or give two separate objects with the same vtables.

### 1.4 The `cvar` export (observed for the store, inferred for the writer)

`cvar` (6F398) and 6F3A0 are both stored by the tier1 connect (1E6A0): the result of `factory("VEngineCvar004", 0)` is written to both. 6F398 is the
exported copy, 6F3A0 is the `g_pCVar` the code reads. Nothing inside the DLL writes 6F398 other than that store, so an external reader
(engine, `ConVar` code in other modules) would see it after `Connect`. Inferred: it exists because the module links the standard tier1 `cvar` global.

### 1.5 Class list (RTTI, observed)

`CDataCache`, `CDataCacheSection`, `CDataCacheSectionFastFind`, `CDataManager<DataCacheItem_t,DataCacheItemData_t,...,CThreadFastMutex>`,
`CDataManagerBase`, `CDefaultDataCacheClient`, `CMDLCache`, `CStudioVCollide`, `CFunctor`/`CFunctor1<void(*)(ModelParts_t*)>` (the deferred functors, 3.5),
`ConVar`, `ConCommandBase`, `CEmptyConVar`, `CDefaultAccessor`. Pools by name: `DataCacheItem_t pool`, `studiodata_t pool`.

---

## 2. Vtable layouts

### 2.1 IDataCache: `VDataCache003`, CDataCache vtable 46B78 (15 slots)

Result (observed): **15 slots = IAppSystem 5 + 10 `IDataCache` virtuals, order identical to the SDK**. No GMod-only, missing or reordered slots.
Evidence: the engine-visible calls are slot 9 `AddSection` and slot 10 `RemoveSection` (the DLL's own Init/Shutdown calls them through its own global 6F500 at
E351/E38A/E3C3 and 135D2/135F8/1361E, 3 sections `ModelData`, `ModelMesh`, `AnimBlock`, strings 47400/47410/47420).

| Slot | SDK name | RVA | Evidence |
|---|---|---|---|
| 0 | Connect | 6310 | tier connect pattern (267 bytes) |
| 1 | Disconnect | 6860 | clears a global, 68 bytes |
| 2 | QueryInterface | 99C0 | `CreateInterface(name, 0)` via `1B000` (the CBaseAppSystem fallback; no name list) |
| 3 | Init | 7830 | pos |
| 4 | Shutdown | A380 | pos |
| 5 | SetSize | A300 | pos |
| 6 | SetOptions | A250 | pos |
| 7 | SetSectionLimits | A2B0 | string `Cannot find requested cache section "%s"` |
| 8 | GetStatus | 76D0 | pos |
| 9 | AddSection | 5E10 | called at +0x48 from CMDLCache::Init (observed) |
| 10 | RemoveSection | 9CF0 | called at +0x50 from CMDLCache::Shutdown (observed) |
| 11 | FindSection | 6D20 | pos |
| 12 | Purge | 9800 | `add rcx,0x10; jmp 1E0B0`: forwards to the embedded `CDataManager` at +0x10 |
| 13 | Flush | 6DD0 | pos |
| 14 | OutputReport | 8950 | 3,379-byte routine with UtlMemory growth code; pos |

Sections returned by AddSection are `CDataCacheSection` (vtable 46910, 34 slots) or `CDataCacheSectionFastFind` (46A28, 34 slots); the interface
`IDataCacheSection` (vtable 467A0, 31 slots, a type-info/vtable stub where slots 1-30 are the same stub 2039C = pure-virtual trap, slot 0 5B60) is the abstract base.
`CDataCacheSection` slot 19 (7400, returns `this+8`) is the frame-unlock counter that `CMDLCache` slot 28 forwards to (see 2.2). The section
interface is not served by `CreateInterface`. A replacement needs it: the engine adds a section for its loaded sounds (2.5).

### 2.2 IMDLCache: `MDLCache004`, CMDLCache vtable 47238 (46 slots)

Result (observed): **46 slots; the SDK `IMDLCache` has 45. GMod adds one slot, a `GetVCollide` overload that takes a float, at slot 12.**
Everything from slot 14 on is the SDK slot number plus one. The SDK header calls both `MDLCACHE_INTERFACE_VERSION` and `_4` "MDLCache004"; the
layout here matches the longer (GetRef, GetVCollideEx, preload) variant.

SDK slot numbers in the "SDK" column are the header order with the extra slot ignored.

| Slot | Offset | SDK name | RVA | Evidence |
|---|---|---|---|---|
| 0-4 | 0x00-0x20 | IAppSystem | BB10, BF20, 11350, E2E0, 13520 | 0: tier1/2/3 connect calls at BB47/BB5E/BB75 then MaterialSystem `AddReleaseFunc`/`AddRestoreFunc` (BBBF, BBD6); 2: compares with `VStudioDataCache005` (returns this+16) and `MDLCache004` (returns this), observed 11363/11397; 3: registers the three sections; 4: RemoveSection x3 |
| 5 | 0x28 | SetCacheNotify | 134E0 | `mov [rcx+0x68],rdx; ret` (observed) |
| 6 | 0x30 | FindMDL | C190 | engine calls it at 123BA9 (scouting) |
| 7 | 0x38 | AddRef | AD70 | `inc word [entry+0x3A]`, returns it (observed) |
| 8 | 0x40 | Release | 11B30 | pos |
| 9 | 0x48 | GetRef | D520 | returns `word [entry+0x3A]` under a flag test (observed) |
| 10 | 0x50 | GetStudioHdr | D550 | string `CMDLCache::GetStudioHdr(0x%X)` (observed) |
| 11 | 0x58 | GetHardwareData | D380 | scouting; called by studiorender 62640 |
| **12** | **0x60** | **GMod-only**: `GetVCollide(handle, float scale)` | D820 | `rax=[rcx]; r8b=1; xmm3=xmm2; jmp [rax+0xF0]` (observed): forwards to GetVCollideEx (slot 30) with synchronous=true and the caller's float |
| 13 | 0x68 | GetVCollide (SDK slot 12) | D800 | same, but `xmm3 = 1.0f` (constant at 481B8, observed) |
| 14 | 0x70 | GetAnimBlock | CE30 | string `Failed to allocate %i animation blocks!` |
| 15 | 0x78 | GetVirtualModel | DE00 | engine call at 12272A (scouting) |
| 16 | 0x80 | GetAutoplayList | D1C0 | pos |
| 17 | 0x88 | GetVertexData | DD40 | scouting |
| 18 | 0x90 | TouchAllData | 13AB0 | scouting; engine call at 122814 |
| 19 | 0x98 | SetUserData | 134F0 | handle check against 0xFFFF then store (pos) |
| 20 | 0xA0 | GetUserData | D7D0 | same shape |
| 21 | 0xA8 | IsErrorModel | ED10 | string `CMDLCache::IsErrorModel(0x%X)` is in EBD0 (slot 39 chunk); pos here |
| 22 | 0xB0 | Flush(handle, flags) | C690 | string `CMDLCache::Flush(0x%X) : invalid handle` (observed). MSVC puts the second overload first |
| 23 | 0xB8 | Flush(flags) | CC60 | pos |
| 24 | 0xC0 | GetModelName | D4F0 | returns `models/error.mdl` for handle 0xFFFF, else `[entry+8]` (observed) |
| 25 | 0xC8 | GetVirtualModelFast | DED0 | pos |
| 26 | 0xD0 | BeginLock | B130 | 35 bytes (pos) |
| 27 | 0xD8 | EndLock | BFB0 | 41 bytes (pos) |
| 28 | 0xE0 | GetFrameUnlockCounterPtrOLD | D370 | `mov rcx,[rcx+0x20]; mov rax,[rcx]; jmp [rax+0x98]`: slot 19 of the section object (observed) |
| 29 | 0xE8 | FinishPendingLoads | C4B0 | scouting; engine call at 101C6D; FS AsyncFinish (+0x188) at C536 |
| 30 | 0xF0 | GetVCollideEx (GMod adds a 4th arg `float`, in xmm3) | D830 | string `CMDLCache::GetVCollideEx(0x%X)`; reads `xmm6=xmm3`, compares with 0 and 1.0 (D8DA, D8E3), per-scale vcollide list at entry+0x80/+0x90 (observed) |
| 31 | 0xF8 | GetVCollideSize | DB90 | string `CMDLCache::GetVCollideSize(0x%X)`; calls `IPhysicsCollision::CollideSize` (+0x88) |
| 32 | 0x100 | GetAsyncLoad | D130 | `cmp edx,5` type check |
| 33 | 0x108 | SetAsyncLoad | 133D0 | scouting |
| 34 | 0x110 | BeginMapLoad | B160 | pos |
| 35 | 0x118 | EndMapLoad | BFE0 | pos |
| 36 | 0x120 | MarkAsLoaded | F830 | pos |
| 37 | 0x128 | InitPreloadData | 8540 | `ret 0`, a no-op (shared with slot 38 and two `CDataCacheSection` slots) |
| 38 | 0x130 | ShutdownPreloadData | 8540 | same no-op |
| 39 | 0x138 | IsDataLoaded | EBD0 | pos |
| 40 | 0x140 | GetFrameUnlockCounterPtr(type) | D330 | `sub edx,1; je ...` switch on type |
| 41 | 0x148 | LockStudioHdr | F7A0 | pos |
| 42 | 0x150 | UnlockStudioHdr | 145B0 | pos |
| 43 | 0x158 | PreloadModel | FC50 | string `CMDLCache:: Late preload of model '%s'`; QueuedLoader +0x98/+0xA0 at FC8A/FC76 |
| 44 | 0x160 | ResetErrorModelStatus | 128C0 | pos |
| 45 | 0x168 | MarkFrame | F8D0 | `mov edx,-1; jmp 10FA0` = ProcessPendingAsyncs(all types), the per-frame pump (observed) |

Missing or reordered: **none missing**; one GMod-only slot (12). An engine/client built against the SDK header with this extra slot would be
off by one from slot 14; the replacement must keep slot 12 and the 4-argument `GetVCollideEx` (the engine calls +0xF0 at 123D96 with the
default-scale path and the client/server may pass a scale).

Argument layout note (inferred from D830): `GetVCollideEx(this, handle:u16 in dx, bool in r8b, float in xmm3)`, return `vcollide_t*`.

### 2.3 IStudioDataCache: `VStudioDataCache005`, vtable 473B0 (7 slots)

Observed: IAppSystem 0-4 are thunks `sub rcx,0x10; jmp <CMDLCache slot>` (BBEC, BF9C, 113BC, E3F0, 1364C), then:

| Slot | SDK name | RVA | Evidence |
|---|---|---|---|
| 5 | VerifyHeaders(studiohdr_t*) | 15360 | strings `MDLCache: Load VVD (verify)` / `Load VTX (verify)`; reads the .vvd/.vtx headers with FS secondary slot 14 `ReadFile` (153C1 flag 0x40 bytes, 155B4 0x24 bytes) and compares checksums (`Model %s has mismatched .vvd + .vtx files!`) |
| 6 | CacheVertexData(studiohdr_t*) | B870 | studiorender's only call into this interface (observed, studiorender 62xxx `call [vtbl+0x30]`) |

Matches the SDK header (`VerifyHeaders`, `CacheVertexData`). Studiorender is the sole requester of `VStudioDataCache005` (section 5).

### 2.4 IDataCacheClient at object +24, vtable 473F0 (2 slots, observed)

0 `HandleCacheNotification` E1D0 (releases the cached block through FS `FreeOptimalReadBuffer` +0x2B0 at E2C2), 1 `GetItemName` D490.

### 2.5 IDataCacheSection: `CDataCacheSection` vtable 46910 (34 slots, observed)

**Who uses it (observed).** `engine.dll`'s sound cache keeps every loaded wave in a section: 571A0 calls slot 6 with the wave's size plus
0x88, then slot 30 with the wave object's address as the client ID (a 64-bit value in `rdx`), and reads an 8-byte handle back. With a
section whose slots return 0, the next `GetDataPointer` fails: `CAudioSourceMemWave (%s): GetDataPointer() failed.` and no menu sound.

**Layout.** Slot 0 is a destructor; slots 1-30 are the SDK's `IDataCacheSection` in header order. Slots 31-33 are the class's own
(31 and 33 are `ret`, 32 is the client-ID search that slot 8 calls); nothing outside the DLL calls them.

| Slot | SDK name | RVA | Observed |
|---|---|---|---|
| 1 | GetSharedCache | 76C0 | returns `[this+0x58]` |
| 2 | GetName | 7420 | `this+0x60` |
| 3 | SetLimits | A240 | copies 16 bytes to `this+0x34` |
| 4 | SetOptions | A2A0 | `[this+0x50] = edx` |
| 5 | GetStatus | 7720 | status from `this+0x1C` (24 bytes), limits from `this+0x34` |
| 6 | EnsureCapacity | 6BC0 | below |
| 7 | Add | 5B90 | slot 30 with flags 0 |
| 8 | Find | 6CF0 | counts the request at +0x2C, a hit at +0x30 |
| 9 | Remove | 99E0 | below |
| 10 | IsPresent | 7F50 | |
| 11 | Lock | 8110 | first lock adds the size to the locked counts; returns the item's data |
| 12 | Unlock | A510 | below |
| 13 | Get | 7080 | with the frame-lock flag while frame locking: slot 17; else the data, and the item becomes the most recent |
| 14 | GetNoTouch | 75A0 | as 13 without the reordering |
| 15 | BeginFrameLocking | 6200 | per thread (TLS record at `this+0x18`): depth plus one, returns it |
| 16 | IsFrameLocking | 7EC0 | the thread has a record |
| 17 | FrameLock | 6F90 | no record: null. Else the item is locked once per record (slot 11) and its data returned |
| 18 | EndFrameLocking | 6AA0 | depth 1: slot 12 for every item of the record, record freed, returns 0; else depth minus one |
| 19 | GetFrameUnlockCounterPtr | 7400 | `this+8` |
| 20 | GetLockCount | 7410 | |
| 21 | BreakLock | 6300 | |
| 22 | Touch | A410 | returns 1 |
| 23 | Age | 5ED0 | returns 1 |
| 24 | Flush(unlockedOnly, notify) | 6E20 | discards the unlocked items, then the locked ones unless `unlockedOnly`; type 2 with `notify`, else 0; returns the bytes |
| 25 | Purge(bytes) | 9810 | discards this section's unlocked items oldest first, type 2, until `bytes` are freed; returns the bytes |
| 26 | OutputReport | 9690 | |
| 27 | UpdateSize | A680 | |
| 28 | LockMutex | 8260 | the mutex at `[this+0x80]`, shared with the data cache |
| 29 | UnlockMutex | A650 | |
| 30 | AddEx | 5BC0 | below |

**AddEx(clientId, data, size, flags, handle\*)** (5BC0). With option bit 3 a client ID already present prints `Duplicate add to data
cache` and the add goes on. Slot 6 with `size`. The item is `{data, size (32 bits), clientId (64 bits), section}`. `*handle` gets 8 bytes.
With flag bit 0 the item is locked (slot 11). Slot 17 is called for every add, so a thread that is frame locking holds what it adds.
Always returns 1.

**Remove(handle, data\*\*, size\*, notify)** (99E0). Handle 0: 1 (not found). Locked: 2. Else the data and size are written when
asked for, the item is discarded with type 3 when `notify`, else type 0, and 0 is returned.

**Unlock(handle)** (A510). Returns the locks left. At zero: the locked counts drop, the counter at `this+8` goes up and slot 6 is called
with 0 bytes, which brings the cache back within its limits.

**EnsureCapacity(bytes, items)** (6BC0). Only when one of the section's limits is set: over `maxBytes`, slot 25 with the excess;
at or over `maxItems`, the oldest unlocked items of the section are discarded with type 2. Then the shared list makes room for
`bytes` within the data cache's size (1D310), which discards with type 1.

**Discard** (6640, 6750). Type 0: no call to the client. Type 1 becomes 2 while the data cache is flushing (`[cache+0xC0]`). The client
(`[this+0x48]`, slot 0) gets `{type, section name, clientId, data, size}` at offsets 0, 8, 16, 24, 32; when it returns false the item
stays. A discarded item that was locked raises the counter at `this+8`.

---

## 3. The model load path

### 3.1 The three settings and the one thread rule (observed)

`mod_load_mesh_async` (ConVar object 6E6E0), `mod_load_vcollide_async` (6EC70), `mod_load_anims_async` (6E7B0), registered with flag value 2 (development
only), default "0". `GetAsyncLoad` (slot 32, D130) maps type 1 and 5 to mesh, 2 to vcollide, 3 to anims; `SetAsyncLoad` (slot 33, 133D0) writes them.
Other convars (strings, observed): `mod_forcedata`, `mod_test_not_available`, `mod_test_mesh_not_available`, `mod_test_verts_not_available`, `mod_trace_load`,
`mod_lock_mdls_on_load`, `mod_load_fakestall`, `mod_load_showstall`, `datacachesize`.
The DLL itself starts **no threads**; "async" means only that the read is handed to the file system's async queue (flag 1) instead of being waited on (flag 5).
`ProcessPendingAsync` is main-thread only (tier0 `ThreadInMainThread`).

### 3.2 Starting a read (observed)

Every read goes through the file system's **AsyncReadMultiple, main slot 37 (+0x128)** with one `FileAsyncRequest_t` and one `FSAsyncControl_t` out slot:
`(this, FileAsyncRequest_t* req, int nRequests = 1, FSAsyncControl_t* out)`. In LoadHardwareData the request is built on the stack at F336-F37B:
`pszFilename` (path buffer), `pData`=0, `nOffset`/`nBytes`=0, `pfnCallback`=0, `pContext`=0, `priority`=0, `flags` = **1** (`FSASYNC_FLAGS_ALLOCNOFREE`, async)
when the setting is on, or **5** (ALLOCNOFREE|SYNC) when off (`cmove` at F352), `pszPathID` = `"GAME"`, `hSpecificAsyncFile`=0. The returned handle is stored in the
pending-load record. Call sites:

| Site | Enclosing function | What |
|---|---|---|
| F382 | LoadHardwareData (F1B3 body, scouting F000) | `models/%s.vtx` (extension from `.dx90.vtx`/`.dx80.vtx`/`.sw.vtx`, chosen by DX level, 3.4) |
| F663 | LoadVertexData (F51E body, scouting F480) | `.vvd` |
| 148BC | anim block load (14620) | `.ani`/anim block range, preceded by FS secondary slot 6 `Size(name,"GAME")` at 1471B for the file size |
| 151C0 | vcollide load (14F65) | `.phy`; string `Sync` / `Async` at 1511D/1512E for the spew; then FS slot 49 `AsyncFinish` at 1531E when synchronous |
| AC97, C7FB | AC70 and the flush path C6E1 | same slot 37, used for re-queueing (pos) |

The studiohdr itself (`MDLCache: Load studiohdr`) is always synchronous: FS **secondary slot 14 `ReadFile(name, buf, "GAME", ...)`** at 11862 (function 117B0, observed).
Existence tests use FS **secondary slot 10 `FileExists`** (F246, FFCA, 155A5). Memory comes from FS slot 85 `AllocOptimalReadBuffer` (102FF, in ProcessDataIntoCache) and is
returned with slot 86 `FreeOptimalReadBuffer` (+0x2B0) at ten sites (BA3B, C964, E2C2, 10325, 10F37, 11117, 111DD, 11232, 11302, 114B7).

### 3.3 Completion (observed)

| Step | RVA | FS slot called |
|---|---|---|
| ProcessPendingAsync(index) (scouting 10DC0; chunk at 10DE7) | main thread, polls | **slot 50 `AsyncGetResult`** (+0x190) at 10E7F; nonblocking, returns 0 while pending (chunk also frees via 10E9A -> slot 86 at 10F37) |
| ProcessPendingAsyncs(type) (10FA0, via MarkFrame F8D0 and the per-type callers) | walks the pending list, stops at the first not-ready entry | slot 50 |
| FinishPendingLoads (slot 29, C4B0) | **blocks** | slot 49 `AsyncFinish(h, wait=1)` at C536 (`mov r8b,1`) then the same process step |
| Drop a pending load (B98F) | abort path | slot 50 at BA22, **slot 51 `AsyncAbort`** at BA05, slot 86 at BA3B, **slot 55 `AsyncRelease`** at BA4E |

Then ProcessDataIntoCache (10130, `switch` on type 0/1/2/3/5): decompress with the DLL's own **LZMA** (1EF90/1EF70/1EFB0, `LZMA Decompression failed (%i)` string, no import),
and the type builders run:

- type 5 (.vvd): B280 (validation, LZMA at B485, fixups, cache insert); `MDLCache: Alloc VVD %s`.
- type 1 (.vtx): B5E0/B71D (version-7 and checksum checks, LZMA at B765, **studiorender LoadModel at B7FE**, flag 1 loaded or 8 no mesh, cache notify at B83C `call [rax]` = `IMDLCacheNotify::OnDataLoaded`).
- type 3 (anim block): 10130 body, string `%s (block %i)` at 102C1, **FS slot 85 AllocOptimalReadBuffer** at 102FF.
- type 2 (vcollide): `IPhysicsCollision::VCollideLoad` at 10576 (see 3.4).

On unload (slot 22/23 Flush, 14504-14563) the cache calls `IMDLCacheNotify::OnDataUnloaded` (call `[rax+8]` at 14504) and studiorender **UnloadModel** at 14563.

### 3.4 Other interfaces called while data arrives (observed, tracked through the connect globals)

| Global (connected as) | Slot (offset) | Name | Call sites (RVA) |
|---|---|---|---|
| 6F4B0 `VStudioRender025` | 10 (0x50) | `IStudioRender::LoadModel(studiohdr, vtxData, studiohwdata)` | B7FE (BuildHardwareData, B71D) |
| 6F4B0 | 11 (0x58) | `UnloadModel(studiohwdata)` | 14563 (144EE) |
| 6F528 `VPhysicsCollision007` | 17 (0x88) | `CollideSize` | DC24, DC94 |
| 6F528 | 36 (0x120) | `VCollideLoad` | 10576 (in 10130) |
| 6F528 | 37 (0x128) | `VCollideUnload` | AC97 (AC70), C7FB (C6E1) |
| 6F478 `MaterialSystemHardwareConfig012` | 32 (0x100) | DX support level (compared with 0x5A = 90 and 0x50 = 80 to pick `.dx90.vtx`/`.dx80.vtx`/`.sw.vtx`) | B49F, DCFE, DD1F (DCF0 returns the extension string) |
| 6F458/6F460 `VMaterialSystem080` | 44 (0x160) / 46 (0x170) | `AddReleaseFunc(11C10)` / `AddRestoreFunc(128F0)`; 45 / 47 (0x168 / 0x178) remove them | BBBF, BBD6 (Connect), BF48, BF5F (Disconnect) |
| 6F458 | 71 (0x238) | `FindMaterial(name, "Model textures")` by pattern (string 'Model textures' in 10B2D) | 10B42 (10A67, deferred functor) |
| 6F458 | 72 (0x240) | material-loaded query by pattern (`.vmt` string at 1164C) | 116AF (11567) |
| 6F458 | 78 (0x270), 102 (0x330), 103 (0x338) | slots used as a bracket (get, set cache handle, restore) around the model's file cache; names not resolved | 109C7/109E3/10C0D/10C22/114CF/1169C/1173C |
| 6F4A8 `QueuedLoaderVersion004` | 9 (0x48) `AddJob` | 12 (0x60) `QueueDynamicLoadFunctor`, 19 (0x98) `IsBatching`, 20 (0xA0) `IsDynamic` | FF30, 10010, 10069, 100C2; 10981, 10CE0, 10CF5, 11795; FC8A; FC76 |

Slot names for `IMaterialSystem` are marked by pattern only. The SDK header places `AddReleaseFunc` at 49-52 and `FindMaterial` at 76, while this DLL
calls them at 44-47 and 71: GMod's `VMaterialSystem080` has **5 fewer slots before those** than the SDK header (inferred), so SDK numbering cannot be used past slot 43.
The `Model textures` texture-group string and the `.vmt` string pin 71/72 only by usage.

File cache (model preload list): FS **slot 102 CreateFileCache** (FE8C), **103 AddFilesToFileCache** (1169C), **105 IsFileCacheLoaded** (1091F), **106 DestroyFileCache**
(100E7, 10D6F), **111 NotifyFileUnloaded** (FC23, path with `game` lower case). These run in the deferred functors (3.5), not on the read path.

### 3.5 Deferred functors (observed)

`CFunctor1<void(*)(ModelParts_t*)>` (vtables 48178/481A0) objects are built at 10933 (body 10900), 10C01, 11567 and queued with QueuedLoader slot 12
(`QueueDynamicLoadFunctor`). Body 10900 asks FS slot 105 whether the cache is loaded, then `MaterialSystem` 102/78 around the work; 10A67 looks materials up in the
`Model textures` group; 11567 walks `.vmt` names. Inferred: this is how the DLL ties a model's materials to the queued loader during map load (IsBatching/IsDynamic checks at FC76/FC8A decide whether
to queue). Textures themselves are not read here: the material system loads them when a material is created (`docs/loading-pipeline.md`).

### 3.6 Summary of FS slots used (observed)

Main vtable: **37** AsyncReadMultiple, **49** AsyncFinish, **50** AsyncGetResult, **51** AsyncAbort, **55** AsyncRelease, **85** AllocOptimalReadBuffer,
**86** FreeOptimalReadBuffer, **102** CreateFileCache, **103** AddFilesToFileCache, **105** IsFileCacheLoaded, **106** DestroyFileCache, **111** NotifyFileUnloaded.
Secondary `IBaseFileSystem` vtable (the call site does `add rcx,8` first): slot **6** `Size(name,pathID)`, slot **10** `FileExists`, slot **14** `ReadFile`.
**No `Open`/`Read`/`Close`, no `AsyncRead` on a specific file and no `AsyncStatus`.** A replacement filesystem must at least provide these slots with the SDK semantics.

---

## 4. Interfaces requested at Connect (observed)

`Connect` (slot 0, BB10) runs three standard helpers, each looping `for i in 0..nFactories: fn = factories[i]; if (!global) global = fn(name, 0)`:

- **Tier1, 1E6A0** (call at BB47): `VEngineCvar004` (stored to 6F398 export and 6F3A0), `VProcessUtils001` (6F3A8).
- **Tier2, 1F0D0** (call at BB5E): `VFileSystem022` (6F450), `VMaterialSystem080` (6F458, 6F460), `InputSystemVersion001` (6F468), `NetworkSystemVersion001` (6F470),
  `MaterialSystemHardwareConfig012` (6F478), `DebugTextureInfo001` (6F480), `VBAllocTracker001` (6F488), `COLORCORRECTION_VERSION_1` (6F490), `VP4001` (6F498),
  `VMDLLIB001` (6F4A0), `QueuedLoaderVersion004` (6F4A8).
- **Tier3, 1F2B0** (call at BB75): `VStudioRender025` (6F4B0, 6F4B8), `VGUI_ivgui008`, `VGUI_Input005`, `VGUI_Panel009`, `VGUI_Surface030`, `VGUI_Scheme010`, `VGUI_System010`,
  `VGUI_Localize005`, `MatSystemSurface008`, `VDataCache003` (6F500), `MDLCache004` (6F508, 6F510), `VDmeMakeFileUtils001` (6F520), `VPhysicsCollision007` (6F528),
  `VSoundEmitter002` (6F530), `VTEX_003` (6F538).

Success condition (observed, BB7A-BB96): Connect returns false if any of **6F478 (hardware config), 6F528 (VPhysicsCollision), 6F4B0 (studio render), 6F460 (material system)** is still
null. The file system, QueuedLoader and cvar are not checked. On success it sets bit 2 of `[this+0xE0]` and registers the release/restore functions with the material system.

Actually used by code (3.4 and 2.1): cvar (ConVar registration), file system, material system (2 copies), hardware config, QueuedLoader, studiorender, physics collision, and its own
`VDataCache003` (the `AddSection`/`RemoveSection` calls go through the factory-obtained pointer, 6F500, not through `this`).
Connected but with **no virtual call found** in the DLL (inferred unused; the standard tier lists): input system, network system, DebugTextureInfo, VBAllocTracker, ColorCorrection,
VP4, VMDLLIB, all VGUI/MatSystemSurface, DmeMakeFileUtils, SoundEmitter, VTEX. Those can be skipped in a replacement.

---

## 5. Who requests this DLL's interfaces

String scan (observed): `MDLCache004` and `VDataCache003` appear in 37 modules of the install (every module that links the tier3 connect list). The ones that matter in the game:

| Module | Strings found | Observed use |
|---|---|---|
| launcher.dll | `datacache.dll` (2B988), `VDataCache003` (lea 2BCB), `MDLCache004` (2BE0), `VStudioDataCache005` (2BF1) | the app-system list: loads `datacache.dll` and requests exactly these three interfaces (inferred pairing of module and interface from the list order: inputsystem, materialsystem, **datacache x3**, studiorender `VStudioRender025`, vphysics `VPhysics031`, vguimatsurface, vgui2, engine). It drives Connect/Init in list order. |
| engine.dll | `MDLCache004` (lea 2C5965, 2A7E2B), `VDataCache003` (2C5948) | tier3 connect stores to globals around 0xAF78DB-0xAF78F7 (the "DBD258" global of the scouting notes is the MDLCache copy). Direct vtable calls through it include slots 5, 6 (FindMDL at 123B1D/117590/117B50), 8, 9, 10-11 (GetStudioHdr/GetHardwareData, 21 and 12 functions), 13, 15, 17 (GetVertexData, 109060/10AF70/10F1A7), 18 (TouchAllData 122814), 26-27 (Begin/EndLock), 29 (FinishPendingLoads 101C10), 30 (GetVCollideEx 123B1D), 36, 41-42 (Lock/UnlockStudioHdr), 44-45. |
| client.dll | `MDLCache004` (53ACE5), `VDataCache003` (53ACC8 and 207A92 via `call [rbp+0x1B8]`) | connect list plus calls to slots 7, 8, 10, 11, 41, 42 from 53B035/53B2B0/53B3B2 (observed minimum: AddRef/Release/GetStudioHdr/GetHardwareData/Lock/UnlockStudioHdr). |
| server.dll | `MDLCache004` (829E25), `VDataCache003` (829E08, 371352 via `call [rbp+0x198]`) | connect list; the taint pass found no direct slot calls through the global (server code may reach the cache through other pointers: unknown 7). |
| studiorender.dll | `MDLCache004` (68715), `VDataCache003` (686F8), `VStudioDataCache005` (60916) | **the only requester of `VStudioDataCache005`**: stores the result at 7EDEC0 and calls slot 6 (`CacheVertexData`); also calls MDLCache slots 10 and 11 from 62640 (GetStudioHdr, GetHardwareData). |
| menusystem.dll, GameUI.dll, vguimatsurface.dll, vgui2.dll, gmod_audio.dll, lua_shared.dll, resources.dll, soundsystem.dll (VDataCache only), AdminServer, ServerBrowser | tier3 connect only | no direct slot calls found; they only fill the globals. |
| hammer, hlmv, studiomdl, hlfaceposer and tools | the same | not used in the game. |

`VStudioDataCache005` appears only in launcher.dll, studiorender.dll, datacache.dll and the tool executables. engine.dll, client.dll and server.dll do **not** contain the string.

---

## 6. Replacement notes (inferred from the above)

1. Export `CreateInterface` and a data export `cvar` (8 bytes). Serve exactly `VDataCache003`, `MDLCache004`, `VStudioDataCache005`.
2. `IDataCache`: SDK layout, 15 slots. `IMDLCache`: 46 slots with the extra slot 12 and the float `GetVCollideEx`. `IStudioDataCache`: 7 slots.
3. `CMDLCache` object layout seen from outside: nothing. All entry offsets (`+0x38` flags, `+0x3A` refcount, `+0x48` dictionary, `+0xE0` state, `+0x68` notify) are private.
   The struct pointers handed to studiorender (`studiohwdata_t`, `studiohdr_t` memory) must stay valid until `UnloadModel`/`OnDataUnloaded`.
4. The file-system contract in 3.6 is small; if the replacement keeps `AsyncReadMultiple` flag 1/5 semantics, it can run the whole model path off the engine's file-system queue unchanged.
5. LZMA of .vvd/.vtx is inline in this DLL (no import), so a replacement needs an LZMA decoder with the same container (5-byte props + 64-bit size, as written by studiomdl `-lzma`). Not decoded here (unknown 4).

---

## 7. Unknowns (open questions)

1. Exact `IMaterialSystem` slot names for 71, 72, 78, 102, 103 in GMod's `VMaterialSystem080`; the SDK header numbering is off by about 5 before slot 44 and unknown after. Needs the materialsystem.dll vtable.
2. Whether `VDataCache003` / `MDLCache004` object state (field offsets, pending-load map, `mod_*` convar addresses) must be preserved for anything outside this DLL. The scouting notes patch the DLL in memory by RVA; a replacement drops those patches.
3. The full contents of the three sections `ModelData`, `ModelMesh`, `AnimBlock`: what type goes in each, their limits (the `datacachesize` convar) and eviction behaviour.
4. LZMA container details (1EF70/1EF90/1EFB0) and the cache-notification return values; only call sites were read.
5. Slot-by-slot confirmation of slots marked "pos" (about 15 of 46 for IMDLCache, all of 0-8/11-14 for IDataCache): positions are fixed by neighbours and the SDK order, not by strings.
6. Whether any caller passes a non-1.0 `scale` through slot 12 and slot 30's float (the engine's single call at 123D96 was not decoded for its argument).
7. server.dll's real use of MDLCache (no direct slot calls found by the taint pass; the pass follows only direct global-to-call chains and misses loads through member pointers). Same caveat for client.dll: the slot lists in section 5 are minimums.
8. How ProcessPendingAsync (10DC0, 10DE7 chunk) orders fakestall/`mod_load_fakestall` and `mod_load_showstall` output; not decoded.
9. Answered: the engine adds a section for its sounds (2.5). Which other modules add one is not searched.
10. Behaviour under a game update: every RVA and field offset above is for sha256 `1beacf16...a112` only.
11. Thread safety contract of `CMDLCache` entry points (a `CThreadFastMutex` guards the pending-load map; `ThreadInMainThread` guards ProcessPendingAsync; the rest unexamined).
12. `CDataCache::QueryInterface` (99C0) uses `CreateInterface` for every name, so it also answers `MDLCache004`/`VStudioDataCache005` when asked on the data cache object; whether anything relies on this is unknown.
