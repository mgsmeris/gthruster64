# Material system phase P3: VTF reading and textures

Code: `gthruster64/native/render/textures/`. Build and test: `gthruster64/native/build-textures.cmd` (builds and `obj\texturetest.exe`; `--asan` builds `obj\texturetest-asan.exe`). Test options: `--only=<letters>` (A fronts, B corpus scan, C ranged reads, D every format, E malformed files, F real files on the GPU, G streaming, H render targets and regenerators, I missing files; `hw` stops after the first adapter), `--no-corpus`.

## What it contains

| File | Role |
|---|---|
| `image_format.*` | Valve's numbering of image formats (the numbers are in the files), sizes as `GetMemRequired` computes them |
| `vtf_file.*` | VTF 7.0 to 7.5 reader over a `ByteSource`: header and resource table validated against the file size, ranged mip reads, thumbnail and resource reads |
| `pixel_convert.*` | GPU format plan per image format (DXGI formats, SRV component mapping, widening conversions) and decoders and encoders for the regenerator path |
| `gpu_texture.*`, `gpu_upload.*` | D3D12 texture creation and views; copy-queue upload ring |
| `texture.*`, `texture_system.h`, `texture_special.cpp` | Streaming texture objects, stand-ins, procedural textures, textures from bits, render targets |
| `scratch_vtf.*`, `gmod_interfaces.h`, `gmod_texture.*` | The GMod ABI that the game DLLs we do not replace call: 30-slot `ITexture`, `ITextureRegenerator`, 54-slot `IVTFTexture` |
| `fs_source.h` | `ByteSource` over `g64fs` search paths (loose files and VPK entries, positional reads) |

## Binary interfaces kept, and which binary forces them

- `ITexture` (30 slots, GMod's order) and `ITextureRegenerator`: `client.dll`, `vguimatsurface.dll` and `engine.dll` hold and call them.
- `IVTFTexture` (54 slots, `ImageData` overloads in MSVC order): handed to regenerators by `client.dll` and `vguimatsurface.dll`.
- `Rect_t`, `Vector`, `RenderTargetSizeMode_t`, `MaterialRenderTargetDepth_t` values: the same callers.

Everything else is our own design.

## Deviations and assumptions

- The thumbnail is read and kept CPU-side (for `GetLowResColorSample` and `GetResourceData`) but not uploaded to the GPU. The mips of at most 32 pixels follow the header in one ranged read instead.
- `P8` is refused (a VTF carries no palette). `IMAGE_FORMAT_DEFAULT` (-2) in `IVTFTexture::Init` is taken as RGBA32323232F (inferred).
- `ATI2N` is read as (second block, first block, 1, 1), as `sa12` does; `d12fmt.h` reads it the same way. `ATI1N` reads (r, 0, 0, 1) in `sa12` (BC4's own mapping, tested against the Direct3D 9 expectation in sa12test) and now in `d12fmt.h` too; it was (r, r, r, r) there, which is not what Direct3D 9 gives (unverified against the stock driver: the Direct3D 10 and Mesa Nine / DXVK behaviour is taken).
- `Unserialize`, `Serialize`, `GenerateSpheremap`, `GenerateHemisphereMap`, `FixCubemapFaceOrientation`, `PostProcess`, `MatchCubeMapBorders` are not implemented (tool-only; they log once and leave the texture unchanged). `ITexture::SaveToFile` and `ForceLODOverride` log and do nothing.
- Cubemap face count rule: 6 faces, or 7 when the version is below 7.5 and `firstFrame != 0xFFFF`. On the installed game (30 cubemaps) the file size fits exactly the faces this rule gives in every case.

## Facts read from the stock `materialsystem.dll` (sha256 2f26f00671e6706a85d1fc9ebf96c3c2c8e6ba80d8e3ccae5ba48781e4e6e788)

Verification status. The reverse-engineering session is shared between agents, so a check only counts when the tool answer names this binary.

- Re-verified after the shared-session warning (answer named `materialsystem.dll`): `IsTranslucent` at 0x18003ecd0 tests `flags & 0x3000`.
- Recorded earlier from answers that named `materialsystem.dll` and this sha256, not repeated since: `IsMipmapped` is `!(flags & 0x100)`; `GetNormalDecodeMode` returns 0; `DecrementReferenceCount` decrements at +0x20 and, at zero with `IMMEDIATE_CLEANUP` (0x100000), asks the texture manager to delete; `DeleteIfUnreferenced` does the same when the count is below 1; `GetApproximateVidMemBytes` is the memory of the sized image times the frame count; `GetResourceData` (resource array at +0x68, count at +0x78, stride 16, inline data when bit 25 is set, size 4); `GetLowResColorSample` (bilinear, wrapping, RGB bytes times 1/255, (255, 255, 0) without thumbnail).
- Two repeat checks during the re-verification returned `studiorender.dll` because another agent switched the session; they were discarded.
- Not read from the stock code, ours: `SaveToFile`, `ForceLODOverride`, the cube-face multiplier of `GetApproximateVidMemBytes`, the byte order of the thumbnail colours (taken as RGB).

## Test results

See the report of the phase; the numbers come from one run of `obj\texturetest.exe` (WARP and the local GPU, D3D12 debug layer on) and one of the AddressSanitizer build for the reader, malformed-file and front tests.
