# The material system recording shim (phase P1)

A replacement `materialsystem.dll` that loads the stock DLL under another name, serves the same interfaces
through proxies, forwards every call and records it into a binary trace. It exists to give the rewrite
(`docs/materialsystem-rewrite.md`) real call sequences: what the engine and the client call, with which
arguments, how often per frame, and how long each call takes. The trace is replayed against the new DLL later
in the way `native/conform/` replays filesystem traces.

Sources: `gthruster64/native/mshim/`. Build and self test: `gthruster64\native\build-msconform.cmd`.
Census of the variables the stock DLL registers: `docs/gmod-materialsystem-cvars.md`.

## 1. What the shim serves and what it records

| Interface (CreateInterface name) | Proxied | Slots | Recorded |
|---|---|---|---|
| IMaterialSystem (`VMaterialSystem080`) | yes | 147 | 124 typed slots, 5 hand-written, 18 (the internal ones) by slot number |
| IMatRenderContext (from `GetRenderContext`, slot 98) | yes, one proxy per context object | 236 | 184 typed, the other 52 by slot number |
| IMaterialSystemHardwareConfig (`MaterialSystemHardwareConfig012`, and `GetHardwareConfig`, slot 14) | yes | 78 | by slot number |
| IColorCorrectionSystem (`COLORCORRECTION_VERSION_1`) | yes | 29 | by slot number |
| IShaderSystem (`ShaderSystem002`) | yes | 7 | by slot number |
| IShaderDLL (`ShaderDLL004`) | yes | 6 | by slot number |
| the stub (`VMaterialSystemStub001`, primary 148 slots, second base 200 slots at +8) | yes | 348 | by slot number |
| `VMaterialSystemConfig002` | no, a plain data struct | | |
| `cvar` data export | copied to the stock DLL's own cell on every `CreateInterface` | | recorded when it changes |

Typed slots (`mstyped.inc`) record their arguments after the call returned (so a pointer the callee fills in shows
what it wrote), then the result. A slot that goes through a thunk (`msthunks.asm`) records its slot number and
the interface only: the thunk saves the argument registers, records, restores them and jumps to the stock slot, so
stack arguments, floating point arguments, struct returns and variadic calls pass unchanged. 308 slots are typed,
537 are thunked; the self test checks both kinds (`obj\ms\msconform.exe`).

Hand-written: `Connect` (slot 0: the engine's factory is replaced by a recording factory, so the DLL's requests for
other modules' interfaces are recorded as `Factory.Request` records), `BeginFrame` (slot 37: counts frames),
`GetHardwareConfig` (14) and `GetRenderContext` (98) (return proxies), `GetShaderFallback` (54: records the text
the stock DLL wrote, bounded by the length argument).

Not typed on purpose, with the reason in the header of `mstyped.inc`: IMaterialSystemInternal slots 129 to 146
(their names are inferred), context slots 89 and 90 to 98 (unused slots and `CreateMorph`, whose format type is not
known), 152 and 155 (a Vector by value), 179 to 182 (non-interactive mode), 188 and 189 (variadic `Printf`), 196
and 197 (GMod-only, argument shapes not read yet), 199 to 226 and 229 to 235 (internal and class-level slots).
Typing a slot later is one line in `mstyped.inc`; the signature must be right, a wrong one corrupts the call.

### Why objects are not proxied

`IMaterial`, `ITexture`, `IMesh`, `IMaterialVar` and the other objects the stock DLL returns are passed through
unchanged and recorded by identity (a handle) plus, for a returned `IMaterial*` or `ITexture*`, the name (slot 0)
and for a texture the mapping width and height (slots 1 and 2). A proxy object handed to the engine would be
dereferenced by stock code that expects its own fields (the engine and the shader DLL read them), and a thunk
cannot translate an argument. Proxies exist only for the objects the design needs: the material system, the
render contexts, the hardware config and the interfaces in the table above. Unwrapping arguments is not needed
for these because the stock DLL never receives a proxy back: the engine factory the shim passes to `Connect`
returns what the engine serves, except for the material system's own names, which the engine gets from the shim.

### KeyValues arguments

`CreateMaterial`, `FindProceduralMaterial` and `GetRecommendedConfigurationInfo` take a `KeyValues*`. When the
stock DLL's sha256 is `2f26f00671e6706a85d1fc9ebf96c3c2c8e6ba80d8e3ccae5ba48781e4e6e788` (checked at load), the
tree is recorded as KeyValues text; the layout (key symbol +0x00, string +0x08, value +0x18, type +0x20, peer +0x28,
sub +0x30) and the name lookup (the function pointer at stock RVA 0xDE1B0) are those of that build. For any
other DLL the argument is a handle and a null text. The read never calls a mutating method and every read of the
caller's memory is guarded, a bad pointer is recorded as null.

## 2. The trace

File: magic `GTMSTRC1`, then records, the format of `conform/trace.h`. A record's code is `slot | interface << 8`
(`msslots.h`: 0 control, 1 IMaterialSystem, 2 IMatRenderContext, 3 hardware config, 4 colour correction,
5 ShaderSystem, 6 ShaderDLL, 7 stub, 8 stub's context, 9 factory). Every call record starts with three integers:
the frame (number of `BeginFrame` calls so far), the QueryPerformanceCounter ticks at entry, and the ticks the
stock call took (-1 for a thunked slot). Then the arguments, then the result. Control records: `Start`
(counter frequency, start ticks, stock path, whether KeyValues text is on), `CreateInterface` (name, returned
pointer, proxied, return code), `CvarSync`, `Stop`. Sequence numbers are taken before the call is forwarded, so
a trace from several threads replays in call order. `msconform --dump <trace>` prints a trace with slot names.

Recording cost is one record per call under a lock and a buffered write; thunked slots cost two function calls.
The recorder is meant for measurement runs, not for play: expect a visible but small slowdown at the frame rates
of a loaded map. The first measurement should be a run without the shim for comparison.

## 3. The offline self test

`build-msconform.cmd` builds `obj\ms\materialsystem.dll` (the shim), `obj\ms\fakems.dll` (a fake stock DLL that serves
the eight interface names with the right slot counts) and `obj\ms\msconform.exe`, then runs the test:

* every typed slot is called directly on the fake and through the shim with generated arguments of its real
  signature; the fake must see the same arguments, return the same result and fill the same out-parameters, and
  the shim's record must hold the header, each argument and the result in the documented form (strings, floats,
  integers, handles, byte blocks, KeyValues text, returned names and texture sizes);
* every other slot of the eight interfaces is called through its thunk with six integer arguments (two on the
  stack) and must reach the fake unchanged and produce a header-only record; a slot with `double`, `float` and
  `int` arguments checks the floating point registers;
* `Connect` (recording factory, factory records), `BeginFrame` (frame counter), `GetHardwareConfig` and
  `GetRenderContext` (the same proxy twice), `GetShaderFallback`, the `cvar` copy and an unknown name;
* the shim as a DLL (`--shim`): loaded with `G64_MS_STOCK` and `G64_MS_TRACE`, it must write a readable trace with
  start and stop records;
* a mutation (the frame counter advanced by two) makes 850 checks fail, so the checks do detect a wrong record.

Last run: 308 typed slots, 537 thunked slots, 8123 checks, 0 failed; end to end 6 checks, 0 failed.
The existing conform self test (`build-conform.cmd`) still passes.

### The real stock DLL, offline

`msconform --stock <path to the game's materialsystem.dll>` loads the stock DLL in place (read only, nothing is
copied) and drives it through the shim. Result on the build above: it loads, `CreateInterface` and the `cvar`
export are found, all seven proxied names are served, the stub's second base is at +8 inside the stock image,
and with the game's own `vstdlib.dll` and `filesystem_stdio.dll` as the engine factory and
`SetShaderAPI("...\shaderapiempty.dll")` called first, **`Connect` returns true** (16 factory requests, 9 served; not
served: input system, network system, hardware config, debug texture info, alloc tracker, `VP4001`, `VMDLLIB001`).
**`Init` (slot 3) faults** with an access violation inside `vstdlib.dll` (RVA 0x6aa7), called from the stock DLL's
Init; it needs state the engine sets up before the material system starts (the full tier1 / ICvar registration of
the engine). A recording of real calls therefore needs the game; the shim's proxying of the real DLL's
`CreateInterface`, `Connect` and the factory requests was exercised without it. Without `SetShaderAPI` first,
`Connect` ends the process with "Missing shader API".

## 4. Recording in the game (a later step, not done yet)

The shim must never be installed into the game folder by an agent. The user does this once, in a test copy:

1. Build with `build-msconform.cmd`; the shim is `obj\ms\materialsystem.dll`.
2. Copy the game's stock `bin\win64\materialsystem.dll` next to the shim's folder under the name
   `materialsystem_stock.dll` (or point `G64_MS_STOCK` at it; the file must be the stock build of section 1,
   otherwise KeyValues text is off).
3. Put the shim in `<GarrysMod>\gthruster64\bin\win64\materialsystem.dll` of a **test copy of the game folder**
   (the redirect loader, `native/redirect.h`, serves our file to `bin\win64\materialsystem.dll` loads), with
   `materialsystem_stock.dll` in the same folder (the shim's folder is searched for the other DLLs it needs:
   `tier0.dll` and `vstdlib.dll` come from the game's `bin\win64`, which the process already has loaded).
4. The redirect loader refuses a replacement that does not export `G64TestedBuilds`, a NUL-terminated list of
   `<sha256> <path from the game folder>` lines for the game's `engine.dll`, `client.dll` and the replaced
   `materialsystem.dll`. **The shim does not export it yet**; adding the export (and the `/EXPORT` data symbol in
   `shim_dll.cpp`, built from the hashes of the test copy) is the one step to do before the first in-game run.
5. Set `mod_materialsystem 1` in `<GarrysMod>\gthruster64\gthruster-options.txt` (the other `mod_*` switches stay 0).
6. Start the game through the launcher, play the scenario to measure (map load, a busy scene, a menu return), quit.
7. The trace is `materialsystem-<process id>.gtrace` beside the shim (or `G64_MS_TRACE`), and
   `materialsystem-shim.log` beside it says what the shim loaded and where it writes. Read it with
   `msconform --dump`.

To stop recording set `mod_materialsystem 0` or remove the file; the game's own DLL is never changed.

## 5. Limits and open points

* Shader DLL traffic: the stock DLL gives the shader DLLs (`stdshader_dx9`) its own internal factory and objects, and
  the shader API calls its own internal interface, so none of that crosses the shim. The calls of the shader DLL
  into the material system, and of the material system into the shader API, are a phase 4 measurement.
* The typed signatures follow `docs/gmod-materialsystem.md` and the SDK headers; the self test proves the shim
  forwards what a signature says, not that the signature is the real one. A signature that is wrong shows up as
  garbage in the first in-game trace; the thunked slots are always safe.
* The stub's second base at +8 is verified (its vtable lies in the stock image); its slots are recorded by number.
* `Connect` supports one engine factory at a time (a second `Connect` replaces the factory of the first).
* Slot names marked "inferred" in `msslots.h` (the internal slots, `Gmod121`, `Gmod128`, `Gmod196`, `Gmod197`) are
  names of position, not of meaning.
