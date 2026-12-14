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
