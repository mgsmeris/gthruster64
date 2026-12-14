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
- **Install.** `shaderapidx9`'s import of `Direct3DCreate9` is patched in memory when the DLL loads, before the engine creates its device. The module must be loaded first (`gthruster64 launch`), the same way the Lua VM swap works.
- **Fallback.** If anything fails while the device is being created, the system Direct3D 9 is used and the reason is logged.
- **Shaders.** SM2/SM3 bytecode is translated to HLSL and compiled with the system `d3dcompiler_47.dll` into SM5 bytecode, which D3D12 accepts. Results are cached in the module's own folder.
- **D3D9 rules.** Things D3D9 does for the application become explicit:
  - alpha test, fog and sRGB writes are added to the pixel shader;
  - user clip planes become clip distances;
  - the half-pixel offset is applied in the vertex shader;
  - fixed-function draws get generated shaders.
- **State.** Render, sampler and declaration state is hashed into pipeline state objects, cached. Constants go to per-draw ring buffers; textures and samplers go through shader-visible descriptor heaps.
- **Resources.** Locks keep D3D9's discard and no-overwrite rules through upload rings. Readbacks (GetRenderTargetData) wait only on the copy they need.
- **Speed.** The render thread's call stream is cut into chunks. Each chunk's starting state is known from a cheap pre-pass, so chunks are recorded into command lists on the job pool, in parallel. D3D9 cannot do this, and it is the gain over the driver's own D3D9.

## Stages, each tested offline before the next
1. **Pass-through layer and census.** Every D3D9 interface is wrapped and forwarded to the system device, with call counts and time per method (`d3d9_census` option).
   - Offline: a scene drawn through the layer gives the same pixels as the system device; object identity and reference counts are kept.
   - In game: the real method inventory, and how long the render thread spends inside D3D9 and the driver. That time is the most a new backend can save.
2. **Shader translator.** Every shader GMod ships is translated and compiled. Offline: all of them compile, and a set of draws matches the system device within tolerance.
3. **D3D12 device.** Resources, state, draws and present. Offline: recorded D3D9 frames replayed through both devices match within tolerance. In game behind `render_d3d12`, with the fallback above.
4. **Parallel recording** on the job pool, measured against stage 3 and against D3D9.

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
