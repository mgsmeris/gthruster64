#include "gpu_texture.h"

namespace g64tex {

std::unique_ptr<GpuTexture> GpuTexture::create(ID3D12Device* device, const GpuTextureDesc& desc) {
    D3D12_RESOURCE_DESC resourceDesc = {};
    resourceDesc.Dimension = desc.depth > 1 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    resourceDesc.Width = desc.width;
    resourceDesc.Height = desc.height;
    resourceDesc.DepthOrArraySize = static_cast<UINT16>(desc.depth > 1 ? desc.depth : (desc.cube ? 6 : 1));
    resourceDesc.MipLevels = static_cast<UINT16>(desc.mips);
    resourceDesc.Format = desc.format.resource;
    resourceDesc.SampleDesc.Count = 1;
    resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (desc.renderTarget) resourceDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (desc.depthStencil) resourceDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    std::unique_ptr<GpuTexture> texture(new GpuTexture);
    texture->desc_ = desc;
    texture->desc_.debugName = nullptr;
    const D3D12_RESOURCE_ALLOCATION_INFO allocation = device->GetResourceAllocationInfo(0, 1, &resourceDesc);
    if (allocation.SizeInBytes == UINT64_MAX) return nullptr;
    texture->bytes_ = allocation.SizeInBytes;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &resourceDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&texture->resource_))))
        return nullptr;
    if (desc.debugName) texture->resource_->SetName(desc.debugName);
    return texture;
}

void GpuTexture::writeSrv(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination, uint32_t firstMip, bool srgb) const {
    D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
    view.Format = (srgb && desc_.format.viewSrgb != DXGI_FORMAT_UNKNOWN) ? desc_.format.viewSrgb : desc_.format.view;
    view.Shader4ComponentMapping = desc_.format.swizzle;
    const UINT levels = desc_.mips - firstMip;
    if (desc_.depth > 1) {
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        view.Texture3D.MostDetailedMip = firstMip;
        view.Texture3D.MipLevels = levels;
    } else if (desc_.cube) {
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        view.TextureCube.MostDetailedMip = firstMip;
        view.TextureCube.MipLevels = levels;
    } else {
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MostDetailedMip = firstMip;
        view.Texture2D.MipLevels = levels;
    }
    device->CreateShaderResourceView(resource_.Get(), &view, destination);
}

void GpuTexture::writeRtv(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination, uint32_t mip, bool srgb) const {
    D3D12_RENDER_TARGET_VIEW_DESC view = {};
    view.Format = (srgb && desc_.format.viewSrgb != DXGI_FORMAT_UNKNOWN) ? desc_.format.viewSrgb : desc_.format.view;
    view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    view.Texture2D.MipSlice = mip;
    device->CreateRenderTargetView(resource_.Get(), &view, destination);
}

void GpuTexture::writeDsv(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination) const {
    D3D12_DEPTH_STENCIL_VIEW_DESC view = {};
    view.Format = desc_.depthView;
    view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(resource_.Get(), &view, destination);
}

}   // namespace g64tex
