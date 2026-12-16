# Scouting and review notes (9 December 2026)
Static analysis of the shipped binaries, plus an adversarial review of the allocator. RVAs are for the December 2026 build. "Verified" means read in the disassembly; proposals are not implemented unless another doc says so.

## texture-load
Read-only static RE of the texture load path (materialsystem.dll + shaderapidx9.dll, current GMod x64 build). Nothing was edited, built or run; I did not start the game.

WHAT THE PATH IS (all verified in the disassembly unless marked inferred):

Trigger: NOT first bind. CTexture::Bind (materialsystem 3C0E0, vtable +F0) only checks IsUsingGraphics and calls shaderapi BindTexture(handle); it never loads. Loading happens when a texture name is first looked up: IShaderInit::LoadTexture (4A600) -> CMaterialSystem::FindTexture (1BE00, call at 4A6B1) -> CTextureManager::FindOrLoadTexture (4D520, call at 1BF02) -> on a dictionary miss CTextureManager::LoadTexture (50EC0) -> CreateFileTexture (3CDF0) -> CTexture::Download via vtable +68 (call at 50F9A -> 3D440). IShaderInit::LoadTexture is what shader DLLs call while a material is being precached (inferred: public engine knowledge), so the load is at material precache. CTexture::Precache (3F690) only reads the VTF header.

CTexture::Download (3D440): shaderapi CanDownloadTextures (+580 -> shaderapidx9 11920) -> CMaterialSystem::Lock (+330 -> 1E590) -> sub_3FD70 (whole load) -> SetFilteringAndClampingMode (+130) -> Unlock (+338 -> 24F30). Lock() in queued mode first waits for the active render-thread job to finish (g_pThreadPool vtbl+58 at 1E653), then takes the global material mutex and ShaderLock. So every first-use texture load in mat_queue_mode 2 is a full sync with the render thread, then read + decode + upload all run on the calling (game) thread.

sub_3FD70 (file branch): sub_3F4D0 (filesystem vtbl+378 notify on "materials/%s.vtf") -> sub_3ECF0 -> if dims changed FreeShaderAPITextures (3D5F0) -> AllocateShaderAPITextures (3B950 -> shaderapi CreateTextures +798 = shaderapidx9 148C0) -> per animation frame: ModifyTexture (+4A0 -> 194F0) + TexImageFromVTF (+4B8 -> 21350) -> free resolved filename -> free the scratch read buffer if it is >= 4 MB.

sub_3ECF0 (LoadTextureBitsFromFile) does file bytes AND decode: open (fs vtbl+228, "rb", path id "GAME" or forced id) at 3EDBF; header read (fs vtbl+230) at 3EE96; header-only Unserialize (VTF vtbl+48 -> 79A40) at 3EED9; CTexture Init from header (3E630) at 3EF7C; mip-skip/actual-size (3C370) at 3EFAA; full read sized by VTF FileSize(mipSkip) at 3F034 (THE file read); close at 3F04E; full Unserialize at 3F071 (THE decode: copies image data out of the read buffer into the VTF object); low-res thumbnail convert (5F500) at 3F14D; resources copy; ConvertToActualFormat (3C730 -> VTF ConvertImageFormat vtbl+148 -> 76900, only when file format != hardware format) at 3F3FB. It uses process-global scratch objects: scratch VTF [20F5160]/[20F5168] and scratch read buffer [20F5170]/size [20F5178] (min 2 MB, via fs AllocOptimalReadBuffer in 3E240).

Upload (shaderapidx9): TexImageFromVTF (21350) -> LoadTextureFromVTF 2D (2C010) / cube (2BD80) / volume (2C280). 2C010: for non-lockable multi-mip textures it creates a D3DPOOL_SYSTEMMEM staging texture (device vtbl+B8 at 2C175), fills every mip (2B8C0 -> 2B410: LockRect / ConvertImageFormat / UnlockRect, called at 2C223), then one IDirect3DDevice9::UpdateTexture (device vtbl+F8 at 2C248). The device pointer [A7CF0] is called directly through its COM vtable on the calling thread: the upload is NOT queued to the material-system thread. A per-mip entry also exists: TexImage2D (+4A8 -> 211F0).

Native low-res mechanism (key find): CTexture has a dimension limit at +3E (desired) / +40 (actual). 3C370 halves the size until both sides <= [tex+3E]; MarkAsExcluded (vtable +180, 3F480) sets it; UpdateExcludedState (vtable +188, 414B0) re-downloads when +3E != +40; LoadTexture (50EC0) already applies it from an exclude dictionary. Because the read size comes from FileSize(mipSkip), a limited load reads only the small mips. So a cheap stand-in can be the texture's own low mips, produced by stock code.

Cleanest split: stand-in pass on the game thread via the +3E limit; read + Unserialize + ConvertImageFormat on a worker into a private VTF object (factory 76CE0); finish on the game thread by re-running the stock tail of sub_3FD70 with the prepared VTF (detour sub_3ECF0). Details in "proposal".

### Proposal
Goal: read + decode on a worker, stand-in meanwhile, upload budgeted on the game thread. Native code only, memory patches only.

SPLIT POINT: the boundary between sub_3ECF0 (materialsystem; produces a filled VTF object) and the tail of sub_3FD70 from 3FF0F (consumes that VTF: free/allocate shaderapi textures, ModifyTexture + TexImageFromVTF). Everything in 3ECF0 after the header (read at 3F034, Unserialize at 3F071, ConvertToActualFormat at 3F3FB) is pure file IO + CPU on a VTF object and needs no Direct3D; everything in the 3FD70 tail needs the material lock and the device.

STAND-IN: use the engine's own dimension limit instead of a foreign texture. Writing a small value (e.g. 32 or 64) to word [tex+3E] before the first Download makes stock code load only mips <= that size (3C370 honors it; read size shrinks with it). The texture keeps its real name, flags, mapping size, frame count, reflectivity, so materials and Lua see correct metadata; only sharpness is missing.

DETOURS (stage 1, three points):
1. materialsystem 50EC0 (CTextureManager::LoadTexture; unoptimized, easy prologue) - or only its call at 50F9A. After CreateFileTexture and the stock exclude lookup, for eligible textures set word [tex+3E] = stand-in limit, let the stock Download run (cheap low-res load), take a reference (tex vtbl+50) and enqueue {tex, name, format [tex+24], generation}. Eligible = file texture (vtbl+C0 and +A8 both false), has mips, single frame at first, not cube/volume, not env_cubemap/.hdr, no stock exclude entry, mapping size above the limit.
2. Worker thread (our own code, no engine state): build "materials/<name>.vtf" as 3FECC does, open/read the whole file through the filesystem, create a PRIVATE VTF object with 76CE0, call its Unserialize (vtbl+48, headerOnly=0, mipSkip captured on the game thread) and ConvertImageFormat (vtbl+148) to the captured format. Must not touch the scratch globals [20F5160], [20F5168], [20F5170], [20F5178].
3. materialsystem 3ECF0 detour + game-thread finisher. Finisher (once per frame, budget by bytes/texture count, all finishes of a frame under ONE Lock/Unlock pair so the render thread is synced once): set [tex+3E]=0, publish 'prepared VTF for tex' in a thread-local, call tex->Download(NULL,0) (vtbl+68). The 3ECF0 detour sees the prepared VTF and skips all file IO: it repeats only the stock bookkeeping between 3EEEC and 3EFAA (Init 3E630 from the VTF getters, reflectivity to [tex+8..+10], 3C370) plus low-res/resource copy, and returns the prepared VTF; otherwise it calls the original. The stock tail of 3FD70 then frees the low-res Direct3D texture, creates the full one and uploads; 3D4D6 sets [tex+40]=[tex+3E] by itself. The 3FD70 tail at 400BF frees the resolved-name pointer, so the detour must return a g_pMemAlloc pointer or NULL there. The private VTF is freed by us after Download returns.

STATE TOUCHED by the replaced part (3ECF0): CTexture +08..+10, +18, +1C, +24, +28..+36, +3C/+3D, +48 (handle array is freed and reallocated by 3E630, so handles change on every Download), +50, +68..+78; globals scratch VTF and scratch read buffer; filesystem handle. By the kept tail (3FD70/3B950/shaderapi): [tex+48] handles, [tex+1C] bit 2, shaderapi 'modify texture' [this+2D48], Direct3D device.

STAGE 2 (true per-mip slices, only if timing shows the upload of one big texture is itself too long): replace the upload loop 40063-400B3. Create the full-size textures into a private handle array with shaderapi CreateTextures (+798), upload a few mips per frame with ModifyTexture (+4A0) + TexImage2D (+4A8, slot 7DA70) from the prepared VTF (image pointer via VTF vtbl+130, mip size via +100), and when complete swap [tex+48] and the actual-size fields in one step under the lock, then DeleteTexture (+480) the stand-in handles. The stand-in stays bound until the swap, so no half-filled texture is ever visible.

Cheaper first experiment if timing shows IO dominates: worker only pre-reads the file bytes; a detour on the two reads in 3ECF0 (3EE96, 3F034) serves them from memory and stock code does the rest.

What NOT to do: no Direct3D or shaderapi call from the worker (device is driven directly from the calling thread, and [this+2D48] is single global state); no finish outside Lock/Unlock.

### Risks
- Lock (1E590) waits for the render thread's job in queued mode. A finisher that locks per texture would add one render-thread sync per texture per frame; batch all finishes of a frame inside one Lock/Unlock, ideally at a frame boundary where the job is already done.
- The stand-in pass is an extra open + small read + CreateTextures for every deferred texture. If file open (search-path walk) or CreateTextures dominates, two passes can cost more total time than one; small textures should load the stock way. Decide thresholds from the in-game timing on paralake_v6.
- Stock code can call Download on a pending texture behind our back: UpdateExcludedState (414B0) when [tex+3E] != [tex+40], ForceLODOverride (3D510), ReloadFilesInList (40150), mat_reloadtextures / picmip change / device restore (reload all). Keep +3E == +40 while pending and use a generation counter so stale worker results are dropped, never applied.
- Texture lifetime: a texture can be removed while a worker job is in flight (refcount zero with flag 0x100000 calls texture manager +D8, level unload, gmod_unload_test). Hold a reference (vtbl+50) per pending job and release it on the game thread.
- Init (3E630) frees and reallocates the handle array on every Download, so shaderapi handles change at finish. Safe only while the render thread is parked by Lock; anything that cached a handle across frames outside the material system would break (none found, not exhaustively searched).
- Textures without mips (UI/HUD, flag 0x100), cubemaps, volume textures, animated textures, HDR fallbacks, names starting with '//' (absolute paths), procedural and render-target textures must be excluded at first; behaviour of the dimension limit on a mip-less file was not checked.
- Code that needs full-resolution pixels or the actual size immediately after first use (texture readback, render-target copies, anything keyed on GetActualWidth/Height) would see the stand-in size until finish. Mapping size (what materials and Lua normally see) is unaffected.
- Scratch globals [20F5160]/[20F5168]/[20F5170]/[20F5178] are not thread-safe; a worker that calls any stock function using them (3ECF0, 3E240, 3F690) would corrupt game-thread loads.
- Filesystem use from a worker is assumed safe but unverified for GMod's addon/GMA mounts; the notify call in 3F4D0 (fs vtbl+378) should stay on the game thread.
- Memory: each in-flight job holds the file buffer plus a private VTF copy (a 4096x4096 DXT5 with mips is about 22 MB each); cap the queue by bytes. The 64-bit address space is not the limit, commit and cache pressure are.
- Visible pop from low mips to full resolution a few frames later; acceptable for streaming-in props, possibly noticeable on UI if those are not excluded.
- All RVAs are for the binaries currently installed; a game update moves them. Every patch needs a byte-signature check before applying and must fall back to stock behaviour on mismatch.
- This was static analysis only; nothing was timed. The belief that upload is a large share (staging fill + UpdateTexture) versus read/copy is unconfirmed until the sites are measured in game on paralake_v6.

### Verified functions
- materialsystem 3D440: CTexture::Download(rect, extraFlags) - CTexture vtable B6338 slot +68 (slot address B63A0). CanDownloadTextures -> Lock -> sub_3FD70 (or 3F960 when a rect is given) -> filtering -> Unlock; then copies word [tex+3E] to [tex+40]
- materialsystem 3FD70: Whole texture load (procedural / render target / file branches). File branch: 3F4D0, 3ECF0, free+allocate shaderapi textures, per-frame ModifyTexture + TexImageFromVTF, free filename, free scratch read buffer when >= 4 MB
- materialsystem 3ECF0: LoadTextureBitsFromFile(tex, fileName, char** resolvedName, bool altScratch) -> VTF*. Opens, reads header, reads body, Unserializes, builds low-res image and resources, converts format. Reads the file bytes AND decodes
- materialsystem 3E240: Get scratch read buffer: global buffer [20F5170], size [20F5178], minimum 0x200000, grown through filesystem vtbl+2A8, freed through +2B0. Not reentrant
- materialsystem 79A40: VTF object Unserialize(buf, headerOnly, skipMips) - VTF vtable BA3E0 slot +48 (slot address BA428). The decode step: copies image data from the read buffer into the VTF object's own allocation
- materialsystem 3C730: ConvertToActualFormat: if file format differs from the hardware format (3C2D0) calls VTF ConvertImageFormat (vtable +148 -> 76900, slot address BA528) and stores the format in [tex+24]
- materialsystem 3C370: Compute actual size / mip skip. Honors dimension limit word [tex+3E], NOLOD flag 0x200, picmip global [DB0AC], hardware max sizes, a per-name LOD override dictionary [20F5080]. Writes [tex+2E],[+30],[+32] (actual w/h/d) and [+34] (mip count)
- materialsystem 3E630: CTexture init from header values: frees shaderapi textures (3D5F0) and the handle array [tex+48], sets format +24, flags +18, mapping dims +28/+2A/+2C, frame count +36, allocates a zeroed handle array
- materialsystem 3B950: AllocateShaderAPITextures: shaderapi CreateTextures (vtbl+798) into [tex+48], optional depth texture (+488), sets internal flag bit 2 in [tex+1C]
- materialsystem 3D5F0: FreeShaderAPITextures: for each handle shaderapi IsTexture (+490) then DeleteTexture (+480); clears internal flag bit 2
- materialsystem 3C0E0: CTexture::Bind(sampler, frame) - vtable +F0. No lazy load: only IsUsingGraphics then shaderapi BindTexture (+4D8) with [tex+48][frame]
- materialsystem 3F690: CTexture::Precache - vtable +138. Reads only the VTF header into a stack buffer (reflectivity etc.), skipped for render targets, procedural, already-loaded and env_cubemap
- materialsystem 50EC0: CTextureManager::LoadTexture(name, group, flags): CreateFileTexture (3CDF0), exclude-dictionary lookup -> MarkAsExcluded (tex vtbl+180), then Download(NULL, flags). Compiled without optimization (plain stack-spill prologue)
- materialsystem 4D520: CTextureManager::FindOrLoadTexture - texture manager vtable B8C08 slot +38 (slot address B8C40): FindTexture (4D5B0), else LoadTexture (50EC0), then insert into the name dictionary (4EF50)
- materialsystem 1BE00: CMaterialSystem::FindTexture - material system vtable B0960 slot +278 (slot address B0BD8). Calls texture manager +38 at 1BF02. Has an alternate branch (when [this+2002FE8] is set) that only adds the file to a filesystem cache list (fs vtbl+338) and returns the error texture
- materialsystem 4A600: IShaderInit::LoadTexture(var, group, flags) - vtable B8520 slot 0. For string vars calls material system FindTexture (+278) at 4A6B1 and stores the texture into the var (+70)
- materialsystem 1E590: CMaterialSystem::Lock - vtable slot +330 (slot address B0C90). If the calling thread's render context is not the hardware context and an active async job exists with status 1/2/4, waits for it through g_pThreadPool vtbl+58 with infinite timeout; if thread mode != 0 takes the global thread-id mutex [20E8C48]; switches the thread's context to the hardware context; shaderapi +6E8 and ShaderLock (+6F8); optional timing report
- materialsystem 24F30: CMaterialSystem::Unlock - vtable slot +338: restores the thread's render context, shaderapi +700, releases the mutex
- materialsystem 414B0: CTexture UpdateExcludedState - vtable +188: if exclude bits differ or word [tex+3E] != word [tex+40], calls Download(NULL,0) and returns true
- materialsystem 3F480: CTexture MarkAsExcluded(bool exclude, int dimensionLimit) - vtable +180: sets/clears bit 0x40 in [tex+1C] and writes word [tex+3E] = exclude ? 0 : limit
- materialsystem 41370: CTexture SwapContents(other) - vtable +D0: swaps the full 0x88-byte object contents of two CTextures
- materialsystem 76CE0: VTF object factory (allocates 0x120 bytes, vtable BA3E0). Fills the global scratch VTF pointers [20F5160] / [20F5168] on first use
- shaderapidx9 21350: Shader API TexImageFromVTF(vtf, frame) - vtable 7D5C8 slot +4B8 (slot address 7DA80). Uses the current modify-texture [this+2D48], builds a load-info struct, dispatches to 2C280 (volume), 2BD80 (cube) or 2C010 (2D)
- shaderapidx9 2C010: LoadTextureFromVTF (2D): checks type/dims, creates a SYSTEMMEM staging texture when the destination is not lockable and has >1 level (device vtbl+B8, pool=2), fills each mip via 2B8C0, then device vtbl+F8 UpdateTexture and releases staging. Direct device calls on the calling thread
- shaderapidx9 2B8C0: Per-mip upload: volume textures handled inline (LockBox/convert/UnlockBox), everything else via 2B410 (GetSurfaceLevel, LockRect, shader-util ConvertImageFormat [A7CB0]+30h, UnlockRect, optional UpdateSurface)
- shaderapidx9 148C0: Shader API CreateTextures - vtable slot +798 (slot address 7DD60). Creates the Direct3D textures and texture-group counters
- shaderapidx9 211F0: Shader API TexImage2D(level, face, dstFormat, z, w, h, srcFormat, tiled, data) - vtable slot +4A8 (slot address 7DA70): per-mip upload into the current modify-texture
- shaderapidx9 194F0: Shader API ModifyTexture(handle) - vtable slot +4A0 (slot address 7DA68): stores the handle in [this+2D48] (single global 'texture being modified' state)
- shaderapidx9 11920: Shader API CanDownloadTextures - vtable slot +580: false when deactivated, else device pointer [A7CF0] != 0. No thread check

### Worth timing
- materialsystem | call at 50F9A (call [rax+68h]) | target 3D440 | texture load: whole, per first-use texture (includes lock wait)
- materialsystem | vtable slot B63A0 (CTexture +68) | target 3D440 | texture load: every Download incl. reloads
- materialsystem | call at 3D47F (call [rax+330h]) | target 1E590 | texture load: material lock (render-thread sync wait in queued mode)
- materialsystem | call at 1E653 (call [rax+58h], g_pThreadPool) | target vstdlib thread pool wait | texture load: wait for render job inside Lock
- materialsystem | call at 3D4A4 | target 3FD70 | texture load: read+decode+create+upload, lock excluded
- materialsystem | call at 3FEB6 | target 3F4D0 | texture load: filesystem notify before load (fs vtbl+378)
- materialsystem | call at 3FF07 | target 3ECF0 | texture load: file read + decode (no Direct3D)
- materialsystem | call at 3EDBF (call [rax+228h]) | target filesystem open (filesystem_stdio, RVA not resolved) | texture load: file open
- materialsystem | call at 3EE96 (call [r10+230h]) | target filesystem read | texture load: header read
- materialsystem | call at 3EED9 (call [rax+48h]) | target 79A40 | texture load: header unserialize
- materialsystem | call at 3F005 | target 3E240 | texture load: scratch read buffer get/grow (alloc via fs vtbl+2A8 at 3E2ED)
- materialsystem | call at 3F034 (call [r10+230h]) | target filesystem read | texture load: body read (the file bytes)
- materialsystem | call at 3F071 (call [rax+48h]) | target 79A40 | texture load: body unserialize (decode/copy)
- materialsystem | vtable slot BA428 (VTF +48) | target 79A40 | texture load: all VTF unserialize calls
- materialsystem | call at 3F14D | target 5F500 | texture load: low-res thumbnail convert
- materialsystem | call at 3F3FB | target 3C730 | texture load: convert to hardware format (normal path)
- materialsystem | call at 3C7A0 (call [r9+148h]) | target 76900 | texture load: VTF ConvertImageFormat (only when formats differ)
- materialsystem | call at 3FF3D | target 3D5F0 | texture load: free old Direct3D textures
- materialsystem | call at 3FF45 | target 3B950 | texture load: allocate Direct3D textures
- materialsystem | call at 3BB2F (call [rdi+798h]) | target shaderapidx9 148C0 | texture load: CreateTextures
- materialsystem | call at 4009E (call [rax+4B8h]) | target shaderapidx9 21350 | texture load: upload one frame (TexImageFromVTF)
- materialsystem | call at 400E6 (call [rax+2B0h]) | target filesystem free read buffer | texture load: free scratch buffer >= 4 MB
- materialsystem | call at 3D4EA (call [rax+338h]) | target 24F30 | texture load: material unlock
- materialsystem | call at 1BF02 (call [rax+38h]) | target 4D520 | texture find-or-load from FindTexture (hit or miss)
- materialsystem | call at 4A6B1 (call [rax+278h]) | target 1BE00 | shader LoadTexture -> FindTexture (per material texture var)
- materialsystem | vtable slot B8520 (IShaderInit slot 0) | target 4A600 | shader LoadTexture entry (trigger from material precache)
- shaderapidx9 | vtable slot 7DA80 (shader API +4B8) | target 21350 | upload: TexImageFromVTF
- shaderapidx9 | vtable slot 7DD60 (shader API +798) | target 148C0 | upload: CreateTextures
- shaderapidx9 | call at 214AE | target 2C010 | upload: 2D texture from VTF
- shaderapidx9 | call at 21492 | target 2BD80 | upload: cubemap from VTF
- shaderapidx9 | call at 2145C | target 2C280 | upload: volume texture from VTF
- shaderapidx9 | call at 2C175 (call [r10+0B8h], device) | target IDirect3DDevice9::CreateTexture | upload: create staging texture
- shaderapidx9 | call at 2C223 | target 2B8C0 | upload: fill one mip (lock/copy/unlock)
- shaderapidx9 | call at 2C248 (call [rax+0F8h], device) | target IDirect3DDevice9::UpdateTexture | upload: staging -> GPU texture

## filesystem-lookup
Read-only static RE of filesystem_stdio.dll (shipped GMod win64 binary) with gthruster64 `re`/`rexref` plus three tiny PE readers. Nothing was edited, built, run in-game or measured; SE2013-master was not touched. Every cost statement below is a count of calls from the disassembly, not a timing.

HOW A RELATIVE NAME IS RESOLVED (verified)
- Object: global CFileSystem_Stdio at rva DF980; main vtable B37E8 (145 slots), IBaseFileSystem vtable B3C70 at object+8.
- Open (B3C70 slot 2, 1EEE0) is a thunk to main slot 69 OpenEx (1EF10). OpenEx rejects names ending in tab/LF/CR/space/'.', parses "//pathid/" (1FD00), then for read modes without '+' calls OpenForRead 1F300 (call at 1F06A), otherwise OpenForWrite 1FA60.
- FileExists (14B80) = Open(name,"rb",pathID) + Close; on failure it asks the GMod addon layer by relative name. Size(name) (23BB0) = Open+Size+Close. ReadFile (20C10) opens through the same slot. So Open, FileExists, Size(name) and ReadFile all funnel into 1F300.
- GetFileTime (19A40) and GetPathTime (1A040) do their own walk, calling 149F0 per search path.

OpenForRead 1F300, in order:
1. FixUpPath (main slot 124, 174F0).
2. If pathID is NULL or "GAME": FNV-1a hash of the fixed name, lookup in the memory-file table at fs+0x3B0 under the mutex at fs+0x3A0. Hit with length != -1 returns a CMemoryFileHandle; hit with length == -1 returns NULL immediately (1F45B..1F4E7).
3. Absolute path: opened directly (handles .zip\ .bsp\ .vpk\ inside the path), no walk.
4. Relative path: iterator ctor FD10 takes the critical section at fs+0x48 and copies the whole search-path list (fs+0x80, 0x38-byte nodes, head index word at fs+0x90, next index at node+0x32) into a private vector, doing `lock inc` on every pack/VPK refcount (13EE0). GetNext 19E30 filters by path-ID symbol and de-duplicates by store id with a linear scan of the visited list (quadratic in visited paths). Each surviving path goes to 15270.

Per search path (15270):
- Pack object at searchpath+0x20 (zip/BSP pak): virtual call [vtbl+0x10](name, mode) at 152A6. In-memory.
- VPK at searchpath+0x28: 6EE50 (call at 15345), result index -1 = miss. Its direct callees are string helpers and 69100; no kernel32 call seen.
- Loose folder: builds "<dir><name>" from the path symbol table (DF2D8, lock DF330) and calls 1AC90 (call at 154EC). 1AC90 runs an in-memory path check (1CFB0), then Trace_FOpen 24050, which calls FixUpPath again, a second path check 13D70, then virtual FS_fopen (main slot 125, 28C50; call at 240BC).
  - FS_fopen 28C50: rejects UNC; calls GetLongPathNameA only if the path contains '~'; if mode is exactly "rb" and filesystem_native != 0 it calls 28E30, which does one CreateFileA (29044 unbuffered, or 290B8 buffered). If that fails it does NOT return: it falls through to CRT fopen (call at 28DA1), which does CreateFileW again.
  - If fopen fails and the search path has the byte flag at +0x12 (or there is no search path), 1AC90 asks the GMod addon layer: 4B200 -> 4AB70 "Addon[GetFile]" on the object at fs+0x4D0. That is std::string + std::map work, no OS call.

GetFileTime per search path (149F0): pack -> virtual ContainsFile; VPK -> returns 0; loose -> virtual FS_stat (main slot 138, 29A20; call at 14AAE) = one GetFileAttributesExA (29A68); on failure always the addon lookup 4B290 "Addon[GetFileSize]".

COST OF ONE FAILED LOOKUP
Let L = loose-folder search paths visible for the path ID (after store-id de-dup), N = all search paths.
- Open/FileExists/Size/ReadFile miss, mode "rb", filesystem_native=1: 2*L failed opens (CreateFileA then CreateFileW per folder). With filesystem_native=0 or a text mode: L.
- GetFileTime miss: L GetFileAttributesExA.
- VPK and pack paths cost 0 OS calls.
- Fixed in-process overhead per relative Open regardless of hit/miss: one critical section, an N-element copy with N interlocked inc and N interlocked dec, quadratic visited scan; per loose folder also 2-3 FixUpPath passes, two path checks with std::string allocations, one sprintf.
- A hit in loose folder k costs 2*(k-1) failed opens first, then up to two CreateFileA (unbuffered + buffered handle) + GetFileSizeEx, and FileExists then closes both.

EXISTING CACHES
- No positive or negative lookup cache on the search-path walk. No "cache"-style strings or convars for one.
- The memory-file table (fs+0x3B0) is the only shortcut, and it does support negative entries (length -1 => Open returns NULL with no walk). It is populated only through RegisterMemoryFile (main slot 107, 21A30) / UnregisterMemoryFile (slot 104, 1CB30). RTTI names CMemoryFileBacking / CMemoryFileHandle are present. It only applies to pathID NULL or "GAME".
- VPK directories and the addon (GMA) index are in-memory structures, so they are already cheap.

Workshop GMAs are not individual search paths: they live in the single addon layer at fs+0x4D0. What multiplies OS calls is the number of loose folders (legacy addons/<name> folders, garrysmod, mounted game dirs, download, etc.). The real L and N on the user's install were not read; they must be measured in-game (console `path`, or walk the list at filesystem_stdio+DF980+0x80).

### Proposal
Two layers, both pure native memory patching (vtable pointer swaps in filesystem_stdio .rdata; no Lua, no game files changed). Do layer 1 first; layer 2 only if timing shows the in-process walk still matters.

LAYER 1 - loose-folder directory listing cache (answers only "this absolute path is not on disk")
Hook two virtual slots of the main vtable B37E8:
- slot 125 FS_fopen, vtable entry rva B3BD0, original 28C50. Signature: (this, const char* absPath, const char* mode, unsigned flags, int64* size) -> handle or NULL.
- slot 138 FS_stat, vtable entry rva B3C38, original 29A20. Signature: (this, const char* path, struct _stat* buf, bool* fromSteamCache) -> 0 or -1.
Both have no direct callers (vtable only), so the swap catches every use.
Behaviour: for a read-mode FS_fopen or any FS_stat, split the absolute path into directory + leaf. Look the directory up in a cache of lower-cased listings, filled lazily with one FindFirstFileExW (FindExInfoBasic, large fetch) the first time a folder is probed. A folder that does not exist is cached as "missing", and any probe below a missing ancestor is answered without touching the OS (most addon folders lack most sub-trees, so this is the big win). If the cache says the leaf is absent, return NULL / -1. In every other case (present, unknown, odd path) call the original unchanged. Never shortcut a positive: the original's CreateFileA-then-fopen fallback and share-mode behaviour must stay.
This removes both failed opens per folder (CreateFileA and the CRT CreateFileW retry) and the GetFileAttributesExA of GetFileTime, and it is automatically correct across search-path and addon mount changes, because those only change which absolute paths get probed; the GMA layer (4AB70) is still consulted by the original caller after our NULL.
Bypass (always call original): UNC, paths containing '~', "..", non-ASCII bytes, trailing dot/space, paths outside the game install roots, folders reached through a junction/symlink.

Invalidation for layer 1 (disk content changes only):
- Writes through the game file system arrive at the same FS_fopen hook with a mode containing 'w', 'a' or '+': mark that leaf present (or drop that folder's listing) before calling the original. This covers Lua data/ writes, download/ and downloads/ (FastDL), screenshots, demos, cfg writes.
- Hook main slot 15 RemoveFile (entry B3860 -> 22250), slot 16 RenameFile (B3868 -> 227F0), slot 17 CreateDirHierarchy (B3870 -> 13FB0): they call the CRT directly, not FS_fopen. Drop the affected folder and its "missing" ancestors.
- Writers that bypass the file system (Steam client updating content or workshop files, the user copying files into addons/, binary modules, sqlite): one ReadDirectoryChangesW watcher with subtree flag per cached root; on any event drop that folder, on buffer overflow drop everything.
- Simplest safe start: cache only content sub-trees (materials, models, sound, particles, resource, scripts, maps) and leave data/, download/, downloads/, cache/, cfg/ and lua/ uncached until measured.

LAYER 2 - whole-lookup negative cache (skips the walk itself)
Hook OpenForRead 1F300 (inline detour; single caller at 1F06A, so patching that call's rel32 is the smallest change) and the per-path time function 149F0's callers if GetFileTime shows up. Key: (path-ID string or NULL, fixed-up lower-case relative name). Store only "found nowhere" results; on a cached miss return NULL before the iterator copy at FD10. Every entry carries a global generation number; a lookup is valid only if the generation matches.
Bump the generation on:
- search-path changes: main slot 7 AddSearchPath (B3820 -> 12480/124A0), slot 8 RemoveSearchPath (B3828 -> 22440), slot 9 RemoveAllSearchPaths (B3830 -> 221D0), slot 10 RemoveSearchPaths (B3838 -> 22640), slot 11 MarkPathIDByRequestOnly (B3840 -> 1E0F0), slot 14 AddPackFile (B3858 -> 12410), and the map pak path 117C0 (reached through slot 7);
- addon (GMA) index changes: 479C0 (file added to index), mount entry points 4CC30 / 4BBB0 / 4DC30, unmount 4F4A0 / 4E6F0 / 4F3F0 / 4F7E0, UpdateModPath 4F8B0;
- every layer-1 invalidation event (game writes, remove/rename/mkdir, watcher events).
An alternative that needs no hook on the read path: register CMemoryFileBacking entries with length -1 through RegisterMemoryFile (slot 107, B3B40 -> 21A30) and remove them with UnregisterMemoryFile (slot 104, B3B28 -> 1CB30); the game then returns NULL at 1F4E7 by itself. It only covers pathID NULL/"GAME", needs objects allocated with the game allocator and the game's own vtable (B0E20), and invalidation means unregistering every entry, so the detour with a generation counter is cleaner.

Both layers must be thread-safe (Open is called from worker threads): reader/writer lock or lock-free table, and the vtable entry swapped with one atomic pointer write after checking the expected original pointer (guards against a game update moving RVAs).

Before building: measure on paralake_v6 how many loose folders are walked (L), how many Open/FileExists/GetFileTime calls miss per frame and during load, and the time inside the sites listed in timing_sites. If misses are rare outside loading, layer 1 alone is enough.

### Risks
- Nothing here was timed: the 2*L failed-open count is from disassembly; whether it is a real frame-time or load-time cost on the user's server is unknown until measured in-game. L and N for the real install were not read.
- Stale negative entry = content silently missing (error models, missing textures/sounds, Lua include failures). Sources: files written by something that bypasses the game file system (Steam client, user copying addons while running, binary modules, sqlite). The directory watcher is asynchronous and can overflow, so there is a short window where a new file is still reported absent.
- Junctioned or symlinked addon folders (common for development): ReadDirectoryChangesW on the parent does not report changes inside the link target. Such folders must be excluded from caching or watched at their real path.
- Windows name semantics: case folding for non-ASCII names, 8.3 short names ('~'), trailing dots/spaces, long paths. Anything not plain ASCII must fall through to the original or the cache can wrongly report a file absent.
- Positive results must never be shortcut: FS_fopen's native CreateFileA uses share-read only and falls back to CRT fopen; a file that fails the first and passes the second is still openable. The cache may only answer 'absent'.
- Layer 2 depends on catching every mutation of the search-path list and the addon index. The addon mount/unmount functions were located by their log strings; I did not trace every writer of the index, so a missed path would leave stale misses. The slot names 7-17 follow the public IFileSystem order and were only partly confirmed by behaviour.
- The meaning of the search-path byte flag at +0x12 that gates the addon fallback in the open path was not identified (likely 'overlay GMA content here'); layer 1 does not depend on it, layer 2 does not either, but any design that skips whole search paths would.
- The memory-file negative route (length -1) hides a name from all search paths for NULL/GAME opens and its lifetime is refcounted by the game; fabricated backings must use the game's allocator and vtable or the game will free them wrongly. Who inside the game already registers such entries was not traced (sub_1AE90 creates them, called through a function pointer).
- All RVAs are for the currently installed filesystem_stdio.dll; a game update moves them. The patcher must verify the expected vtable pointers / prologue bytes before writing and disable itself on mismatch.
- Open is called from several threads; a cache without correct locking, or a non-atomic hook install while workers are running, can crash or corrupt lookups.
- Layer 1 does not remove the fixed per-Open overhead (lock, copying all N search paths with interlocked inc/dec, quadratic de-dup, per-folder string work). If N is in the hundreds this may remain visible; only layer 2 removes it.

### Verified functions
- filesystem_stdio DF980: Global CFileSystem_Stdio object; main vtable B37E8 at +0, IBaseFileSystem vtable B3C70 at +8
- filesystem_stdio 1EEE0: IBaseFileSystem::Open (B3C70 slot 2): thunk to main slot 69 with flags=0
- filesystem_stdio 1EF10: OpenEx (main slot 69): validates name, calls 1FD00, then OpenForRead 1F300 (call at 1F06A) or OpenForWrite 1FA60 (call at 1F08A)
- filesystem_stdio 1F300: OpenForRead: FixUpPath, memory-file hash check, absolute-path branch, search-path iterator loop
- filesystem_stdio 1F35B: Memory-file shortcut inside OpenForRead: taken when pathID is NULL or equals "GAME"; length -1 entry returns NULL at 1F4E7
- filesystem_stdio 21A30: RegisterMemoryFile (main slot 107, +358h): inserts backing keyed by its name pointer at +20h into table fs+3B0h
- filesystem_stdio 1CB30: UnregisterMemoryFile (main slot 104, +340h)
- filesystem_stdio FD10: Search-path iterator constructor: locks fs+48h, copies entire list via 13EE0, resolves path-ID symbol
- filesystem_stdio 13EE0: Copies every search-path node (stride 38h, next index at +32h) and does lock inc on each pack/VPK refcount
- filesystem_stdio 19E30: Iterator GetNext: pack/non-pack filter, path-ID match, linear de-dup by store id
- filesystem_stdio 15270: FindFileInSearchPath: pack ([sp+20h] virtual +10h at 152A6), VPK ([sp+28h] -> 6EE50 at 15345), loose (-> 1AC90 at 154EC)
- filesystem_stdio 1AC90: Loose-file open: path check 1CFB0, Trace_FOpen 24050 (call at 1ACF2), then addon fallback 4B200 (call at 1ADF3) gated by searchpath byte +12h
- filesystem_stdio 24050: Trace_FOpen: FixUpPath (slot 124), check 13D70, virtual FS_fopen via [vtbl+3E8h] at 240BC, registers open file under lock fs+3D0h
- filesystem_stdio 28C50: FS_fopen (main slot 125): UNC reject, '~' -> GetLongPathNameA, native path 28E30 when mode=="rb" and filesystem_native!=0, then falls through to CRT fopen 87F40 on failure
- filesystem_stdio 28E30: CWin32ReadOnlyFile open: exactly one CreateFileA on failure (29044 unbuffered or 290B8 buffered); two handles + GetFileSizeEx on success when unbuffered
- filesystem_stdio 149F0: Per-search-path file time: pack ContainsFile, VPK returns 0, loose -> virtual FS_stat [vtbl+450h] at 14AAE, then addon 4B290 at 14B0E
- filesystem_stdio 29A20: FS_stat (main slot 138): FixUpPath + one GetFileAttributesExA (call at 29A68), returns -1 on failure
- filesystem_stdio 14B80: FileExists (B3C70 slot 10): Open("rb") + Close; on miss asks addon object (main slot 114 -> fs+4D0h) by relative name
- filesystem_stdio 23BB0: Size(name, pathID) (B3C70 slot 6): Open + Size(handle) + Close
- filesystem_stdio 4AB70: GMod addon (GMA) layer GetFile: normalize path, std::map directory then file lookup, no OS call seen
- filesystem_stdio 124A0: AddSearchPath body (main slot 7 thunk 12480): .bsp -> 117C0, .vpk -> 128C0, else adds a loose-folder node; store id counter at D70D0
- filesystem_stdio 1FA60: OpenForWrite: resolves write path (1A8D0) and opens through the same Trace_FOpen 24050 / FS_fopen slot
- filesystem_stdio 479C0: Addon index file insert (duplicate-file check)
- filesystem_stdio 4F4A0: Addon unmount (also 4E6F0, 4F3F0, 4F7E0 for other unmount variants; 4CC30 / 4BBB0 / 4DC30 mount variants)

### Worth timing
- filesystem_stdio | vtable slot B3C80 (IBaseFileSystem slot 2) | target 1EEE0 | Open thunk: count and time all opens
- filesystem_stdio | vtable slot B3CC0 (IBaseFileSystem slot 10) | target 14B80 | FileExists (already has VProf scope CBaseFileSystem::FileExists, group FileSystem)
- filesystem_stdio | vtable slot B3CD8 (IBaseFileSystem slot 13) | target 19A40 | GetFileTime (VProf scope CBaseFileSystem::GetFileTime)
- filesystem_stdio | vtable slot B3CE0 (IBaseFileSystem slot 14) | target 20C10 | ReadFile
- filesystem_stdio | vtable slot B3CA0 (IBaseFileSystem slot 6) | target 23BB0 | Size(name) = Open+Size+Close (VProf scope CBaseFileSystem::Size)
- filesystem_stdio | vtable slot B3A10 (main slot 69) | target 1EF10 | OpenEx (VProf scope CBaseFileSystem::Open)
- filesystem_stdio | call at 1F06A | target 1F300 | OpenForRead: whole read lookup; NULL return = miss, gives miss rate and miss cost
- filesystem_stdio | call at 1F894 | target FD10 | search-path iterator ctor: lock + copy of all N search paths per Open
- filesystem_stdio | call at 1F948 | target 15270 | FindFileInSearchPath: one call per search path tried; calls per Open = paths walked
- filesystem_stdio | call at 15345 | target 6EE50 | VPK lookup per VPK search path
- filesystem_stdio | call at 152A6 (indirect [rax+10h]) | target pack-file virtual open | zip/BSP pak lookup per pack search path
- filesystem_stdio | call at 154EC | target 1AC90 | loose-folder open attempt per loose search path
- filesystem_stdio | call at 1ACF2 | target 24050 | Trace_FOpen inside loose open
- filesystem_stdio | call at 240BC (indirect [r10+3E8h]) / vtable slot B3BD0 (main slot 125) | target 28C50 | FS_fopen: proposed layer-1 hook point; time and count NULL returns
- filesystem_stdio | call at 28D2A | target 28E30 | native read-only open (first failed probe)
- filesystem_stdio | call at 29044 (IAT AF000) | target kernel32!CreateFileA | unbuffered CreateFileA
- filesystem_stdio | call at 290B8 (IAT AF000) | target kernel32!CreateFileA | buffered CreateFileA
- filesystem_stdio | call at 28DA1 | target 87F40 | CRT fopen fallback (second failed probe, CreateFileW)
- filesystem_stdio | call at 1ADF3 | target 4B200 (-> 4AB70) | GMod addon/GMA lookup after a failed loose open
- filesystem_stdio | call at 19B3C | target 149F0 | per-search-path file time from GetFileTime
- filesystem_stdio | call at 14AAE (indirect [rax+450h]) / vtable slot B3C38 (main slot 138) | target 29A20 | FS_stat: proposed layer-1 hook point
- filesystem_stdio | call at 29A68 (IAT AF028) | target kernel32!GetFileAttributesExA | the stat syscall
- filesystem_stdio | call at 14B0E | target 4B290 | addon GetFileSize lookup after a failed stat
- filesystem_stdio | call at 14BE5 (indirect [rax+10h]) | target 1EEE0 | Open issued by FileExists
- filesystem_stdio | call at 14C70 (indirect [r8+68h]) | target addon object virtual | FileExists addon fallback by relative name
- filesystem_stdio | data: word at DF980+90h (list head), nodes at [DF980+80h] stride 38h, next index at +32h | n/a | read once to count search paths (N) and loose ones (node+20h and node+28h both zero)

## lua-alloc-vector
Read-only reverse engineering of lua_shared.dll and client.dll (both in garrysmod\bin\win64; client.dll is not in bin\win64 as the task text said). Nothing was edited, built or run in game.

(1) Allocator: the Lua states use LuaJIT's built-in lj_alloc, not tier0 g_pMemAlloc. luaL_newstate creates a private arena with VirtualAlloc and passes lj_alloc_f as the allocf. CLuaInterface::Init calls luaL_newstate, and nothing calls lua_setallocf afterwards.

(2) Vector/Angle creation: each Vector or Angle returned to Lua is ONE allocation, not two. It is a single 32-byte userdata (0x50 bytes with the GCudata header, an 88-byte lj_alloc small-bin chunk) with the 12 floats stored inline. There is no tier0 allocation, no string hashing, and no __gc finalizer on either class.

The cost per Vector is therefore mostly call overhead plus GC debt, not allocation. One push goes through about 14 control transfers, 6 of them indirect:
- NewUserdata virtual -> lua_newuserdata -> lj_udata_new -> lj_mem_realloc -> allocf -> lj_alloc_malloc, plus a memset call
- PushMetaTable virtual -> CLuaObject::Push in client.dll -> ReferencePush virtual -> lua_rawgeti
- SetMetaTable virtual -> lua_setmetatable -> index2adr

Exports used per push: lua_newuserdata, lua_rawgeti, lua_setmetatable.

client.dll does not call the ILuaBase PushVector/PushAngle virtuals for this. It has its own core at client 10AF20, reached from Push_Vector (14F880, 184 call sites) and Push_Angle (10C040, 70 call sites). Ten further inline NewUserdata(0x20) sequences exist; 150D7F is Vector __add, and the rest sit in the Vector/Angle library code range but were not individually named.

Pooling the memory would gain little, because lj_alloc small bins are already O(1) free lists. The cheaper native path is to collapse the metatable attach and the virtual chain; see the proposal. The actual saving is untested and should be measured first.


### Proposal
Measure first on paralake_v6: count calls per frame of client 10AF20 and of the lua_shared NewUserdata slot, and time 10AF20 inclusive. The collapse below removes roughly 9 of about 14 control transfers per Vector; that only matters at several thousand Vectors per frame. This estimate is inferred, not measured.

Stage 1: replace client 10AF20 as a whole function. It is a normal-ABI function (rcx = ILuaBase*, rdx = float*, r8d = type), so a plain detour works. Native body:
1. L = [lua+8]; p = lua_newuserdata(L, 0x20), calling the export directly. This keeps the GC check, gc.total accounting, stack growth and main-thread list linking exactly as today.
2. [p+0] = p+0x10; byte [p+8] = type; copy the 12 bytes to p+0x10.
3. Write the cached metatable GCtab* straight into GCudata.metatable, which is at p-0x10 (udata+0x20).

Step 3 replaces PushMetaTable, CLuaObject::Push, ReferencePush, lua_rawgeti, SetMetaTable, lua_setmetatable and index2adr. No GC barrier is needed: lj_udata_new marks the object with the current white, and no allocating call happens between creation and the store.

Metatable cache: resolve once on the game thread, per interface and type. Read CLuaObject* from [iface + 0x1B8 + type*8] and its ref from [obj+0x10]; then lua_rawgeti(L, LUA_REGISTRYINDEX, ref), lua_topointer, pop. On every call re-check the iface pointer, L, the object pointer and the ref (four loads and compares). On any mismatch or a null entry, fall through to the original function. Drop the cache when the state shuts down.

Stage 2 (optional): apply the same replacement to lua_shared vtable slots 49 and 48 (EE80 PushVector, E9F0 PushAngle), which binary modules and other DLLs use. The 10 inline sites in client.dll (Vector()/arithmetic, including __add at 150D7F) are not covered by stage 1. They could be covered by replacing the PushMetaTable slot (lua_shared 8DA68) with a function that recognises a fresh Vector/Angle udata on top of the stack (len 0x20, metatable null, [p] == p+0x10, type byte matches), attaches the metatable directly and returns false so the caller skips SetMetaTable. Only do this if measurement shows Lua-side Vector math dominates.

Stage 3 (pooling, not recommended up front): recycle 0x50-byte udata by replacing the userdata entry of gc_freefunc (lua_shared data 91200 -> 299C0) with a native LIFO push, and popping in the fast path. gc.total must still be adjusted exactly as lj_udata_free and lj_mem_realloc do, or GC pacing changes. Expected gain is small because lj_alloc small bins are already O(1) lists, and it does nothing for the real per-Vector cost: 0x50 bytes of GC debt and one more object to sweep.

All of this is native memory patching on the game thread; no Lua is injected, wrapped or replaced, and no game file is modified.

### Risks
- Nothing here was executed in game; the cost split (call overhead versus allocation versus GC) is inferred from the code, and the saving could be too small to matter at real Vector counts.
- Writing GCudata.metatable directly depends on offsets verified only for this build (lua_shared.dll 788296 bytes, client.dll 10167632 bytes, both dated Dec 5): payload at udata+0x30, metatable at +0x20, iface metatable array at +0x1B8, CLuaObject ref at +0x10. Gate on file size or a byte signature and disable on mismatch.
- A stale metatable pointer would corrupt the GC. The cached GCtab stays alive only while its registry ref does; if a ref is freed and the same number reused for another table, the pointer and ref compare would not notice. The state can also be destroyed and recreated on map change or disconnect, so the cache must be cleared on shutdown.
- Skipping the GC barrier is valid only while no allocating LuaJIT call sits between lua_newuserdata and the metatable store. Any later change that adds one could leave a black object pointing at a white table.
- Stage 1 covers client.dll only, and only the 10AF20 path. server.dll (which runs in single player and listen servers) and menusystem.dll have their own copies that were not examined, and the 10 inline sites in client.dll stay on the old path.
- The PushMetaTable-slot shortcut changes that virtual's meaning for one stack shape. A caller that wants the metatable pushed while a fresh metatable-less Vector is on top of the stack would get false instead. No such caller was looked for.
- Pooling keeps pointers into lj_alloc arenas that lua_close releases wholesale; a pool not emptied before state close hands out freed memory. Any drift in gc.total accounting changes GC pacing and can cause the spikes already noted for the userdata walk.
- The no-__gc conclusion comes from client.dll's static method tables. A Lua addon can still add __gc to the Vector or Angle metatable at runtime; the fast path still works then, since it creates the udata through lua_newuserdata, but pooling would not be safe without checking.
- All LuaJIT calls must stay on the game thread inside the binding's own call, as the earlier lua_sethook thread race showed.

### Verified functions
- lua_shared 1CE70: luaL_newstate (export): creates the lj_alloc arena, then lua_newstate(allocf = 26BF0, ud = arena), then stores 1D360 at g+0x148 (panic handler)
- lua_shared 26A00: lj_alloc_create: private arena for the Lua state
- lua_shared 26BF0: lj_alloc_f, the lua_Alloc used by every state
- lua_shared 271E0: lj_alloc_malloc small-bin path
- lua_shared AAD0: CLuaInterface::Init (vtable slot 55): the only caller of luaL_newstate
- lua_shared 8D8C8: CLuaInterface vtable start (ILuaBase layout)
- lua_shared E8D0: CLuaInterface::NewUserdata thunk
- lua_shared 18780: lua_newuserdata (export)
- lua_shared 299E0: lj_udata_new (GMod-modified)
- lua_shared 20410: lj_mem_realloc
- lua_shared 299C0: lj_udata_free
- lua_shared EE80: CLuaInterface::PushVector (slot 49, type 10); E9F0 PushAngle (slot 48, type 11) is byte-for-byte the same shape
- lua_shared EBC0: CLuaInterface::PushMetaTable(type)
- lua_shared F230: CLuaInterface::ReferencePush
- lua_shared 10920: CLuaInterface::SetMetaTable thunk -> lua_setmetatable (19350)
- client 10AF20: Core Vector/Angle push used by client.dll: (ILuaBase* lua, const float[3]* v, int type)
- client 14F880: Push_Vector(const Vector*) helper
- client 10C040: Push_Angle(const QAngle*) helper
- client AFD20: CLuaObject::Push (CLuaObject vtable 674640, slot 33 at 674748), called by PushMetaTable
- client 150D7F: One of 10 inline NewUserdata(0x20) vcall sites in client.dll (this one is inside Vector __add at 150D20)
- client 674428: "__gc" string: no finalizer is registered for the Vector or Angle classes
- client DA160: Example C binding returning a Vector (EyePos)

### Worth timing
- client:fn:10AF20 (function entry, inclusive) - core Vector/Angle push; count per frame and total time
- client:14F89D 10AF20 Push_Vector tail jump into core (jmp, not call)
- client:10C05D 10AF20 Push_Angle tail jump into core (jmp, not call)
- client:DA1AF 14F880 EyePos binding -> Push_Vector (sample direct call site)
- client:DA14F 10C040 EyeAngles binding -> Push_Angle (sample direct call site)
- client:10AF40 lua_shared:E8D0 core: vcall NewUserdata(0x20) (indirect, call [rax+88h])
- client:10AF69 lua_shared:EBC0 core: vcall PushMetaTable(type) (indirect, call [rax+1A0h])
- client:10AF7E lua_shared:10920 core: vcall SetMetaTable(-2) (indirect, call [rax+40h])
- lua_shared:vt:8D950 E8D0 NewUserdata slot - every userdata creation, all types
- lua_shared:vt:8DA68 EBC0 PushMetaTable slot - metatable fetch for every typed push
- lua_shared:vt:8D908 10920 SetMetaTable slot
- lua_shared:vt:8D9F0 F230 ReferencePush slot (lua_rawgeti on the registry)
- lua_shared:vt:8DA50 EE80 ILuaBase PushVector slot (modules and other DLLs)
- lua_shared:vt:8DA48 E9F0 ILuaBase PushAngle slot
- client:vt:674748 AFD20 CLuaObject::Push (called from PushMetaTable)
- lua_shared:1879E 1FDF0 lj_gc_step triggered from lua_newuserdata (GC debt paid at userdata creation)
- lua_shared:187D6 299E0 lj_udata_new from lua_newuserdata
- lua_shared:29A18 20410 lj_mem_realloc inside lj_udata_new (the single allocation)
- lua_shared:29A68 63FE0 memset of the payload inside lj_udata_new
- lua_shared:data:91200 299C0 gc_freefunc entry for userdata (lj_udata_free) - sweep-side cost per dead Vector
- client:150D7F lua_shared:E8D0 Vector __add inline NewUserdata(0x20) (indirect) - Lua-side vector math
- client:10C101 lua_shared:E8D0 inline NewUserdata(0x20) in the Angle library code range (indirect; function not identified)

## model-build
Static analysis only (nothing run in game, no files changed).

Main findings:
1. docs/loading-pipeline.md is wrong about datacache sub_13180. It is only the bookkeeping insert/remove in the (handle,type,block)->pending-load map under a mutex (SetAsyncInfoIndex). It does no waiting and no processing. Timers placed on the "13180 call sites" measure essentially nothing.
2. The real path is: getter -> loader (LoadHardwareData sub_F000 / LoadVertexData sub_F480 / anim sub_14620 / collision sub_14F65) -> file system async read (vtable +0x128; flags 1 async, 5 = blocking) -> sub_10DC0 (ProcessPendingAsync, main thread only) -> file system status poll (vtable +0x190; status 1 = still pending -> return 0) -> sub_10130 (ProcessDataIntoCache, switch on type) -> builders.
3. Hardware data build runs INSIDE that chain, on the game thread, in the same call that notices the read has finished: sub_10130 type 1 -> sub_B5E0 (version 7 + checksum check, LZMA-decompress of the .vtx, then studiorender LoadModel through vtable +0x50 at datacache B7FE). studiorender LoadModel = sub_63570: per LOD it calls sub_63100 (material lookup: materialsystem FindMaterial +0x238, group "Model textures"), sub_64940 (static mesh creation, "R_StudioCreateStaticMeshes (...)", which calls sub_64640 -> sub_63990 "Model Verts" mesh create/lock/fill and sub_64280 index/strip build), sub_60430. Vertex data: sub_10130 type 5 -> sub_B280 (checks, LZMA-decompress of the .vvd, fixups, cache insert).
4. There is no per-frame pump. With async on, a finished read is only picked up the next time some caller asks a getter again (or at FinishPendingLoads, which blocks on every pending read, or ProcessPendingAsyncs(type) which only polls). So the build lands in whichever frame first asks after the read is done, typically a draw call.
5. Getters return null while pending: GetHardwareData (sub_D380) returns 0 when LoadHardwareData returns false; LoadHardwareData first requires GetVertexData to be non-null, so mesh waits for vertexes. LoadVertexData returns the cache lookup (null until built).
6. Null handling by callers: all 12 engine call sites of GetHardwareData (+0x58) and all 3 of GetVertexData (+0x88) found through the engine's MDLCache global tolerate null (immediate test, a later test, or passed to studiorender's decal-list creation sub_7DC0 which tests for null). client.dll has two GetHardwareData sites (EFB19 in function EF8E0, 53B0DF in function 53AFC0) that store the pointer into a draw-info block without an immediate test; not resolved whether the consumer checks.
7. mod_forcedata (datacache ConVar 6E960, default "1", flag 2) does NOT force mesh data. It is read at one place only (sub_10130 at 1081F, studiohdr case): it calls GetVirtualModel (+0x78), GetAnimBlock (+0x70) for every anim block 1..n-1, then ProcessPendingAsyncs(3), which polls and does not wait. So it forces include models and animation blocks at model load; with anim async off each block read blocks, with anim async on they are only queued.
8. What forces mesh data at load is the engine: Studio_LoadModel (engine sub_123B10) gates on mod_touchalldata (7E5640, default "1", flag 0) and calls sub_122710, which calls GetVirtualModel and, if mod_forcetouchdata (7E56C0, default "1", flag 0) is set, MDLCache TouchAllData (+0x90 = datacache sub_13AB0): all include headers, all anim blocks, vertex data, hardware data. TouchAllData does not wait either; with async on it only starts the reads.

Conclusion: turning on mesh async (types 1/5) and anim async (type 3) through SetAsyncLoad looks safe on the engine side for null handling, with two unresolved client sites. It only moves the disk read off the game thread. Still on the game thread: studiohdr read in FindMDL, collision load, LZMA decompress of .vvd and .vtx, vertex fixups, studiorender LoadModel (mesh/index buffer fill and material lookups), plus material/texture loads. I could not measure shares statically; given the earlier capture showed little disk wait, my estimate is that roughly 80-95% of a model load's game-thread time remains, and it moves from load time into a gameplay frame (first draw after the read completes), which can make hitches more visible rather than less unless the build itself is also moved or spread.

### Proposal
1. Fix the timers first: drop the "datacache 13180 call sites" and time the sites in timing_sites instead (10DC0 -> 10130 split into B280, B5E0, and inside B5E0 the LoadModel call at B7FE; in studiorender the three per-LOD calls). That gives read vs decompress vs mesh build vs material lookup per model, on paralake_v6.
2. Measure with defaults before touching async. If, as expected, 10130 dominates and the +0x128 read is small, the built-in async flags are not worth enabling on their own.
3. If async is tried: enable only types 5 and 1 (mesh) and 3 (anims) through IMDLCache::SetAsyncLoad (vtable +0x108) on the game thread, never type 2 (collision). Expect the work to move from model load into the first draw after the read completes. Before shipping, resolve the two client sites (EF8E0, 53AFC0) for null handling and test ragdolls, model panels and decals on models.
4. The real win needs native work on what stays: the LZMA decompress of .vvd/.vtx (datacache 1EFB0 calls at B485 and B765) is pure CPU on a private buffer and is the cleanest piece to move to a worker (decompress ahead of time, hand the result to the existing code path); mesh buffer fill in studiorender (63990/64280) touches the render context and must stay on the game thread or be budgeted per frame. All of this is in-memory patching only; no Lua and no modified game files.
5. Update docs/loading-pipeline.md: 13180 is the pending-map insert; 10DC0/10130 are the processing functions; mod_forcedata forces include models and anim blocks only; mesh forcing comes from the engine's mod_touchalldata + mod_forcetouchdata.

### Risks
- With async on, getters return null until a later poll; two client.dll GetHardwareData sites (EFB19, 53B0DF) are not confirmed null-safe, and server.dll/other modules were not scanned.
- No per-frame pump exists: the mesh build runs in whichever frame first asks after the read finishes, so load-time cost becomes an in-game hitch (visible pop-in plus a spike) unless the build is also spread or moved.
- LoadHardwareData refuses to proceed until vertex data exists, so a model needs at least two polls (vertexes, then mesh); models stay invisible for several frames.
- ProcessPendingAsync must run on the main thread (returns -1 otherwise) and takes the cache mutex at +0xD0; calling getters or SetAsyncLoad from another thread is unsafe.
- Collision (type 2) must stay synchronous: physics creation at spawn expects the data; the engine loads it explicitly during model load (123D96).
- mod_forcedata=1 queues every anim block of a model at load; with anim async on that is many simultaneous async reads per model (and include models), which can flood the file system's async queue on large maps such as paralake_v6.
- FinishPendingLoads blocks on all pending reads at level transitions; with many queued async loads this can lengthen that stall.
- All RVAs are for the current December 2026 build; verify bytes before patching or hooking. Slot labels are inferred from behaviour.
- Vertex/hardware data that failed to load sets sticky flags (0x10 / 8) so the model never renders; an async read error would be permanent for that session where a blocking read would have reported at load.

### Verified functions
- datacache 13180: SetAsyncInfoIndex(handle,type,block,index): mutex + insert/remove in pending-load map; returns index. NOT a load processor (corrects docs/loading-pipeline.md)
- datacache D040: GetAsyncInfoIndex(handle,type,block)
- datacache 10DC0: ProcessPendingAsync(index): main-thread only; polls file system (+0x190), returns 0 if pending, else ProcessDataIntoCache then frees buffer (+0x2B0), returns 1
- datacache 10130: ProcessDataIntoCache(handle,type,...,data,size,valid): switch on type 0/1/2/3/5
- datacache B5E0: BuildHardwareData: vtx version==7 and checksum check, LZMA decompress (1EF90/1EF70/1EFB0), then studiorender LoadModel via [6F4B0] vtable +0x50 at B7FE, sets flag 1 (loaded) or 8 (no mesh), cache-notify at B83C
- datacache B280: Build and cache vertex data (.vvd): validation, LZMA decompress at B485, fixups, cache insert
- datacache F000: LoadHardwareData(handle): requires GetVertexData (+0x88) non-null first, starts .vtx read (+0x128, flags 1 or 5 from mod_load_mesh_async), SetAsyncInfoIndex, ProcessPendingAsync at F41B; returns false if pending
- datacache F480: LoadVertexData(studiohdr): starts .vvd read, ProcessPendingAsync at F750, returns cache lookup (null while pending); early-out if flag 0x10
- datacache D380: IMDLCache::GetHardwareData (vtable +0x58): returns null if test convars set, if flag 8, or if LoadHardwareData returns false
- datacache DD40: IMDLCache::GetVertexData (vtable +0x88): GetStudioHdr then secondary vtable +0x30 (cache get, else LoadVertexData via B870)
- datacache 10FA0: ProcessPendingAsyncs(type): main-thread, walks pending list, polls each of that type, stops at first not-ready; does not wait
- datacache C4B0: IMDLCache::FinishPendingLoads (vtable +0xE8): blocks on each pending read (file system +0x188) then processes all
- datacache 13AB0: IMDLCache::TouchAllData (vtable +0x90): include model headers, all anim blocks, vertex data, hardware data; no waiting
- datacache 1081F: Only reader of mod_forcedata (ConVar 6E960, default "1", flag 2): after studiohdr load calls +0x78 (GetVirtualModel), +0x70 (GetAnimBlock) for blocks 1..n-1, then ProcessPendingAsyncs(3)
- datacache 47238: CMDLCache IMDLCache vtable start (+0x50 GetStudioHdr D550, +0x58 GetHardwareData D380, +0x70 GetAnimBlock CE30, +0x78 GetVirtualModel DE00, +0x88 GetVertexData DD40, +0x90 TouchAllData 13AB0, +0xE8 FinishPendingLoads C4B0, +0x100 GetAsyncLoad D130, +0x108 SetAsyncLoad 133D0)
- studiorender 63570: IStudioRender::LoadModel(studiohdr, vtx data, hardware data out) - vtable slot +0x50 (slot address 91648, vtable start 915F8)
- studiorender 63100: Per-LOD material loading inside LoadModel: materialsystem FindMaterial (+0x238) for each texture/search path, error-material checks (+0x150)
- studiorender 64940: Static mesh creation per LOD (calls 60BE0 and 64640)
- studiorender 63990: Builds one mesh group's vertex buffer (create static mesh, lock, fill, unlock)
- studiorender 7DC0: Decal list creation target (IStudioRender +0x110): returns early when hardware data is null
- engine 123B10: Studio model load (called from the model loader sub_11D000, "Load of %s took %.3f msec"): FindMDL (+0x30) at 123BA9, collision GetVCollideEx (+0xF0) at 123D96, then touch-all gated by mod_touchalldata (ConVar 7E5640, default "1", flag 0)
- engine 122710: Touch model data: GetVirtualModel (+0x78), marks include models, and if mod_forcetouchdata (ConVar 7E56C0, default "1", flag 0) calls MDLCache TouchAllData (+0x90) at 12283E
- engine 101C6D: Engine call of FinishPendingLoads (+0xE8) at the start of a level transition/loading screen (function 101C10; callers include Host_NewGame, connect, load_game)
- engine DBD258: Engine global holding the MDLCache interface pointer; all GetHardwareData/GetVertexData call sites through it handle null

### Worth timing
- datacache | call at F41B -> 10DC0 | ProcessPendingAsync from LoadHardwareData (.vtx arrival: decompress + studiorender LoadModel)
- datacache | call at F750 -> 10DC0 | ProcessPendingAsync from LoadVertexData (.vvd arrival: decompress + fixups)
- datacache | call at 149A2 -> 10DC0 | ProcessPendingAsync from anim block loader
- datacache | call at 10F20 -> 10130 | ProcessDataIntoCache for types 1/2/5 (all game-thread build work for a finished read)
- datacache | call at 10F8F -> 10130 | ProcessDataIntoCache for anim blocks (type 3)
- datacache | call at 106C2 -> B5E0 | BuildHardwareData (vtx decompress + LoadModel)
- datacache | call at 101F7 -> B280 | Build and cache vertex data (vvd decompress + fixups)
- datacache | call at B7FE -> studiorender 63570 (indirect, [6F4B0] vtable +0x50) | studiorender LoadModel only
- datacache | call at B765 -> 1EFB0 | LZMA decompress of .vtx
- datacache | call at B485 -> 1EFB0 | LZMA decompress of .vvd
- datacache | call at F382 -> file system vtable +0x128 (indirect) | .vtx read (blocking when async off)
- datacache | call at F663 -> file system vtable +0x128 (indirect) | .vvd read (blocking when async off)
- datacache | call at 148BC -> file system vtable +0x128 (indirect) | anim block read
- datacache | vtable slot 47290 (+0x58) -> D380 | GetHardwareData (whole getter, includes polls)
- datacache | vtable slot 472C0 (+0x88) -> DD40 | GetVertexData
- datacache | vtable slot 472A8 (+0x70) -> CE30 | GetAnimBlock
- datacache | vtable slot 472C8 (+0x90) -> 13AB0 | TouchAllData (per-model forced load at engine model load)
- datacache | vtable slot 47320 (+0xE8) -> C4B0 | FinishPendingLoads (blocking drain)
- datacache | vtable slot 47268 (+0x30) -> C190 | FindMDL (studiohdr read, always synchronous; includes mod_forcedata anim/include forcing)
- studiorender | vtable slot 91648 (+0x50) -> 63570 | LoadModel
- studiorender | call at 636EC -> 63100 | LoadModel per-LOD material lookup
- studiorender | call at 6370B -> 64940 | LoadModel per-LOD static mesh creation (vertex/index buffers)
- studiorender | call at 63728 -> 60430 | LoadModel per-LOD post step
- studiorender | call at 64809 -> 63990 | vertex buffer build for one mesh group ("Model Verts")
- studiorender | call at 6483A -> 64280 | index/strip build for one mesh group
- studiorender | call at 632B3 -> materialsystem vtable +0x238 (indirect) | FindMaterial during LoadModel
- engine | call at 12283E -> datacache 13AB0 (indirect, +0x90) | TouchAllData from engine model load (mod_forcetouchdata)
- engine | call at 123D96 -> datacache vtable +0xF0 (indirect) | collision load at model load
- engine | call at 123BA9 -> datacache C190 (indirect, +0x30) | FindMDL at model load
- engine | call at 101C6D -> datacache C4B0 (indirect, +0xE8) | FinishPendingLoads at level transition

## Allocator review

Confirmed:
- **Push() failures are ignored: slot is lost for good and g_warmBytes stays inflated** (resource): Confirmed by source reading of C:\Users\Marcel\Documents\Projects\gthruster64\gthruster64\native\bigalloc.h; I could not refute it, but the impact is narrower than the claim states. Severity is low: a leak under commit exhaustion, no corruption.

What holds (source, verified):
- Push() (line 76-85) returns false when the 64 KiB MEM_COMMIT at line 80 fails, and all three callers (149, 169, 175) discard the result. g_classes is a zero-initialised global, so warmCap/coldCap start at 0 and the first push onto each stack needs a commit.
- Line 175, big class: fetch_add at 163 has already counted the 
- **After a second module instance is injected, allocator statistics stop and the log claims it is not installed** (minor): Confirmed by reading the code; I could not refute it. Nothing here depends on engine behaviour, so no binary check was needed.

Chain, all in C:\Users\Marcel\Documents\Projects\gthruster64\gthruster64\native:
- bigalloc.h Install() patches the tier0 vtable in place (InterlockedExchangePointer on vt[0..5], vt[8]). After build A installs, the vtable is still inside tier0 but vt[0/2/4/8] point into build A's DLL.
- Injector.cs:23-24 loads a content-hash-named copy, so a rebuilt build B is a separate module with its own bigalloc globals and g_bigAllocOn = false.
- gthruster64_dll.cpp:1257: in build B,
- **allocbench's realloc test never reaches HookRealloc's owned-block path (verified in tier0)** (wrong-behaviour): Confirmed; I could not refute it. This is a test-coverage and documentation defect, not a bug in HookRealloc itself.

**Code trace (C:\Users\Marcel\Documents\Projects\gthruster64\gthruster64\native\allocbench.cpp:110-124, bigalloc.h:207-219)**
- Step 1 is `EngineRealloc(nullptr, 100)`: HookRealloc line 209 calls HookAlloc(100), and 100 < MinSize, so it goes to g_origAlloc and returns an engine block.
- Every later step has a non-null pointer that is not ours, so line 210 returns g_origRealloc. Lines 211-218 can only run if the original Realloc returns a pointer inside our arena.

**Verified in t
- **Push() result ignored: a failed stack commit drops the slot and, on the warm path, permanently inflates g_warmBytes** (resource): Real, but low severity and narrower than claimed. It only fires when a 64 KiB VirtualAlloc(MEM_COMMIT) fails, i.e. at the system commit limit or a job memory limit. Nothing was built or run (read-only task, no game start, so nothing here was exercised on paralake_v6); the failure is constructed from the code, and no test in allocbench.cpp makes VirtualAlloc fail.

Verified in C:\Users\Marcel\Documents\Projects\gthruster64\gthruster64\native\bigalloc.h:
- Push (76-85) returns false without storing the index when the stack-chunk commit fails. All three callers (149, 169, 175) discard the result.
-
- **Warm budget is first-come with no aging: idle slots in unused classes pin all 64 MiB and hot big classes get no caching** (resource): Real as a code defect, but the claimed in-game trigger (paralake_v6 load) is contradicted by the only in-game log. I ran nothing and did not start the game; the conclusions come from reading the code and existing logs.

**Verified in the code (`C:\Users\Marcel\Documents\Projects\gthruster64\gthruster64\native\bigalloc.h`)**
- `g_warmBytes` is one global counter. It is decremented only at line 118 (same-class pop) and line 165 (undoing the failed add). Nothing ever moves a warm slot to cold.
- Once idle classes hold more than 64 MiB minus one slot, every big free takes lines 165-171 (decommit) an
- **Slots under 64 KiB are never returned: commit only ratchets up to the sum of per-class peaks** (resource): Verdict: the mechanism is real and I could not refute it. The size of the effect in a real load is unmeasured, so the out-of-memory scenario is possible but not demonstrated. Treat it as a medium-risk retention defect, not a proven crash.

**Verified in the code** (`C:\Users\Marcel\Documents\Projects\gthruster64\gthruster64\native\bigalloc.h`)
- **19 small classes:** `ClassSize` gives 2560 to 57344 bytes for classes 0-18; class 19 is 65536, which equals `BigSlot`.
- **No release path:** for these classes the only commit is the 1 MiB step at lines 127-136. The only `MEM_DECOMMIT` in the file is l
- **No test executes any failure path, and the budget test cannot detect g_warmBytes drift** (minor): Confirmed by reading the code; nothing was built or run, and nothing was started in the game (this step is read-only). It is a test-coverage gap, not a production bug by itself. One part of the claim is wrong and one is overstated.

**Confirmed: no failure path is ever executed**
- The only tests of bigalloc are `RunTests` in `C:\Users\Marcel\Documents\Projects\gthruster64\gthruster64\native\allocbench.cpp` (lines 87-170) and the round-trip block in `C:\Users\Marcel\Documents\Projects\gthruster64\gthruster64\native\selftest.cpp` (lines 189-218).
- Neither makes `VirtualAlloc` fail: there is no inj

Rejected after verification:
- Exact-fit slots with uncommitted neighbours turn benign engine over-reads and stale reads into access violations: Not confirmed: the allocator mechanism is as described, but I could not construct a failure, and the claim itself names no engine call site that over-reads. I did not search the binaries for one, so this is unproven, not disproven.

Verified by reading the code (C:\Users\Marcel\Documents\Projects\gt
- SRW class locks can hang the game at exit if a thread is terminated inside the allocator: Refuted: the claim's key premise ("an SRW lock ... has no shutdown handling, unlike the heap's critical section") is wrong on this machine's Windows build, so the exit scenario ends in process termination, not a zombie.

Verified in code (C:\Users\Marcel\Documents\Projects\gthruster64\gthruster64\nati
- Blocks of ours are no longer process-heap blocks: third-party frees that worked before would now crash (no call site found): Not a defect: I could not construct the failure, and the claim itself names no call site.

What I checked: I read C:\Users\Marcel\Documents\Projects\gthruster64\gthruster64\native\bigalloc.h only (HookAlloc/HookFree/HookRealloc/HookSize and Install). I did not re-run the binary tool for this entry, so
- Recycled blocks of 1 MiB and more now carry stale data where the Windows heap always returned zeroed pages: Verdict: the behaviour change is real and I confirmed it, but no failure can be constructed from it, so by the stated standard this is not a demonstrated defect. It is an optional hardening item.

Verified in the code (C:\Users\Marcel\Documents\Projects\gthruster64\gthruster64\native\bigalloc.h):
- Al

## Prior art

SCOPE NOTE: This step was web research only; nothing was run in the game.

Legend: [V] = confirmed from a source. [M] = from memory, not re-verified. "Applies" = usable by a client-side GMod x64 module that patches only in memory and never touches Lua.

## 1. Comparable mods: technique -> symptom -> applicability

**SSE Engine Fixes (Skyrim SE)** [V, from its shipped config file]
- Memory manager override: replaces the game's global allocator, scrap heap, Havok allocator, render-pass cache and Scaleform allocator with direct malloc/free backed by tbbmalloc (earlier jemalloc); optional replacement of imported CRT memory functions. Fixes allocator contention/stalls and hides fewer heap errors. Applies in principle: Source routes nearly all allocation through one tier0 allocator interface, but swapping it after startup needs an "who owns this block" check on free. Gain in GMod is unmeasured.
- Form caching: cache in front of the global form lookup table. Tree LOD reference caching: memoises a function whose cost grows with plugin count (frame drops). Applies as a pattern: memoise lookups whose cost scales with addon/entity count.
- MaxStdIO: raises the CRT open-file-handle limit. Applies only if GMod hits handle limits with many addons (unsure).
- INI setting collection speedup (startup with many plugins), safe exit. Pattern only.

**Buffout 4 (Fallout 4)** [V from user configs only; official page blocked]
- MemoryManager, SmallBlockAllocator, ScaleformAllocator: replace engine allocators with OS allocators. BSMTAManager described as "general rendering performance improvement". Same applicability as above. A BSTextureStreamer heap patch exists as far as I recall [M].

**New Vegas Tick Fix / Stutter Remover / Heap Replacer**
- NVTF [V, README]: replaces GetTickCount with QueryPerformanceCounter (coarse ~15.6 ms / 64 Hz timer caused microstutter); dynamic FPS delta for high frame rates; critical-section spin-count tweaking; "optimization of heavy functions"; fast exit; DXGI flip model in windowed mode. D3D9Ex / default-pool texture options exist per user reports [V, anecdotal]; details [M].
- NVSR [V names, M mechanics]: hooks critical sections (modes: vanilla / fair / staggered / suppressed / prioritise main thread, per-section spin counts), hashtable overrides (resizing undersized tables), heap replacement, FPS management, "64 Hz fix". Known to break on Windows 10 for the light critical section hook.
- NV Heap Replacer [V]: replaces the old heap; "quite large" gains with heavy mods.
- Applies: timer precision and spin-count tuning are plain Win32 and need no Lua. Whether Source x64 still uses a coarse timer anywhere on the frame path is unverified.

**GTA IV FusionFix** [V, README]
- Stops pinning the main thread to CPU core 0 -> fewer stutters while driving.
- Loader continues as soon as data is read instead of sleeping between polls -> shorter hitches on area loads.
- Shader precompilation before the menu -> removes first-use effect stutter.
- Streaming budget tied to free address space; system-memory texture copies moved out of the game's address space (32-bit specific, not relevant to x64).
- Frame limiter; timers corrected for high FPS; optional DXVK / D3D9On12 backend.
- Applies: affinity check, removing sleep-poll waits in loaders, and pre-warming are all directly transferable ideas.

**DSFix (Dark Souls PTDE)** [V]
- Proxy DLL (first d3d9.dll, later dinput8.dll) intercepting D3D9 calls: render-target resolution override, texture override by hash, FPS unlock done by scanning the binary for patch addresses. Applies as method (signature scanning to survive game updates; proxy DLL as an alternative entry point), not as a stutter fix.

**Special K**
- Frame limiter wrapped around Present; Latent Sync (VSync-off scanline-timed limiter, D3D9/11/12/GL; not in DWM-composed windowed modes) [V].
- Timer work [V, release notes]: uses ZwSetTimerResolution, upgrades low-resolution waitable timers created by the game to high-resolution on Windows 10+, 0.5 ms resolution.
- Flip-model swapchain override, waitable swapchains [V]. D3D11 texture cache (keeps textures a game repeatedly re-creates) [V it exists; D3D11 only as far as I know, M].
- Applies: limiter/timer precision yes. Texture cache no (D3D9, different problem).

**Sodium / Lithium (Minecraft)** [V, high level]
- Sodium: multithreaded chunk meshing with frame-rate-independent scheduling and effort estimation, upload limiting per frame by size estimate, combined draw commands, per-region caches. Lithium: sleeping inactive tickers (hoppers, furnaces), lookup tables, cached pathing nodes, allocation avoidance, all behaviour-preserving and individually toggleable.
- Applies as design rules only: budget work per frame, skip idle work, every patch individually switchable.

## 2. Source / Garry's Mod specific

- **HolyLib filesystem search cache** [V, README]: once a file is found, its search path is remembered and tried first. Measured by the author: 1000 x file.Exists with 101 legacy addons went from 1.907 s to 0.036 s (~53x). Limitation stated by the author: a file that does not exist still walks every search path. Server-side module, optimizations not implemented on Windows 32-bit. Also fixes duplicated gamemode paths and skips invalid Lua include paths. Applies: the concept is engine-level and Lua-free; needs own Windows x64 hooks.
- **Why addons make lookups slow** [V, garry.net + Facepunch wiki]: each mounted folder addon is another search path and every lookup walks them; .gma addons use an in-memory filename tree and are much cheaper. With filesystem_native on, Windows tries to open each file twice per search path (native read-only file, then stdio); the wiki's small benchmark favoured filesystem_native 0 (0.024 s vs 0.030 s per 100 opens, no addons).
- **HolyLib other** [V]: thread pool fix (ExecuteToPriority called SuspendExecution with no jobs; "huge" speedup mounting legacy addons; already merged into GMod), faster cvar find, faster physics-object validity check, trimmed datapack path lists to help client filesystem, faster vprof, sigsegv-derived network transmit optimizations (server only).
- **Garry's 2012 optimisation post** [V]: profiled with timedemo + vprof + Very Sleepy; 127 -> 157 FPS from cheaper userdata type checks, entity handle storage, and caching a function called ~50x more often than needed. Moving hooks to C++ was slower and reverted.
- **GMod July 2024 update** [V]: the mod_load_*_async convars were hidden because enabling them is linked to a game hang; Matrix memory management changed to reduce GC stutter; spawnicon lookup avoids regenerating icons.
- **mastercomfig (TF2)** [V, gists]: async mesh/anim/vcollide loading set to 1, mat_queue_mode 2 (with crash caveat), mat_forcemanagedtextureintohardware trade-off (0 = more FPS but possible stutter). Config only. The separate "tf2-patches" source project should be avoided; I believe it derives from leaked code [M].
- **CS:GO texture streaming (May 2020)** [V]: defers loading high-resolution textures until needed for rendering; lowers memory and load time, textures may pop in on slow disks. Not present in GMod's branch; reimplementing it by memory patching is a large job.
- **vphysics_jolt (Volt)** [V]: full replacement of the physics DLL with Jolt; needs GMod-specific builds; no benchmarks found. Not an in-memory patch.
- **gm_asyncio**: not found. Closest is gm_async_write (Lua-facing async file writes), not applicable under the no-Lua rule. sourcepp is a file-format parsing library, not a performance mod [M]. L4D2 async loading: no usable source found.

## 3. Ranked: 8 most promising for GMod stutter

1. **Search-path result cache plus a negative cache** for file open/exists/time, invalidated on mount/unmount and on writes. Best evidence of all (53x), and the negative cache covers the case HolyLib leaves slow. Addon-heavy servers are exactly this workload.
2. **Remove the double open per search path** (the filesystem_native behaviour). Cheapest item; try the convar first, then patch.
3. **Profile-driven memoisation of hot engine lookups** whose cost scales with addons/entities (the Engine Fixes form cache / Garry's 50x over-call pattern). Use VProf to pick targets.
4. **Timer and frame limiter precision**: high-resolution waitable timers, 0.5-1 ms timer resolution, accurate fps_max wait. Pure Win32, low risk. Benefit depends on whether the engine's limiter is currently imprecise (unverified).
5. **I/O pre-warming on a worker thread**: when a model/material name first appears, read its files into the OS cache off-thread without touching engine state, so the main-thread load does not block on disk. My inference from FusionFix prewarming and CS:GO streaming, untested. Do not enable the engine's own async model loading; Facepunch tied it to hangs.
6. **Allocator replacement** behind tier0's allocator interface (mimalloc/tbbmalloc). Proven in Bethesda games; gain in GMod x64 unknown, moderate risk. Measure allocator time and lock contention first.
7. **Lock contention tuning**: spin counts on the hottest critical sections found by contention profiling (NVSR/NVTF approach). Unknown gain; NVSR shows it can break on newer Windows.
8. **Main-thread scheduling and loader waits**: verify the main thread is not pinned to core 0 and replace sleep-polling waits in loaders (FusionFix). Small but cheap to check.

Lower value: D3D9Ex/flip model (Source already uses D3D9Ex by default as far as I know [M]; must hook before device creation), CS:GO-style texture streaming, draw-call batching.

## Sources
- https://github.com/RaphaelIT7/gmod-holylib
- https://github.com/aers/EngineFixesSkyrim64 (config file EngineFixes.toml)
- https://github.com/carxt/New-Vegas-Tick-Fix
- https://github.com/ThirteenAG/GTAIV.EFLC.FusionFix
- https://wiki.special-k.info/en/SpecialK/Tools
- https://forums.blurbusters.com/viewtopic.php?p=78884
- https://wiki.facepunch.com/gmod/Filesystem
- https://garry.net/posts/more-stuff-i-did
- https://garry.net/posts/optimising-gmod
- https://gmod.facepunch.com/news/july-2024-update
- https://gist.github.com/mastercoms/95d2bfc5ebddd50a62ec37db6033a327
- https://www.nexusmods.com/newvegas/mods/34832 (NVSR), https://www.nexusmods.com/newvegas/mods/66537 (NVTF), https://www.nexusmods.com/fallout4/mods/64880 (Buffout 4) - pages blocked to fetch, cited via search snippets
- https://github.com/misyltoad/VPhysics-Jolt
- https://www.modrinth.com/mod/lithium/changelog, https://modrinth.com/project/Sodium
- https://devtrackers.gg/csgo/p/43839310-pre-release-notes-for-5-13-2020

## Results: lookup cache in the game (rp_paralake_city_v6, singleplayer)

Run C (cache off) and run D (cache on), game thread only, from the module's log
(docs/run-c-fileopens.log.txt, docs/run-d-lookupcache.log.txt):

| | Cache off | Cache on |
|---|---|---|
| File opens in the load window | 12,139 in 1,626 ms | 12,130 in 679 ms |
| Not-found opens right after spawn | 2,679 costing 604 ms | 28 costing 2 ms |
| Frames >= 30 ms in the 90 s after load | 11 + 140 + 35 | 2 + 2 + 0 |
| Disk probes during map load | not counted | 239,624 asked, 219,282 answered without a system call |

Not controlled: the game window was in the foreground in run C and in the background in
run D, and the not-found burst after spawn did not recur in D, so the hitch counts are
not a clean before/after. The per-open cost in the load window (0.134 ms -> 0.056 ms) is
the comparable figure. Not checked: whether anything looked wrong on screen.

## Reference tree study (9 Dec 2026)

The `sdk2013/` folder (the nillerusr source-engine tree) was read as a reference only.
Nothing from it is copied into this project and it is not committed. Every detail below
that a patch relies on was confirmed in the game's own binaries.

Confirmed in the game's binaries:

- **Lock sleep.** tier0 `CThreadFastMutex::Lock` (rva B8F0): after two spin phases of
  0x2000 tries it asks for the thread's priority (B9AB); above normal makes the final
  wait `Sleep(1)`, otherwise `Sleep(0)`. The module no longer raises the game thread.
  Two 90 s runs on rp_paralake_city_v6 (normal against above normal) both had 4 frames
  of 30 ms or more, so the change is based on the code, not on a measured difference.
- **Worker limit.** vstdlib `CThreadPool::Start` (rva 7B80): logical processors, halved
  when tier0 reports hyper-threading, minus one, cut to 3 (7BE0-7BF2). tier0 reports
  16 logical and no hyper-threading on the Ryzen 7 260; the live pool has 3 workers.
  `-threads N` is read in the one-argument start (rva 9A00). Not changed yet: what the
  pool's jobs cost per frame has not been measured.
- **No texture streaming.** The reference's low-resolution-first loader has no trace in
  the game's materialsystem.dll (none of its settings or file names).
- **Interface versions** match the reference for the file system, model cache, studio
  renderer, data cache and shader API; the material system is 080 against 081.

Leads from the reference, not yet confirmed in the binaries:

- File lookups on full paths copy the whole search-path list under a lock about three
  times per folder tried.
- The model cache may process finished loads once per host frame (the earlier binary
  reading found no such pump).
- Lookup-cache invalidation should also cover search-path changes, delete and rename.
- Allocator contract: the reported size is used as capacity; size of null means total
  heap use.

### Follow-up (same day)

- **Lookup cache invalidation.** RenameFile and CreateDirHierarchy (IFileSystem slots 16
  and 17, filesystem_stdio 227F0 and 13FB0) now drop every listing. A map load on
  rp_paralake_city_v6 caused 5 drops; 207,533 of 227,695 probes in the load window were
  still answered without a system call. Search-path changes and deletes need nothing:
  the cache is keyed on real folders and only ever answers "not there".
- **Allocator contract.** Checked against the list above: size of null and foreign
  blocks go to the engine, the reported size is the whole usable slot, and a failed
  allocation falls back to the engine. No change needed. The `memory` command's total
  does not count our blocks.
- **Self-test** loads a private copy of the module, so the options file in `dist` no
  longer changes what it installs.

## Map load measurements (10 Dec 2026, rp_paralake_city_v6)

The load frame is about 7.1 to 8.6 s on the game thread. From the timers and VProf:

| Part | Time | Notes |
|---|---|---|
| Textures, whole | 5.0 to 5.9 s | about 6,000 loads |
| of which file read + parse | 2.6 to 2.9 s | 17,006 reads, 2.1 to 2.4 s inside the read call |
| of which create on the GPU | 1.4 to 1.8 s | |
| File opens | 0.3 to 0.5 s | with the lookup cache on |
| Model builds, all kinds | 0.06 s | 7 builds; 0.05 s of it is material lookup |

- **Read volume.** The process reads 3,965 MB in 20,334 operations during the load
  frame. That is about 1.75 GB/s, so the time is bulk copying out of the file cache,
  not per-call overhead. `+filesystem_unbuffered_io 0` made no difference (2.4 s).
- **Models are not a target on this map.** Builds cost 58 ms in total and the cache
  already processes finished loads once per frame, so forcing builds at load would gain
  nothing measurable here. Models that first appear mid-game (other players on a
  server) are not covered by a single-player run.
- **What this means for textures.** Nearly 4 GB of texture data is read and uploaded
  at full resolution before the first frame, on a GPU that shares system memory.
  Loading three mip levels lower first would cut the bytes read and uploaded to about
  1/64, with full resolution brought in afterwards only for textures that are drawn.

## Low-resolution-first textures (10 Dec 2026)

Option `texture_lowres=1`, code in `gthruster64/native/texstream.h`. It uses the engine's
own per-texture size limit (word at CTexture+3Eh) and stock reloads; no texture data is
read or uploaded by our code.

- **At load:** the call to the mip-skip computation inside the file load (materialsystem
  3EFAA, calling 3C370) goes through our function, which gives eligible textures a limit
  of 128 pixels. Eligible: a plain file texture with mips, one frame, not a cubemap, not
  marked "keep full size", larger than the limit, with no engine limit already set.
- **When drawn:** CTexture::Bind (vtable slot 30) marks a small texture as wanted. At the
  start of each frame the game thread reloads wanted textures with the limit lifted, for
  at most 3 ms per frame.
- **Lifetime:** each tracked texture holds one engine reference until it is brought to
  full size or found unused (only our reference left) by a sweep every 30 s.

Measured on rp_paralake_city_v6 (one run each, same script):

| | Off | On |
|---|---|---|
| Load frame | 7.1 to 8.6 s | 3.8 s |
| Texture time in the load frame | 5.0 to 5.9 s | 1.9 s |
| File data read in the load frame | 3,965 MB | 1,832 MB |
| Textures started small | 0 | 5,255 of 6,221 |
| Brought to full size in 45 s of play | all at load | 317, 273 ms in total |

Not checked: a close visual comparison (one screenshot, taken with the menu open, looks
right); textures used without Bind; code that reads a texture's actual size right after
loading; a map change (the sweep released nothing in this run); behaviour on a server.
Hitch counts from this run are not comparable: the window was unfocused, which makes
the engine sleep 50 ms per frame.

## The user's own session (13 Dec 2026, listen server, models spawned by hand)

First measurement from real play instead of the empty test spot.

- **Frame time.** 29.9 ms per frame on the game thread over 30 s (about 20 to 24 ms
  while the window had focus). SwapBuffers is 0.4 ms, so the frame is limited by the
  game thread, not the GPU. Per frame: view render 13.6 ms (static props 5.1 ms across
  the main view and the 3D skybox, skybox view 3.5 ms in total, VGUI paint 1.8 ms),
  VGUI simulate with its Lua 3.1 ms, server 2.2 ms, physics 1.8 ms.
- **Spawn stutter.** 70 model builds cost 936 ms in 30 s. The hardware (mesh) build is
  923 ms of that over 23 models: 40 ms on average, 151 ms at worst. Inside it, mesh
  creation is 660 ms (up to 40 ms per call) and material lookup 262 ms (up to 68 ms).
  Vertex data is 13 ms. The worst frame of the session was 1,215 ms.
- **Capture flaw found.** With every frame at 20 ms the fixed 10 ms threshold logged
  ordinary frames and used up the 25 detailed reports per window, so the spawn frames
  themselves were not broken down. The threshold is now 2.5 times the usual frame.

## Second spawn session (13 Dec 2026)

- **Mesh build is CPU work, not waiting.** The material lock (where the game thread would
  wait for the render thread) took 0.3 ms in total over 2,563 calls. The hardware build
  spent 940 ms of 1,148 ms in the strip-group create+fill (studiorender 63990), and
  696 ms of that in the per-vertex function 5E500 (1.89 million calls across 8 models,
  about 236,000 vertices each). Strips and morph data cost nothing.
- **The timer made it worse.** A timer on a call made per vertex adds its own cost to
  every vertex; removed. Lesson: never time a call that runs per element.
- **Texture pop-in.** Starting textures at 128 pixels was plainly visible in play. The
  start size is now 512, so only textures of 1024 pixels and more start reduced.
- **Next check.** A one-shot probe logs whether the vertex pointers point into
  write-combined memory (a locked GPU buffer). If so, filling ordinary memory first and
  copying it in one pass is the likely fix.

## Staged model vertex fill (13 Dec 2026)

- **Measured cause.** The one-shot probe showed the vertex pointers of the model mesh
  build point into write-combined memory (protect 0x404): the engine writes each vertex
  in small scattered stores straight into a locked graphics buffer.
- **Change (`model_staging`).** The lock (studiorender 63AC9, mesh slot 90h) and unlock
  (63ED2, slot A8h) calls of the strip-group build are rewritten to call our hooks. After
  the lock, the descriptor's vertex pointers are moved into an ordinary buffer of the
  same layout; before the unlock it is copied into the graphics buffer in one pass and
  the pointers are put back. The descriptor layout is checked on every lock; a mesh that
  does not match is filled the stock way. No path leaves the fill without reaching the
  unlock (checked in the disassembly).
- **Checked offline:** the staged fill gives the same bytes as the stock fill, pointers
  are restored before the unlock, mismatched layouts fall back. Not yet run in game.

## Staged vertex fill, first in-game runs (13 Dec 2026, rp_paralake_city_v6, listen server)

- **It never staged a spawned model at first.** Run 1: 8,218 meshes staged during the map
  load, then 0 of 1,768 spawn-time meshes. Reject counters (run 2) showed every one
  failed "component outside vertex" on component 17 (user data): compression type 1
  (VERTEX_COMPRESSION_ON), stride 32, user-data pointer at offset 32.
- **Why.** With compressed vertices the tangent is packed into the normal: studiorender
  C6E0 ends with `or [normal], tangent` (reference: `CVertexBuilder::CompressedUserData`,
  combined UBYTE4 mode, whose own FIXME notes the read back from write-combined memory).
  The user-data element has no bytes and points one past the vertex; it is never written
  through. So compressed meshes paid a WC read-modify-write per vertex on top of the
  scattered stores.
- **Fix.** That one case (component 17, compression on, pointer exactly one stride along)
  keeps its original pointer; everything else is staged. Self-test covers the accepted
  case and three that must stay rejected.
- **Measured (spawning cars and props; different models per run, so per call):**

| | Stock fill (runs 1-2) | Staged (run 3, two 30 s windows) |
|---|---|---|
| Meshes staged | 0 of 4,389 | 3,013 of 3,013 |
| Mesh group create+fill, per call | 0.52 / 0.57 ms | 0.20 / 0.17 ms |
| Worst mesh group | 13.7 / 11.0 ms | 6.2 / 2.3 ms |
| Worst model hardware build | 150 / 190 ms | 50 / 49 ms |

  Fill into ordinary memory 127-140 ms per window for 2.4-2.6 million vertices; the copy
  into the GPU buffer 4.3-4.4 ms. The user reports spawn stutter as "barely noticeable".
  Still in the hardware build: material lookup about 185 ms per window (up to 19 ms per
  model) and mesh creation.
- **Takeover bug found.** When a newer module is injected, the lookup cache is not
  reinstalled: the new instance checks the file-system vtable before the old instance
  has put it back.

## Material lookup (15 Dec 2026, static reading and offline test)

Where a model's "load: model materials" time goes (studiorender 63100, materialsystem
FindMaterialEx 1B880, reached through FindMaterial 1B850 and vtable +3B8):

- **Per texture, per $cdmaterials path** until one is not the error material, with
  complain off; a texture missing from every path is asked again on every path with
  complain on (the reference's "go through the motions" second pass).
- **Found name** (already in the dictionary): copy, lower-case (CRT tolower for bytes
  >= 80h), strip extension, slashes, intern in the DLL-wide symbol table (string tree
  behind a critical section), walk the dictionary (RB tree keyed by "manually created"
  flag then symbol id, compared through a function pointer, one Links() call per level).
  About 0.5 to 0.75 us per call offline; more in game, where the symbol table is larger.
- **Name not in the dictionary:** a new KeyValues pair and LoadVMTFile (10210), which
  opens "materials/<name>.vmt" through every GAME search path. Missing: nothing is
  remembered (only the warning list when complain is on), so every later lookup of a
  missing name repeats the disk probe. Found: AddMaterial and PrecacheVars (CMaterial
  vtable +200h, 11050): shader init and every texture the material names, so the
  texture loads counted under "load: texture" run inside this.
- **In the 14 Dec log:** a 138 ms spawn frame had 81 ms of material lookup, of which
  17 ms texture download, about 11 ms file opens and 23 ms file reads (both also used by
  textures). The rest is .vmt parsing, shader init and the per-name work above; the new
  timers below split it.

Change (`material_cache`, `gthruster64/native/matcache.h`): a found name is answered
without the string work. The raw name maps to the symbol id it normalises to (learned
once with the DLL's own functions; ASCII names within the engine's 259-character limit
only); each call walks the live dictionary with the engine's comparison and returns the
node's GetQueueFriendlyVersion. Not found, or a node without a material: the engine's own
function runs through a trampoline. Nothing about the dictionary is stored, so reloads,
map changes and removed or duplicated materials need no invalidation. Offline (selftest):
256,172 lookups in many spellings, the dictionary changed three times under a warm cache,
same material and same virtual calls every time; found names about 2x faster per call.

Not done: a cache of missing names. It would skip the repeated .vmt probes, but a name can
appear on disk at any time (downloads, workshop mounts, files copied in), so it would not
give the engine's answer in every case.

New timers: "load: material .vmt read (find)" (the LoadVMTFile call at 1BAD5) and
"load: material precache (shader, textures)" (CMaterial vtable slot AE168).

## Steam callbacks and network messages: where their hitches go (2026-12-16)

Measured: game-thread stack samples of bench-20261216-054518 (0.2.27, public server), the part under
CSteam3Client::RunFrame (engine+A3870) and under CL_ReadPackets (engine+9C850), frames over the spike
threshold only. Sampled CPU time: waits are not in it, and time inside Windows file calls counts as one.

| Inside | RunFrame, 1,796 ms | CL_ReadPackets, 1,751 ms |
|---|---|---|
| Picture files made into materials: scaling | 816 | 415 |
| the same: PNG/JPG decoding | 172 | 309 |
| the same: texture download, material, rest | 138 | 236 |
| Model rebuild in game.MountGMA (client+D8610) | 574 | - |
| Lua itself (interpreter, compiled code, library) | 24 | 365 |
| Engine and client code outside Lua (entities, prediction) | 12 | 362 |
| Other functions called from Lua | 6 | 64 |
| Steam itself | 32 | 0 |
| File system outside the above | 23 | 0 |

File time, from the engine profiler in the hitch lines of the same run: RunFrame 171 ms in opens (111 ms of
it in 20 opens outside Lua, about 5.5 ms each) and 103 ms in reads, of 1,460 ms; CL_ReadPackets 42 ms in
opens and 99 ms in reads, of 1,191 ms. The two sources count different frames, so do not add them.

JSON, string conversion, net.Read* and decompression do not show up. In bench-20261215-170457 the
scaling was 1,641 of 2,642 ms in RunFrame; CL_ReadPackets loaded no pictures there.

`Material("x.png")` and `AddonMaterial` go to resources.dll 3EF0 -> 1F00. It decodes the file with
FreeImage, scales it to a power of two, and RegenerateTextureBits (2DF0) scales every mip level again
from that full picture. CResizeEngine (16FE0) does this in scalar doubles: 13200 along the rows, 17580
along the columns, weights from 12E40.

Change (`image_resize`, `gthruster64/native/imgresize.h`): the four calls of the two passes go to AVX2
versions on several threads, for 32-bit pictures; the rest stays with the game's functions. The sums are
formed in the same order, so the bytes are the same. Offline (selftest, the installed resources.dll):
266 pictures identical over six filters and four rounding modes; 1280x720 to 2048x1024 25-38 ms before,
5-8 ms now; its mip levels 84-114 ms before, 9-19 ms now (three runs on a busy machine).

Not done:
- Model rebuild after game.MountGMA: about 300 of the 574 ms build virtual models (datacache 18310,
  merging the animation lists of included models). Whether the same models are rebuilt after every
  mount is not measured. Keeping a result would need proof that no included file changed.
- Decoding on another thread: the name is known only when the script asks, and the script can read
  the material's size at once, so only the decoder itself could be made faster.
- The 20 slow opens in Steam callbacks: which file they open is not recorded (diag_file_opens=1 shows it).
- Spreading Steam callbacks over frames: the cost is inside single callbacks, so it would not shorten
  the worst frame, and it would change the frame in which scripts see the result.
