// What generated frames need of the picture itself (frame_generation.h).
//
// PresentCanvas: the picture the game draws into while the window has AMD's swap chain and the output is SDR. The buffers that chain
// gives out are plain textures with a format, which cannot be viewed as sRGB as the draw path views the system's (BackBufferSrgbRtv),
// so the frame is drawn here and copied into the buffer at its end. HDR output has a canvas of its own (hdr_output.h).
//
// InterfaceFreePicture: the finished picture before the interface is drawn over it, in the format of the chain's buffers.
//
// Included by frame.h.
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include "fullscreen.h"

namespace sa12
{
using Microsoft::WRL::ComPtr;

// A texture of one mip that can be drawn into, with its view.
class DrawnPicture
{
public:
    bool Made() const { return picture != nullptr; }
    ID3D12Resource* Get() const { return picture.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE Rtv() const { return rtvHeap->GetCPUDescriptorHandleForHeapStart(); }
    bool Make(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT format, DXGI_FORMAT viewFormat, D3D12_RESOURCE_STATES state)
    {
        picture.Reset();
        const D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (!rtvHeap && FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) return false;
        const D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        const D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, format, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&picture)))) return false;
        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = viewFormat; rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev->CreateRenderTargetView(picture.Get(), &rv, Rtv());
        return true;
    }
    void Release() { picture.Reset(); rtvHeap.Reset(); }

private:
    ComPtr<ID3D12Resource> picture;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
};

class PresentCanvas : public DrawnPicture
{
public:
    static constexpr D3D12_RESOURCE_STATES IdleState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    bool Make(ID3D12Device* dev, UINT w, UINT h) { return DrawnPicture::Make(dev, w, h, DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM, IdleState); }
    // The canvas, in IdleState, into a buffer of the swap chain, which stays in the present state.
    void CopyTo(ID3D12GraphicsCommandList* l, ID3D12Resource* buffer) const
    {
        Transition(l, { { buffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST } });
        l->CopyResource(buffer, Get());
        Transition(l, { { buffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT } });
    }
};

class InterfaceFreePicture : public DrawnPicture
{
public:
    static constexpr D3D12_RESOURCE_STATES IdleState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    bool Make(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT format) { return DrawnPicture::Make(dev, w, h, format, format, IdleState); }
    void CopyFrom(ID3D12GraphicsCommandList* l, const PresentCanvas& canvas) const
    {
        Transition(l, { { Get(), IdleState, D3D12_RESOURCE_STATE_COPY_DEST } });
        l->CopyResource(Get(), canvas.Get());
        Transition(l, { { Get(), D3D12_RESOURCE_STATE_COPY_DEST, IdleState } });
    }
};
}  // namespace sa12
