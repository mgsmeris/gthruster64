// Textures made elsewhere (the texture library's streaming D3D12 resources) handed to sa12, so that a shader
// binds them by shader API handle like any other texture. sa12 owns the handle and the two descriptors of the
// texture; the caller owns the resource's contents and writes the views into those descriptors.
//
// Imported resources stay in the COMMON state: the graphics queue reads them through implicit promotion and the
// caller's copy queue writes them, so sa12 never issues a barrier for one.
#pragma once
#include <d3d12.h>

#include <cstdint>

struct Sa12ImportInfo {
    int width, height, depth, mips;
    bool cube, volume;
    int imageFormat;         // Valve's ImageFormat number, for the texture's reports
    uint8_t minFilter, magFilter;   // ShaderTexFilterMode_t
    uint8_t wrap[3];                // ShaderTexWrapMode_t
};

// Where the caller writes the shader views of an imported texture.
struct Sa12ImportedViews {
    D3D12_CPU_DESCRIPTOR_HANDLE linear;
    D3D12_CPU_DESCRIPTOR_HANDLE srgb;
};

extern "C" {
// The device sa12 draws with; the texture library must create its resources on it.
ID3D12Device* Sa12Device();
// Makes a shader API texture over `resource` and returns its handle (0 on failure). `views` receives the descriptors to fill.
intptr_t Sa12ImportTexture(ID3D12Resource* resource, const Sa12ImportInfo* info, Sa12ImportedViews* views);
// Points an imported texture at new contents: a new resource, or a changed set of resident mips. The old
// descriptors stay valid until the GPU has passed the frames that used them; `views` receives new ones to fill.
bool Sa12RetargetTexture(intptr_t handle, ID3D12Resource* resource, Sa12ImportedViews* views);
// Deletes the handle; the resource is released once the GPU is done with the frames that used it.
void Sa12ReleaseImportedTexture(intptr_t handle);
}
