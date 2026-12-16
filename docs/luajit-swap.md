# Replacing GMod's LuaJIT with LuaJIT 2.1 (in memory)

## Why
GMod's `lua_shared.dll` reports "LuaJIT 2.1.0-beta3". Its trace recorder cannot compile `pairs()`/`next` traversal: the JIT monitor shows that most penalised positions are functions built around a `pairs` loop (`table.Merge`, `table.Copy`, the notification and halo hooks). The self-test reproduces the abort ("NYI bytecode"). Since almost all addon code uses `pairs`, it runs interpreted on every server. Current LuaJIT 2.1 compiles it.

Verified in this repo (`third_party/luajit`, commit `b82d612`, built by `native/build-luajit.cmd`): the same loop becomes a loop trace plus a side trace.

## What the game sees of Lua (verified in the installed binaries, 14 Dec 2026)
- No game module imports any `lua_shared.dll` export (import tables of engine, client, server and the rest).
- The engine gets Lua through one interface, `LUASHARED003`. Its factory is at lua_shared `14450` and returns the `CLuaShared` object at `B2C10`. `LUACONVARS001` is the only other interface.
- The C++ RTTI is intact, which gives these vtables:
  - `CLuaShared`, 19 slots, vtable `8FCF8`.
  - `CLuaInterface`, 131 slots (ILuaBase included), vtable `8D8C8`.
  - `CLuaConVars`, 8 slots, vtable `8D528`.
- Game bindings receive a raw `lua_State*` and read GMod's `ILuaBase*` at `lua_State+0x78`: 1814 `mov rcx,[rcx+78h]; mov rax,[rcx]; call [rax+..]` sites in client.dll. Standard LuaJIT GC64 `lua_State` ends at `+0x5C`.
- The lexer has GMod's keyword table with `continue` added. `!=`, `&&` and `||` appear as operator strings, so GMod's syntax extensions are in the parser.
- Compiled `gmcl_`/`gmsv_` modules link against the standard `lua_*` exports of lua_shared.

## Design
1. **The VM.** Our module statically links LuaJIT 2.1 (GC64). `lua_State` is padded so that GMod's `ILuaBase*` sits at `+0x78`. GMod's lexer and parser extensions are ported into `lj_lex.c`/`lj_parse.c` (`continue`, `!=`, `!`, `&&`, `||`, `//` and `/* */` comments), each checked against the original by differential tests.
2. **GMod's Lua layer on top of it.** (Changed in step 2: GMod's own layer is kept and its VM exports are redirected; see "Step 2 done".) Planned originally: New `CLuaShared`, `CLuaInterface` and `CLuaConVars` that match the vtable slots one for one:
   - the stack API;
   - GMod's userdata (`{void* data; uint8 type}`) and the type registry;
   - metatables and the references table;
   - error handling through `CLuaGameCallback`;
   - file loading and include;
   - the bit library and GMod's changes to base functions.

   Each slot is reverse-engineered from the original (`lua_shared`, Ghidra/REA) and documented next to its implementation.
3. **Early load, no file changes.** A launcher (`gthruster64.exe launch`) starts `gmod.exe` suspended and loads the module, which hooks `lua_shared!CreateInterface` in memory before the engine asks for `LUASHARED003`. The engine then only ever creates Lua states on the new VM. Switchable (`lua_vm=new|stock`) per launch: a running game cannot change VM.
4. **Binary modules.** Calls through the standard `lua_*` export names go to the new VM. The old exports are patched in memory to forward.
5. **Our existing Lua-side features.** The relink pass, JIT limits, GC timers and JIT monitor are moved onto the new VM's own structures (now from source, not offsets).

## Testing (offline first, as for every feature)
- **Differential self-test:** the same Lua chunks run in the original `lua_shared` (loaded as today) and in our VM, and their results, errors and stack effects are compared. This covers GMod syntax, every `CLuaInterface` slot, userdata and metatable behaviour, and error messages.
- **JIT check:** the GMod library functions that fail to compile today (`table.Merge`, `table.Copy`, …) are run hot in the new VM, and the test checks that they compile.
- **In game:** single player first, then large servers. Frame-time percentiles and the JIT monitor are compared against the stock VM in the same scenes.

## Risks
- Behaviour must match exactly. Any difference in GMod's layer breaks addons, hence one differential test per slot.
- VAC: replacing the VM is a far larger change than the current patches. Single player and own test setups only, until the VAC risk assessment the brief requires is done.
- Bytecode: GMod may load precompiled bytecode (for example `.lua` cache files). The bytecode format of LuaJIT 2.1 differs from beta3, so this needs checking. Any precompiled chunks the game loads must still load, or be compiled from source.

## Step 1 done: the VM (14 Dec 2026)
Changes to the vendored source (each marked `gthruster64:`; base commit in `third_party/luajit.commit`):
- `lj_obj.h`: `lua_State` gets `gmod_reserved[0x1C]` and `gmod_luabase`, so GMod's `ILuaBase*` sits at `+0x78`. The state is `0x80` bytes, as the stock VM allocates it (lua_shared `15BB0`).
- `lj_state.c`/`.h`: a new thread inherits `gmod_luabase` from its parent and calls the hook `lj_gmod_onthread`. This is what the stock VM's `stack_init` tail does (`14570`), which then calls vtable slot 50 of the interface.
- `lj_lex.c`: GMod's `//` line comments and `/* */` block comments. They don't nest, and an unterminated block runs to the end of the chunk without an error, as in the stock VM.
- FFI off, as in GMod: `native/luajit-msvcbuild.bat` is a copy of LuaJIT's MSVC script with `/DLUAJIT_DISABLE_FFI` and no DynASM `FFI` flag.

LuaJIT 2.1 already has `continue`, `!=`, `!`, `&&` and `||`, and they behave as in GMod (checked).

The standard libraries open the way the stock `luaL_openlibs` does (in step 1 through `native/gmodlibs.h`; since step 2 inside the vendored openers, so plain `luaL_openlibs` is GMod's):
- globals: no `io`, `dofile`, `load`, `loadfile`, `loadstring` or `require`;
- `os` keeps only `clock`, `date`, `difftime` and `time`;
- `package`: no `path`, `cpath`, `loadlib` or `searchpath`, and `preload` and `loaders` are empty;
- `string.gfind`, `math.mod`, and `jit.util` as a field, also in `package.loaded`;
- no `jit.security`.

`native/vmdiff.exe` (`build-luajit.cmd`, then `build-vmdiff.cmd`) runs 81 cases in both VMs: GMod syntax, comments, `continue`, errors and their messages, library keys, number formatting, `math.random` after a seed, `os.date`/`os.time`, coroutines, metatables. 0 differ, apart from these intended ones:
- `jit.version` names the real VM.
- Syntax that LuaJIT 2.1 accepts on top of GMod's: `continue` as a field or variable name, bitwise `&`/`|`, short `|x|` functions. Code that compiles in GMod means the same here; only code GMod rejects compiles.

JIT reach, measured with the same chunks in both VMs (10 rounds each, two runs):

| GMod pattern | stock | new |
|---|---|---|
| `table.Merge` (table.lua:85) | 0 traces, 88-103 ms | 16-21 traces, 69-75 ms (1.2-1.5x) |
| `table.Copy` (table.lua:28) | 0 traces, 117-120 ms | 11 traces, 95-104 ms (1.2x) |
| `pairs` hook loop with `continue` (notification.lua:151 style) | 0 traces, 22-23 ms | 5 traces, 8-9 ms (2.5-2.7x) |

Merge and Copy mostly allocate new tables, so the GC limits their gain.

## Step 2 done: GMod's layer on the new VM (14 Dec 2026)
**Audit (lua_shared, Ghidra/REA and a byte scan of `.pdata` ranges).** GMod's code (`CLuaShared`, `CLuaInterface`, `CLuaConVars`, `~4F00-15700`) reaches the VM only through the exported `lua_*`/`luaL_*` functions:
- no calls to non-exported LuaJIT internals;
- no inline TValue decoding (no 47-bit masks or tagged constants in GMod code; the VM region has 223);
- `CLuaInterface` slots are thin wrappers around the state at `this+8`.

So the rewrite keeps GMod's own interface code and moves the VM under it. The 145 function exports (all but `CreateInterface`, `GMOD_LoadBinaryModule` and `luaJIT_version_2_1_0_beta3`) are redirected to the statically linked LuaJIT 2.1. Binary modules that import these names land on the new VM too (step 4).

**GMod's VM changes**, found where the VM core calls GMod code or differs from LuaJIT 2.1.0-beta3, and ported under `LUAJIT_GMOD` (set in `native/luajit-msvcbuild.bat`; each place is marked `gthruster64:`; `src/lj_gmod.h` has the interface calls):

| Stock (rva) | Change | Ported in |
|---|---|---|
| `14570` from `stack_init` | a new thread copies `L+0x78` and calls `SetState(parent)` (slot 50) | `lj_state.c` |
| `14500` from `newproxy` | `SetState(L)`, then `PushUserType(NULL, 7)` (slot 53) instead of `lua_newuserdata(L, 0)` | `lib_base.c` |
| `14540` from `print` | output through `Msg("%.*s")` (slot 101) | `lib_base.c` |
| `14560` from `lj_udata_new` | at least 16 payload bytes, zero-filled | `lj_udata.c` |
| `19A40` `lua_typename(L, t, idx)` | for userdata with an index, the metatable's `MetaName`, else "UserData" | `lj_gmod.c` (`gmod_lua_typename`) |
| `17690` `luaL_newmetatable` | sets `MetaName` and `MetaID` | `lj_api.c` |
| `178E0` `luaL_newmetatable_type`, `19120` `lua_resume_real` | GMod-only exports | `lj_gmod.c` |
| `38FB0` `debug.getregistry` | returns a new empty table | `lib_debug.c` |
| number formatting | exact ties round away from zero (`%.1f` of 0.25 is "0.3") | `lj_strfmt_num.c` |
| library openers | GMod's library set (see step 1) | `lib_*.c` |

**Intended difference.** An error in `__gc`: GMod's VM (beta3) rethrows it into whatever code started the collection. In the offline test that crashed its error unwinder (`16BC0`, endless access violations). LuaJIT 2.1 reports it instead, through the `_VMEVENTS` registry table, as "ERROR in finalizer: …" in GMod's console (`Msg`). The extra registry key is the only visible difference.

**Redirect** (`native/luavm.h`, sites in `native/luavm_sites.h`):
- each export entry gets a 14-byte `jmp [rip]` to the new function;
- before anything is written, the CLuaShared vtable and the first 16 bytes of every site are checked against this build;
- the install is all-or-nothing and is refused while GMod has any Lua state (`CLuaShared+0x78..0x88`), because states cannot move between VMs;
- `Remove` restores every site, also only while no state exists.

Every export has at least 14 bytes before the next function. The only branches into those bytes come from other exports' bodies, which are unused once redirected.

**Differential test through GMod's code** (`native/vmslots.h`, part of `vmdiff.exe`):
- an interface object takes the real `CLuaInterface` vtable, with the state at `+8` and itself at `L+0x78`;
- 20 cases call the slots: stack, tables, `next`, references, `PushSpecial`, the Check* errors, `ThrowError`/`ArgError`, `Call`/`PCall`, typed userdata with `MetaName`/`MetaID`, `SetUserType`/`GetUserdata`, Vector/Angle, plus Lua using `newproxy`, coroutines and the library changes;
- each case runs on the stock VM, then on the new VM through the same exports after `Install`, then on the stock VM again after `Remove`;
- result: 0 of 20 differ, apart from the registry key above. The refusals (a live state, a site with other bytes) are tested too.

`CreateMetaTable` and `PushMetaTable` need GMod's object factory (slot 79), which the minimal interface object lacks. Their VM part (`luaL_newmetatable_type`) is tested through the export.

`vmdiff.exe` now runs 89 Lua cases (0 differ) and the 20 interface cases, and exits 0.

Not done yet at step 2: wiring the redirect into the module with an option, and loading early enough (step 3); the module's own Lua-side features on the new VM (step 5); bytecode; the VAC assessment.

## Step 3 done: launch and early install (14 Dec 2026)
**Option.** `lua_vm=1` in `gthruster-options.txt`, together with `gthruster64 launch [game arguments]`. Without the launch, the option only logs why it cannot apply, and the game keeps the stock VM.

**Launch** (`Injector.Launch`):
- starts `gmod_win64.exe` from the Steam library folder, suspended, in the game folder;
- loads the module with `LoadLibraryW` on a remote thread, which also runs the loader's process initialisation;
- then resumes the main thread.

Steam must be running. The game folder's own `steam_appid.txt` (4000) keeps the game in this process instead of a relaunch through Steam. `lua_shared.dll` is not a static import of the exe or the engine (checked: gmod_win64, launcher, engine, client, menusystem): the game loads it later with `LoadLibrary`.

**Early install** (`luavm::ArmOnLoad`, called from the module's DllMain when `lua_vm=1`):
- a loader notification (`LdrRegisterDllNotification`) installs the swap when `lua_shared.dll` is mapped, before its initialisation runs;
- at that point the checks read the image itself: the export table and the CLuaShared vtable in `.rdata` (slot 6 must be `GetLuaInterface`). They use no `GetProcAddress` and don't need CLuaShared's constructor;
- if it is too late (lua_shared already loaded), or a check fails, the stock VM stays, and the log says why.

**The module under the new VM** (`native/newvm.cpp`, so LuaJIT's headers stay out of the module's main file):
- `lua_shared`'s `lua_pcall` export points to a wrapper that runs the module's game-thread work (`PcallPre`), then the new VM's `lua_pcall`. This replaces the stock first-instruction patch.
- The hook and `__gc` check uses the new VM's own `hookmask` (`gmod_hookflags`).
- Off under the new VM, because they read beta3's structures by offset:
  - the userdata relink;
  - the GC call-site timers;
  - the JIT monitor (`diag_jit`).
- Still on:
  - the GC pause;
  - the JIT limits (accepted when `jit.opt.start` is the new VM's own function);
  - the profiler (through the exports);
  - every engine-side feature.
- A later copy of the module injected into the same game stays out. The VM lives in the copy that swapped it.

**Tests:**
- `vmdiff.exe` runs a child process that arms the notification, then loads `lua_shared.dll`. Checks:
  - the swap went in while the loader mapped it;
  - lua_shared's initialisation then wrote 1035 bytes of its `.data`, proof the swap came first;
  - it initialised normally;
  - all 89 cases through its exports equal the new VM.

  It also checks that arming is refused once `lua_shared` is loaded.
- `selftest.exe` has two new checks.
  - Child one loads a private copy of the module with `lua_vm=1` first, then `lua_shared`. Checks:
    - the log line;
    - the exports run LuaJIT 2.1 and give the stock results;
    - game-thread work runs through the new `lua_pcall`;
    - the native setup works, with the relink off.
  - Child two does what `launch` does: it is created suspended, the module is loaded into it from outside, then it resumes. Its `lua_shared` then runs the new VM.

Next: in-game test through `gthruster64 launch` (single player first); bytecode; the VAC assessment before any public server.

## Step 5 done: the module's Lua-side features inside the new VM (14 Dec 2026)
The three features that read beta3's structures by offset now live in the VM source, under `LUAJIT_GMOD` and marked `gthruster64:`. The module reads them through `lj_gmodapi.h` (plain C types) and `native/newvm.h`.

**Userdata off the finalizer walk** (the relink, rebuilt; replaced by two userdata lists on 15 Dec 2026, see step 1 of docs/lua-stability-plan.md):
- **The cost.** The atomic GC phase walks every userdata to find finalizers (`lj_gc_separateudata`). GMod's Vector/Angle make that walk the longest GC pause.
- **The move.** `lua_setmetatable` now moves a userdata to the ordinary object list when:
  - it is the newest userdata (so the unlink is O(1));
  - its metatable has no `__gc` key at all.

  The sweep still frees it. During the sweep the move keeps the sweep's cursor valid and whitens the object, as the sweep would. Every type without a `__gc` gets this, not only a list of GMod's types.
- **Watched metatables.** A metatable with a moved userdata is flagged (bit 0x80 of its `marked`, unused for tables). Two events set a recheck:
  - a new `__gc` key in a flagged metatable (`lj_tab_newkey`);
  - a moved userdata getting a metatable with a `__gc`.

  Before the next walk, every moved userdata whose metatable now has a `__gc` key goes back to the walk. Finalizers therefore run exactly as in the stock VM.
- **Switch.** On by default with `lua_vm=1`; `gc_udata_move=0` turns it off.

**GC phase timers.** The VM times its own atomic sub-phases:
- the remark, roots, gray-again, finalizer walk, finalizer marking and weak-table clearing;
- the whole atomic phase;
- string table resizes.

The results arrive through a hook the module sets. They count as sites in the module's existing GC summary and trace events. The weak-table and userdata-histogram reports read the VM's lists through its API, at the end of atomic. The `lua_shared` lines of `gthruster64-gc-sites.txt` are skipped (that code doesn't run); the engine sites are patched as before. Under the new VM the 30 s GC summary runs on the game thread.

**JIT monitor** (`diag_jit`):
- **Aborts.** `penalty_pc` reports each abort to a module hook as it happens. The report carries chunk, line, op, reason and the new penalty, or "blacklisted". This replaces reading the penalty cache by offset and walking back to the function header.
- **Counts.** Trace counts, limits and hotloop come from `jit_State`. `lj_trace_flushall` counts full flushes that dropped traces.
- **Hook reads.** Each hook pointer is read once per use, so the module can clear it from its own thread.

**Tests:**
- `vmdiff.exe` "step 5", run on both VMs through the C API:
  - The same userdata scenario runs in the stock VM and the new one:
    - 100000 userdata, every 50th with a `__gc` metatable and dropped, one in ten of the rest kept;
    - 100 switched to the `__gc` metatable after the move;
    - then `__gc` added to the plain metatable and everything dropped.

    Finalizer counts are equal: 2000, then 10100.
  - The new VM moved the 98100 userdata without a `__gc` and moved 10100 back. With the move off, nothing moved, and the heap ends the same.
  - The finalizer walk over 300000 live userdata: 4.4–5.2 M TSC ticks without the move, under 0.4 M with it (offline, warm caches; in game the walk took 30–57 ms).
  - Every atomic sub-phase is timed, and the weak tables are seen.
  - A closure in a loop (FNEW) gives 11 aborts at `=jitcase:2`, reason NYI bytecode, then a blacklist; `jit.flush()` counts as one flush.
- `selftest.exe`, new-VM child, through the module:
  - its GC timing installs 8 phase sites and patches nothing in `lua_shared`;
  - the log has the timed finalizer walk;
  - "relink (in the VM): 300000 userdata moved" for 300000 Vector-like userdata.

Not tested yet: any of it in the game.

## First in-game test: crash at world load, fixed (14 Dec 2026)
**What happened.** Started with `gthruster64 launch` and `lua_vm=1`. The swap went in before GMod's first Lua state, and the main menu ran on the new VM. Loading a map crashed: an access violation in `server.dll` +14986d.

**From GMod's minidump** (`garrysmod/crashes`, read with a small parser; module frames resolved through a map file of the same build):
- the parser allocated a string, which ran a GC step;
- the GC step ran a finalizer (`gc_finalize` → `lj_BC_FUNCC`);
- the finalizer was a `server.dll` binding, whose prologue reads `L+0x78` and calls `SetState(L)`;
- `L+0x78` was null.

The `lua_State` was not the main thread: the dispatch-table register put the main thread below it.

**Cause.** LuaJIT 2.1 runs `__gc` finalizers and VM event handlers on its own VM thread (`g->vmthref`), unlike beta3, which ran them on the running thread. The VM thread is created inside `luaL_newstate`, before GMod stores its `ILuaBase*` in the main thread (stock `aad0`: `SetState(L)`, then `L+0x78 = this`). So its `+0x78` stayed null.

**Fix** (`lj_gmod.h`: `gmod_vmthread_enter` / `gmod_vmthread_leave`, used in `gc_call_finalizer` and `lj_vmevent_call`):
- before the call, the VM thread gets the running thread's `ILuaBase*`;
- after it, the interface is set back to the running thread (the binding's `SetState` had pointed it at the VM thread). GMod's C++ code that set off the GC step then keeps using the right stack, as with beta3.

**Test.** vmslots case "__gc in a GMod binding": userdata with a C finalizer that runs GMod's prologue, collected from the main thread and from a coroutine.
- Before the fix: all 5 finalizers ran without an `ILuaBase*`.
- Now: the results equal the stock VM, 21 of 21 interface cases.

## Second in-game test: in game, Lua errors from table.insert, fixed (14 Dec 2026)
**What happened.** The map loaded and the game ran on the new VM. GMod's scripts then raised errors:
- `dcombobox.lua:143: table index is nil`;
- `undo.lua:357: bad argument #1 to 'WriteInt'`.

**Cause.** Both scripts use the result of `table.insert`. GMod's VM returns the position it inserted at; stock LuaJIT returns nothing. The step 2 audit missed it.

**Fix** (`lib_table.c`): `table.insert` returns the position. The JIT recorder (`lj_ffrecord.c`) returns it from compiled appends too.

**Tests added to vmdiff:**
- the return values of the standard libraries (table, base, string, math, coroutine, bit, os, debug), including hot insert loops that the JIT compiles;
- the names and types of everything in `_G`, `string`, `table`, `math`, `os`, `debug`, `coroutine`, `bit` and `package`.

Only `table.insert` differed. Now 124 of 124 cases are equal.

## JIT coverage: what still ends traces in GMod-style code (15 Dec 2026)
**Measuring it.** The VM reports every recorder event to a hook (`gmod_set_jitevent`, `lj_gmodapi.h`): each compiled trace with its link type, each abort with its reason (root and side traces), each C function call that was stitched, and each C call that ended a trace without stitching, with the reason and the place. `native/jitcov.exe` (`build-jitcov.cmd`) uses it. It builds a small GMod-like world in C:
- 448 entities, 48 of them players;
- GMod-style userdata (`{void* data; uint8 type}`) with C methods;
- `Vector` with a C `__index`, `__newindex` and C arithmetic, as in the game;
- `net`, `surface`, `sql` and `util.TraceLine` as C functions.

On top of it runs GMod's own Lua layer, in the shapes the game ships: the `Entity`/`Player` `__index` functions (`entity.lua`, `player.lua`), `IsValid` (`util.lua`), `hook.Call`/`hook.Run` (`hook.lua`, with `isstring` as a C function), and `timer`, `Color` and `draw.SimpleText`. Twelve workloads run for 600 frames each:
- think hooks, HUD paint, entity scan, entity fields, pairs over data, net send;
- `hook.Run` with varargs, vector math, timers, traces, sql and strings, NW writes.

Each runs three ways: interpreter (`jit.off`), the VM before these changes, and with them. The result values and a hash of every C call (name and arguments, in order) must be the same in all three. Three edge workloads check the changes themselves:
- varargs: 0 to 66 values, `nil` holes, `select`;
- C metamethods returning 0, 1 or 2 values, throwing inside `pcall`, or calling back into Lua;
- C results of 0 to 3 values feeding `f(c())`, `{c()}` and `return x, c()`, with a `jit.flush()` while running.

**Found (12 workloads, before the changes).**
- 37 aborts:
  - 17 LINNER: the `pairs` loops of `hook.Call` and `table.Count`, reached as inner loops;
  - 11 LLEAVE;
  - 9 NYIBC: 4 are the `v( ... )` VARG in `hook.Call`, 5 are FNEW (`timer.Simple(0, function() … end)`).
- 43 C calls stitched, as LuaJIT 2.1 does for a C function called from a Lua `CALL`.
- 16 C calls that ended a trace, and the rest of the loop then ran in the interpreter:
  - 8 C metamethods (`Vector.__index` for `pos.x`, `__add`, `__mul`): LuaJIT stitches only Lua calls;
  - 5 C results used as a variable number of values (`net.WriteString(ply:Nick())`, `table.insert(t, e:EntIndex())`, `f(c())`): a stitched trace cannot start at a `CALLM`;
  - 3 tail calls in a trace's base frame (`IsValid`'s `return isvalid(object)`).

**Changes** (vendored VM, all under `LUAJIT_GMOD`, marked `gthruster64:`, switch `jit_coverage`, mask `gmod_set_jitcov`):
1. **Varargs in a trace's base frame** (`lj_record.c`, `rec_varg`). `v( ... )`, `{...}` and `return ...` with the trace starting in the vararg function were NYI. The trace now specialises on the vararg count seen while recording. The guard compares the whole frame link, the same check LuaJIT already uses for fixed counts. Any other count leaves through the guard before the VARG does anything. Up to 8 varargs; above that it is NYI as before.
2. **Stitching around C metamethods** (`lj_ffrecord.c`, `recff_stitch_mm`; `vm_x64.dasc`, `cont_stitchra`/`cont_stitchnop`).
   - Covered: a C function called as a metamethod with LuaJIT's `cont_ra` or `cont_nop` continuation, from table get/set, global get/set, arithmetic, unary minus and length bytecode.
   - Its continuation frame moves up one slot, and the previous trace goes below it.
   - When the C function returns, the new continuation does exactly what `cont_ra`/`cont_nop` does: the first result (nil if none) goes to RA of the instruction that called the metamethod, or nothing is stored. It then links to the next trace, or starts it, the same way `cont_stitch` does.
   - Not covered: comparisons and concatenation (other continuations), which still end the trace.
3. **Stitching before a `*M` instruction** (`lj_ffrecord.c`, `lj_record.c`, `lj_dispatch.c`, `vm_x64.dasc`).
   - The stitched trace is recorded for the number of results the C function returned at the time and stores it (`GCtrace.gmod_mres`, the unused GC64 padding).
   - `cont_stitch` enters it only when `MULTRES` matches; otherwise the interpreter continues.
   - Its first snapshot covers the results, so an exit at the `*M` instruction restores them.

**Equivalence.** All 15 workloads give the same results and C-call hashes in the interpreter, the old VM and the new VM, with each change alone (mask 1, 2, 4) and all together. `vmdiff.exe` (124 cases, 21 interface cases, step 5, early install) and `selftest.exe` pass.

**After (12 workloads).**
- 15 aborts: 9 LINNER (the `hook.Call` loop as an inner loop), 5 FNEW, 1 LLEAVE.
- 113 stitches.
- One C call still ends a trace: the base-frame tail call.

**Timing.** This thread's CPU cycles, best of 9 runs, modes interleaved; the machine had other load. Unchanged workloads vary by about ±3%.

| Workload | interpreter | JIT before | JIT with the changes |
|---|---|---|---|
| hook.Run varargs | 114.9 | 121.6 | 101.0 (-17%) |
| HUD paint | 79.5 | 73.3 | 64.7 (-12%) |
| entity scan | 178.3 | 134.3 | 126.3 (-6%) |
| vector math | 552.8 | 531.5 | 504.7 (-5%) |
| sql and strings | 185.4 | 168.6 | 160.0 (-5%) |
| NW writes | 59.5 | 53.3 | 51.1 (-4%) |
| net send | 290.4 | 283.8 | 286.5 (+1%, noise) |
| all 12 | 2020.4 | 1761.8 | 1687.3 (-4.2%) |

The values are millions of cycles. The JIT's gain over the interpreter goes from 12.8% to 16.5%. The rest of the time is the C functions themselves: GMod's bindings, `lua_*` API calls and userdata allocation, which no trace removes. Stitching pays off where there is Lua work between C calls, and costs about as much as the interpreter where the C calls are back to back.

**Known edge, checked again on 16 Dec 2026.** A `select(i, ...)` loop called with very different vararg counts gets one side trace per count and value types. That is LuaJIT's own behaviour for varargs inside a trace, and its `maxside` parameter ends it at 100 side traces per root trace. With every count from 0 to 66 the loop built 77 to 125 traces and ran 5 times faster than the interpreter (24 seeds). The slow case noted before (about 100 side traces, slower than the interpreter, 1 run in 16) did not come back in 340 runs of the varargs edge workload: with the changes it always ended with 15 traces. What did happen, in 3 of 300 runs and only without the changes (`jit_coverage=0`, the unchanged recorder): the loop was blacklisted after repeated aborts and ran at interpreter speed. Nothing was changed.

**Not done.**
- `isstring`/`isnumber`/… as fast functions: they are `client.dll`/`server.dll` code. Replacing them would mean checking game code per build, and they stitch now.
- FNEW (closures): NYI in LuaJIT 2.1.
- The base-frame tail call: the C function would replace the trace's base frame.
- JIT parameters unchanged: no workload hit maxtrace, maxmcode or a flush with the module's limits (20000 traces, 64 MB). The `diag_jit` report now has one more line per 30 s: traces compiled and aborted, C calls stitched (and how many as metamethods), and C calls that ended a trace, by reason. It is the in-game measurement for tuning.

## The order of pairs() (16 Dec 2026)

`pairs()` gave string keys in another order in every game start. Lua does not define the order, but in GMod's VM it was always the same for the same insertions, on every computer, so an addon can depend on it without anyone having noticed.

**Cause.** Not the hash seed alone. Where a string key goes in a table is decided by `GCstr.sid`, and current LuaJIT 2.1 numbers strings as they are made, from a random start that changes every few strings (`LUAJIT_SECURITY_STRID`). GMod's 2.1.0-beta3 used the string's hash there, and that hash had no seed.

**Change** (`lj_str.c`, `lj_gmod.h`; switch `lua_pairs_order`, on): the sparse hash has no seed, which makes it beta3's, and it is the string's ID. Table code is unchanged, and the layout rules are still beta3's, so the order is the stock VM's.

**One exception, on purpose.** The hash reads at most 16 bytes of a string. In beta3 all keys that differ only elsewhere share one chain in a table: measured with a build that did only the above, 2000 model paths that differ in a number before `.mdl` cost 1,040 ns per lookup and 20000 cost 4,970 ns (2.5 ns with LuaJIT 2.1's IDs). So only the first 8 strings alive with the same hash get it as their ID; later ones get a hash of the whole string. Such tables do not iterate in the stock order, and their order can depend on which of the strings were made first. With that: 2.5 to 7.5 ns per lookup in every key shape tested (numbered names, SteamIDs, model, material and URL paths).

**Safety.** The seed protected string interning against chosen collisions. Interning still switches a chain that grows past 32 to the dense hash, which keeps its random seed, so a fixed sparse hash does not open that again (the sparse hash was easy to collide with any seed: it does not read most bytes). What a script can do again is fill one table with keys of the same ID, as in the stock game; it can also just loop. A server's Lua harms only a client that joined it.

**Tested** (`pairsorder.h`, in `vmdiff.exe`):
- 100 random programs that fill, empty and refill tables with string, number and boolean keys and table constructors iterate exactly as in the stock `lua_shared.dll`, and none does with the switch off.
- With the collector running 83 of 100 do: a removed key whose string was collected in between is a new string when it comes back and takes another place. That depends on when the collector ran, in the stock VM as well.
- Two fresh processes give the same order.
- The model path case stays fast.
- jitcov: 15 workloads give the same results; time within the noise of the machine (three alternating runs, -7% to +9%).

**Not matched.** `pairs(_G)`, `pairs(os)` and `pairs(jit)` in an empty state differ from stock in a few places, because the libraries register their functions in another order (`string`, `table`, `math`, `debug`, `coroutine`, `bit` and `package` are equal). Keys that are tables, functions or userdata are placed by address, in both VMs.
