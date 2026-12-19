// A D3D12 texture resource and the views the renderer writes for it. The descriptors themselves
// belong to the renderer (it owns the heaps); this class only fills the ones it is handed.
#pragma once
#include "pixel_convert.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <memory>

namespace g64tex {

struct GpuTextureDesc {
    uint32_t width = 1, height = 1, depth = 1;   // depth > 1 makes a volume texture
    uint32_t mips = 1;
    bool cube = false;                           // six array slices viewed as a cube
    GpuFormat format;
    bool renderTarget = false;
    bool depthStencil = false;
    DXGI_FORMAT depthView = DXGI_FORMAT_UNKNOWN;     // the depth-stencil view format when depthStencil is set
    const wchar_t* debugName = nullptr;
};

// Textures live in the COMMON state outside copies: the copy queue writes them (D3D12 promotes
// COMMON resources to COPY_DEST for the copy and decays them back), the graphics queue reads
// them (promoted to a shader resource state the same way). Render targets are the renderer's
// to transition.
class GpuTexture {
public:
    // Null when the device refuses the description (out of memory, unsupported size).
    static std::unique_ptr<GpuTexture> create(ID3D12Device* device, const GpuTextureDesc& desc);

    ID3D12Resource* resource() const { return resource_.Get(); }
    const GpuTextureDesc& desc() const { return desc_; }
    uint32_t arraySlices() const { return desc_.cube ? 6 : 1; }
    uint32_t subresource(uint32_t mip, uint32_t slice) const { return mip + slice * desc_.mips; }
    uint64_t bytes() const { return bytes_; }

    // A shader view of mips firstMip..last. Only those mips need to hold data.
    void writeSrv(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination, uint32_t firstMip, bool srgb) const;
    // The linear view, or the sRGB one where the format has it (draws with sRGB writes enabled).
    void writeRtv(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination, uint32_t mip = 0, bool srgb = false) const;
    void writeDsv(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination) const;

private:
    GpuTexture() = default;

    Microsoft::WRL::ComPtr<ID3D12Resource> resource_;
    GpuTextureDesc desc_;
    uint64_t bytes_ = 0;
};

}   // namespace g64tex
