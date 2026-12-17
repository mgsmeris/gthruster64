# Our filesystem_stdio.dll: milestones 1 and 2

`native\fs\` builds `obj\fs\filesystem_stdio.dll`, written from scratch against the contract documented in
`gmod-filesystem.md`. It serves `VFileSystem022` and `VBaseFileSystem011` from one two-vtable object like the stock DLL (144 and 17 slots).
Build and test with `native\build-fs.cmd`; it builds the DLL and `obj\fstest.exe` and runs the test.
The DLL exports no `G64TestedBuilds`, so the redirect loader (`native\redirect.h`) refuses to load it in the game until it is complete.

Milestone 2 adds GMA addon packs, BSP map packs (zip in lump 40, stored and LZMA entries), and a handful of small slots (see "Milestone 2" below).

What works: search paths and path IDs, loose files and VPKs (v1 and v2, chunk files), open/read/write/seek/tell/size/EOF/ReadLine,
FileExists, IsDirectory, FindFirst/FindNext/FindClose, RelativePathToFullPath, FullPathToRelativePath, ReadFile, WriteFile, ReadToBuffer,
and the async reads (AsyncReadMultiple, AsyncFinish, AsyncFinishAll, AsyncGetResult, AsyncAbort, AsyncStatus, AsyncAddRef, AsyncRelease,
Alloc/FreeOptimalReadBuffer).

## Slots not implemented yet

An unimplemented slot reports `filesystem: slot N (Name) of VFileSystem022 is not implemented in this build` once (debug output, tier0
`Warning`, or stderr) and returns the documented failure value: `FSASYNC_ERR_FAILURE` (-5) for slots 38, 39, 42, 47, 48, 53, 79, 80
(they return an `FSAsyncStatus_t`) and 0 (false, null, no-op) for all others.
`CreateInterface` with any other name (for example `QueuedLoaderVersion004`) returns null with code 1 and reports each such name once.
A null file name, path or wildcard fails the call (false, null, 0, or an invalid find handle) instead of faulting.
`OpenEx` with a non-null `ppszResolvedFilename` reports once and fails, because the caller would free the name with an allocator we do not share.

| Interface | Slots |
|---|---|
| VFileSystem022, SDK part | 6 MountSteamContent, 13 GetSearchPath, 14 AddPackFile, 15 RemoveFile, 16 RenameFile, 17 CreateDirHierarchy, 19 FileTimeToString, 20 SetBufferSize, 21 IsOk, 24 FPrintf, 25 LoadModule, 26 UnloadModule, 35 FindOrAddFileName, 36 String |
| async | 38 AsyncAppend, 39 AsyncAppendFile, 42 AsyncFlush, 43 AsyncSuspend, 44 AsyncResume, 45 AsyncAddFetcher, 46 AsyncRemoveFetcher, 47 AsyncBeginRead, 48 AsyncEndRead, 53 AsyncSetPriority, 79 AsyncWrite, 80 AsyncWriteFile |
| resources, tracing | 56 WaitForResources, 57 GetWaitForResourcesProgress, 58 CancelWaitForResources, 59 HintResourceNeed, 61 GetLocalCopy, 62 PrintOpenedFiles, 63 PrintSearchPaths, 64 SetWarningFunc, 65 SetWarningLevel, 66 AddLoggingFunc, 67 RemoveLoggingFunc, 68 GetFilesystemStatistics |
| key values, preload, misc | 71 ReadFileEx, 72 FindFileName, 73 SetupPreloadData, 74 DiscardPreloadData, 75 LoadCompiledKeyValues, 76 and 77 LoadKeyValues, 78 ExtractRootKeyName, 82 GetFileTypeForFullPath, 84 GetOptimalIOConstraints, 87 BeginMapAccess, 88 EndMapAccess, 90 GetPathIndex, 91 GetPathTime, 92 GetDVDMode |
| whitelist, CRC, file cache | 93 EnableWhitelistFileTracking, 94 RegisterFileWhitelist, 95 MarkAllCRCsUnverified, 96 CacheFileCRCs, 97 CheckCachedFileHash, 98 GetUnverifiedFileHashes, 99 GetWhitelistSpewFlags, 100 SetWhitelistSpewFlags, 101 InstallDirtyDiskReportFunc, 102 CreateFileCache, 103 AddFilesToFileCache, 104 IsFileCacheFileLoaded, 105 IsFileCacheLoaded, 106 DestroyFileCache, 107 RegisterMemoryFile, 108 UnregisterMemoryFile, 109 CacheAllVPKFileHashes, 110 CheckVPKFileHash, 111 NotifyFileUnloaded |
| GMod | 112 RemoveSearchPathsByStoreId (the source of the store id is unknown), 113, 122 BuildSearchPaths, 124 FixUpPath |
| GMod stdio | 125 FS_fopen, 126 FS_setbufsize, 127 FS_fclose, 128 FS_fseek, 129 FS_ftell, 130 FS_feof, 131 FS_fread, 132 FS_fwrite, 133 FS_setmode, 134 FS_vfprintf, 135 FS_ferror, 136 FS_fflush, 137 FS_fgets, 138 FS_stat, 139 FS_chmod, 140 FS_FindFirstFile, 141 FS_FindNextFile, 142 FS_FindClose, 143 FS_SectorSize |
| VBaseFileSystem011 | 9 Precache, 11 IsFileWritable, 12 SetFileWritable, 13 GetFileTime, 16 UnzipFile |

Implemented, with the notes that apply:

| Slot | Note |
|---|---|
| main 0-5 (Connect, Disconnect, QueryInterface, Init, Shutdown, IsSteam) | `Connect` ignores its factory, `Init` returns INIT_OK, `Shutdown` finishes all async reads, `IsSteam` is false |
| main 7 AddSearchPath, 8 RemoveSearchPath, 9 RemoveAllSearchPaths, 10 RemoveSearchPaths, 11 MarkPathIDByRequestOnly | a path ending in `.vpk` is mounted as a pack |
| main 12 RelativePathToFullPath, 32 GetLocalPath, 33 and 89 FullPathToRelativePath(Ex) | formats as in the stock DLL, see "Stock behaviour we copy" |
| main 18 IsDirectory, 22 EndOfFile, 23 ReadLine, 27-31 FindFirst, FindNext, FindIsDirectory, FindClose, FindFirstEx | |
| main 37 AsyncReadMultiple, 40 AsyncFinishAll, 41 AsyncFinishAllWrites, 49-52, 54, 55, 81, 85, 86 | `AsyncFinishAllWrites` returns at once: no write is ever queued |
| main 69 OpenEx, 70 ReadEx, 83 ReadToBuffer | `OpenEx` without a resolved-name pointer only |
| base 0-8, 10 | Read, Write, Open, Close, Seek, Tell, Size(name), Size(handle), Flush, FileExists. `Flush` does nothing: every write already went to the system, which is all a stdio `fflush` does (`FlushFileBuffers` would wait for the disk) |
| base 14 ReadFile, 15 WriteFile | CUtlBuffer, see `gmod-filesystem.md` section 6 |

## Design

### Threads

* Game threads call the slots and never wait for anyone else: a lookup reads an immutable snapshot of the search paths, a read goes straight to the
  file, a write goes to the file. The only locks are a mutex held for the length of a pointer copy (the search path snapshot) and a mutex
  around the find-handle table.
* Async reads run on 4 worker threads (`kWorkerCount` in `async.cpp`) that block on a process-wide I/O completion port. The workers are
  detached and live for the process, and starting them pins the DLL so an engine `FreeLibrary` cannot unmap code they run; the job
  queue is a priority heap (higher priority first, then submission order).
* The workers are not jobs of the core's scheduler (`core\g64core.h`): they spend their life blocked in `GetQueuedCompletionStatus`,
  and a scheduler worker blocked on I/O is a compute thread lost to the frame. Reports go through `report.cpp` (tier0 `Warning`), not the
  core's log, because this DLL is loaded by the engine before and without the core.
* One file object belongs to one thread at a time, like a stdio stream; the engine already guarantees that.

### Asynchronous reads: overlapped I/O with a completion port

Chosen over IoRing because IoRing needs Windows 11 build 22000 and the game still runs on Windows 10; overlapped I/O is the same primitive
the stock DLL uses, it needs no kernel feature test, and a completion port gives us one place to count in-flight reads.
Every file is opened once with `FILE_FLAG_OVERLAPPED` and associated with the port. A blocking positional read (a normal `Read`) uses an
event with the low bit of `hEvent` set, which keeps its completion off the port.
A job is an `OVERLAPPED` subclass, reference counted: one count per control handle (`AsyncAddRef`/`AsyncRelease`), one held by the queue,
and one held by whoever runs the job until it finishes. Exactly one thread claims a job (an atomic flag): a worker, a caller of
`AsyncFinish(wait)` on a job no worker has started (it runs the job on its own thread rather than wait its turn, as the SDK's thread pool
does), or `AsyncAbort`, which finishes a job that has not started as aborted at once (its callback runs on the aborting thread). A job
already reading is cancelled with `CancelIoEx`; one that completes first ends `FSASYNC_OK` with valid data.
Status is an atomic with `wait`/`notify_all`, so `AsyncFinish(wait)` sleeps on the status itself.
A read that returns no bytes where the size promised some (a cut chunk file) ends `FSASYNC_ERR_READING`; a request of 2 GiB or more fails.
Request flags keep the stock meaning: `FSASYNC_FLAGS_ALLOCNOFREE` (1) the caller frees the buffer (with `FreeOptimalReadBuffer`),
`FSASYNC_FLAGS_SYNC` (4) the work is done inline before the call returns, `FSASYNC_FLAGS_NULLTERMINATE` (8) adds a zero byte, so the
datacache's flag values 1 and 5 behave as before. `FSASYNC_FLAGS_FREEDATAPTR` with a caller buffer is refused loudly. The request's callback
runs on the thread that completed the read, before the final status is stored.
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
