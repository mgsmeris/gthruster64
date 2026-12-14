# D3D12 render backend

## Where it sits
`shaderapidx9.dll` is GMod's only renderer backend. It imports one function from `d3d9.dll`, `Direct3DCreate9`, and from then on talks to Direct3D 9 only through COM objects.

Static count (14 Dec 2026, this build), counting only calls made straight after loading the device pointer from its global at rva A7CF0:
- 386 call sites;
- 55 distinct `IDirect3DDevice9` methods.

They include:
- resources: CreateTexture, CreateCubeTexture, Create{Vertex,Index}Buffer, CreateRenderTarget, CreateDepthStencilSurface;
- copies and readback: UpdateSurface, UpdateTexture, GetRenderTargetData, StretchRect;
- render targets and frame: Set/GetRenderTarget, Set/GetDepthStencilSurface, Begin/EndScene, Clear, Present, Reset;
- state: SetRenderState, SetSamplerState, SetTexture, SetScissorRect, SetViewport, SetClipPlane;
- shaders and their constants: SetVertexDeclaration, Create/Set{Vertex,Pixel}Shader, Set{Vertex,Pixel}ShaderConstant{F,I,B};
- draws and buffers: SetStreamSource, SetIndices, DrawPrimitive, DrawIndexedPrimitive;
- queries: CreateQuery;
- some fixed-function state: SetTransform, SetLight, LightEnable, SetTextureStageState, SetFVF.

Not used: the `*UP` draws, state blocks, patches.

So the boundary to replace is the Direct3D 9 API as `shaderapidx9` uses it, a few hundred methods counting the resource objects. GMod's shader API above it (about 800 methods across IShaderAPI, IShaderDevice and IShaderShadow, plus every stdshader) stays as it is. Its shaders reach Direct3D as Shader Model 2/3 bytecode.

## Design
A Direct3D 9 device of our own, running on D3D12, handed to `shaderapidx9` in place of the system one:
- **Install.** `d3d9.dll`'s export `Direct3DCreate9` is pointed at the module the moment `d3d9.dll` is mapped, before `shaderapidx9` binds its import (stage 1's install). Only `shaderapidx9` gets our object. The module must be loaded first (`gthruster64 launch`), the same way the Lua VM swap works.
- **Fallback.** If anything fails while the device is being created, the system Direct3D 9 is used and the reason is logged.
- **Shaders.** SM2/SM3 bytecode is translated to HLSL and compiled with the system `d3dcompiler_47.dll` into SM5 bytecode, which D3D12 accepts. Variants are compiled on first draw and kept for the session (no disk cache yet).
- **D3D9 rules.** Things D3D9 does for the application become explicit:
  - alpha test, fog and sRGB writes are added to the pixel shader;
  - user clip planes become clip distances;
  - the half-pixel offset is applied in the vertex shader;
  - fixed-function draws are skipped and counted; `shaderapidx9` draws everything with shaders.
- **State.** Render, sampler and declaration state is hashed into pipeline state objects, cached. Constants go to per-draw ring buffers; textures and samplers go through shader-visible descriptor heaps.
- **Resources.** Locks keep D3D9's discard and no-overwrite rules: dynamic buffers are renamed, static ones and textures are copied in through per-frame upload rings. Readbacks (GetRenderTargetData, reading locks of render targets) wait for the GPU.
- **Speed.** The render thread's call stream is cut into chunks. Each chunk's starting state is known from a cheap pre-pass, so chunks are recorded into command lists on the job pool, in parallel. D3D9 cannot do this, and it is the gain over the driver's own D3D9.

## Stages, each tested offline before the next
1. **Pass-through layer and census.** Every D3D9 interface is wrapped and forwarded to the system device, with call counts and time per method (`d3d9_census` option).
   - Offline: a scene drawn through the layer gives the same pixels as the system device; object identity and reference counts are kept.
   - In game: the real method inventory, and how long the render thread spends inside D3D9 and the driver. That time is the most a new backend can save.
2. **Shader translator.** Every shader GMod ships is translated and compiled. Offline: all of them compile, and a set of draws matches the system device within tolerance.
3. **D3D12 device.** Resources, state, draws and present. Offline: scenes drawn by both devices match. In game behind `render_d3d12`, with the fallback above.
4. **Command stream.** The calling thread records, a worker thread builds the D3D12 command lists; measured against stage 3 and against D3D9. Splitting the worker's lists across the job pool is the step after it.

## Stage 2: shader translator (`native/sm3hlsl.h`)

### The corpus
`native/shadercorpus.py "<GarrysMod folder>" <out>` pulls every shader out of the game's VPKs and VCS files and writes one file per distinct bytecode, plus `index.txt`:
- VPK v1/v2, VCS v5/v6, with raw, LZMA or bzip2 blocks.
- 1,142 VCS files, 1,094,914 combos, 350,079 distinct shaders:

| Model | Shaders |
|---|---|
| ps 1.1 | 48 |
| ps 2.0 | 22,664 |
| ps 2.b | 135,219 |
| ps 3.0 | 180,929 |
| vs 1.1 | 62 |
| vs 2.0 | 5,462 |
| vs 3.0 | 5,695 |

VCS versions 2 and 4 (383 files, dx8-era) are not read; GMod's DX9 path does not use them.

### What the translator does
- One HLSL function per shader, with the D3D9 registers as globals and subroutines (`call`, `callnz`) as functions.
- Constants:
  - vertex shaders read cbuffer `b0`: `int4 ci[16]`, then the bools as one `uint` of bits, then `float4 c[256]` from byte 272;
  - pixel shaders read `b1`, laid out the same with `c[224]`;
  - only the float constants a shader reads are uploaded per draw (all of them when it indexes them);
  - fixed-function leftovers (half-pixel offset, alpha reference, fog, clip planes) come from `b2`.
- One link structure between the stages for every shader pair, so any vertex shader pairs with any pixel shader without a per-pair link step.
- **Pixel centres.** The vertex shader moves positions by `(1/width, -1/height)`: a D3D9 vertex at screen x covers the pixel centred at x.
- **D3D9 float rules**, measured on this GPU with `shadereq --semantics` and copied:
  - a multiply with a 0 factor gives 0, even against inf or NaN; this applies to `mul`, `mad`, `dp*`, `lrp` and `m*x*` (SM5 gives NaN);
  - `pow` is `exp(y · log|x|)` with that multiply;
  - compares with NaN take the false side.

  Only shaders containing an op that can make inf or NaN (`rcp`, `rsq`, `log`, `exp`, `pow`, `nrm`) get the exact forms; the others use plain maths. NaN tests are done on the bits, because the HLSL compiler folds `x == x` and may swap `>=` for `<`.
- **Textures.** Pixel samplers use t/s 0–15; vertex samplers use t/s 0–3 of the vertex stage. Shadow samplers become comparison samplers when the option asks.

### Results (14 Dec 2026)
- **Compile, `shadertest <corpus>`.** Translates and compiles every ps/vs 2.0–3.0 shader with `d3dcompiler_47` to `ps_5_0` / `vs_5_0`, on all cores.
  - First full run: 347,286 of 349,969 compiled (1,836 s).
  - All 2,683 failures had one cause: vertex samplers bound past slot 15. Moved to the vertex stage's own slots 0–3.
  - Full run after the fix: **349,969 of 349,969 compile** (ps 2.0 22,664; ps 2.b 135,219; ps 3.0 180,929; vs 2.0 5,462; vs 3.0 5,695), 4,533 s with other work on the machine.
- **Pixels, `shadereq <corpus> 2000`.** Each pixel shader is drawn by Direct3D 9 from the original bytecode and by Direct3D 11 from the translation, into a 32×32 float target, with the same constants, interpolants and textures. The vertex shaders that feed them are D3D9 bytecode too, translated for the D3D11 side.
  - Constants 0.05–1, as materials use: **2,000 of 2,000** pixel shaders draw the same (rerun after the constant layout change: same result).
  - Signed constants (`--signed`, a stress run): 1,965 of 2,000. Every difference is in a skin shader, on about 22 pixels, where `log`/`pow` of a negative value makes NaN. On those paths the D3D9 driver's own optimiser decides the result: cutting the shader short changes D3D9's answer for the same inputs (`--probe`).
- **Hardware differences kept out of the comparison:**
  - D3D11 and D3D12 filter across cube-map faces and D3D9 does not, so cube maps are point sampled in the test;
  - 2D and volume textures are bilinear, so a last-bit coordinate difference cannot flip a texel.

### Not covered yet
- Vertex shaders from the corpus are compile-tested only; the D3D12 device's own vertex paths are checked by the stage 3 scenes.
- Shader model 1 (110 shaders) is not translated; the DX9 path GMod runs does not use it.

## Stage 3: the D3D12 device (`native/d3d9on12.h`)

### What it is
- `d12::Direct3D9` forwards everything to the system `IDirect3D9` except:
  - `CreateDevice`, which makes the D3D12 device and falls back to the system device on any failure;
  - format checks, answered from the device's own format table (`native/d12fmt.h`). It reports the NVIDIA set of vendor formats: `INTZ` and `NULL` yes; `RAWZ`, `DF16`, `DF24` no.
- `d12::Device9` implements the 55 device methods `shaderapidx9` calls (stage 1 census) and the object types behind them.
  - Methods it never calls fail with `D3DERR_INVALIDCALL` and are counted (`d3d9stub.h`, generated by `gen_d3d9wrap.py`).
  - Fixed-function draws are skipped and counted.
- `d3d12.dll`, `dxgi.dll` and `d3dcompiler_47.dll` are loaded when a device is made, so the module imports none of them.

### How it maps
- **Frames.** Three frames in flight. Each has its own command allocator, fence value, upload ring, and list of GPU objects and descriptors to free once it is done. Present copies the back buffer into a flip-model swap chain (tearing allowed when the interval is immediate), submits, and moves on to the next frame.
- **Root signature, one for all draws.**
  - Constant buffers: `b0` vertex, `b1` pixel, `b2` fixed-function values.
  - Descriptor tables: 16 SRVs and 16 samplers for the pixel stage, 4 and 4 for the vertex stage.
- **Descriptors.** CPU heaps for SRV, RTV and DSV. A shader-visible heap of 3 × 65,536 SRVs, one segment per frame, filled per draw by copying the bound textures' views. Sampler tables are cached by content in a 2,048-entry heap.
- **Pipeline states** are keyed by the shader variants, the declaration, and the blend, depth, stencil, raster, topology and target formats. They are created on first use and kept.
- **Shader variants** are keyed by what the translator needs from state:
  - vertex shaders: clip planes, and integer input types from the declaration;
  - pixel shaders: alpha test, fog mode, and which samplers hold depth textures (comparison).
- **Resources.**
  - Textures are typeless where an sRGB view is needed. D3D9 formats without a DXGI twin (R8G8B8, X8L8V8U8, …) are converted at upload.
  - Static buffers live in default memory and are copied in on unlock.
  - Dynamic buffers are renamed on `DISCARD` (and when the GPU still uses them), to a version whose frame is done or a new one.
  - Index buffers keep a CPU copy, so triangle fans become index lists.
- **Queries.** Event queries are fence values. Occlusion queries use a query heap resolved into a mapped readback buffer.
- **Present parameters, Reset.** `Reset` waits for the GPU, resizes the swap chain, makes a new back buffer and depth buffer, and restores the default state.

### Offline test: `d12test`
The same 21 scenes are drawn by the system Direct3D 9 device and by the D3D12 device, each for 4–6 frames with Present in between, then read back and compared. `--debug` runs the D3D12 debug layer and fails on any error or warning; `--msaa` gives the device a 4× back buffer. They cover:
- clears; triangle lists, strips and fans, indexed and not; static and dynamic buffers (400 draws through `NOOVERWRITE`/`DISCARD`);
- 2D textures with filters, address modes, mips and `MAXMIPLEVEL`; DXT1 and DXT5; render-to-texture; `StretchRect` scaled and 1:1; cube maps;
- depth tests, alpha blending, reverse subtract, stencil replace/incr/equal; colour write masks, separate alpha, blend factor; sRGB reads and writes;
- alpha test and table fog with ps_2_0; viewports, scissor, culling;
- occlusion and event queries; vertex texture fetch; two render targets; UBYTE4 and SHORT2 inputs, integer loops and bool constants;
- `UpdateTexture`, `UpdateSurface` and `ColorFill`; `INTZ` depth reads and hardware shadow compares;
- FVF codes in place of a declaration; a texture left bound while it is a render target;
- a 4× multisampled target with depth, resolved 1:1 into part of a surface and scaled 2:1 into a texture;
- `Reset` to a new size, and every reference released at the end.

Result (14 Dec 2026): **21 of 21 scenes match with 0 differing pixels**, the occlusion counts are equal (3,072 both), and the debug layer reports nothing, with and without the 4× back buffer. Bugs the test found, all fixed:
- a blend factor set after the first draw was never sent;
- pipeline states were cached by the shader variant's address, so a shader made after another was freed could get the freed one's pipeline state (now keyed by bytecode hash and variant);
- a partial resolve of a multisampled surface resolved all of it (now: whole-surface resolves go straight to the target, others through a temporary);
- `SetFVF` did not replace the declaration; a texture still bound after use as a render target was not moved back to the shader-read state;
- the declarations `SetFVF` made held the device alive.

Not compared, because the hardware paths differ and neither result is wrong:
- slanted edges in multisampled targets: the D3D9 driver and D3D12 place the 4 samples differently;
- scaled copies from multisampled surfaces: on antialiased edges the D3D9 driver reads raw samples instead of the resolved pixel.

### In game
- Option `render_d3d12=1` in `gthruster-options.txt`. It takes the place of `d3d9_census`, which only wraps the system device.
- The log gets one line per 30 s: draws (and those skipped), shader variants and pipeline states created and the time spent on them, uploads, submits, and CPU waits on the GPU.
- Not measured in game yet.

### Known gaps
- One worker builds one command list at a time; at 10,000 draws a frame it needs about as long as the immediate device (stage 4).
- Shader variants and pipeline states are compiled when first drawn. Expect hitches the first time each material is seen until a disk cache exists.
- `GetRenderTargetData` and reading locks of render targets wait for the whole GPU.
- MSAA back buffers are not made (the swap chain is single-sampled); MSAA render targets work and resolve through `StretchRect`.
- Gamma ramps, `ShowCursor` and dialog boxes are ignored.

## Stage 4: command stream (`native/d3d9on12.h`, option `render_d3d12_thread`)

### What it does
With `render_d3d12_thread=1`, the thread that calls the device (the game's render path) only records the calls. One worker thread replays them on the same device and builds the D3D12 command lists:
- **Chunks.** Calls are packets placed in 64 KB chunks: a callable with the arguments copied in, constants and clear rectangles inline. A chunk goes to the worker when it is full, at `Present`, or when the caller has to wait. The worker holds the device lock for one chunk at a time and lets a waiting caller in between chunks.
- **References.** Every object a chunk names gets one reference for that chunk, dropped after the chunk has run. Objects can then be released by the game at any time; the last release of the device can happen on the worker, which deletes it there.
- **Answers.** `Get*` calls for state, `GetRenderTargetData`, reading locks and `Reset` wait for the worker first; render target and depth surface are mirrored, so `GetRenderTarget` does not wait. Queries answer `S_FALSE` until the worker has run their `Issue`; `D3DGETDATA_FLUSH` hands the chunk over and asks the worker to submit.
- **Buffers.** Dynamic buffers are renamed by the caller. A version is reused only when the worker has passed the chunk that retired it and the GPU has passed the last fence that read it. Writes to static buffers and textures travel with the packet, so the caller can lock again at once.
- **System memory.** A lock of a system-memory surface waits only for the copies recorded from it (`UpdateSurface`, `UpdateTexture`).
- **Pacing.** The caller stays at most one frame ahead of the worker.
- **Several callers.** Recording takes a slim lock, so calls from more than one thread (Source with `D3DCREATE_MULTITHREADED`) keep their order.

The immediate device got cheaper on the way, since the worker runs the same code:
- sampler tables are looked up only when sampler states change, not when textures change;
- the vertex stage's tables are set once per command list while its shaders sample nothing;
- the integer-input variant bits are worked out once per shader and declaration;
- the last draw's pipeline state is reused without a hash lookup;
- index buffers are bound only when they change; vertex buffers only when dirty (they were bound on every draw);
- keys are hashed 8 bytes at a time.

### Results (14 Dec 2026, offline: `d12test --bench N`)
A frame shaped like Source's: small indexed draws, each with a 4×4 matrix and a tint in vertex constants and two pixel constants; textures changing every 3 draws, blend and sampler state every 10, shaders and buffers every 40. The GPU work is tiny, so the numbers are what the calling thread pays. Milliseconds per frame on the calling thread, mean of 100 frames after warm-up:

| draws per frame | D3D9 | D3D12 stage 3 | D3D12 now, immediate | D3D12 threaded: recording | D3D12 threaded: frame |
|---|---|---|---|---|---|
| 2,000 | 1.05 | 1.62 | 1.15 | 0.37 | 1.10 |
| 10,000 | 5.12 | 7.15 | 4.81 | 1.48 | 4.82 |

The stage 3 column is from the run before these changes (D3D9 measured 1.15 and 5.22 in that run); the others are from one run.

- The calling thread pays about 150 ns per draw in threaded mode, against about 480 ns immediate and about 510 ns in the system D3D9 driver.
- The worker does the rest: a frame of 10,000 draws still takes it about 4.8 ms, so the frame rate is bound by it whenever the game thread needs less than that for everything else. Splitting its work into several command lists recorded in parallel is the next step.
- The scenes test passes in both modes: 21 of 21 with 0 differing pixels, 0 references left, 0 debug-layer messages (`--threaded`, `--threaded --debug`, `--threaded --msaa`).

### Not done
- Not measured in game.
- The worker builds one command list; recording chunks in parallel needs each chunk's starting state and its own descriptor and upload ranges.
- A plain lock (neither `DISCARD` nor `NOOVERWRITE`) of a dynamic buffer always renames it in threaded mode, copying its contents.
- Triangle fans from a dynamic index buffer read its CPU copy on the worker while the caller may be writing it (fans are not used by `shaderapidx9`).
