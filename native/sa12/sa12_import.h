// Textures made elsewhere (the texture library's streaming D3D12 resources) handed to sa12, so that a shader
// binds them by shader API handle like any other texture. sa12 owns the handle and the two descriptors of the
// texture; the caller owns the resource's contents and writes the views into those descriptors.
//
// Imported sampled resources stay in the COMMON state: the graphics queue reads them through implicit promotion and the
// caller's copy queue writes them, so sa12 never issues a barrier for one. Imported render targets start in COMMON and
// sa12 transitions them as it does its own.
#pragma once
#include <d3d12.h>

#include <cstdint>

struct Sa12ImportSampler {
    uint8_t minFilter, magFilter;   // ShaderTexFilterMode_t
    uint8_t wrap[3];                // ShaderTexWrapMode_t
};

struct Sa12ImportInfo {
    int width, height, depth, mips;
    bool cube, volume;
    int imageFormat;         // Valve's ImageFormat number, for the texture's reports
    Sa12ImportSampler sampler;
    // Render targets: a texture that is drawn into gets its views from the caller too, and sa12 transitions its
    // resource between the target state and the shader-resource state like one of its own render targets.
    uint8_t target;                 // Sa12TargetKind
    int srvFormat;                  // DXGI_FORMAT of the linear shader view, which the copy calls read
    int rtvFormat, rtvSrgbFormat;   // DXGI_FORMAT of the colour views (target == Sa12Colour)
    int dsvFormat;                  // DXGI_FORMAT of the depth view (target == Sa12Depth)
};

// Sa12NullColour: a colour target of the null format, which has no memory. The import takes no resource and gives no
// views; a draw into it writes only its depth buffer, over the width and height given.
enum Sa12TargetKind : uint8_t { Sa12Sampled = 0, Sa12Colour = 1, Sa12Depth = 2, Sa12NullColour = 3 };

// Where the caller writes the shader views of an imported texture.
struct Sa12ImportedViews {
    D3D12_CPU_DESCRIPTOR_HANDLE linear;
    D3D12_CPU_DESCRIPTOR_HANDLE srgb;
    D3D12_CPU_DESCRIPTOR_HANDLE rtvLinear;   // colour targets
    D3D12_CPU_DESCRIPTOR_HANDLE rtvSrgb;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv;         // depth targets
};

extern "C" {
// The device sa12 draws with; the texture library must create its resources on it.
ID3D12Device* Sa12Device();
// Whether the renderer's depth buffers are reversed floats (gfx_reversed_z); the texture library then makes its depth targets as floats.
bool Sa12ReversedDepth();
// Whether HDR is on and of the integer kind: the shaders then multiply environment maps by 16 (any thread).
bool Sa12IntegerHdr();
// Makes a shader API texture over `resource` and returns its handle (0 on failure). `views` receives the descriptors to fill.
// `resource` is null for a null colour target, which has no descriptors.
intptr_t Sa12ImportTexture(ID3D12Resource* resource, const Sa12ImportInfo* info, Sa12ImportedViews* views);
// Points an imported texture at new contents: a new resource, or a changed set of resident mips. The old
// descriptors stay valid until the GPU has passed the frames that used them; `views` receives new ones to fill.
bool Sa12RetargetTexture(intptr_t handle, ID3D12Resource* resource, Sa12ImportedViews* views);
// Gives an imported texture another sampler. No draw may be recorded at the same time.
void Sa12SetImportedSampler(intptr_t handle, const Sa12ImportSampler* sampler);
// Clears an imported colour target, in the order of the frame's commands.
void Sa12ClearImportedTarget(intptr_t handle, const float rgba[4]);
// Deletes the handle; the resource is released once the GPU is done with the frames that used it.
void Sa12ReleaseImportedTexture(intptr_t handle);
}
