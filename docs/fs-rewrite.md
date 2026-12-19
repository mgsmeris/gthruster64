# Our filesystem_stdio.dll: milestones 1 to 3

`native\fs\` builds `obj\fs\filesystem_stdio.dll`, written from scratch against the contract documented in
`gmod-filesystem.md`. It serves `VFileSystem022` and `VBaseFileSystem011` from one two-vtable object like the stock DLL (144 and 17 slots).
Build and test with `native\build-fs.cmd`; it builds the DLL and `obj\fstest.exe` and runs the test.
The DLL exports `G64TestedBuilds` (`native\tested_builds.h`), which lists the game build this computer built and tested against (`dll-regroup.md`, "Build lock"); the redirect loader (`native\redirect.h`) serves it when `mod_filesystem` is on.

Milestone 2 adds GMA addon packs, BSP map packs (zip in lump 40, stored and LZMA entries), and a handful of small slots (see "Milestone 2" below).

What works: search paths and path IDs, loose files and VPKs (v1 and v2, chunk files), open/read/write/seek/tell/size/EOF/ReadLine,
FileExists, IsDirectory, FindFirst/FindNext/FindClose, RelativePathToFullPath, FullPathToRelativePath, ReadFile, WriteFile, ReadToBuffer,
and the async reads (AsyncReadMultiple, AsyncFinish, AsyncFinishAll, AsyncGetResult, AsyncAbort, AsyncStatus, AsyncAddRef, AsyncRelease,
Alloc/FreeOptimalReadBuffer).

## Slots not implemented

An unimplemented slot reports `filesystem: slot N (Name) of VFileSystem022 is not implemented in this build` once (debug output, tier0
`Warning`, or stderr) and returns the documented failure value: `FSASYNC_ERR_FAILURE` (-5) for the slots that return an `FSAsyncStatus_t`
and 0 (false, null, no-op) for all others. After milestone 3 these are the slots that fail this way:

| Slot | Why it is left |
|---|---|
| 6 MountSteamContent, 14 AddPackFile, 63 PrintSearchPaths, 73 SetupPreloadData, 74 DiscardPreloadData, 87 BeginMapAccess, 88 EndMapAccess, 95 MarkAllCRCsUnverified, 97 CheckCachedFileHash, 98 GetUnverifiedFileHashes, 109 CacheAllVPKFileHashes, 110 CheckVPKFileHash, base 16 UnzipFile | no module in the survey calls them, and the stock bodies were not recovered |
| 45 AsyncAddFetcher, 46 AsyncRemoveFetcher | no caller; the stock fetchers are offered each request, ours would need the dispatch |
| 75 LoadCompiledKeyValues, 76 and 77 LoadKeyValues, 78 ExtractRootKeyName | **called** (76: client 1, server 2, soundemittersystem 2). They build a `KeyValues` object with the engine's own statically linked class; we have no x64 vstdlib import library and no KeyValues implementation, and a hand-built object in raw layout is too risky. Open item |
| 122 BuildSearchPaths | **called by engine.dll at RVA 1B957B** (through a stored object, so the survey does not count it). The stock body (17C60, 7.5 KB) builds the whole GMod search path set and reads `cfg/mount.cfg` with KeyValues. Needed before the DLL can be loaded in the game. Open item |
| Addon 0, 1, 3-33; Gamemode, GameDepot, LegacyAddons and Language 0-n | the workshop client (SteamUGC). Only Addon slot 2 (Mount) is implemented, partly |

`CreateInterface` with any other name (for example `QueuedLoaderVersion004`) returns null with code 1 and reports each such name once.
A null file name, path or wildcard fails the call (false, null, 0, or an invalid find handle) instead of faulting.

Implemented, with the notes that apply:

| Slot | Note |
|---|---|
| main 0-5 (Connect, Disconnect, QueryInterface, Init, Shutdown, IsSteam) | `Connect` ignores its factory, `Init` returns INIT_OK, `Shutdown` finishes all async reads, `IsSteam` is false |
| main 7 AddSearchPath, 8 RemoveSearchPath, 9 RemoveAllSearchPaths, 10 RemoveSearchPaths, 11 MarkPathIDByRequestOnly | a path ending in `.vpk` is mounted as a pack |
| main 12 RelativePathToFullPath, 32 GetLocalPath, 33 and 89 FullPathToRelativePath(Ex) | formats as in the stock DLL, see "Stock behaviour we copy" |
| main 18 IsDirectory, 22 EndOfFile, 23 ReadLine, 27-31 FindFirst, FindNext, FindIsDirectory, FindClose, FindFirstEx | |
| main 37 AsyncReadMultiple, 40 AsyncFinishAll, 41 AsyncFinishAllWrites, 49-52, 54, 55, 81, 85, 86 | `AsyncFinishAllWrites` finishes every queued job |
| main 69 OpenEx, 70 ReadEx, 83 ReadToBuffer | |
| base 0-8, 10 | Read, Write, Open, Close, Seek, Tell, Size(name), Size(handle), Flush, FileExists. `Flush` does nothing: every write already went to the system, which is all a stdio `fflush` does (`FlushFileBuffers` would wait for the disk) |
| base 14 ReadFile, 15 WriteFile | CUtlBuffer, see `gmod-filesystem.md` section 6 |

## Design

### Threads

* Game threads call the slots and never wait for anyone else: a lookup reads an immutable snapshot of the search paths, a read goes straight to the
  file, a write goes to the file. The only locks are a mutex held for the length of a pointer copy (the search path snapshot) and a mutex
  around the find-handle table.
* Async reads are served from `g64stream.dll` (`docs/g64stream.md`): `async.cpp` is an adapter that maps the stock `AsyncRead*` slots to stream requests
  (one group per file system object, class G64_LOAD, the engine's priority as rank) and keeps the stock status, callback and buffer rules byte for byte. The
  4 workers, the queue and the completion port live in the stream DLL, which must sit next to `filesystem_stdio.dll` or in the folder above it. The file
  system also serves the stream its file lookup (`QueryInterface("G64StreamResolver001")`), so the data cache and the renderer can ask the stream for a
  path directly.
* The workers are not jobs of the core's scheduler (`core\g64core.h`): they spend their life blocked in `GetQueuedCompletionStatus`,
  and a scheduler worker blocked on I/O is a compute thread lost to the frame. Reports go through `report.cpp` (tier0 `Warning`), not the
  core's log, because this DLL is loaded by the engine before and without the core.
* One file object belongs to one thread at a time, like a stdio stream; the engine already guarantees that.

### Asynchronous reads: overlapped I/O with a completion port (in g64stream.dll)

The stream's default is overlapped I/O; an IoRing backend exists (Windows 11 only, chosen by the environment variable `G64_STREAM_BACKEND=ioring`) and measured slower on cached files (`docs/g64stream.md`). Overlapped I/O is the same primitive
the stock DLL uses, it needs no kernel feature test, and a completion port gives us one place to count in-flight reads. The text below describes the
engine that moved into the stream.
Every file is opened once with `FILE_FLAG_OVERLAPPED` and associated with the port. A blocking positional read (a normal `Read`) uses an
event with the low bit of `hEvent` set, which keeps its completion off the port.
A job is an `OVERLAPPED` subclass, reference counted: one count per control handle (`AsyncAddRef`/`AsyncRelease`), one held by the queue,
and one held by whoever runs the job until it finishes. Exactly one thread claims a job (an atomic flag): a worker, a caller of
`AsyncFinish(wait)` on a job no worker has started (it runs the job on its own thread rather than wait its turn, as the SDK's thread pool
does), or `AsyncAbort`, which finishes a job that has not started as aborted at once (its callback runs on the aborting thread). A job
already reading is cancelled with `CancelIoEx`; one that completes first ends `FSASYNC_OK` with valid data.
Status is an atomic; `AsyncFinish(wait)` sleeps on a second atomic flag (`wait`/`notify_all`) that is set once the callback has returned.
A read that returns no bytes where the size promised some (a cut chunk file) ends `FSASYNC_ERR_READING`; a request of 2 GiB or more fails.
Request flags keep the stock meaning: `FSASYNC_FLAGS_ALLOCNOFREE` (1) the caller frees the buffer (with `FreeOptimalReadBuffer`),
`FSASYNC_FLAGS_SYNC` (4) the work is done inline before the call returns, `FSASYNC_FLAGS_NULLTERMINATE` (8) adds a zero byte, so the
datacache's flag values 1 and 5 behave as before. `FSASYNC_FLAGS_FREEDATAPTR` with a caller buffer is refused loudly. The request's callback
runs on the thread that completed the read, after the final status is stored (so the callback, and a thread it hands the result to, reads the final status) and before `AsyncFinish` waiters wake.
Read buffers come from `_aligned_malloc` with 4096 alignment so unbuffered reads stay possible later.

### Ownership

* `State` (file system, async engine) is created on the first call and leaked on purpose: detached workers use it until the process ends.
* `SearchPaths` holds a `shared_ptr<const SearchPathSet>`. An edit copies the set, changes the copy and swaps the pointer. A reader keeps its
  snapshot for the length of the call; a mounted VPK stays alive as long as an open file or a job holds a `shared_ptr` to it.
* Open files own their handles (RAII); a pack entry file holds its pack.

### Caches and data structures

* A VPK is parsed once when mounted: a name arena and an open-addressing hash table keyed by the lower-case path (FNV-1a), a directory
  table with parent and subdirectory lists for `IsDirectory` and listings. Chunk files (`x_000.vpk`...) open on first use (`call_once`).
  Every read of the directory file is bounds-checked, and a path longer than `MAX_PATH - 1` refuses the pack: the engine cannot ask for
  such a name, and the limit bounds the name arena (each file repeats its directory) and the directory recursion of a hostile tree.
* A loose lookup costs one `GetFileAttributesExA` per search path that takes part, and two allocations: the lower-case key and one
  path buffer reused across the search paths. Path IDs are compared without regard to case, without lowering a copy. There is no directory cache yet; the first one to add is
  a per-directory listing cache with a negative cache keyed by search path generation (the GMod `GenerationCounter` slots 119/120 are the engine's invalidation hook).
* Loose reads use a 16 KiB read-ahead block; larger reads bypass it.

### Packs

`Pack` (`pack.h`) is the abstract interface: a `PathIndex` (name arena, directory tree, FNV-1a hash table, built once and then read-only) plus
`entrySize(id)` and `openEntry(id, PackSource&)`. A `PackSource` is a file, a base offset, optional preload bytes and an optional buffer that keeps
decoded bytes alive; `FileReader::openPackEntry` and the async engine read through it, so a VPK, a GMA and a map pack share one read path.
`VpkArchive`, `GmaArchive` and `BspPack` implement it; `SearchPath::pack` is a `shared_ptr<Pack>`. `SearchPaths::add` picks the pack by extension.

## Milestone 2

### Slots implemented

34 GetCurrentDirectory (Win32 call, false when the buffer is too small), 60 IsFileImmediatelyAvailable (a file that is found is available),
114-118 the subsystem objects (see below), 119 and 120 the generation counter (a plain integer, increment returns the new value), 121 AddVPKFile
(search path at the tail with the given path ID, `jmp`ed from the VPK branch of AddSearchPath in the stock DLL), 123 (no-op in the stock DLL).
Slots 114-118 return objects with the stock shape (Addon 34 slots, Gamemode 10, GameDepot 7, LegacyAddons 2, Language 5): every slot reports once and
returns 0, so a caller never dereferences null. Their semantics were not established: the addon system's slot 2 takes MSVC `std::string` objects across the ABI.

### GMA

Verified against the stock addon parser by disassembly (the stock cannot mount a GMA through the public slots, so there is no replay test for GMA):
magic `GMAD`, version byte, steam id (u64), timestamp (u64), required content strings when the version is 3 or newer (version byte >= 2 in the stock
code path), title, description and author as zero-terminated strings, addon version (u32), then entries until a file number of 0: file number (u32),
name, size (u64), CRC (u32). Data follows the table, one entry after another. The stock refuses an entry above 2,000,000,000 bytes, a file of 4 GB or more,
and an offset that passes the end of the file ("Malformed .gma file"); any error leaves the whole addon unmounted. We do the same with a bounds-checked
reader, lower-case and normalise names, refuse empty names and names longer than 259 characters.
A GMA is mounted by `AddSearchPath("x.gma", pathId)`, which is our extension: the stock DLL treats such a path as a loose directory and consults GMAs through
its addon layer after the loose search of each path. We treat each GMA as a search path in mount order. The stock whitelist of file names (`lua/*.lua`,
`maps/*.bsp`, ...) is not enforced, and CRCs are not verified.

### BSP map packs

`AddSearchPath("maps/x.bsp", pathId)` mounts the zip in lump 40, as `AddMapPackFile` in the stock DLL does (checked by disassembly and by replay).
The BSP version must be 19, 20 or 21, else nothing is mounted and nothing is reported; a lump under 17 bytes mounts nothing; we also check the `VBSP` magic.
The L4D2 layout (an int above 1000 at header offset 0x10) is detected and its lump table rotated. The zip is read from its end record and central directory
(multi-disk, zip64, directory outside the lump are refused); entries are stored (method 0) or LZMA (method 14, zip layout: version, property size,
properties, raw stream; decoded with the public domain LzmaDec.c from the SDK, size capped at 256 MiB). The stock DLL also fails to extract Valve's own
LZMA container, so it is not supported.
Only one map pack exists at a time: adding a `.bsp` removes the previous map pack first, even when the new map has no pack (stock). A duplicate is ignored.
Replay against the stock DLL (`fstest.exe`, 21074 calls, 0 differences) fixed these behaviours, all copied:

* the stock whitelist applies to map pack files: a file in a directory outside the stock patterns is not served ("BSP embedded file failed whitelist check"); fixtures use `materials/`, `models/`, `sound/`, `maps/`, `particles/`. We do not enforce the whitelist, so a hostile map can serve more names than stock, but never outside the map.
* `RelativePathToFullPath` of a map pack file is `<lower-case bsp path>\<entry path>`, path type `PATH_IS_MAPPACKFILE` (2); `FILTER_CULLPACK` skips it and `FILTER_CULLNONPACK` keeps only it.
* `IsDirectory` is false inside a map pack; directories are listed by `FindFirst` (files first, in zip order), but the order of subdirectories at the root is the stock's hash order, which we do not copy, so the root is not compared.
* text mode returns the bytes as they are for `Read`; `ReadLine` drops every CR; `Seek` past the end stops at the end.
## Milestone 3: the remaining slots

### Caller survey

Which `VFileSystem022` slots the game's modules call, counted statically: for each module, find the global that receives the factory
result for `"VFileSystem022"`, follow the register through `mov` and `lea`, and count every `call [reg+disp]` with slot = disp / 8
(`capstone`, `native` scratch script; not REA). It is a lower bound: calls through an object member or a copied pointer are not seen
(for example engine.dll's slot 122 and 121 calls from RVA 1B957B). Counts are call sites. Slots with no count were not seen.

| Module | Slot:call sites |
|---|---|
| engine.dll | 0:1 1:1 12:2 13:6 15:3 17:5 18:2 19:2 24:7 27:2 28:3 29:2 30:3 31:1 34:3 35:2 36:9 64:2 70:1 72:1 82:1 83:1 89:2 90:2 91:1 93:2 113:1 114:5 115:4 |
| client.dll | 12:2 15:17 16:3 17:16 18:6 22:1 23:1 24:2 27:7 28:15 29:5 30:15 31:8 37:3 49:4 55:4 70:1 71:6 76:1 79:1 89:1 114:26 115:7 116:3 117:3 118:9 120:2 |
| server.dll | 7:1 11:1 12:2 13:2 15:27 16:1 17:9 18:6 22:1 23:3 24:4 27:2 28:8 29:4 30:8 31:6 35:3 36:10 37:1 71:3 76:2 83:2 86:1 90:2 91:2 114:14 115:5 116:4 117:3 120:2 |
| datacache.dll | 37:4 49:2 50:2 51:1 55:1 85:1 86:11 102:1 103:1 105:1 106:2 111:1 |
| materialsystem.dll | 24:1 25:1 26:6 35:3 36:1 69:1 70:2 84:1 85:1 86:2 103:1 111:3 |
| studiorender.dll | none (the global is found, no call) |
| other modules that matter | menusystem 12:5 15 16:2 17 18:3 22 23 28-31 37 49:3 55:3 89 114:26 115:4 116:4 118:5 119:2 120:2; lua_shared 7:2 12:3 18:2 28-31 33 71 86 89; vgui2 13:2 27 28 30 32:2 61 70 84 85 86:2; soundemittersystem 35:2 36:2 72 76:2; launcher 5 15 17:3 66 67; shaderapidx9 23 84 85 86; vguimatsurface 12 32 61:3 92 123 |

Called and not implemented before milestone 3: 13, 15, 16, 17, 19, 20, 24, 25, 26, 35, 36, 61, 64, 66, 67, 71, 72, 76, 79, 82, 84, 90, 91, 92, 93,
102, 103, 105, 106, 111, 113 and the five subsystem accessors' objects. All but 76 are implemented now. No module calls the base interface through a global.

Subsystem objects (slots 114-118): Addon is called by client (2:1 3:3 6 7 11:8 12:3 13:3 16:2 17 19), server, engine and menusystem; Gamemode, GameDepot,
LegacyAddons and Language by client, server and menusystem. They are the workshop client and stay failures except Addon slot 2.

Not called through a global by any module, and implemented where it was cheap (the brief listed them): 38, 39, 42-44, 47, 48, 53, 56-59, 62, 65, 68, 80, 94, 96, 99-101, 104, 107, 108, 112, 124, 125-143.

### Implemented, with the evidence

Stock bodies were read from the stock DLL's disassembly (RVAs of `filesystem_stdio.dll`); "differential" means `fstest` runs the same calls on the stock DLL and ours and compares.

| Slot | What we do | Evidence |
|---|---|---|
| 13 GetSearchPath | `;`-joined list for the path ID: loose directories lower case with a trailing backslash, a VPK as the set name without `_dir` in the case it was added with, map packs only when asked; returns the length plus 1 (the terminator); `NOSUCH` gives "" and 1 | differential (the stock lists VPKs even with `bGetPackFiles` false) |
| 15 RemoveFile, 16 RenameFile, 17 CreateDirHierarchy | `//id/` prefix beats the argument; names are made under the write path of the ID; a name with `..` is refused; Rename creates the destination's directory; Remove takes files and empty directories | stock 22250, 227F0, 13FB0; differential; the `..` refusal is ours (the stock does not check) |
| 19 FileTimeToString | ctime text without the line feed | stock 14D10; differential |
| 20 SetBufferSize, 21 IsOk | no-op; true for a non-null file | IsOk not verified (no caller) |
| 24 FPrintf | formats and writes through the file object | differential |
| 25 LoadModule, 26 UnloadModule | each loose path of the ID (default `EXECUTABLE_PATH`) joined with the name, then the bare name; `.dll` is added when the name has no extension | stock 1D9D0 and 66370 |
| 35 FindOrAddFileName, 36 String, 72 FindFileName, 90 GetPathIndex | handle = file symbol << 16 \| directory symbol; both symbols are interned in one pool, directory first, text stored in lower case; `String` and `GetPathIndex` take the handle **by reference** (the stock reads two 16-bit words through the pointer); the stock pool already holds names of its own, so the symbol numbers start higher there | differential, compared relative to the first handle |
| 56-59, 61, 62, 64-68, 92, 93, 94, 96, 99-101, 113 | the stock bodies are stores, constants or `ret`: WaitForResources 1, progress 0 and complete, DVD mode 0, whitelist flag stores | stock disassembly |
| 60 IsFileImmediatelyAvailable | true for every name (milestone 2 answered "found") | stock 1EED0; differential |
| 71 ReadFileEx | stock 20D00: open `rb`, size, `maxBytes` limit minus the terminator, buffer from the caller's allocator, an optimal buffer or the game allocator, `ReadEx`, terminator | differential |
| 82 GetFileTypeForFullPath | `SHGetFileInfoW` type name | no differential (shell text) |
| 84 GetOptimalIOConstraints | 1, 1, 1 and false | differential |
| 91 GetPathTime, base 13 GetFileTime | unix seconds of a file or directory, 0 if absent (a pack file: the pack's time) | differential |
| base 9 Precache, 11 IsFileWritable, 12 SetFileWritable | existence, the read-only attribute | differential for 11 and 12 |
| 38, 39, 79, 80 AsyncAppend, AppendFile, Write, WriteFile | the bytes are copied, the job runs on the async pool (write or append, or read-then-append); `bFreeMemory` frees with the game allocator | differential for 38 and 79 |
| 42 AsyncFlush, 43/44 Suspend/Resume, 47/48 Begin/EndRead, 53 SetPriority | flush aborts everything and waits; suspend stops starting queued jobs; BeginRead gives the "pool off" handle 0xFFFF; priority reorders a queued job | stock 42-48 bodies |
| 49 AsyncFinish with `wait` false | raises the priority to the highest and returns Ok instead of the job's status | stock; differential |
| 102-106, 111 file cache; 107/108 memory files | see below | stock 14190, 11540, 1AE90, 11030, 21A30, 24630 |
| 112 RemoveSearchPathsByStoreId | finishes all async reads; search paths carry no store id, so none is removed | stock 22740, first half only |
| 124 FixUpPath | backslashes, repeated separators collapsed, lower case; an absolute path keeps nothing special (base path compare is case-insensitive) | stock 174F0; differential |
| OpenEx with `ppszResolvedFilename` | the resolved full path is copied with the game allocator | stock allocates through `g_pMemAlloc` |
| 125-143 stdio layer | thin CRT wrappers; the handle is a `FILE*` (the stock handle type is private: no module calls these) | stock forwards to a file object; signatures inferred |
| Addon slot 2 | `bool Mount(const std::string& path, void* result, int, void*, int mode)`; mounts the pack as a search path with ID `GAME` at the head and reports success; the 48-byte result block is left as the caller zeroed it | std::string layout from the stock body (4CC30: SSO threshold 16, heap block with 0x27 header, 32-byte alignment); the result block and the real path ID are open items |

Memory files: the registry is keyed by the **exact name the backing carries**; the open path looks up the *fixed-up* name (slot 124), so only
lower-case backslash names are found, as in the stock DLL (found by differential: a registration of `Dir/Mem.TXT` is never hit).
`Open`, `FileExists` and `Size` consult it when the path ID is null or `GAME`; a backing of length -1 hides a file on disk. Register adds a registration and
a reference; Unregister removes the entry at the last registration. The file cache loads its files with flag 1 through the async engine, registers them as
`OwnedBacking` objects (own vtable) and its destroy aborts and waits for each job first.

### Asynchronous callback

The completion callback gets the request with `data` set to the buffer that was filled (the caller's, or the one the read allocated) and the byte count;
`fstest` checks both (the datacache loader depends on it). A failed read with a system-allocated buffer hands the callback a null `data`, since the
stock callbacks free the data themselves on failure and would free it twice.

### Facts re-verified

All survey counts and slot bodies above come from my own capstone disassembly of the stock DLL, which no other session can switch. Two REA batches returned
results for other binaries (`stdshader_dx9.dll`, `engine.dll`) and were discarded. Facts that REA gave for `filesystem_stdio.dll` and that were cross-checked
by disassembly or by the differential tests: the async callback shim, AsyncReadMultipleCreditAlloc (25B30), RemoveFile (22250), LoadKeyValues (1D8A0).

### Gaps

* 76/77/75/78 key values; 122 BuildSearchPaths (blocks loading in the game); Addon's other slots and the four other subsystem objects; 45/46 fetchers.
* Registered warning and logging functions are stored and never called; the statistics block stays zero.
* AddFilesToFileCache's path ID argument is ignored, as in the stock DLL.
* Addon Mount: the result block and the path ID of the mount are guesses.

## Milestone 4: key values, BuildSearchPaths, subsystem objects

### Key-value slots 75-78
- The SDK's `tier1/KeyValues.cpp` (with `utlbuffer`, `strtools`, `strtools_unicode`, `characterset`, `generichash`) is compiled into the DLL, its C allocation calls renamed to `gamesdk/game_heap.cpp` (built once by `build-gamesdk.cmd` and shared with the material system), so every block comes from the game's allocator. The layout is the stock one (0x40 bytes); the stock DLL embeds the same class (ctor at RVA 5F010, LoadFromFile at 60210). `tier0.dll` and `vstdlib.dll` (`KeyValuesSystem`) are now load-time imports, made from `gamesdk/tier0.def` and `gamesdk/vstdlib.def`.
- Slot 75 interns the archive name only (stock 1D7B0). Slot 77 (1D7F0) returns a new object even when the load fails. Slot 76 (1D8A0) loads into a given object; a `//id/` prefix names the path ID, `//*/` means none, and a path ID argument besides the prefix warns "FS: Specified two path IDs". Slot 78 (147A0, helper 1DFA0) opens the file with mode "r" (text), reads the first line, drops a leading quote and the trailing line end and quotes.

### Slot 122 BuildSearchPaths (stock 17C60)
Order, with the AddSearchPath type in brackets: GAMEBIN [3]; workshop with workshop, GAME, thirdparty [0x10d]; garrysmod.vpk and, only when `vpk_build` exists under BASE_PATH, overrides [0xd]; the game folder for MOD, MOD_WRITE, DEFAULT_WRITE_PATH, GAME, GAME_WRITE, garrysmod [0xd]; request-only marks for workshop, thirdparty, garrysmod; the sourceengine packs and folder, then platform [0x11]; the `mount.cfg` paths [0x17] (name from `-mountcfgfile`, validated; "Failed to load keyvalues file" when missing; each mounted game depot named in it is marked); download for GAME and DOWNLOAD [0x19]; fallbacks.vpk and, only with `vpk_build`, the fallbacks folder [0x1b].

### AddSearchPath type
Bit 0 is tail (1) or head (0). Bit 8 (0x100) marks "ask the addon layer after a failed loose open". The rest shifted right once is the priority (0 becomes 1). The list is sorted by priority ascending: a head entry goes before the first entry of priority >= its own, a tail entry before the first of priority > its own. Adding an existing path+ID again removes the old entry first. `RemoveSearchPathsByStoreId(id)` removes the entries of priority `id >> 1`. AddVPKFile takes `(path, id, type)` and accepts a name without ".vpk". A pack named `x.vpk` is read from `x_dir.vpk` when that exists.

### Subsystem objects
Addon slots 2 (Mount: the GMA becomes a search path of GAME), 6, 7 (empty lists in the MSVC `std::list` layout), 11, 12; GameDepot slots 4 (MarkMounted, a no-op), 5, 6. Other slots report once and return 0.

### Tests
`fstest` runs BuildSearchPaths on the real game folder in both DLLs and compares the search path list of every path ID, the full path and size of eight names, and the key-value trees and root names of five files (slots 76-78), plus priority ordering, re-adding, removal by priority and the subsystem list shapes.

### Gaps
- The Addon Mount result block, its path ID and the workshop-aware parts of the stock 4CC30 are not recovered; Mount here ignores the result block.
- The GameDepot table of mountable games (static data in the stock constructor) is not recovered, so MarkMounted matches nothing. Gamemode, LegacyAddons and Language slots are not implemented.
- The `developer`-gated "mount.cfg looking in/adding" messages are not printed.

## Stock behaviour we copy

All of this was found by recording one scenario against the stock DLL and replaying it on ours until the harness showed no difference
(`fstest.exe`; the first scenario has 15553 calls, the map pack scenario 21074, both with 0 differences).

* `RelativePathToFullPath` returns the whole path of a loose file or directory in lower case, with backslashes. A VPK file is
  `<vpk path without "_dir">.vpk\<entry path>` in the case the pack was added with, and its path type is `PATH_IS_NORMAL` (a VPK is not a
  pack for the filters: `FILTER_CULLPACK` does not skip it and `FILTER_CULLNONPACK` skips it). It also finds directories on loose paths, not in VPKs.
  `*pathType` is set to 0 even when nothing is found. A buffer that is too small gets a truncated path and the call still returns the buffer.
* `FullPathToRelativePath(Ex)`: lower case, backslashes; the search path itself with a trailing slash gives true and an empty string; a path that is not
  under a search path (a VPK path included) gives false and the input copied into the buffer.
* `FindFirst`/`FindNext`: loose paths give their `.` and `..` entries (once, the names are de-duplicated without regard to case), then the entries in
  the operating system's order; a VPK gives its files and then its subdirectories. A name already returned by an earlier search path is not repeated.
* `IsDirectory("")` is true.
* `FileExists`, `Size` and the like resolve `..` through the operating system (`FileExists("../Second/only2.txt")` is true); Open does too.
* Text mode (`"rt"`, `"r"`) on a loose file ends at the first Ctrl-Z (0x1A) and turns CRLF into LF; `Tell` counts raw bytes.
* `ReadLine` ends a line at a NUL byte and returns that byte as `\n`.
* `Seek` to a position past the end is kept; `Tell` returns it.
* A write path ID that has no loose search path fails; `"wt"` turns LF into CRLF; no directory is created.

## Stock behaviour we do not copy

These are bugs or quirks of the stock DLL that the scenario leaves out; the test names them so nobody mistakes them for a gap.

* `Seek(n, FILESYSTEM_SEEK_TAIL)` with a negative `n` lands at `size - n` on the stock DLL (it adds instead of subtracting), and in text mode the
  next `Tell` returns -1. A negative target from `FILESYSTEM_SEEK_HEAD` is stored as a negative position. Ours seeks from the end and ignores a negative target.
* On a VPK entry, `Seek(0, TAIL)` and a seek past the end land one byte before the end (`Tell` is `size - 1`, a read returns that byte).
* Listing the root of a VPK with `*` adds a `/` directory entry between its files and its directories.
* Text mode on a binary file stops at its first 0x1A byte and `Tell` then returns a value that is neither raw nor translated.
* After a text-mode `ReadFile`, the bytes between `put + 1` and the end of the file's raw size contain stale raw data in the stock DLL; ours leaves them alone.
* `ReadFile` into a fixed (non-growable) buffer too small for the file ends the process on the stock DLL
  (`CUtlMemory::EnsureCapacity on externally allocated buffer!`); ours returns false and reads nothing.

## Open items

* Not decoded or not compared yet: the write-path rules without a path ID, `AddSearchPath` with relative paths, wildcards that contain a directory part with wildcards, `FindFirst` with absolute paths.
* `ReadFile`/`WriteFile` and `ReadToBuffer` are compared with the stock DLL by `fstest` directly because the conformance harness buffer has no overflow function (see `gmod-filesystem.md`, section 6).

### Addon subsystem (milestone 5)

Files: `fs/addon.cpp` (object and slots), `fs/key_values.cpp` (`loadKeyValueList`/`saveKeyValueList` for cfg/addonnomount.txt), test `fs/fstest_addon.inc`.

**Object layout the callers read** (stock, 0xc8 bytes): list of subscribed addons at +0x48 (`std::list` head + count; nodes of 0xd0 bytes: four `std::string` at +0x10, +0x30, +0x50, +0x70 = name, cache path, title, error; id at +0x98; flags at +0xc4..+0xc8), details list at +0x58 (slot 23), id list at +0x68 (slot 7), value at +0x78 (slots 10, 11), job count at +0xb0 (slot 20), pending-mount flag at +0xc0 (slots 29, 30). The mounted-GMA list at +0x18 and the file index at +0x08 are internal to the stock object; here they are `AddonState`.

**Slot map (stock RVA, what it does, state here)**

| slot | stock | meaning | here |
|---|---|---|---|
| 0, 21 | 490D0, 4F170 | forget every mounted addon (21 tail-calls 0) | implemented |
| 1 | 4E9B0 (+4F8B0) | UpdateModPath (`<MOD>\workshop\`, `Addon[UpdateModPath]` developer messages), pass over the subscriptions, "Mounted %i of %i workshop addons!" | implemented; "usable" is approximated (file found under MOD, no error text), the stock test 4BBB0 is not decoded |
| 2 | 4CC30 | Mount (below) | implemented |
| 3, 4 | 4F0F0, 4F0C0 | should-mount set by id; slot 3 loads the file first | implemented |
| 5, 33 | 4ECE0, 4B9D0 | write / read `cfg/addonnomount.txt` (KeyValues `addonnomount`, one numbered key per switched-off id, path ID `DEFAULT_WRITE_PATH`; the read is done once per process) | implemented |
| 6, 7, 23 | 4B660, 4B680, 4B670 | list accessors (+0x48, +0x68, +0x58) | implemented |
| 10, 11 | 4F0B0, 4E4C0 | set / get the value at +0x78 | implemented |
| 12 | 4B980 | IsKnown(id): subscribed list (+0x98) and id list (+0x58 of its nodes) | implemented |
| 14 | 47900 | add a subscription copy; an equal id is replaced with "Replacing existing addon '%llu'!" | implemented |
| 17 | 4F3F0 | unmount by id, "Unmounting (%s) '%s'" | implemented |
| 18 | 4F7E0 | unmount the addons marked as downloaded from a server, then update when a mount is pending | implemented |
| 20 | 490C0 | no worker job pending | implemented |
| 22 | 485E0 | register a worker job (calls its slot 4 with the object, then keeps it) | implemented |
| 24 | 4DC30 | every `*.gma` of GAME becomes a floating-addon subscription, "Mounting Floating Addon '%s'" | implemented |
| 26 | 4E590 | append a 0x2638-byte details block to the list at +0x58 | implemented |
| 28 | 49430 | drop the "No info about this addon from Steam" text | implemented |
| 29, 30 | 4B690, 4BBA0 | pending-mount flag | implemented |
| 31, 32 | 4E520, 4E4D0 | copy a details record's flag into the subscription with its id (31 also marks the mount pending) | implemented |
| 8 | 4EEF0 | registers the Steam callbacks and creates the worker jobs ("SFS: !get") | gap: needs SteamUGC |
| 9 | 4F210 | worker teardown | gap: Steam jobs |
| 13 | 494B0 | refresh of the subscription titles from Steam details | gap: Steam |
| 15 | 491B0 | allocates a job and hands it to slot 22 | gap: Steam jobs |
| 16 | 4A660 | looks into a workshop folder (`%s/*.*`) for the addon file by extension (gma, dupe, gms, dem) | gap: the argument order was not pinned down |
| 19 | 4B6A0 | checks workshop details ("Addon is banned", "Bad consumer AppID", ...) | gap: Steam |
| 25 | 479C0 | adds an addon to the file index: tag check, whitelist, duplicate check against the other addons | gap: the whitelist table (B5E08-B6410) and the index are stock-internal; our GMA parser already refuses malformed packs and applies the stock structural limits |
| 27 | 48870 | fills a subscription from Steam state / the folder ("Unknown UGC Addon #") | gap: Steam |

Slots without a body here report once ("not implemented in this build") and return 0.

**Mount (4CC30), recovered.** Arguments `(this, const std::string& path, result, workshopId, context, mode)`; `result` is a `std::vector<std::string>` (begin, end, capacity: 24 bytes, the "48-byte block" of milestone 3 was larger than the real one) that gets one string per file of the addon, only when the pointer is not null. `workshopId` 0 means "take it from the path": the lower-cased path is searched for `content/4000/` and the digits up to the next slash are the id. The mounted list is searched for the same path: with `mode == 1` the call prints `Addon '%s' is already mounted, ignoring...` and returns true; with another mode the addon is mounted again. A missing file prints `Couldn't mount file [%s]`, a pack the reader refuses prints `Couldn't mount file [%s] (invalid pack file)`, both return false. The entry records the id and the "server downloaded" flag, which is set for `mode` 1 or 2 (used by slot 18). The path ID is GAME (the stock files go into the addon layer that GAME opens fall back to; here the pack is added to the head of GAME).

**Callers.** `g64fs`'s survey of `call [reg+0x390]` followed by a vtable call found Addon slots 1, 2, 13, 17 (client.dll, server.dll) and 113 (lua_shared); the Lua side reaches the rest through the stock object it holds a pointer to, so the call set is wider than the direct calls and every slot above was kept callable.

**Tests (`compareAddon`, run on the game folder after BuildSearchPaths, stock and ours in the same process).** List shapes, slots 3/4/10/11/12/14/20/28/29/30/31/32 compared field by field with the stock object (subscribed nodes include the strings, the id and the flag bytes), Mount of a generated GMA (false for an empty path, a missing file and a broken pack, the same served file, the result block, mode 1 and mode 2 on a second mount, a workshop path), slot 17 and slot 0. The save slot (5) is not called because it writes to the game folder.

### Gamemode, LegacyAddons and Language (milestone 5)

Sources: `fs/gamemode.cpp`, `fs/gamemode_file.cpp` (the SDK KeyValues reader, built with the SDK flags like `key_values.cpp`), `fs/legacy_addons.cpp`, `fs/language.cpp`; headers `legacy_addons.h` (the list node and `modDirectory`) and `language.h`. All stock addresses are RVAs of the stock `filesystem_stdio.dll`. The three objects keep the stock layouts (`static_assert`ed), because the game's modules read the lists directly: `server.dll` calls LegacyAddons slot 1 and Gamemode slot 4 (caller survey; it also found a call of Language slot 5, which the 5-slot object cannot answer, so that one is probably a mis-decoded call).

**Gamemode** (vtable B0038, constructor 7D00, object at fs+0x5D8). Layout: vptr, `std::list` of records at +8 (container: head pointer, count at +0x10), `current` at +0x18 (starts as "sandbox"), `previous` at +0x38, `pending` at +0x58. A list node is the two links and the 0xB0-byte record: exists (+0), menusystem (+1), title (+8), name (+0x28), maps (+0x48), base (+0x68), category (+0x88), workshop id (+0xA8).

| Slot | Stock | What it does |
|---|---|---|
| 0 | 9750 | SetGamemode: `pending = name`; the first switch stores the current name in `previous`; switches (8A70) and counts a generation (main slot 119) when it did |
| 1 | 97E0 | RestorePrevious: clears `pending`, switches back to `previous` ("Restoring gamemode to %s") and counts a generation, clears `previous` |
| 2 | 9860 | Scan: Clear, every `gamemodes/*` of GAME through 7FA0, mounts the content of the current gamemode (8D30), reapplies the language (Language slot 2) |
| 3 | 8B40 | Clear: drops the list, RemoveSearchPathsByStoreId(10) |
| 4 | 7F90 | GetCurrentInfo = Find(current) |
| 5 | 8BD0 | Find(name): linear, case-sensitive; an unknown name gets a record with `exists` false and the name filled in (ours: a thread-local record, the stock one is a shared static) |
| 6 | 99E0 | SetCurrentName |
| 7 | 66D0 | the list container (`this+8`) |
| 9 | 9850 | Scan when a switch is pending |
| 8 | 8CE0 | a tail call through the game's script interface (`[df5e8]->[7]->[9]`): left as the reporting stub |

8A70 (switch): returns false when the name is the current one or has no record; otherwise `Msg("%s gamemode to %s\n", "Switching" or "Restoring", name)`, SetCurrentName, Scan. 7FA0 (one gamemode): "." and ".." are skipped, the name is lower-cased, `gamemodes/<name>/<name>.txt` is loaded as KeyValues "Info" from GAME (a file that does not load adds nothing); each block of `settings` without `dontcreate` is checked: no `name` gives "Gamemode '%s' has a convar in 'settings' block without a 'name' key!", a name with a character outside `!+-.0-9A-Z^_a-z~` gives "Not registering convar '%s' for gamemode '%s' beacuse it has invalid symbols!", one shorter than 2 characters gives "... beacuse its name is too short!" (the stock spelling is kept); fields: title (default "Missing Title"), maps, base, category, menusystem (bool), workshopid (`sscanf %llu`). 8D30 (mount): for each legacy addon with a gamemodes folder `<addon gamemodes path>/<name>/content`, if it is a directory under MOD, is added to GAME and thirdparty with type 0xB (priority 5); `<game>/workshop/gamemodes/<name>/content` is added without a check with type 0x10B (addon layer); `gamemodes/<name>/content` the same way as the addon folders; then the same for `base`, up the chain. A chain that returns to a name it has seen stops there (the stock function would recurse forever).

**LegacyAddons** (vtable B07E0, constructor D900, object at fs+0x670): vptr, container at +8. A node is 0x90 bytes: links, then four strings at +0x10 (folder name), +0x30 (`addons/<name>`), +0x50 (`addons/<name>/lua` when the folder exists, else empty), +0x70 (`addons/<name>/gamemodes`, same rule). Slot 1 (66D0) returns the container. Slot 0 (DA90) clears the list, RemoveSearchPathsByStoreId(8) and (0x12), lists `<game>\addons\*` (an absolute wildcard), and for every directory that does not start with '.' and resolves under MOD: `Msg("Adding Filesystem Addon '%s'\n", "addons/<name>")`; the folder is mounted under GAME and thirdparty with type 8|1, or 0x12|1 when it holds all three files of one of these sets (each set that matches prints its own warning): `scripts/game_sounds_manifest.txt`, `scripts/game_sounds_physics.txt`, `scripts/propdata.txt` ("\tAddon contain game scripts?! Lowering mount priority."); `scripts/kb_act.lst`, `scripts/kb_def.lst`, `scripts/soundmixers.txt` ("... (2)"); `resource/loadingdialog.res`, `resource/clientscheme.res`, `resource/gamemenu.res` ("\tAddon contains game resources?! Lowering mount priority.").

**Language** (vtable B0E48, built by the file system constructor FA90, object at fs+0x688): vptr, `std::map<std::string, std::wstring>` at +8, `code` at +0x18, two unused strings at +0x38 and +0x58.

| Slot | Stock | What it does |
|---|---|---|
| 0 | A2C0 | SetLanguage(code, force): returns when the code is unchanged and not forced; lists `resource/localization/en/*.properties` and, unless the code is "en", `resource/localization/<code>/*.properties` (GAME); with at least one file the map is cleared and each file loaded through BDC0, English first |
| 1 | AF80 | SetLanguageByName: a Steam name to a code (english en, danish da, dutch nl, finnish fi, french fr, german de, italian it, koreana ko, norwegian no, polish pl, portuguese pt-PT, russian ru, schinese zh-CN, tchinese zh-TW, spanish es-ES, swedish sv-SE, thai th, japanese ja, hungarian hu, czech cs, turkish tr, bulgarian bg, greek el); unknown or null is "en" |
| 2 | C760 | Reapply: SetLanguage(code, true) when the code has at least 2 characters |
| 3 | B4C0 | Localize(key, out, count): `map.find(key)`, else `find(key+1)` for a key that starts with '#'; the destination is zeroed (count characters) and gets at most count-1 |
| 4 | C780 | no argument: the Source name of the current code; "[Language] Cannot find Source Engine language for '%s'" (DevMsg) for an unknown code |

BDC0 (load a file): `ReadFile` of the path into a text buffer (CRLF to LF, Ctrl-Z ends), "Failed to read language file %s" when it cannot be read. The text is split at line feeds; a line that starts with '#' is skipped; a line with '=' sets `map[text before the first '=']` to the unescaped text after it (nothing is trimmed); a value with an odd number of trailing backslashes continues in the next line, which has its leading tabs and spaces removed and is appended to the last key's value. B7D0 (unescape): UTF-8 to UTF-16 (at most 0xFFF characters); `\uXXXX` is one code unit (a bad digit prints "Error pasring localization string.." and leaves the raw digit value in), `\n` a line feed, any other backslash is dropped and the next character is read on its own.

**Left out (gaps).** All of them need the engine's console system or script interface, which this DLL is not connected to (`mainConnect` takes no factory):
- Gamemode 7FA0 does not register the console variables of a `settings` block (ConVar flags 0x80180, or 0x82180 with `replicate`; skipped when `ICvar::FindVar` (+0x68) finds the name, refused with "... because there's a command with that name!" when `FindCommand` (+0x78) does). Only the three refusals that do not need the console are reported. Needs the cvar interface (`VEngineCvar004`, stock global E4D50) and the game's `ConVar` class.
- Language slot 0 does not store the code in `gmod_language` (done by the stock slot when the variable holds fewer than 2 characters) and does not run the `LanguageChanged` hook; slot 4 does not set `cl_language`.
- Gamemode slot 8 is a tail call into the script interface (`[df5e8]`, the value of main slot 113).
- The game folder (the stock `[df5e8]->[1]()` in LegacyAddons slot 0 and in the workshop part of 8D30) is the first MOD search path without its trailing separator (`modDirectory`); the game hands over the same folder.
- Deviations on purpose: Localize with `count <= 0` returns true without writing (the stock memset size would wrap); the base chain stops on a repeat.

**Tests.** `fstest_language.inc` (`compareLanguage`): the real game folder plus a generated properties file with CRLF line ends, escapes, continuations, duplicate and empty keys; the whole phrase map (read with our own `std::map` type, same layout) is compared with the stock object after each of the 23 Steam names, an unknown one, a repeat and Reapply; Localize is compared for sampled keys, with and without '#', with destinations of 1, 2, 5 and 512 characters. `fstest_gamemode.inc` (`compareGamemodeAndLegacy`): a generated tree in front of MOD and GAME with seven addons (scripts, resources, lua, gamemode, hidden folder, plain file) and a gamemode with settings blocks; legacy list and the GAME and thirdparty search path lists, gamemode list records, Find, GetCurrentInfo, SetGamemode/RestorePrevious/slot 9/SetCurrentName/Clear (strings at +0x18, +0x38, +0x58, the list, the search paths, the generation counter) compared with the stock objects. The stock objects get a console system and a game interface that answer every question (`FakeConsole` writes the stock global E4D50, `FakeGame` is handed over through main slot 113), and every stock call runs under a hardware-exception guard. The checks above were compiled with the full test source; the language parsing (properties syntax, escapes, Localize, the name table) was also run on its own with the file system calls stubbed (all passed). The stock-vs-ours runs have not been executed yet: they need the full build.

### GameDepot and the mount.cfg messages (milestone 5)
- The object (`fs/game_depot.cpp`, stock vtable AFA08) keeps the stock layout: the list container at +8, the change counter at +0x18, nodes of 0x70 bytes (links, then a 0x60-byte payload: app id, title, folder, five flag bytes at +0x48..+0x4c, a list of extra folders at +0x50).
- The table of 31 mountable games (`fs/game_depot_table.cpp`) was read back from the stock DLL by calling its own builder (RVA 51D0) in a test process and dumping the list, so titles, folders, extra folders and the default flags are the stock values. Per entry: mounted by default (Half-Life 2, Counter-Strike: Source, Team Fortress 2), has `pak01`, may mount from the engine's content pack (the first two plus none other).
- Slot 1 (4A20 -> 7220): once per process the list is built; `ISteamApps` (BIsSubscribedApp slot 6, BIsAppInstalled 19, GetAppInstallDir 18) sets the owned and installed flags (`fs/steam.cpp` reaches it through `steam_api64.dll`'s flat exports; without Steam every answer is no); the mounted flags come from `cfg/mountdepots.txt` (root `gamedepotsystem`, a subkey per mounted folder, nonzero value), which is written from the defaults when it is missing; then search path priorities 7 and 10 are removed.
- Slot 0 (70B0): slot 1, then per entry: owned, installed and selected mounts the game (6760: the install folders extra folders first and the folder last, 6C00 and 4A60: every `*_000.vpk` pack under GAME and the game's path ID, the folder itself, request-only mark; without an install folder every game except `hl2` falls back to its folder in the working directory plus `pak01`); otherwise an entry that may fall back mounts `<install>\sourceengine\content_<folder>.vpk` (68F0).
- Slot 2 (7120) saves the selection. Slot 3 (71F0) sets the flag of every entry with the app id and counts a change. Slot 4 (66F0) marks the entry whose folder equals the name (an exact comparison, no change count). The list is empty until slot 1 has run, as on the stock object, so a `MarkMounted` before that marks nothing; slots 5 and 6 return the list and the counter.
- The `developer` gated messages (`MountableGame looking in/adding`, and mount.cfg's `looking in '%s'...` and `adding '%s'`) go through tier0's `DevMsg`, which the engine gates by the `developer` console variable; the stock DLL reads the variable itself and calls `Msg`. Same output, one gate fewer in our DLL (it holds no console variable of its own).
- Gaps: the base directory of the engine's content packs is the install directory BuildSearchPaths was given, where the stock DLL asks a global game object (vtable +0xF0 of the object at df5e8); mounting itself needs a running Steam, so the tests compare the table, slots 3 to 6 and the flags with the stock object (whose builder is called directly), not the mounted search paths.

## Milestone 6: console and script interfaces

Recovered from the stock `filesystem_stdio.dll` (RVAs of that DLL).

- **Connection.** The main object's Connect (slot 0, 13D00) always connects tier1 (`[this+0x10] = 1`, set by the constructor at F880): `ConnectTier1Libraries` (647A0) asks the factory for `VEngineCvar004` and stores the answer in E4D50 and E4D58. Disconnect (142B0) zeroes them. Init (slot 3, 1B020) first runs `ConVar_Register` (64520): `AllocateDLLIdentifier` (ICvar slot 5), the default accessor (registers through slot 6), then every static console object that was created before, newest first (LIFO), and last `ProcessQueuedMaterialThreadConVarSets` (slot 33). Objects created later register on creation. Our `Console` (`console.h`) does the same; the ConVar and ICvar layouts are those of `gamesdk/convar.h` and `gamesdk/console_interface.h`.
- **Slot numbers.** `FindVar` is slot 13 (+0x68) and `FindCommand` slot 15 (+0x78); 33 is `ProcessQueued...`, called at the end of the registration, which settled the earlier 33 against 13 conflict. A `ConVarRef` to a name nothing has warns every time while a console is present (`ConVarRef %s doesn't point to an existing ConVar`), only once without one.
- **Game and script interface.** Main slot 113 stores the pointer to the game object (global DF5E8, `game_interface.h`). Slot 1 returns the game folder, slot 5 the Lua shared object (its slot 6 returns the interface of script state N), slot 7 the script host and slot 30 (+0xF0) the base directory of the engine's content packs. LegacyAddons slot 0 and the workshop part of 8D30 use slot 1 as the game folder, the depot (68F0) mounts `<slot 30>\sourceengine\content_<folder>.vpk`; each falls back to the earlier behaviour while no game object is set.
- **Static console objects.** Created in the order of the stock initialiser table: `gamemode` ("sandbox", callback 9B00), `gmod_language` (flags 0x280, callback D630), `fs_tellmeyoursecrets`, `fs_report_sync_opens`, `fs_warning_mode`, `fs_monitor_read_from_pack`, `filesystem_buffer_size`, `async_mode`, `async_simulate_delay`, `async_allow_held_files`, the commands `async_suspend` and `async_resume`, `filesystem_unbuffered_io`, `filesystem_native`, `filesystem_max_stdio_read`, `filesystem_use_overlapped_io`, `loader_spew_info`, `loader_spew_info_ex`, the empty-named fallback variable of tier1 and `lzma_persistent_buffer`. The tests compare the registration log of both DLLs.
- **Gamemode settings (7FA0).** Per block that is not `dontcreate`: missing name (warning), invalid symbols (warning), too short (warning), found as variable (skipped silently), found as command (warning), else the variable is created with `default`, `help` and flags 0x82180, or 0x80180 with `replicate 0`.
- **Gamemode variable (9B00).** Reads its new value through a console lookup, returns when it is the current name, otherwise finds the gamemode: unknown → warning and the old value is set back; known → `Changing gamemode to %s (%s)`, SetCurrentName, Scan (slot 2) and the generation counter (main slot 119).
- **Language.** Slot 0: unforced and unchanged → nothing; the code is stored, a `gmod_language` shorter than two characters is set to the code, the files are loaded and, unless forced, the LanguageChanged hook runs (only when files were found). Hook (menu state 2 first, then client state 0, each through `shared->[6](state)`): `L->[79]()` gives the handler, `L->[58]()` the hook table, `hookTable->[30]("LanguageChanged", handler)`, then for a valid handler (`[38]()`) `[33]()`, `L->[29](code, 0)`, `L->[65](1)`, and finally `L->[78](handler)`. The `gmod_language` callback (D630) calls Reapply (slot 2) for a value shorter than two characters, otherwise `SetLanguage(value, false)`. Slot 4 sets `cl_language` to the Source name of the code; an unknown code prints the DevMsg and still sets "english".
- **Language slot 5.** It does not exist: the vtable at B0E48 ends at slot 4. The calls `[rax+0x3b0]` found in `lua_shared.dll` are slot 118 of its Lua interface.
- **Gamemode slot 8 (8CE0).** Tail call `[df5e8]->[7]()->[9](a, b, c)`, returning 0 without a game object.
- **Tests.** `fstest_fakes.inc` holds a recording console (ICvar) and a recording game, Lua and script host; `fstest_console.inc` and the extended gamemode and language tests run both DLLs against them and compare the calls and arguments (Init registrations, gamemode settings with replicate, taken names and commands, the language and hook sequence, cl_language, both variable callbacks, slot 8).
- Gaps: `loader_dump_table` (the queued loader) is not created, the test removes it from the stock log; the names of the script and handler slots in the hook are roles read from the argument patterns; the stock GameDepot slot 0 needs Steam, so the depot content folder is only tested on our DLL.

## Milestone 6: GMA index and usable subscriptions

What this part of milestone 6 decoded and built. RVAs are those of the stock `filesystem_stdio.dll`.

### Correction: slot 25 is not a file index

Milestone 5 listed slot 25 (479C0) as "GMA file index with whitelist". It is `AddSubscriptionFromDetails(this, const SteamUGCDetails_t*)`, the function that turns the details Steam sent for one workshop item into a subscription (slot 9 feeds it every node of the details list). The whitelist is not in the Addon object at all: it is applied by the GMA parser while it reads the file table (5B190, called from the parser at 526A3). Our slot 25 is `addonAddFromDetails` in `addon_details.cpp`; the whitelist is `checkAddonFileName` in `whitelist.cpp`, called by `gma.cpp`.

### Slot 25 (479C0)

1. An older subscribed node with the same id and `flagC8` set is unlinked and deleted.
2. The kind comes from the tags at details+0x1ffb (4A9F0), tested in this order, case-insensitive: `dupe`, `save`, `demo` (each as `"x,"` anywhere, `",x"` anywhere, or the whole list), then `addon` (only `"addon,"` or `",addon"`), then `servercontent` (only `"servercontent,"` or `",servercontent"`). A list that is exactly `addon` or `servercontent` therefore has no kind. Dupe, save and demo go to 486C0 and end there: a 0x70-byte node in the list at +0x68 (title +0x10, tags +0x30, added-to-list time +0x50, id +0x58, owner +0x60, rank +0x68, a zero byte at +0x69); an earlier node of the same id whose +0x69 byte is set is replaced.
3. No kind: `Warning("'%s' is missing Addon, ServerContent, Dupe, Demo or Save tag!\n")`, and the item goes on as an addon.
4. Slot 19 (4B6A0) gives the error text; a non-empty one is logged as `Error! Refusing to load addon '%s' (%llu)! %s!`.
5. `ISteamUGC::GetItemState` (vtable slot 76). When installed and not "needs update" (`state & 12 == 4`), `GetItemInstallInfo` (slot 77) gives the install time, and a time that differs from `timeUpdated` sets "needs update" (8).
6. The cache path is `cache/workshop/<id>.gma` when bit 2 (the legacy item) is set, empty otherwise. A subscribed node with `flagC7`, the same cache path and `flagC8` clear makes the new item a duplicate: `Tried to add duplicate file from '%s' (%llu) which is already mounted from '%s' (%llu)`, and nothing is added.
7. The record for slot 14 is filled with title, cache path, tags (the record's third string, +0x40), the error text, `timeUpdated` (+0x80), id, owner, file handle (details+0x2400), file size (+0x2514), preview handle (+0x2408), added-to-list time, and the flags +0xb4 = needs update, +0xb5 = installed and not legacy (`state & 6 == 4`), +0xb7 = legacy. An empty title becomes `Hidden addon #<id>`; every CR and LF is removed from the title.
8. A legacy item without an error: its cache file is opened (MOD, then any path), the 32-bit packing time at offset 13 is read, and a difference from `timeUpdated` logs `Legacy addon update available! [%s] (US: %u != THEM: %u)\n[%s]` and sets +0xb4. Slot 30 marks a mount pending.
9. Slot 14 stores the record.

The first three strings of `SubscriptionRecord` and `SubscribedAddon` are named `name`, `cachePath`, `title` in the code; the stock meaning is title, cache path, tags, then the error text. The names stay because other code uses them. Slot 19 is called with the stock convention for a by-value struct (the object, the address of the string to fill, the address of the details).

### The whitelist (5B190 and the table at d91b0)

The function takes the lower-cased name as the pack stores it (backslashes not yet replaced) and the creation time of the addon, and returns an empty string or the reason:

- `Invalid filename: '<name>': Code point <n>` for a byte below 0x20 (bytes are widened as signed values, so 0x80 and above are not control characters) or one of `: ? " < > |`.
- Then the 67 patterns of the table, in order (`lua/*.lua` first, `shaders/fxc/*.vcs` last), each matched with a wildcard where `*` is any run of characters including `/` and `?` any one character, byte for byte and case-sensitive. Two patterns carry extra rules: `gamemodes/*/*.txt` and `gamemodes/*/*.fgd` refuse a name with more than two `/`, and `gamemodes/*/content/data/*.txt` and `gamemodes/*/content/maps/*_ttt.txt` are refused when `creationTime - 1` (unsigned) is above 0x65b9715f, which includes a creation time of 0. A refused match goes on to the next pattern.
- No pattern accepts: `File not on whitelist: <name>`.

### The GMA parser (51F50, 52230, 522FA, 52570, 52601, 52AC0)

Every line is a `Warning` that ends in a line feed. By path: `Not loading addon '<path>' - file doesn't exist`, `- file is empty?`, `- file is too small?` (up to 0x24 bytes), `- addon header invalid`, `- couldn't read required addons!`, `- file size too large (above 4GB)`. By title: `Not loading addon '<title>', failed to parse addon file list!`, `Not loading addon '<title>' - <whitelist reason>`, `Not loading addon '<title>' - <name> is too large! (<size>)` (an entry above 2,000,000,000 bytes; the size is written as `%.1f GB`, `MB`, `KB` or `%llu B` from float arithmetic, largest unit that is at least 1), `Not loading addon '<title>' - Malformed .gma file` (the data would end after the file). Some truncated files fail without a line. Per entry the order is: file number, name, size, crc, lower-casing, **whitelist**, backslashes to slashes, size limit.

`GmaArchive::mount` takes `GmaMountOptions{applyWhitelist, creationTime}` and puts the stock line in `error`; the plain search-path route (`AddSearchPath`) still mounts without the whitelist, as before. A name the pack index cannot hold (empty, or over 259 characters) is no longer a refusal when the addon layer mounts: its bytes stay in the file and the entry is not served. `SearchPaths::add` takes an optional parsed pack, so the addon layer parses once.

### Mount (slot 2, 4CC30) — `mountAddonFile` in `addon_mount.cpp`

The key of an addon is the lower-cased path as given (no absolute-path conversion). A path that starts with `content/4000/` names a workshop item: the digits up to the next `/` are the id and slot 16 finds its file. An addon already mounted is one whose key equals the key, or is a prefix of the path; mode 1 then logs `Addon '%s' is already mounted, ignoring...` and returns true. A refused file logs the parser line, then `Couldn't mount file [<path>]`; a file that parses but cannot be opened logs `... (invalid pack file)`. The `serverDownloaded` flag is set for modes 1 and 2 unless the earlier mount was a server download. The mount serves the pack as a GAME search path and fills the file index; a Lua file that a different workshop id served first is reported (`Addon '%s' (%llu) contains file from %llu: '%s'`, or the call into the object slot 10 was given, when there is one). The fifth argument is the time that goes to the whitelist.

### 4BBB0, the "usable" test of slot 1 — `mountSubscription`

An error text or `flagC5` clear returns at once (true for the latter); a legacy item loses a stale `<cache path>.outdated`; an id that slot 3 says not to mount returns **true** without mounting. A non-legacy item takes its file from slot 16 (`flag = true`); an empty path sets the error `Missing file`, logs `Addon '%s' (%llu) doesn't have a file, nothing to mount...` and calls the script host (game interface slot 7, then its slot 8 with `2, "missing_addon_file", title`). Then: parse (`Failed to parse addon file`, `Couldn't mount addon file '%s' from '%s' (%llu)`), open (`Failed to open addon file`, `Failed to open addon file '%s', not mounting!`), serve, count the `.mdl` files into +0x94 of the node. A subscription without a title (or with id 0) takes the title of the GMA.

Slot 1 (4E9B0) is `UpdateModPath`, then for every subscription without an error: usable (4BBB0 true) and slot 3 true counts as mounted; unusable with `flagC7` and a cache path that starts with `cache/` logs `Removing bad addon <path>` and removes the file. `isUsable` is gone.

### Tests

`fstest_addon_index.inc` (included from `fstest_subsystems.inc`):

- the stock table read from the stock module's memory (d91b0, stride 0x20) equals ours: 67 patterns, same order;
- the stock function called by address (5B190) on about 1,100 names (every pattern filled several ways, near misses, control characters, high bytes, depth rules) at ten creation times: same text for every pair;
- packs mounted on our object through slot 2 and judged by the stock function: 22 crafted packs (bad extension, capitals, backslashes, forbidden characters, duplicates, gamemode depth, creation-time rules), seven refusals with their exact lines (empty, too small, bad magic, cut short, 2,000,000,001 bytes, 3 GB, a bad name behind a good one), a missing file, two packs that share a file, and the `.gma` files of the game's `cache/workshop` folder (read only, up to 60);
- slot 25 and slot 1 on both objects with the same details (an addon, tags in capitals, tags alone, server content, dupe, save, demo, repeated ids, substrings of tags, line breaks, empty title, banned, another game, another file type) and three subscriptions: the lists (all strings and numbers of every node, in both lists) and the logged lines are equal. The stock object asks Steam, so its three Steam imports (`SteamInternal_ContextInit`, `SteamInternal_FindOrCreateUserInterface`, `SteamAPI_GetHSteamUser`) are replaced for the duration by an interface that knows nothing.

The shared `testAddonMountAndStdio` in `fstest.cpp` mounted the test `.vpk` through slot 2; the stock Mount refuses anything that is not a GMA, so it now mounts a whitelisted GMA and checks that the `.vpk` is refused.

### Gaps

- The stock Mount (4CC30) cannot run in the test process (it waits for the Steam client), so its messages and the file index are held to the decoded code; the whitelist function itself and the parser's whitelist verdicts are compared against the stock function.
- The legacy-file branch of slot 25 (cache file present, packing time compared) and the install-time rule need a Steam state other than "nothing known"; they are implemented from the decoded code and not compared.
- The stock file index also holds names the pack index cannot (empty, over 259 characters); ours does not serve them.
- `build-fs.cmd` has to list `whitelist.cpp`, `addon_mount.cpp` and `addon_details.cpp` in `FS_SOURCES`.

## Milestone 6: Addon Steam slots

Files: `steam_ugc.{h,cpp}` (ISteamUGC v021, ISteamUser, ISteamUtils through `SteamInternal_ContextInit` and the flat callback exports, as the stock DLL reaches them), `addon_workshop.{h,cpp}` (queue, small tasks, slots), `addon_subscriptions.cpp` (GetSubscriptions, SubscribedFiles), `addon_download.cpp` (DownloadFile, legacy extraction), `addon_tasks.h`, `addon_records.h`. Test: `fstest_addon_steam.inc`.

**Slots (stock RVA).** 8 (4EEF0) starts the session: a dedicated server only scans (slot 24; the stock collection fetch 57850 is not recovered), a client registers callbacks 1321/1322 (handlers 4E630/4E6F0), queues AddFloatingAddons, GetSubscriptions, MountAvailable, and DownloadAddons(0) unless the user is offline (4B930), then runs slot 9. 9 (4F210) runs the front task (start once, update, isDone, delete, next in the same call); with an empty queue it hands the details list (+0x58) to slot 25, clears it, queues DownloadAddons(1) and calls notifier slot 9. 13 (494B0) answers from the pack the search paths resolve a file to (the stock index belongs to slot 25's domain). 15 queues ClearUnusedGMAs. 16 (4A660) finds "<folder>/<file>" in the install folder (gma, dupe, gms, dem). 19 (4B6A0) returns the details error text. 22 (485E0) attaches a task and queues it; the count is kept in the field at +0xb0 that slot 20 reads (std::deque replaces the stock map-of-blocks deque). 27 (48870) turns a Steam item state into a subscription or an entry of the non-addon list (save/dupe/demo by extension).

**Tasks** (vtable: dtor, start, update, isDone, attach): AddFloatingAddons B6C78, GetSubscriptions B67F8, MountAvailable B6858, DownloadAddons B68C0, ClearUnusedGMAs B66F8, NotifyStart B68F0, NotifyEnd B6920, UpdateTotals B83D0, DownloadFile B7FA8, OnSubscribed B6970. DownloadFile does not advance without a notifier (5C450 returns at once). The legacy container (`<hash>_legacy.bin`: LZMA-alone stream plus a footer of size and 0xBEEFCACE) is read and unpacked on worker threads to `cache/workshop/<id>.gma`, and the item's time stamp is written at offset 13. The extraction of the real container of workshop item 1092550507 is byte-identical in both DLLs (25419942 bytes).

**Evidence.** `compareAddonSteam` replaces the exports of steam_api64.dll with jumps to recording fakes (so the stock DLL and ours reach the same fake UGC, user and utils objects), hands both DLLs a fake game interface and notifier, and compares the calls in order, with arguments, and the resulting subscription and non-addon lists: slots 8+9 with and without a logged-in user and without subscriptions, 27, 19, 16, 15, and a legacy download. Slots 19, 16, 15 and 27 are identical; the lists, the Steam calls, the notifier calls, the callback registrations and the failure hook text ("addon_download_failed", "<name>;Failed to extract file") are identical.

**Remaining differences, all outside this code** (seen by the same test): `addon_mount.cpp` calls the script host as (2, "missing_addon_file", name) where the stock call is ("missing_addon_file", 2, name) after two Game[7] calls, and it does not make the Game[1] calls the stock slot 1 makes; the first MountAvailable of the legacy scenario prints "#ugc.mounting" in ours only (the mount-pending flag differs after the earlier scenarios). RemoveFile on the MOD path ID reaches a different folder in the stock file system when several MOD paths are set (the game has one); the slot 15 check therefore only looks at a file both keep.

**Gaps.** The stock collection fetch for servers (57850), the DownloadFile timing (tick counter replaced by steady_clock), the unidentified game interface slot 19 that the stock progress poll calls (repeated, not named), the real Steam client (nothing here ran against it). `SubscribedAddon`/`SubscriptionRecord` exist in both addon.cpp and `addon_records.h` and should be reduced to the header. `build-fs.cmd` lists the new sources.
