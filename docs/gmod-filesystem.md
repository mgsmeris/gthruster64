# GMod x64 filesystem_stdio.dll: reference for a drop-in replacement

Binary: `GarrysMod\bin\win64\filesystem_stdio.dll`, 965,456 bytes, sha256 `18d53be8edaab3f11c2d7de4e5ea9bfd000d6693b3505d4711c6fd397d741efb`,
PE32+ x64, image base 0x180000000. All addresses below are RVAs (hex, no prefix) unless written as full VAs.
Build path string (0xCAD88): `...\garrysmod.main\prerelease\src\filesystem\obj\filesystem_stdio\win64\Release\filesystem_stdio.pdb`.

Method: REA/Ghidra for the PE, plus a Python PE reader with a disassembler (vtables, RTTI, call patterns).
Reference: `sdk2013/mp/src/public/filesystem.h`, `appframework/IAppSystem.h`, `filesystem/IQueuedLoader.h`, `tier1/interface.h`.
The SDK slot numbers are the MSVC x64 layout of those headers with `TRACK_BLOCKING_IO` undefined (it is not defined anywhere in
the SDK tree): IAppSystem 0-4, IFileSystem's own virtuals from 5. Overloaded virtuals are laid out by MSVC in reverse
declaration order inside the first overload's position, so the order of the two `LoadKeyValues` and of the two `Size` differs
from the header text but matches MSVC.

Labels: **observed** = read directly from bytes/code/strings, with an RVA. **inferred** = concluded from surrounding evidence.
Nothing here was run in the game; no timing was measured.

Earlier notes in `docs/scouting-notes.md` (section filesystem-lookup) overlap. Two corrections to them:
the main vtable has 144 slots (0-143), not 145 (the 145th qword is the COL pointer of the next vtable), and main slot 104 is not
UnregisterMemoryFile (see section 2.3).

---

## 1. Exports and served interfaces

### 1.1 Exports (observed, export directory at D5640, DLL name `filesystem_stdio.dll`)

| Ordinal | Name | RVA | Kind |
|---|---|---|---|
| 1 | `CreateInterface` | 663B0 | code |
| 2 | `cvar` | E4D50 | data (8 bytes in .data, zero at rest; a pointer variable, see 1.4) |

No other exports. No forwarders.

### 1.2 CreateInterface (observed, 663B0)

Standard Source `InterfaceReg` list walk: head pointer at E4D70 (`s_pInterfaceRegs`), node = `{ fn (+0), name (+8), next (+0x10) }`.
Name compare is `FUN 96780`, a case-insensitive string compare (it folds A-Z by adding 0x20). On a match it sets `*pReturnCode = 0`
and tail-jumps to the node's `fn`; on no match it sets `*pReturnCode = 1` (IFACE_FAILED) and returns 0.
The registration helper is at 66050 (`InterfaceReg::InterfaceReg(fn, name)`: writes fn, name, old head, new head).

### 1.3 Served interfaces (observed: three static `InterfaceReg` initialisers in the CRT init table, 18D0 / 18F0 / 1AA0)

Exactly three names are registered. No `VFileSystem017`/`VFileSystem021`/`VAdvancedFileSystem` or any other version string exists in the image.

| Name (string RVA) | Factory fn | Returns | Vtable RVA | Slots | Class (RTTI) |
|---|---|---|---|---|---|
| `VFileSystem022` (B36C0) | 29DF0 (`lea rax,[DF980]; ret`) | `&g_FileSystem_Stdio` = DF980 | **B37E8** | **144** (IFileSystem part: 112, see 2.1) | `CFileSystem_Stdio` (base `CBaseFileSystem`, `IFileSystem`, `IAppSystem`, `IBaseFileSystem`) |
| `VBaseFileSystem011` (B1650) | 29DE0 (`lea rax,[DF988]; ret`) | `&g_FileSystem_Stdio + 8` = DF988 | **B3C70** | **17** | same object, secondary base `IBaseFileSystem` (COL offset 8) |
| `QueuedLoaderVersion004` (B3FF0) | 3BC60 (`lea rax,[E0540]; ret`) | global `CQueuedLoader` at E0540 | **B4170** | **24** | `CQueuedLoader` (`IQueuedLoader` + `IAppSystem`) |

Object DF980 is constructed at runtime (all zero in the file). The constructor at 1A10 calls the `CBaseFileSystem` ctor at F880,
then writes vptr B37E8 to DF980 and B3C70 to DF988 (observed: stores at 1A30 and 1A45). The `CBaseFileSystem` vtables
(B0FA8, 144 slots; B1430, 17 slots) are the same shape and are the base-class copies.
The IFileSystem vtable and the IBaseFileSystem vtable come from the same object, so `VBaseFileSystem011` is the MSVC secondary base: a pointer 8 bytes into the object.
A replacement must return `this+8` for it (or give the object the same two-vptr layout), and the primary
object must be what `VFileSystem022` returns.

`IAppSystem::QueryInterface` (main slot 2, 29D10) does `memcmp(name, "VFileSystem022", 15)`: equal returns `this`, otherwise it tail-calls
20960 (not decoded; probably the CBaseAppSystem fallback). Observed for the compare, inferred for what 20960 does.

### 1.4 The `cvar` export (inferred)

`cvar` at E4D50 is an 8-byte data export with no static initialiser. It is the `ICvar*` that `CTier1AppSystem` code (`g_pCVar`) reads. engine.dll or the app
framework most likely writes it, or the DLL's own `Connect` fills it, but no store was traced. RTTI shows `ConVar`, `ConCommand`, `CEmptyConVar`, `IConCommandBaseAccessor`
inside this DLL, so convars are registered from here (list in 3.9).

---

## 2. Vtable layouts

### 2.1 VFileSystem022 main vtable B37E8 (144 slots)

Result (observed counts, inferred names where marked):
- Slots **0-111 follow the SDK 2013 order exactly** (IAppSystem 0-4, then IFileSystem 5-111). That is 112 slots, one fewer than the SDK's 113.
- **SDK `GetCaseCorrectFullPath_Ptr` (last SDK slot, 112) is absent.** Main slot 112 (22740) takes `(this, int)`, calls AsyncFinishAll(0x80000000) and
  removes the search-path nodes whose store id matches (compares `[node+4]` with `arg>>1`). That is a GMod/CBaseFileSystem virtual, not the SDK method.
- Slots **112-143 (32 slots) are not in IFileSystem**: `CBaseFileSystem` virtuals (accessors for GMod subsystems, FixUpPath, the `FS_*` stdio layer). RTTI `CBaseFileSystem` has the same 144-slot shape.
- Slots 76/77 (`LoadKeyValues` pair) are reversed relative to the header text, as MSVC does. Not a GMod change.

Slot evidence. "pos" = confirmed only by position between observed anchors; name from SDK order.

| Slot | SDK name | RVA | Evidence |
|---|---|---|---|
| 0 | Connect | 13D00 | checks init flag byte +0x10, calls 647A0. pos |
| 1 | Disconnect | 142B0 | flag test, tail call 64830. pos |
| 2 | QueryInterface | 29D10 | string `VFileSystem022` (observed) |
| 3 | Init | 1B020 | strings `fs_debug`, `-fs_log`, `BSP`, `GAME`, `CommandLine_Tier0` |
| 4 | Shutdown | 23810 | `-fs_logbins` and the batch-file text (`copy "%%binsrc%%\bin\*.dll"`, `-fs_target`) |
| 5 | IsSteam | 149E0 | returns 0 |
| 6 | MountSteamContent | 28B50 | returns 0 (stub; shared with slot 59) |
| 7 | AddSearchPath | 12480 -> 124A0 | `.bsp` -> 117C0 (map pack), `.vpk` -> 128C0 (VPK); strings `.bsp`, `.vpk`; else loose folder node |
| 8 | RemoveSearchPath | 22440 | string `.bsp`, search-path write lock |
| 9 | RemoveAllSearchPaths | 221D0 | takes the list mutex |
| 10 | RemoveSearchPaths | 22640 | calls vtbl+0x140 (slot 40 AsyncFinishAll) with INT_MIN, then walks nodes (head index word +0x90) |
| 11 | MarkPathIDByRequestOnly | 1E0F0 | spin write lock, sets a flag by path-ID symbol |
| 12 | RelativePathToFullPath | 21B80 | `%s%s`, search-path iterator (FD10, 19E30) |
| 13 | GetSearchPath | 1A2C0 | pos (large frame 0x1E0) |
| 14 | AddPackFile | 12410 -> 12460 | string `Should never see this: AddPackFileFromPath` |
| 15 / 16 / 17 | RemoveFile / RenameFile / CreateDirHierarchy | 22250 / 227F0 / 13FB0 | `FS: Specified two path IDs`, `Unable to rename %s to %s!` (16) |
| 18 | IsDirectory | 1C750 | pos (frame 0x578) |
| 19 | FileTimeToString | 14D10 | calls 87F4C (ctime-style), strips trailing LF |
| 20-22 | SetBufferSize / IsOk / EndOfFile | 231B0 / 1CF00 / 146B0 | `Tried to SetBufferSize/IsOk/EndOfFile NULL file handle` |
| 23 | ReadLine | 214A0 | pos |
| 24 | FPrintf | 148E0 | VProf scope `CBaseFileSystem::FPrintf` |
| 25 / 26 | LoadModule / UnloadModule | 1D9D0 / 24620 | `EXECUTABLE_PATH`; 26 tail-calls 66370 |
| 27 | FindFirst | 15510 | calls vtbl+0xF8 = slot 31 with pathID 0 |
| 28 / 29 / 30 | FindNext / FindIsDirectory / FindClose | 16910 / 16900 / 14ED0 | 29 is `([h]>>4)&1`; pos for 28, 30 |
| 31 | FindFirstEx | 15520 | target of slot 27 |
| 32 / 33 | GetLocalPath / FullPathToRelativePath | 19E00 / 176B0 | 32 calls vtbl+0x60 = slot 12; 33 calls vtbl+0x2C8 = slot 89 |
| 34 | GetCurrentDirectory | 199E0 | imports `GetCurrentDirectoryA` |
| 35 / 36 | FindOrAddFileName / String | 172D0 / 23D10 | both add 0x438 (file-name table at fs+0x438) and jump |
| 37 | AsyncReadMultiple | 25B00 | calls vtbl+0x288 = slot 81 AsyncReadMultipleCreditAlloc |
| 38 | AsyncAppend | 13410 | calls vtbl+0x278 = slot 79 AsyncWrite (append=true) |
| 39-42 | AsyncAppendFile / AsyncFinishAll / AsyncFinishAllWrites / AsyncFlush | 25750 / 25980 / 259F0 / 25A50 | 40 takes a CThreadMutex; 40 is the slot called with INT_MIN by 10 and 112 |
| 43 / 44 | AsyncSuspend / AsyncResume | 26150 / 260C0 | forward to the object at fs+0x150, vtbl+0x48 / +0x50 |
| 45-55 | AsyncAddFetcher ... AsyncRelease | 25710 25FF0 258A0 25920 25940 25AB0 25660 26140 260E0 25740 25FE0 | 50 zeroes the two out-params and returns -5 on null; 52 reads `[h+0x18]`, default -5; 54/55 are `jmp [obj]` / `jmp [obj+8]` (AddRef/Release) |
| 56-62 | WaitForResources ... PrintOpenedFiles | 149D0 29C40 7560 28B50 1EED0 7560 7560 | stubs (return 1 / out-params 0,true / ret / 0 / ...) |
| 63 | PrintSearchPaths | 20590 | strings `---------------`, `Paths:` |
| 64-68 | SetWarningFunc ... GetFilesystemStatistics | 23630 23640 117A0 223D0 19DF0 | pos |
| 69 | OpenEx | 1EF10 | `CBaseFileSystem::Open`, `Open( %s )`; parses `//pathid/` (1FD00); calls OpenForRead 1F300 / OpenForWrite 1FA60 |
| 70 | ReadEx | 20B40 | `CBaseFileSystem::Read`, `Tried to Read into NULL memory!` |
| 71 | ReadFileEx | 20D00 | string `rb` |
| 72 | FindFileName | 15500 | fs+0x438 table, jump 67580 |
| 73 / 74 | SetupPreloadData / DiscardPreloadData | 23660 / 14200 | `-fs_nopreloaddata` |
| 75 | LoadCompiledKeyValues | 1D7B0 | calls slot 35 on the archive name, stores the handle in a per-type table at fs+0x460+type*16+8 |
| 76 | LoadKeyValues (bool, `KeyValues&`) | 1D8A0 | MSVC puts it first. Called from 77 (call at 1D87E) |
| 77 | LoadKeyValues (returns `KeyValues*`) | 1D7F0 | allocates 0x40 bytes (KeyValues) |
| 78 | ExtractRootKeyName | 147A0 | 5 args (one on stack) |
| 79 / 80 | AsyncWrite / AsyncWriteFile | 26170 / 26280 | pos |
| 81 | AsyncReadMultipleCreditAlloc | 25B30 | target of 37 |
| 82 | GetFileTypeForFullPath | 19CF0 | imports `SHGetFileInfoW`, `MultiByteToWideChar` |
| 83-86 | ReadToBuffer / GetOptimalIOConstraints / AllocOptimalReadBuffer / FreeOptimalReadBuffer | 21630 29BA0 28830 29B60 | 85 calls 23CA0 and the CRT allocator 88330; 86 frees (88300) |
| 87 / 88 | BeginMapAccess / EndMapAccess | 13450 / 14550 | pos |
| 89 | FullPathToRelativePathEx | 176D0 | target of 33 |
| 90 / 91 | GetPathIndex / GetPathTime | 19FE0 / 1A040 | 91: `CBaseFileSystem::GetPathTime`, `filetime` |
| 92 | GetDVDMode | 19A30 | `mov eax,[rip+..]; ret` |
| 93 | EnableWhitelistFileTracking | 14540 | only writes 0 to fs+0x450 (the flag that FS_fclose/FS_fseek test before using the tracker at fs+0x180). Differs from the SDK in behaviour, not in position |
| 94 | RegisterFileWhitelist | 218B0 | zeroes `*ppFilesToReload` (r8) |
| 95 / 97 / 98 | MarkAllCRCsUnverified / CheckCachedFileHash / GetUnverifiedFileHashes | 1E0E0 / 13AA0 / 1A8B0 | each does `rcx += 0x180` and jumps to 2E440 / 2AF00 / 2BC30: methods of `CFileTracker2` at fs+0x180 |
| 96 | CacheFileCRCs | 7560 | `ret` (no-op) |
| 99 / 100 | GetWhitelistSpewFlags / SetWhitelistSpewFlags | 1A8C0 / 23650 | field +0x20 |
| 101 | InstallDirtyDiskReportFunc | 1C740 | stores fn at +0x458 |
| 102-106 | CreateFileCache / AddFilesToFileCache / IsFileCacheFileLoaded / IsFileCacheLoaded / DestroyFileCache | 14190 11780 1CB30 1CC20 141E0 | 102 allocs 0x40; 105 is `[h+8]==0`; 104 is `(this, x, name)->bool` hash lookup in the memory-file table |
| 107 | RegisterMemoryFile | 21A30 | CThreadFastMutex at fs+0x3A0, FNV-1a of the name, insert in table fs+0x3B0 (call F470) |
| 108 | UnregisterMemoryFile | 24630 | same lock, `refcount at [p+0x18]` decrement, remove (F570), release via vtbl |
| 109 / 110 | CacheAllVPKFileHashes / CheckVPKFileHash | 13700 / 13AB0 | 110 prints `File %s offset %x hash %s does not match ( should be %s )` |
| 111 | NotifyFileUnloaded | 1EEC0 | `rcx += 0x180; jmp 2F0E0` (CFileTracker2) |

Summary: of 112 slots, about 60 carry a string, import, or call-graph anchor; the rest are pinned by position between anchors.
No anchor contradicts the SDK order below slot 112.

### 2.2 Slots 112-143: CBaseFileSystem virtuals after the interface (not part of IFileSystem)

| Slot | RVA | What | Basis |
|---|---|---|---|
| 112 | 22740 | `(int id)`: AsyncFinishAll(INT_MIN), remove search-path nodes by store id (`[node+4] == id>>1`) | observed; name unknown, GMod-only |
| 113 | 23550 | `mov [DF5E8], rdx; ret`: setter of a global | observed; purpose unknown |
| **114** | 12C80 | returns `this+0x4D0` = **Addon::FileSystem** (`IAddonSystem`), GMod-only | observed; used at 14C09/14C5F inside the DLL |
| **115** | 199C0 | returns `this+0x5D8` = **Gamemode::System** (`IGamemodeSystem`) | observed (ctor at FAA3 builds it) |
| **116** | 199D0 | returns `this+0x650` = **GameDepot::System** (`IGameDepotSystem`) | observed |
| **117** | 1D700 | returns `this+0x670` = **LegacyAddons::System** (`ILegacyAddons`) | observed |
| **118** | 1D640 | returns `this+0x688` = **CLanguage** (`IGModLanguage`) | observed (vptr store at FAC7) |
| 119 / 120 | 142C0 / 1D650 | `inc [this+0x700]` / read `[this+0x700]` | observed; looks like a generation counter, purpose unknown |
| 121 | 12C70 | `jmp 128C0`: add a VPK file (the `.vpk` branch of AddSearchPath) | observed. Engine calls it directly (3.4) |
| 122 | 17C60 | 7,516-byte routine that builds the whole GMod search-path set; see 3.4 | observed |
| 123 | 7560 | no-op | observed |
| 124 | 174F0 | FixUpPath (`BASE_PATH`, ctor of the iterator and all opens call it) | observed (string); name per scouting notes |
| 125 | 28C50 | FS_fopen `(this, path, mode, flags, int64* size)`: rejects UNC, `~` -> GetLongPathNameA, "rb" + `filesystem_native` -> native CreateFileA reader 28E30, else CRT fopen | observed |
| 126-137 | 29970 28A70 297C0 29850 28B00 29180 29880 299B0 29AF0 28B30 28B60 28B80 | FS_setbufsize, fclose, fseek, ftell, feof, fread, fwrite, setmode, vfprintf, ferror, fflush, fgets | order inferred from the stdio shape. The "FILE*" is a `CStdFilesystemFile*`: each forwards to the file object's own vtable (14 slots, `CStdioFile` B3D78, `CWin32ReadOnlyFile` B3DF0). fclose/fseek also call the tracker (`fs+0x180`) when `[fs+0x450] != 0`. fread/fwrite import `ThreadInMainThread` |
| 138 | 29A20 | FS_stat: FixUpPath + `GetFileAttributesExA` (call at 29A68) | observed |
| 139 | 28A20 | FS_chmod: FixUpPath, then CRT 87FE0 | inferred |
| 140 / 141 / 142 | 28990 / 289D0 / 28970 | FS_FindFirstFile / FindNextFile / FindClose: `FindFirstFileA`, `FindNextFileA`, `FindClose` | observed (imports) |
| 143 | 28A00 | forwards to file object vtbl+0x68 (sector size) | inferred |

IFileSystem needs slots 0-111. A replacement must still expose 112-143 at the same offsets, because engine.dll, client.dll and others index past 111
(114-118 and 121-122 are called from other modules, see 3.4). Their `this` is the same object; the offsets inside it (+0x4D0, +0x5D8, +0x650, +0x670, +0x688, +0x700, +0x450, +0x180) are private.

### 2.3 Differences from earlier notes
`docs/scouting-notes.md` calls main slot 104 UnregisterMemoryFile. Observed shape of 1CB30: `(this, unused, const char* name) -> bool`, hash lookup only, no
removal, which is `IsFileCacheFileLoaded(cacheId, name)` by position and signature. The real Unregister is slot 108 (24630, decrements the backing's refcount at `+0x18`).

### 2.4 VBaseFileSystem011 vtable B3C70 (17 slots), all match the SDK `IBaseFileSystem`

Order matches the SDK with the MSVC overload reversal on `Size`.

| Slot | SDK name | RVA | Evidence |
|---|---|---|---|
| 0 | Read | 209A0 | 31-byte thunk, calls vtbl+0x230 = main slot 70 ReadEx |
| 1 | Write | 24BA0 | `CBaseFileSystem::Write` |
| 2 | Open | 1EEE0 | thunk, calls vtbl+0x228 = main slot 69 OpenEx with flags 0 |
| 3 | Close | 13C40 | `CBaseFileSystem::Close` |
| 4 | Seek | 22F50 | `CBaseFileSystem::Seek` |
| 5 | Tell | 23D20 | `CBaseFileSystem::Tell` |
| 6 | Size(name, pathID) | 23BB0 | Open + Size + Close (MSVC puts this overload first) |
| 7 | Size(FileHandle) | 23B10 | `CBaseFileSystem::Size` |
| 8 | Flush | 17600 | `CBaseFileSystem::Flush` |
| 9 | Precache | 1FDE0 | string `rb`, two-path-ID message |
| 10 | FileExists | 14B80 | `CBaseFileSystem::FileExists`, `rb`; falls back to the Addon layer by name |
| 11 / 12 | IsFileWritable / SetFileWritable | 1CC30 / 23210 | two-path-ID message, `%s%s` |
| 13 | GetFileTime | 19A40 | 24-byte thunk to the per-path walk |
| 14 | ReadFile | 20C10 | strings `rb`, `rt` |
| 15 | WriteFile | 24DD0 | strings `wb`, `wt` |
| 16 | UnzipFile | 24750 | `Bad or missing zip file, failed to open ` |

This vtable has no `IAppSystem` part and no GMod-only slots.

### 2.5 QueuedLoaderVersion004 vtable B4170 (24 slots)

SDK `IQueuedLoader` is IAppSystem (5) + 19 virtuals (both `ClaimAnonymousJob` overloads included) = 24. The count matches. Slot RVAs:
0:37D20 1:37D70 2:28B50 3:38BB0 4:3AEA0 5:393E0 6:393F0 7:149E0 8:37E30 9:36B30 10:36E30 11:37DA0 12:39C00 13:37B20 14:377A0 15:37660 16:39440 17:39450 18:39420 19:39400 20:39410 21:385A0 22:39AB0 23:36AF0.
Observed anchors: slots 9, 14, 15 carry `QueuedLoader: Late Queued Job:` / `Anonymous Job '%...` strings. Slot 2 (28B50) and slot 7 (149E0) are the shared stubs
`return 0` and `return false`. Everything else is position only. Treat this interface as unchanged from the SDK.

---

## 3. GMod-specific behaviour

### 3.1 Classes present (RTTI, observed)

`CFileSystem_Stdio`, `CBaseFileSystem`, `CBaseFileSystem::CSearchPath`, `CPackFile`/`CZipPackFile`/`CPackFileHandle`, `CPackedStore`, `CPackedStoreRefCount` (VPK),
`CFileHandle`, `CMemoryFileHandle`, `CMemoryFileBacking`, `CStdioFile`, `CWin32ReadOnlyFile`, `CFileAsync{Read,Write,WriteFile,AppendFile,FileSize}Job`,
`CFileTracker2`, `CQueuedLoader`, `CZip`, and the GMod set: `Addon::FileSystem` (`IAddonSystem`), `LegacyAddons::System` (`ILegacyAddons`),
`GameDepot::System` (`IGameDepotSystem`), `Gamemode::System` (`IGamemodeSystem`), `CLanguage` (`IGModLanguage`), `Addon::Job::Base` with tasks
`Task::{MountAvailable, GetSubscriptions, DownloadAddons, DownloadFile, ClearUnusedGMAs, AddFloatingAddons, OnSubscribed, UpdateTotals, NotifyStart, NotifyEnd}`,
`Steamworks::{SubscribedFiles, FileDetails::Request, ...}`, `ThreadedUGCAccess`, Bootil (`Bootil::Buffer`, `Threads::Thread`, `Compression::LZMA`).
Only IFileSystem, IBaseFileSystem and IQueuedLoader are served by `CreateInterface`. The five GMod interfaces are reached only through slots 114-118.

### 3.2 Addon (GMA) layer: `Addon::FileSystem`, vtable B5318, 34 slots, embedded at fs+0x4D0

Slot RVAs (observed): 0:490D0 1:4E9B0 2:4CC30 3:4F0F0 4:4F0C0 5:4ECE0 6:4B660 7:4B680 8:4EEF0 9:4F210 10:4F0B0 11:4E4C0 12:4B980 13:494B0 14:47900
15:491B0 16:4A660 17:4F3F0 18:4F7E0 19:4B6A0 20:490C0 21:4F170 22:485E0 23:4B670 24:4DC30 25:479C0 26:4E590 27:48870 28:49430 29:4B690 30:4BBA0
31:4E520 32:4E4D0 33:4B9D0. Method names are inferred from strings only:
- 1 (4E9B0 -> 4F8B0): `Addon[UpdateModPath]: ModPath [%s]` / `Cleaned [%s]`. Updates the legacy mod path.
- 2 (4CC30): mount a GMA file (callee chain to the pack reader).
- 5 (4ECE0) and 33 (4B9D0): read/write `cfg/addonnomount.txt` under `DEFAULT_WRITE_PATH` (key `addonnomount`).
- 8 (4EEF0): registers the Steam callbacks (`SteamAPI_RegisterCallback`/`Unregister`), string `SFS: !get`.
- 14 (47900): `Replacing existing addon '%llu'!`. 19 (4B6A0): `Addon is banned`, `Bad workshop file type`, `Addon is hidden, banned or doesn't exist` (SteamUGC details check).
- 16 (4A660): `%s/*.*`, `%s/%s` (folder walk). 24 (4DC30): `*.gma`, `GAME` (scan and mount loose `.gma` files).
- 25 (479C0): index insert with the duplicate check (`Tried to add duplicate file from '%s' (%llu) which is already mounted from '%s' (%llu)`).
- 27 (48870): `Subscription %llu doesn't have subscribed state?`.
- Non-virtual lookups used by the open path: GetFile 4AB70 (`Addon[GetFile]`, normalised path, `std::map` directory then file, no OS call), wrappers 4B200
  (called from 1ADE8), 4B290 (`Addon[GetFileSize]`, from 14B02), 4B830 (1C9FC), 499C0 (15885), `Addon[FindFirst]` and `Addon[IsDirectory]` lookups.

Storage and rules (observed strings):
- Workshop cache `cache/workshop/%llu.gma` (also `cache/workshop/*.gma`), dedicated-server cache `cache/srcds/%llu.gma`, list file `cfg/srcds_addons.txt`, loose `addons/*.gma`,
  GMA path `garrysmod\`, and `\workshop\`, `/workshop/gamemodes/`, `content/4000/`.
- The whole workshop client is inside this DLL: SteamUGC (`STEAMUGC_INTERFACE_VERSION021`), SteamUser023, SteamUtils010, SteamGameServer015, STEAMAPPS_INTERFACE_VERSION009;
  `ISteamUGC_GetItemInfo/GetCollectionInfo/ItemDownloader` callbacks; `+host_workshop_collection`, `-authkey` message, `WS:` log lines; download watchdog
  (`Cancelling workshop download %llu, it's too slow`; 10 minute Steam-call timeout); `Mounted %i of %i workshop addons!`; `Addons have changes - remounting`.
- GMA validation messages: `Not loading addon '%s' - file doesn't exist / is empty / too small / addon header invalid / Malformed .gma file / file size too large (above 4GB)`.
- File whitelist: a fixed pattern table at B5E08-B6410 (`lua/*.lua`, `maps/*.bsp`, `gamemodes/*/gamemode/*.lua`, `gamemodes/*/content/materials/*.vmt|vtf|png|jpg`,
  `gamemodes/*/content/sound/*.wav|mp3|ogg`, `models/*.mdl|vtx|phy|ani|vvd`, ...). Files outside it are refused (`File not on whitelist: `). Tag check:
  `'%s' is missing Addon, ServerContent, Dupe, Demo or Save tag!`.
- Cleanup: `ClearUnusedGMAs` task (`Removing '%s' - Invalid filename, must be Workshop ID`, `Workshop item is no longer installed`), concommand `menu_cleanupgmas` (registered at 53410).
- Priority tweaks: when an addon holds `scripts/game_sounds_manifest.txt`, `game_sounds_physics.txt`, `propdata.txt` or `resource/gamemenu.res` the log says
  `Addon contain game scripts?! Lowering mount priority.` (legacy path, 3.3).

Open-path hook (observed in 1AC90 / 14B80, from the scouting notes): after the loose-folder open fails, if the search-path byte flag at node+0x12 is set (or there is no path), the
open asks the addon layer by relative name. Workshop and loose GMAs are therefore not individual search paths; they sit in one layer at fs+0x4D0.

### 3.3 Legacy `addons/` folders, depots, gamemodes, language (observed strings, inferred roles)

- `LegacyAddons::System` (vtable B07E0, 2 slots; slot 0 = DA90, 5,958 bytes): `\addons\*` on path `MOD`, `Adding Filesystem Addon '%s'`, the priority-lowering messages above.
  Mounts `addons/<name>` folders as search paths.
- `GameDepot::System` (vtable AFA08, 7 slots): `cfg/mountdepots.txt`, `gamedepotsystem`, `MountableGame looking in '%s'...`, `Mounting game '%s' (%s, %i)...`, `... as fallback`,
  `content_%s.vpk`, a table of mountable games (e.g. `Zeno Clash (Model Pack)`, `Insurgency (Source Mod)`, `G String Game`).
- `Gamemode::System` (vtable B0038, 10 slots): `gamemodes/*`, `gamemodes/`, convar `gamemode` ("The current gamemode"), `Changing gamemode to %s (%s)`, per-gamemode convars from a
  `settings` block (with the three rejection messages), `workshopid`, `/content` mount per gamemode.
- `CLanguage` (vtable B0E48, 5 slots): convar `gmod_language`, language table (`english`, `danish`, `dutch`, ...).

### 3.4 Where mounting happens, and who drives it

Inside this DLL (observed): Steam UGC callbacks (`CCallback<Addon::FileSystem, RemoteStoragePublishedFileSubscribed_t/Unsubscribed_t>` registered by the Addon layer),
the worker `Addon::Task::*` jobs (they run on the DLL's own thread pool via `V_CreateThreadPool`/`g_pThreadPool` and `CreateSimpleThread`), the concommand `menu_cleanupgmas`, `Init`
(slot 3), `AddSearchPath` (slot 7, 124A0), the memory-file table and the VPK/zip readers.

Driven from outside, through the interface (observed in engine.dll, VA = RVA + 0x180000000):
- engine.dll function at RVA 1B9472-1B9652 calls fs vtbl+0x3D0 (**slot 122**) at 1B957B with `(this, stack path buffer, string)`, then vtbl+0x3C8 (**slot 121**, AddVPKFile) at 1B95CE and
  1B9617 with `\sourceengine\content_hl2.vpk` / `content_cstrike.vpk` and path ID `GAME`, then checks `-noaddons`, then calls vtbl+0xF8 (slot 31 FindFirstEx) with `addons/*` on path `MOD`.
  So the engine drives search-path setup through slot 122, and enumerates legacy addons itself (the DLL also has the `LegacyAddons::System` loop).
- Slot 122 body (17C60) is the GMod search-path builder (observed strings): `-mountcfgfile`, `cfg/mount.cfg`, `mount.cfg looking in`, `BASE_PATH`, `DEFAULT_WRITE_PATH`, `GAME`, `GAME_WRITE`, `GAMEBIN`, `MOD`,
  `MOD_WRITE`, `DOWNLOAD`, `workshop`, `garrysmod`, `garrysmod.vpk`, `fallbacks`/`fallbacks.vpk`, `hl2_misc.vpk`, `hl2_sound_misc.vpk`, `hl2_sound_vo_english.vpk`, `hl2_textures.vpk`,
  `platform`, `platform_misc.vpk`, `sourceengine`, `thirdparty`, `overrides`, `vpk_build`, `bin`, `win64`. It is not called inside the DLL.
- Slots 114-118 (the GMod subsystem accessors) are called from other modules: raw byte counts of `call [reg+0x390..0x3B8]` are large in client.dll, server.dll and menusystem.dll, but the same
  offsets are shared by unrelated classes, so those counts do not attribute the calls. What is observed: only 114 is also used inside this DLL (14C09, 14C5F).

Conclusion (inferred): the mount logic, workshop download and GMA indexing live entirely in this DLL; engine.dll sets up the base search paths through slot 122/121 and the
lua/menu side reaches the five subsystems through slots 114-118. No `mount`-style call into this DLL from client.dll was individually confirmed.

### 3.5 Search paths and path IDs

- Search-path list at fs+0x80, 0x38-byte nodes, head index word at fs+0x90, next index at node+0x32, store id at node+4 (observed). Lock: spin RW lock plus a mutex at fs+0x48.
- Path-ID names seen in code: `GAME`, `MOD`, `GAME_WRITE`, `MOD_WRITE`, `DEFAULT_WRITE_PATH`, `BASE_PATH`, `EXECUTABLE_PATH`, `GAMEBIN`, `DOWNLOAD`/`download`, `BSP`, `VPK`, `workshop`.
  `game`/`game_write`/`mod_write` appear in lower case for the write-path lookup (`Requested non-existent write path %s!`).
- A table of 15 `const char*` at D70E0 (`.data`) points to: `DEFAULT, ENGINECORE, LUA, MAP, ADDONCONTENT, GMCONTENT, GMODCORE, CURRENTGAME, SOURCESDK, BADDONCONTENT,
  GAMECONTENT, MOUNTCFG, DOWNLOADS, FALLBACKS, WORKSHOP` (strings B0D48-B0E08). It is read at 205DA / 20641 / 2074B inside the search-path print code. **`LUA` exists here only as a name in that table.**
  No `DATA` path-ID string exists in this DLL, nor `lcl`/`lsv`/`LuaMenu`: those IDs, and the real search paths for them, are added by engine/client through `AddSearchPath`.
- Two path-ID symbols (words at D7158 / D715C) are compared in the walk code; NULL or `GAME` also enables the memory-file shortcut (1F35B).
- Pure-server hooks: `CFileTracker2` at fs+0x180 (whitelist, CRC, VPK hash), `VPK dir file hash does not match`, `Hashing all VPK files for pure server operation`.

### 3.6 VPK (observed)

`.vpk` in AddSearchPath goes to 128C0 (also slot 121). File names built from `%s_dir.vpk`, `%s.vpk`, `%s_%03d.vpk`. Version check `Unknown version %d for vpk %s`, signature block size check,
limit `Exceeded limit of number of vpk files supported (%d)!`. Lookups run through 6EE50 (called at 15345 from FindFileInSearchPath 15270); `FindNextFileInVPKHelper` at 17074. Per-file MD5 chunk
hash verification with messages `VPK hash for file %d failure at offset %x.`, `VPK chunk hash hash does not match...`. Slot 122 loads the shipped content VPKs listed in 3.4.

### 3.7 BSP and zip pack files (observed)

- `.bsp` in AddSearchPath -> 117C0 (AddMapPackFile; error `AddMapPackFile failed! [%s]` at 122A2 inside 1197E). The map's embedded pak is read through `CZipPackFile`
  (vtable B0F18, 12 slots, base `CPackFile` B0EB0, refcounted). If the pack cannot be memory-mapped the map is extracted to `cache/map_pack.bsp`
  (`Extracting BSP to cache/map_pack.bsp in order to mount BSP embedded content...`). A fix-up for L4D2 lumps exists (`Applying lump data fix for L4D2 maps...`).
  Embedded file checks: `BSP embedded file '%s' has funny length`, `failed whitelist check`. Zip errors: `Corrupted pack file detected with invalid file name length %i!`,
  `Incompatible pack file detected!`, `CZipPackFile hash collision!`.
- **ReadFromPack = `CZipPackFile` vtable slot 7 at 21080** (observed: B0F18 slot 7). Strings `Read From Pack: [Preload] Requested:%d, Compressed:%d, %s` are in it; the sync
  `Read From Pack: Sync I/O: Requested:%7d, Offset:0x%16.16llx, %s` is in the code at 20EA0-20FA4; convar `fs_monitor_read_from_pack` enables the spew.
  Known cost: it unpacks compressed entries whole on every read (see `docs/known-issues.md` #9).
- Paths through `.zip\`, `.bsp\`, `.vpk\` inside an absolute path are opened directly (1F590).

### 3.8 Open path summary (observed, from scouting-notes and re-checked)

`Open(B3C70 slot 2)` -> `OpenEx` (main 69) -> `OpenForRead 1F300`: FixUpPath (124) -> memory-file table (NULL/`GAME`) -> absolute path branch -> search-path iterator (FD10 lock + copy,
19E30 filter and de-dup) -> `FindFileInSearchPath 15270` per path: pack (virtual +0x10), VPK (6EE50), loose folder (1AC90 -> Trace_FOpen 24050 -> FS_fopen slot 125) -> addon layer (4B200). Dangerous
path block: `Attempt to open dangerous file path! Blocking: '%s'.` (1D597).

### 3.9 ConVars and commands registered here (observed names)

`fs_debug`, `fs_tellmeyoursecrets`, `fs_report_sync_opens`, `fs_warning_mode`, `fs_monitor_read_from_pack`, `filesystem_buffer_size`, `filesystem_unbuffered_io`, `filesystem_native`,
`filesystem_max_stdio_read`, `filesystem_use_overlapped_io`, `async_mode`, `gamemode`, `gmod_language`, `menu_cleanupgmas`. Command-line: `-fs_log`, `-fs_logbins`, `-fs_target`, `-fs_nopreloaddata`,
`-mountcfgfile`, `-noaddons` (engine side), `+host_workshop_collection`. The `-fs_logbins` text is the stock SDK batch-file generator (bin copy lines for hl2.exe, mss32.dll, ...), dead code in practice.

---

## 4. Imports (observed, import directory at D5528)

6 DLLs, 208 functions, no delay imports. imphash `13699188ba692e1232f8ef1f4a252a35`.

| DLL | Count | Notes |
|---|---|---|
| KERNEL32.dll | 130 | `CreateFileA/W`, `ReadFile`, `WriteFile`, `GetOverlappedResult` (overlapped IO), `GetFileSizeEx`, `SetFilePointer(Ex)`, `SetEndOfFile`, `FlushFileBuffers`, `FindFirstFileA`, `FindNextFileA`, `FindFirstFileExW`, `FindNextFileW`, `FindClose`, `GetFileAttributesExA/W`, `SetFileAttributesW`, `DeleteFileA/W`, `MoveFileExW`, `CreateDirectoryW`, `RemoveDirectoryW`, `GetDiskFreeSpaceA`, `GetLongPathNameA`, `GetFullPathNameW`, `GetCurrentDirectoryA/W`, `GetTempPathW`, `LoadLibraryExA/W`, `GetProcAddress`, `FreeLibrary`, `VirtualProtect`, `CreateThread`, events/critical sections, TLS/FLS, MultiByteToWideChar/WideCharToMultiByte, plus CRT startup APIs |
| SHELL32.dll | 1 | `SHGetFileInfoW` (slot 82 GetFileTypeForFullPath) |
| USER32.dll | 1 | `MessageBoxA` |
| steam_api64.dll | 9 | `SteamInternal_ContextInit`, `SteamInternal_FindOrCreateUserInterface`, `SteamInternal_FindOrCreateGameServerInterface`, `SteamAPI_RegisterCallback/UnregisterCallback`, `SteamAPI_RegisterCallResult/UnregisterCallResult`, `SteamAPI_GetHSteamUser`, `SteamGameServer_GetHSteamUser` |
| tier0.dll | 63 | see below |
| vstdlib.dll | 4 | `V_CreateThreadPool`, `g_pThreadPool`, `KeyValuesSystem`, `RandomInt` |

tier0 (observed): `g_pMemAlloc`, `g_pVCR`, `g_VProfCurrentProfile`, `?EnterScope/ExitScope@CVProfile`, `CommandLine_Tier0`, `Plat_GetCommandLine`, `Plat_FloatTime`, `Plat_MSTime`,
`Plat_DebugString`, `Plat_IsInDebugSession`, `g_ClockSpeedSecondsMultiplier`, logging `Msg`, `Warning`, `Error`, `DevMsg`, `?DevMsg/DevWarning`, `?ConColorMsg`, `_SpewMessage`, `_SpewInfo`,
asserts `CallAssertFailedNotifyFunc`, `DoNewAssertDialog`, `ShouldUseNewAssertDialog`, `_ExitOnFatalAssert`, `COM_TimestampedLog`, threads `CreateSimpleThread`, `ReleaseThreadHandle`, `ThreadJoin`,
`ThreadSleep`, `ThreadSetPriority`, `ThreadGetPriority`, `ThreadGetCurrentId`, `ThreadInMainThread`, `ThreadWaitForObjects`, `ThreadInterlocked{AssignIf64, AssignIf128, Exchange64, CompareExchangePointer}`,
`GetThreadedLoadLibraryFunc`, classes `CThreadMutex`, `CThreadFastMutex::Lock`, `CThreadSpinRWLock`, `CThreadRWLock`, `CThreadEvent`, `CThreadSyncObject`, `CThreadLocalBase`.
No `engine.dll` / `client.dll` symbol is imported.
The DLL depends only on tier0, vstdlib, steam_api64 and the system. Anything from engine comes in through the `CreateInterfaceFn` given to `Connect` (slot 0).

---

## 5. Unknowns (open questions)

1. Purpose of slot 113 (23550, sets global DF5E8) and slots 119/120 (counter at fs+0x700): who reads them, what they invalidate.
2. Real name/signature of slot 112 (removal by store id) and whether the engine calls it. SDK `GetCaseCorrectFullPath_Ptr` has no counterpart in this build; confirm no
   other interface exposes it and no module calls main vtbl+0x380 expecting it.
3. Exact arguments of slot 122 (engine passes a path buffer and a string; the semantics of the 7.5 KB body past the strings in 3.4 are not decoded) and whether anything but engine.dll calls it.
4. Per-slot attribution of calls to 114-118 from client.dll, server.dll, menusystem.dll, GameUI.dll, lua_shared.dll. Counts are polluted by identical offsets in other classes; a type-aware trace is needed.
5. `IAddonSystem` method names and signatures (34 slots): only string-based guesses in 3.2. Same for `ILegacyAddons` (2), `IGameDepotSystem` (7), `IGamemodeSystem` (10), `IGModLanguage` (5).
6. Meaning of the 15-entry path-ID table at D70E0 and who adds `LUA`, `DATA`, `lcl`, `lsv`, `MAP`-style path IDs (not in this DLL). Meaning of symbols D7158/D715C.
7. Meaning of the search-path node flag at +0x12 that gates the addon fallback in the open path (from scouting; unresolved).
8. What `QueryInterface`'s fallback (20960) does for names other than `VFileSystem022` (does it serve `VBaseFileSystem011` and `QueuedLoaderVersion004`?).
9. Who writes the `cvar` export (E4D50) and when; whether the replacement must export it as a plain `ICvar*` variable.
10. Slots 93-98 (whitelist/CRC) are thunks into `CFileTracker2` (fs+0x180); the tracker's own vtable (B3F88, 3 slots, `IThreadedFileMD5Processor`) and what depends on slot 93 only clearing the flag at fs+0x450.
11. IQueuedLoader slot names beyond count and 3 string anchors (24 slots).
12. How `CBaseAppSystem::Connect` (slot 0) obtains tier0/vstdlib globals and the thread pool; which `CreateInterfaceFn` factories it queries (`Connect` body 647A0 not decoded).
13. Whether the 6 `FS_*`/stdio slots 126-137 have exactly the SDK signatures; the `FILE*` argument is a `CStdFilesystemFile*` object here, not a CRT `FILE*` (inferred from the forwarding code).
14. Behaviour under a game update: all RVAs and field offsets (+0x80, +0x180, +0x3A0, +0x3B0, +0x438, +0x450, +0x4D0, +0x5D8, +0x650, +0x670, +0x688, +0x700) are for this exact build (sha256 above).
15. Thread safety contract for slots 69 and 114-118 under the Task threads (the DLL runs Steam callbacks and workers on its own threads); not analysed.

---

## 6. CUtlBuffer layout and ReadFile / ReadToBuffer / WriteFile (verified from the stock DLL)

The `CUtlBuffer` the engine passes to `ReadFile` (base slot 14) and `WriteFile` (base slot 15) has the SDK x64 layout, 64 bytes:

| Offset | Field |
|---|---|
| +0x00 | `m_Memory.m_pMemory` |
| +0x08 | `m_Memory.m_nAllocationCount` |
| +0x0C | `m_Memory.m_nGrowSize` (negative: external memory, does not grow) |
| +0x10 | `m_Get` |
| +0x14 | `m_Put` |
| +0x18 | `m_Error` (bit 0 PUT_OVERFLOW, bit 1 GET_OVERFLOW) |
| +0x19 | `m_Flags` (1 TEXT_BUFFER, 2 EXTERNAL_GROWABLE, 4 CONTAINS_CRLF, 8 READ_ONLY) |
| +0x1C | `m_Tab` |
| +0x20 | `m_MaxPut` |
| +0x24 | `m_nOffset` |
| +0x28 | `m_GetOverflowFunc` (non-virtual member function pointer, 8 bytes: a code address called with `this` in rcx) |
| +0x30 | `m_PutOverflowFunc` |
| +0x38 | `m_Byteswap` |

Evidence, RVAs in the stock DLL (sha256 `18d53be8...741efb`):

* `ReadFile` (20C10): the mode is `"rb"` unless the buffer is text and not (text and CRLF), then `"rt"`: `flags & 5 == 5` selects `"rb"`.
  It opens through base slot 2 and, if `nStartingByte != 0`, seeks through slot 4. It calls main slot 83 `ReadToBuffer` (this - 8) and closes through slot 3.
  With an allocator it hands the name to the allocator through a thread-local string (tier0 `CThreadLocalBase::Set/Get`).
* `ReadToBuffer` (21630): `SetBufferSize(0)` (slot 20) and `Size`; a size of 0 returns true; the size is clamped by `nMaxBytes` and by what is left after `Tell`.
  With an allocator: `alloc(name, size)`, then `SetExternalBuffer` (65B40: external memory, grow size -1, offset 0, put 0, max put -1, flags without EXTERNAL_GROWABLE, then `AddNullTerminator`).
  Without: `EnsureCapacity` (64DF0) for `put + size`. Then `ReadEx` (slot 70) into `memory + (put - offset)` with the destination size `alloc - put`,
  `SeekPut(SEEK_CURRENT, nRead)` (65AB0, which calls the put-overflow function with `~newPut` and sets `put`), `AddNullTerminator` (64A00),
  then it seeks the file to `start + nRead` and returns `nRead != 0`.
* `AddNullTerminator` (64A00): nothing if `put <= maxPut`; otherwise, unless the buffer is read-only or PUT_OVERFLOW is set, it grows through the put-overflow function
  when `alloc < put - offset + 1`, writes `memory[put - offset] = 0` and sets `maxPut = put`.
* `WriteFile` (24DD0): mode `"wb"`, except `"wt"` for a text buffer without CRLF; opens through base slot 2, calls `Write(memory, buffer.put, file)` (`put`, not `maxPut`), closes, and returns `written == put`.

Why the stock DLL faults on the conformance harness buffer (`conform::UtlBuf`): the harness leaves the put-overflow function pointer at +0x30 null,
and `SeekPut` and `AddNullTerminator` call it unconditionally (`call [rcx+0x30]`). The layout is right; the harness buffer needs non-null functions at +0x28 and +0x30
(like `fstest`'s `TestBuffer`, whose overflow function grows a malloc'ed block) before its `ReadFile`/`WriteFile` replay can run against the stock DLL.
Our DLL calls the put-overflow function with `~newPut` after the read (always, as `SeekPut` does), with 1 to grow for the terminator (as `AddNullTerminator` does),
and, where the stock DLL grows the memory with `EnsureCapacity`, with the missing byte count: the buffer's own overflow function then grows it with the engine's allocator,
which this DLL does not share. So it needs the same non-null pointers. A fixed buffer that cannot grow makes ours return false; the stock DLL ends the process there.

The conformance harness now has that buffer: `conform::UtlBufHost` (`conform/fsslots.h`) lays out the 64 bytes with an offset check for every field and installs overflow functions with the SDK's semantics (grow when growable, fail when fixed; the get overflow always fails). ReadFile/WriteFile are recorded on the stock DLL and replayed with 0 differences.
