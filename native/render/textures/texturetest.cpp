// Offline test of the VTF reader, the streaming texture system, the GMod fronts and the render
// targets. Real files are read from the installed game (read-only); everything else is made here.
#include "fs_source.h"
#include "gmod_texture.h"
#include "pixel_convert.h"
#include "texture_system.h"

#include <dxgi1_4.h>
#include <d3d12sdklayers.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <random>
#include <set>

extern "C" const G64Core* G64CoreGet();

using namespace g64tex;
using Microsoft::WRL::ComPtr;

namespace {

constexpr const char* kGameDirectory = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";

int g_checks = 0, g_failures = 0;

void check(bool ok, const char* format, ...) {
    g_checks++;
    if (ok) return;
    g_failures++;
    va_list args;
    va_start(args, format);
    std::printf("  FAIL: ");
    std::vprintf(format, args);
    std::printf("\n");
    va_end(args);
}

double nowMs() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::milli>(clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------- reference decoders (independent of pixel_convert.cpp)

float u8(uint8_t v) { return v / 255.0f; }
float s8(uint8_t v) { return std::max(static_cast<int8_t>(v) / 127.0f, -1.0f); }
uint32_t le16(const uint8_t* p) { return p[0] | (p[1] << 8); }
float bits5(uint32_t v) { return v / 31.0f; }
float bits6(uint32_t v) { return v / 63.0f; }
float bits4(uint32_t v) { return v / 15.0f; }

// What a shader reading the texture should see for one uncompressed pixel, with the stock engine's rules for
// channels the format lacks.
void referencePixel(ImageFormat f, const uint8_t* p, float o[4]) {
    o[0] = o[1] = o[2] = 0;
    o[3] = 1;
    switch (f) {
        case ImageFormat::Rgba8888: for (int i = 0; i < 4; i++) o[i] = u8(p[i]); break;
        case ImageFormat::Abgr8888: o[0] = u8(p[3]); o[1] = u8(p[2]); o[2] = u8(p[1]); o[3] = u8(p[0]); break;
        case ImageFormat::Argb8888: o[0] = u8(p[1]); o[1] = u8(p[2]); o[2] = u8(p[3]); o[3] = u8(p[0]); break;
        case ImageFormat::Bgra8888: o[0] = u8(p[2]); o[1] = u8(p[1]); o[2] = u8(p[0]); o[3] = u8(p[3]); break;
        case ImageFormat::Bgrx8888: o[0] = u8(p[2]); o[1] = u8(p[1]); o[2] = u8(p[0]); break;
        case ImageFormat::Rgb888: o[0] = u8(p[0]); o[1] = u8(p[1]); o[2] = u8(p[2]); break;
        case ImageFormat::Bgr888: o[0] = u8(p[2]); o[1] = u8(p[1]); o[2] = u8(p[0]); break;
        case ImageFormat::Rgb888Bluescreen:
            o[0] = u8(p[0]); o[1] = u8(p[1]); o[2] = u8(p[2]);
            o[3] = (p[0] == 0 && p[1] == 0 && p[2] == 255) ? 0.0f : 1.0f;
            break;
        case ImageFormat::Bgr888Bluescreen:
            o[0] = u8(p[2]); o[1] = u8(p[1]); o[2] = u8(p[0]);
            o[3] = (p[0] == 255 && p[1] == 0 && p[2] == 0) ? 0.0f : 1.0f;
            break;
        case ImageFormat::Rgb565: { const uint32_t v = le16(p); o[0] = bits5(v & 31); o[1] = bits6((v >> 5) & 63); o[2] = bits5(v >> 11); break; }
        case ImageFormat::Bgr565: { const uint32_t v = le16(p); o[2] = bits5(v & 31); o[1] = bits6((v >> 5) & 63); o[0] = bits5(v >> 11); break; }
        case ImageFormat::Bgrx5551: { const uint32_t v = le16(p); o[2] = bits5(v & 31); o[1] = bits5((v >> 5) & 31); o[0] = bits5((v >> 10) & 31); break; }
        case ImageFormat::Bgra5551: { const uint32_t v = le16(p); o[2] = bits5(v & 31); o[1] = bits5((v >> 5) & 31); o[0] = bits5((v >> 10) & 31); o[3] = (v >> 15) ? 1.0f : 0.0f; break; }
        case ImageFormat::Bgra4444: { const uint32_t v = le16(p); o[2] = bits4(v & 15); o[1] = bits4((v >> 4) & 15); o[0] = bits4((v >> 8) & 15); o[3] = bits4(v >> 12); break; }
        case ImageFormat::I8: o[0] = o[1] = o[2] = u8(p[0]); break;
        case ImageFormat::Ia88: o[0] = o[1] = o[2] = u8(p[0]); o[3] = u8(p[1]); break;
        case ImageFormat::A8: o[3] = u8(p[0]); break;
        case ImageFormat::Uv88: o[0] = s8(p[0]); o[1] = s8(p[1]); o[2] = 1; break;
        case ImageFormat::Uvwq8888: for (int i = 0; i < 4; i++) o[i] = s8(p[i]); break;
        case ImageFormat::Uvlx8888: o[0] = s8(p[0]); o[1] = s8(p[1]); o[2] = (p[2] >> 1) / 127.0f; break;
        case ImageFormat::Rgba16161616F: for (int i = 0; i < 4; i++) o[i] = HalfToFloat(static_cast<uint16_t>(le16(p + 2 * i))); break;
        case ImageFormat::Rgba16161616: for (int i = 0; i < 4; i++) o[i] = le16(p + 2 * i) / 65535.0f; break;
        case ImageFormat::R32F: std::memcpy(o, p, 4); o[1] = o[2] = 1; break;
        case ImageFormat::Rgb323232F: std::memcpy(o, p, 12); break;
        case ImageFormat::Rgba32323232F: std::memcpy(o, p, 16); break;
        default: break;
    }
}

// BC decoders written from the format descriptions, in floating point.
void bcColours(const uint8_t* b, bool threeColour, float pal[4][4]) {
    auto rgb565 = [](uint32_t v, float* o) { o[0] = bits5(v >> 11); o[1] = bits6((v >> 5) & 63); o[2] = bits5(v & 31); o[3] = 1; };
    const uint32_t c0 = le16(b), c1 = le16(b + 2);
    rgb565(c0, pal[0]);
    rgb565(c1, pal[1]);
    for (int i = 0; i < 4; i++) {
        if (c0 > c1 || !threeColour) {
            pal[2][i] = i == 3 ? 1.0f : (2 * pal[0][i] + pal[1][i]) / 3;
            pal[3][i] = i == 3 ? 1.0f : (pal[0][i] + 2 * pal[1][i]) / 3;
        } else {
            pal[2][i] = i == 3 ? 1.0f : (pal[0][i] + pal[1][i]) / 2;
            pal[3][i] = 0;
        }
    }
}

void bcChannel(const uint8_t* b, float pal[8]) {
    const float a0 = u8(b[0]), a1 = u8(b[1]);
    pal[0] = a0;
    pal[1] = a1;
    if (b[0] > b[1]) {
        for (int i = 1; i <= 6; i++) pal[1 + i] = ((7 - i) * a0 + i * a1) / 7;
    } else {
        for (int i = 1; i <= 4; i++) pal[1 + i] = ((5 - i) * a0 + i * a1) / 5;
        pal[6] = 0;
        pal[7] = 1;
    }
}

int bcIndex(const uint8_t* b, int texel) {
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= uint64_t{b[2 + i]} << (8 * i);
    return static_cast<int>((bits >> (3 * texel)) & 7);
}

void referenceBlock(ImageFormat f, const uint8_t* b, float out[16][4]) {
    float pal[4][4];
    for (int i = 0; i < 16; i++) out[i][0] = out[i][1] = out[i][2] = 0, out[i][3] = 1;
    switch (f) {
        case ImageFormat::Dxt1: case ImageFormat::Dxt1OneBitAlpha:
            bcColours(b, true, pal);
            for (int i = 0; i < 16; i++) std::memcpy(out[i], pal[(b[4 + i / 4] >> (2 * (i % 4))) & 3], sizeof out[i]);
            break;
        case ImageFormat::Dxt3:
            bcColours(b + 8, false, pal);
            for (int i = 0; i < 16; i++) {
                std::memcpy(out[i], pal[(b[12 + i / 4] >> (2 * (i % 4))) & 3], sizeof out[i]);
                out[i][3] = bits4((b[i / 2] >> (4 * (i % 2))) & 15);
            }
            break;
        case ImageFormat::Dxt5: {
            float alpha[8];
            bcChannel(b, alpha);
            bcColours(b + 8, false, pal);
            for (int i = 0; i < 16; i++) {
                std::memcpy(out[i], pal[(b[12 + i / 4] >> (2 * (i % 4))) & 3], sizeof out[i]);
                out[i][3] = alpha[bcIndex(b, i)];
            }
            break;
        }
        case ImageFormat::Ati1n: {
            float r[8];
            bcChannel(b, r);
            for (int i = 0; i < 16; i++) out[i][0] = r[bcIndex(b, i)];
            break;
        }
        default: {   // Ati2n: what the shader sees is (second block, first block, 1, 1)
            float first[8], second[8];
            bcChannel(b, first);
            bcChannel(b + 8, second);
            for (int i = 0; i < 16; i++) {
                out[i][0] = second[bcIndex(b + 8, i)];
                out[i][1] = first[bcIndex(b, i)];
                out[i][2] = 1;
            }
        }
    }
}

// What the GPU's data means once read through the plan's view format and component mapping.
void sampleGpuPixel(const GpuFormat& plan, const uint8_t* p, float out[4]) {
    float raw[4] = {0, 0, 0, 1};
    switch (plan.view) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: for (int i = 0; i < 4; i++) raw[i] = u8(p[i]); break;
        case DXGI_FORMAT_B8G8R8A8_UNORM: raw[0] = u8(p[2]); raw[1] = u8(p[1]); raw[2] = u8(p[0]); raw[3] = u8(p[3]); break;
        case DXGI_FORMAT_B8G8R8X8_UNORM: raw[0] = u8(p[2]); raw[1] = u8(p[1]); raw[2] = u8(p[0]); break;
        case DXGI_FORMAT_A8_UNORM: raw[0] = raw[1] = raw[2] = 0; raw[3] = u8(p[0]); break;
        case DXGI_FORMAT_R8_UNORM: raw[0] = u8(p[0]); break;
        case DXGI_FORMAT_R8G8_SNORM: raw[0] = s8(p[0]); raw[1] = s8(p[1]); break;
        case DXGI_FORMAT_R8G8B8A8_SNORM: for (int i = 0; i < 4; i++) raw[i] = s8(p[i]); break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: for (int i = 0; i < 4; i++) raw[i] = HalfToFloat(static_cast<uint16_t>(le16(p + 2 * i))); break;
        case DXGI_FORMAT_R16G16B16A16_UNORM: for (int i = 0; i < 4; i++) raw[i] = le16(p + 2 * i) / 65535.0f; break;
        case DXGI_FORMAT_R32_FLOAT: std::memcpy(raw, p, 4); break;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: std::memcpy(raw, p, 16); break;
        default: break;
    }
    for (int i = 0; i < 4; i++) {
        const uint32_t selector = D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(static_cast<uint32_t>(i), plan.swizzle);
        out[i] = selector <= 3 ? raw[selector] : (selector == 4 ? 0.0f : 1.0f);
    }
}

// ---------------------------------------------------------------- GPU harness

struct Gpu {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12InfoQueue> info;
    std::wstring name;
    bool debugLayer = false;
};

bool createGpu(bool warp, Gpu& gpu) {
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
        debug->EnableDebugLayer();
        gpu.debugLayer = true;
    }
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    ComPtr<IDXGIAdapter1> adapter;
    if (warp) {
        if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)))) return false;
    } else {
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 desc;
            adapter->GetDesc1(&desc);
            if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
            adapter.Reset();
        }
        if (!adapter) return false;
    }
    DXGI_ADAPTER_DESC1 desc;
    adapter->GetDesc1(&desc);
    gpu.name = desc.Description;
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&gpu.device)))) return false;
    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(gpu.device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&gpu.queue)))) return false;
    gpu.device.As(&gpu.info);
    return true;
}

// Copies one subresource into a readback buffer and returns its rows without the pitch padding.
bool readback(Gpu& gpu, const GpuTexture& texture, uint32_t mip, uint32_t slice, std::vector<uint8_t>& out) {
    ID3D12Resource* resource = texture.resource();
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    const UINT subresource = texture.subresource(mip, slice);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT rows;
    UINT64 rowBytes, total;
    gpu.device->GetCopyableFootprints(&desc, subresource, 1, 0, &footprint, &rows, &rowBytes, &total);
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bufferDesc = {};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = total;
    bufferDesc.Height = bufferDesc.DepthOrArraySize = bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) return false;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
    D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
    dst.pResource = buffer.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = footprint;
    src.pResource = resource;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = subresource;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    list->Close();
    ID3D12CommandList* lists[] = {list.Get()};
    gpu.queue->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    gpu.queue->Signal(fence.Get(), 1);
    fence->SetEventOnCompletion(1, event);
    WaitForSingleObject(event, INFINITE);
    CloseHandle(event);
    uint8_t* mapped;
    D3D12_RANGE range = {0, static_cast<SIZE_T>(total)};
    if (FAILED(buffer->Map(0, &range, reinterpret_cast<void**>(&mapped)))) return false;
    const uint32_t depth = footprint.Footprint.Depth;
    out.resize(static_cast<size_t>(rowBytes) * rows * depth);
    for (uint32_t z = 0; z < depth; z++)
        for (uint32_t r = 0; r < rows; r++)
            std::memcpy(out.data() + (size_t{z} * rows + r) * rowBytes,
                        mapped + footprint.Offset + (size_t{z} * rows + r) * footprint.Footprint.RowPitch, static_cast<size_t>(rowBytes));
    D3D12_RANGE none = {0, 0};
    buffer->Unmap(0, &none);
    return true;
}

// ---------------------------------------------------------------- synthetic VTF files

struct SyntheticSpec {
    uint32_t width = 16, height = 16, depth = 1, frames = 1;
    int mips = 0;                 // 0: the full chain
    ImageFormat format = ImageFormat::Bgra8888;
    uint32_t flags = 0;
    bool cube = false;
    int minor = 2;
    uint32_t seed = 1;
    bool lowRes = false;
};

void put16(std::vector<uint8_t>& v, size_t at, uint32_t x) { v[at] = static_cast<uint8_t>(x); v[at + 1] = static_cast<uint8_t>(x >> 8); }
void put32(std::vector<uint8_t>& v, size_t at, uint32_t x) { put16(v, at, x & 0xFFFF); put16(v, at + 2, x >> 16); }
void put16Raw(uint8_t* p, uint32_t x) { p[0] = static_cast<uint8_t>(x); p[1] = static_cast<uint8_t>(x >> 8); }

// Fills `count` pixels (or blocks) of `format` with random bytes that decode to finite values.
void fillPixels(ImageFormat f, std::mt19937& rng, uint8_t* bytes, size_t pixels) {
    const FormatInfo* info = GetFormatInfo(f);
    const size_t total = pixels * info->bytes;
    for (size_t i = 0; i < total; i++) bytes[i] = static_cast<uint8_t>(rng());
    std::uniform_real_distribution<float> range(-2.0f, 2.0f);
    if (f == ImageFormat::Rgba16161616F) {
        for (size_t i = 0; i < pixels * 4; i++) put16Raw(bytes + 2 * i, FloatToHalf(range(rng)));
    } else if (f == ImageFormat::R32F || f == ImageFormat::Rgb323232F || f == ImageFormat::Rgba32323232F) {
        for (size_t i = 0; i < total / 4; i++) {
            const float value = range(rng);
            std::memcpy(bytes + 4 * i, &value, 4);
        }
    }
}

struct Synthetic {
    std::vector<uint8_t> file;
    uint32_t faces = 1;
    std::vector<std::vector<uint8_t>> mipData;   // [mip]: every frame and face of the mip, frame then face order
};

constexpr uint32_t kHeader72 = 80;

Synthetic buildSynthetic(const SyntheticSpec& spec) {
    Synthetic s;
    std::mt19937 rng(spec.seed);
    s.faces = spec.cube ? 6 : 1;
    const int full = FullMipCount(spec.width, spec.height, spec.depth);
    const int mips = spec.mips ? spec.mips : full;
    const bool resources = spec.minor >= 3;
    const uint32_t headerSize = resources ? 96 : kHeader72;
    std::vector<uint8_t> header(headerSize, 0);
    std::memcpy(header.data(), "VTF\0", 4);
    put32(header, 4, 7);
    put32(header, 8, static_cast<uint32_t>(spec.minor));
    put32(header, 12, headerSize);
    put16(header, 16, spec.width);
    put16(header, 18, spec.height);
    put32(header, 20, spec.flags | (spec.cube ? VtfFlag::EnvMap : 0));
    put16(header, 24, spec.frames);
    put16(header, 26, spec.cube ? 0xFFFF : 0);   // no spheremap face
    const float reflect = 0.5f;
    for (int i = 0; i < 3; i++) std::memcpy(header.data() + 32 + 4 * i, &reflect, 4);
    const float bump = 1.0f;
    std::memcpy(header.data() + 48, &bump, 4);
    put32(header, 52, static_cast<uint32_t>(spec.format));
    header[56] = static_cast<uint8_t>(mips);
    put32(header, 57, spec.lowRes ? static_cast<uint32_t>(ImageFormat::Rgb888) : 0xFFFFFFFFu);
    header[61] = header[62] = spec.lowRes ? 4 : 0;
    put16(header, 63, spec.depth);

    std::vector<uint8_t> lowRes;
    if (spec.lowRes) {
        lowRes.resize(4 * 4 * 3);
        for (auto& b : lowRes) b = static_cast<uint8_t>(rng());
    }
    std::vector<uint8_t> image;
    s.mipData.resize(static_cast<size_t>(mips));
    for (int mip = 0; mip < mips; mip++) {
        const uint32_t w = MipDimension(spec.width, mip), h = MipDimension(spec.height, mip), d = MipDimension(spec.depth, mip);
        const uint64_t one = ImageBytes(spec.format, w, h, d);
        auto& data = s.mipData[static_cast<size_t>(mip)];
        data.resize(static_cast<size_t>(one * spec.frames * s.faces));
        const FormatInfo* info = GetFormatInfo(spec.format);
        fillPixels(spec.format, rng, data.data(), data.size() / info->bytes);
    }
    if (resources) {
        put32(header, 68, 2);
        const uint32_t lowResOffset = headerSize;
        const uint32_t imageOffset = headerSize + static_cast<uint32_t>(lowRes.size());
        // entry 0: the thumbnail when there is one, otherwise the LOD clamp stored inline
        put32(header, 80, spec.lowRes ? VtfResourceTag::LowRes : VtfResourceTag::Lod);
        if (spec.lowRes) put32(header, 84, lowResOffset);
        else { header[83] = 0x02; put32(header, 84, 0x0404); }
        put32(header, 88, VtfResourceTag::Image);
        put32(header, 92, imageOffset);
    }
    s.file = header;
    s.file.insert(s.file.end(), lowRes.begin(), lowRes.end());
    for (int mip = mips - 1; mip >= 0; mip--) s.file.insert(s.file.end(), s.mipData[static_cast<size_t>(mip)].begin(), s.mipData[static_cast<size_t>(mip)].end());
    return s;
}

class MemoryOpener final : public FileOpener {
public:
    void add(std::string name, std::vector<uint8_t> bytes) { files_[std::move(name)] = std::make_shared<std::vector<uint8_t>>(std::move(bytes)); }
    std::unique_ptr<ByteSource> open(std::string_view name) const override {
        const auto found = files_.find(std::string(name));
        if (found == files_.end()) return nullptr;
        return std::make_unique<MemorySource>(*found->second);
    }

private:
    std::map<std::string, std::shared_ptr<std::vector<uint8_t>>> files_;
};

// Counts the bytes read, to show that a ranged read reads only its range.
class CountingSource final : public ByteSource {
public:
    explicit CountingSource(const ByteSource& inner) : inner_(inner) {}
    uint64_t size() const override { return inner_.size(); }
    size_t readAt(uint64_t offset, void* destination, size_t length) const override {
        bytesRead += length;
        return inner_.readAt(offset, destination, length);
    }
    mutable uint64_t bytesRead = 0;

private:
    const ByteSource& inner_;
};

// ---------------------------------------------------------------- verifying a texture's GPU contents

struct Expect {
    ImageFormat format = ImageFormat::Unknown;
    uint32_t frames = 1, faces = 1;
    std::function<const uint8_t*(uint32_t frame, uint32_t face, int fileMip)> data;
};

struct Tally {
    uint64_t pixels = 0, mips = 0, blockBytes = 0;
    double maxError = 0, maxDecodeError = 0;
};

bool close(float a, float b, double& error) {
    if (std::isnan(a) && std::isnan(b)) return true;
    if (a == b) return true;   // equal infinities
    const double diff = std::fabs(static_cast<double>(a) - b);
    if (diff > error) error = diff;
    return diff <= std::max(0.003, 1e-5 * std::fabs(static_cast<double>(b)));
}

constexpr double kBlockDecodeTolerance = 0.0075;   // integer palette steps against floating point ones

// Checks every resident mip of every frame and face against the file's bytes.
bool verifyTexture(Gpu& gpu, Texture& texture, const Expect& expect, Tally& tally, const char* label) {
    const TextureProps& p = texture.props();
    const FormatInfo* info = GetFormatInfo(expect.format);
    bool ok = true;
    for (uint32_t frame = 0; frame < expect.frames && ok; frame++) {
        const TextureView view = texture.view(frame);
        if (!view.gpu || view.standIn) {
            check(false, "%s: frame %u has no texture", label, frame);
            return false;
        }
        const GpuFormat plan = view.gpu->desc().format;
        for (uint32_t gpuMip = view.firstMip; gpuMip < p.mips && ok; gpuMip++) {
            const int fileMip = static_cast<int>(gpuMip + p.baseMip);
            const uint32_t w = MipDimension(p.mappingWidth, fileMip), h = MipDimension(p.mappingHeight, fileMip), d = MipDimension(p.mappingDepth, fileMip);
            for (uint32_t face = 0; face < view.gpu->arraySlices(); face++) {
                const uint8_t* src = expect.data(frame, face, fileMip);
                std::vector<uint8_t> raw;
                if (!readback(gpu, *view.gpu, gpuMip, face, raw)) {
                    check(false, "%s: readback of mip %u failed", label, gpuMip);
                    return false;
                }
                tally.mips++;
                std::vector<float> decoded(size_t{w} * h * d * 4);
                const bool decodedOk = DecodeToRgbaF(expect.format, src, w, h, d, decoded.data());
                check(decodedOk, "%s: DecodeToRgbaF refused mip %d", label, fileMip);
                if (info->blockSize > 1) {
                    const uint32_t columns = (w + 3) / 4, rows = (h + 3) / 4;
                    const size_t rowBytes = size_t{columns} * info->bytes;
                    bool same = raw.size() == rowBytes * rows * d;
                    for (uint32_t z = 0; z < d && same; z++)
                        for (uint32_t r = 0; r < rows && same; r++)
                            same = std::memcmp(raw.data() + (size_t{z} * rows + r) * rowBytes, src + (size_t{z} * rows + r) * rowBytes, rowBytes) == 0;
                    tally.blockBytes += raw.size();
                    if (!same) { check(false, "%s: mip %d block bytes differ from the file", label, fileMip); ok = false; }
                    for (uint32_t z = 0; z < d && ok; z++)
                        for (uint32_t by = 0; by < rows && ok; by++)
                            for (uint32_t bx = 0; bx < columns && ok; bx++) {
                                float block[16][4];
                                referenceBlock(expect.format, src + ((size_t{z} * rows + by) * columns + bx) * info->bytes, block);
                                for (int i = 0; i < 16; i++) {
                                    const uint32_t x = bx * 4 + i % 4, y = by * 4 + i / 4;
                                    if (x >= w || y >= h) continue;
                                    const float* got = &decoded[((size_t{z} * h + y) * w + x) * 4];
                                    float expected[4] = {block[i][0], block[i][1], block[i][2], block[i][3]};
                                    if (expect.format == ImageFormat::Ati2n) std::swap(expected[0], expected[1]);   // the production decode keeps file order
                                    const int channels = expect.format == ImageFormat::Ati2n ? 2 : expect.format == ImageFormat::Ati1n ? 1 : 4;
                                    for (int c = 0; c < channels; c++) {
                                        const double diff = std::fabs(got[c] - expected[c]);
                                        tally.maxDecodeError = std::max(tally.maxDecodeError, diff);
                                        if (diff > kBlockDecodeTolerance) { check(false, "%s: mip %d block decode channel %d differs by %.4f", label, fileMip, c, diff); ok = false; break; }
                                    }
                                    if (!ok) break;
                                }
                            }
                } else {
                    const size_t gpuPixel = plan.bytes;
                    if (raw.size() != size_t{w} * h * d * gpuPixel) { check(false, "%s: mip %d readback is %zu bytes", label, fileMip, raw.size()); return false; }
                    for (uint32_t z = 0; z < d && ok; z++)
                        for (uint32_t y = 0; y < h && ok; y++)
                            for (uint32_t x = 0; x < w && ok; x++) {
                                const size_t index = (size_t{z} * h + y) * w + x;
                                float expected[4], sampled[4];
                                referencePixel(expect.format, src + index * info->bytes, expected);
                                sampleGpuPixel(plan, raw.data() + index * gpuPixel, sampled);
                                for (int c = 0; c < 4; c++) {
                                    if (!close(sampled[c], expected[c], tally.maxError)) {
                                        check(false, "%s: mip %d (%u,%u,%u) channel %d: gpu %.5f, expected %.5f", label, fileMip, x, y, z, c, sampled[c], expected[c]);
                                        ok = false;
                                        break;
                                    }
                                    const uint32_t selector = D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(static_cast<uint32_t>(c), plan.swizzle);
                                    double decodeError = 0;
                                    if (selector != 5 && !close(decoded[index * 4 + static_cast<size_t>(c)], expected[c], decodeError)) {
                                        check(false, "%s: mip %d (%u,%u,%u) channel %d: decoder %.5f, expected %.5f", label, fileMip, x, y, z, c, decoded[index * 4 + static_cast<size_t>(c)], expected[c]);
                                        ok = false;
                                        break;
                                    }
                                    tally.maxDecodeError = std::max(tally.maxDecodeError, decodeError);
                                }
                                tally.pixels++;
                            }
                }
            }
        }
    }
    return ok;
}

Expect expectFromSynthetic(const Synthetic& s, const SyntheticSpec& spec) {
    Expect e;
    e.format = spec.format;
    e.frames = spec.frames;
    e.faces = s.faces;
    e.data = [&s, spec](uint32_t frame, uint32_t face, int mip) {
        const auto& all = s.mipData[static_cast<size_t>(mip)];
        const size_t one = all.size() / (spec.frames * s.faces);
        return all.data() + (size_t{frame} * s.faces + face) * one;
    };
    return e;
}

Expect expectFromFile(const std::vector<uint8_t>& file, const VtfInfo& info) {
    Expect e;
    e.format = info.format;
    e.frames = info.frames;
    e.faces = info.gpuFaces();
    e.data = [&file, &info](uint32_t frame, uint32_t face, int mip) { return file.data() + VtfFaceOffset(info, mip, frame, face); };
    return e;
}

// Runs frames until every texture is Full or Failed, or the time is up.
bool settle(TextureSystem& system, const std::vector<Texture*>& textures, double timeoutMs, int* framesUsed = nullptr) {
    static uint64_t frame = 1000;
    const double start = nowMs();
    int frames = 0;
    for (;;) {
        system.beginFrame(++frame);
        system.pump();
        frames++;
        bool done = true;
        for (Texture* t : textures) {
            const TextureState s = t->state();
            if (s != TextureState::Full && s != TextureState::Failed) done = false;
        }
        if (done) break;
        if (nowMs() - start > timeoutMs) {
            const TextureStats st = system.stats();
            std::printf("  settle timeout: chains %u, loaded %llu, failed %llu, mips %llu, deferred %llu\n", st.chainsActive, (unsigned long long)st.texturesLoaded, (unsigned long long)st.texturesFailed, (unsigned long long)st.mipsUploaded, (unsigned long long)st.jobsDeferred);
            if (framesUsed) *framesUsed = frames;
            return false;
        }
        Sleep(1);
    }
    system.waitForIdle(5000);
    system.pump();
    if (framesUsed) *framesUsed = frames;
    return true;
}

// ---------------------------------------------------------------- the installed game's VTF files

struct CorpusFile {
    std::string name;     // "materials/.../x.vtf"
    uint64_t size = 0;
    VtfInfo info;
};

struct Corpus {
    g64fs::SearchPaths paths;
    std::unique_ptr<SearchPathOpener> opener;
    std::vector<std::string> names;
    std::vector<CorpusFile> files;
    bool available = false;
};

void mountCorpus(Corpus& corpus) {
    namespace fs = std::filesystem;
    const fs::path root = kGameDirectory;
    if (!fs::exists(root / "garrysmod")) return;
    corpus.paths.add((root / "garrysmod").string(), "game", g64fs::AddType::ToTail);
    for (const char* folder : {"garrysmod", "platform", "sourceengine"})
        for (const auto& entry : fs::directory_iterator(root / folder))
            if (entry.path().filename().string().find("_dir.vpk") != std::string::npos)
                corpus.paths.add(entry.path().string(), "game", g64fs::AddType::ToTail);
    corpus.opener = std::make_unique<SearchPathOpener>(corpus.paths);

    std::set<std::string> seen;
    const auto set = corpus.paths.snapshot();
    for (const auto& entry : set->paths) {
        if (!entry->isPack()) continue;
        std::function<void(const std::string&)> walk = [&](const std::string& directory) {
            entry->pack->forEachInDirectory(directory, [&](std::string_view leaf, bool isDirectory) {
                const std::string path = g64fs::joinRelative(directory, leaf);
                if (isDirectory) walk(path);
                else if (g64fs::endsWithNoCase(path, ".vtf")) seen.insert(path);
            });
        };
        walk("");
    }
    std::error_code error;
    for (fs::recursive_directory_iterator it(root / "garrysmod" / "materials", fs::directory_options::skip_permission_denied, error), end; it != end; it.increment(error)) {
        if (error) break;
        if (it->is_regular_file() && g64fs::endsWithNoCase(it->path().string(), ".vtf"))
            seen.insert(g64fs::toLowerAscii(fs::relative(it->path(), root / "garrysmod").generic_string()));
    }
    corpus.names.assign(seen.begin(), seen.end());
    corpus.available = !corpus.names.empty();
}

void testCorpusScan(Corpus& corpus) {
    std::printf("\n[B] corpus scan\n");
    if (!corpus.available) { std::printf("  game files not found: skipped\n"); return; }
    std::map<int, uint64_t> byVersion;
    std::map<std::string, uint64_t> byFormat, errors;
    uint64_t exact = 0, trailing = 0, short_ = 0, cubes = 0, volumes = 0, animated = 0, withLowRes = 0, withResources = 0;
    struct Rule { uint64_t six = 0, seven = 0, neither = 0, both = 0; };
    std::map<std::string, Rule> cubeRules;
    const double start = nowMs();
    uint64_t bytesRead = 0;
    for (const std::string& name : corpus.names) {
        auto source = corpus.opener->open(name);
        if (!source) { errors["unopenable"]++; continue; }
        CountingSource counted(*source);
        VtfInfo info;
        const VtfError error = ReadVtfInfo(counted, info);
        bytesRead += counted.bytesRead;
        if (error != VtfError::None) { errors[VtfErrorName(error)]++; continue; }
        byVersion[info.versionMinor]++;
        byFormat[GetFormatInfo(info.format)->name]++;
        if (info.imageEnd == info.fileSize) exact++;
        else if (info.imageEnd < info.fileSize) trailing++;
        else short_++;
        if (info.isCubeMap()) {
            cubes++;
            uint64_t perFace = 0;
            for (uint32_t m = 0; m < info.mips; m++) perFace += info.mipBlockBytes[m] * info.frames;
            const uint64_t end6 = info.imageOffset + perFace * 6, end7 = info.imageOffset + perFace * 7;
            char key[64];
            std::snprintf(key, sizeof key, "7.%d firstFrame=%s", info.versionMinor, info.firstFrame == 0xFFFF ? "FFFF" : "other");
            Rule& rule = cubeRules[key];
            if (end6 == info.fileSize && end7 == info.fileSize) rule.both++;
            else if (end6 == info.fileSize) rule.six++;
            else if (end7 == info.fileSize) rule.seven++;
            else rule.neither++;
        }
        if (info.depth > 1) volumes++;
        if (info.frames > 1) animated++;
        if (info.lowResBytes) withLowRes++;
        if (info.resourceCount) withResources++;
    }
    const double elapsed = nowMs() - start;
    std::printf("  %zu files, headers read in %.0f ms (%.1f us each, %.1f KiB read in all)\n", corpus.names.size(), elapsed,
                elapsed * 1000 / static_cast<double>(corpus.names.size()), static_cast<double>(bytesRead) / 1024);
    for (auto& [version, count] : byVersion) std::printf("  version 7.%d: %llu\n", version, static_cast<unsigned long long>(count));
    for (auto& [format, count] : byFormat) std::printf("  format %-16s %llu\n", format.c_str(), static_cast<unsigned long long>(count));
    for (auto& [error, count] : errors) std::printf("  refused: %-22s %llu\n", error.c_str(), static_cast<unsigned long long>(count));
    std::printf("  layout: image ends exactly at the file end %llu, file has trailing bytes %llu, file too short %llu\n",
                static_cast<unsigned long long>(exact), static_cast<unsigned long long>(trailing), static_cast<unsigned long long>(short_));
    std::printf("  cubemaps %llu, volumes %llu, animated %llu, with thumbnail %llu, with resource table %llu\n", static_cast<unsigned long long>(cubes),
                static_cast<unsigned long long>(volumes), static_cast<unsigned long long>(animated), static_cast<unsigned long long>(withLowRes),
                static_cast<unsigned long long>(withResources));
    for (auto& [key, rule] : cubeRules)
        std::printf("  cube faces, %s: file size fits 6 faces %llu, 7 faces %llu, both %llu, neither %llu\n", key.c_str(), static_cast<unsigned long long>(rule.six),
                    static_cast<unsigned long long>(rule.seven), static_cast<unsigned long long>(rule.both), static_cast<unsigned long long>(rule.neither));
    check(short_ == 0, "%llu files are shorter than their header says yet were accepted", static_cast<unsigned long long>(short_));
    uint64_t refusedCount = 0;
    for (auto& [error, count] : errors) refusedCount += count;
    check(refusedCount == 0, "%llu real files were refused", static_cast<unsigned long long>(refusedCount));
    for (auto& [key, rule] : cubeRules) check(rule.neither == 0, "cube rule %s: %llu files fit neither", key.c_str(), static_cast<unsigned long long>(rule.neither));
}

// ---------------------------------------------------------------- ranged reads

void checkRangedReads(const std::vector<uint8_t>& file, const char* label) {
    MemorySource memory(file);
    VtfInfo info;
    if (ReadVtfInfo(memory, info) != VtfError::None) { check(false, "%s: header refused", label); return; }
    const int mips = static_cast<int>(info.mips);
    int rangesChecked = 0;
    for (int first = 0; first < mips; first++)
        for (int last = first; last < mips; last++) {
            CountingSource counted(memory);
            std::vector<uint8_t> got;
            const VtfError error = ReadVtfMips(counted, info, first, last, got);
            const VtfSpan span = VtfMipSpan(info, first, last);
            bool same = error == VtfError::None && got.size() == span.bytes && span.offset + span.bytes <= file.size() &&
                        std::memcmp(got.data(), file.data() + span.offset, got.size()) == 0;
            check(same, "%s: ranged read of mips %d..%d differs from the full file", label, first, last);
            check(counted.bytesRead <= span.bytes, "%s: ranged read of mips %d..%d read %llu bytes for a %llu byte range", label, first, last,
                  static_cast<unsigned long long>(counted.bytesRead), static_cast<unsigned long long>(span.bytes));
            rangesChecked++;
        }
    // a range outside the file's mips is refused
    std::vector<uint8_t> none;
    check(ReadVtfMips(memory, info, 0, mips, none) != VtfError::None, "%s: a range past the last mip was accepted", label);
    check(ReadVtfMips(memory, info, 2, 1, none) != VtfError::None || mips < 2, "%s: an empty range was accepted", label);
    (void)rangesChecked;
}

void testRangedReads(Corpus& corpus) {
    std::printf("\n[C] ranged reads against full reads\n");
    int files = 0;
    for (ImageFormat f : {ImageFormat::Rgba8888, ImageFormat::Dxt1, ImageFormat::Dxt5, ImageFormat::Rgb888, ImageFormat::Ati2n}) {
        SyntheticSpec spec;
        spec.format = f;
        spec.width = 64;
        spec.height = 32;
        spec.frames = 2;
        spec.lowRes = true;
        const Synthetic s = buildSynthetic(spec);
        checkRangedReads(s.file, GetFormatInfo(f)->name);
        files++;
    }
    {
        SyntheticSpec cube;
        cube.cube = true;
        cube.width = cube.height = 16;
        cube.format = ImageFormat::Dxt1;
        checkRangedReads(buildSynthetic(cube).file, "cube");
        SyntheticSpec volume;
        volume.depth = 4;
        volume.width = volume.height = 8;
        volume.format = ImageFormat::Bgra8888;
        checkRangedReads(buildSynthetic(volume).file, "volume");
        SyntheticSpec modern;
        modern.minor = 5;
        modern.lowRes = true;
        checkRangedReads(buildSynthetic(modern).file, "7.5 with resource table");
        files += 3;
    }
    if (corpus.available) {
        std::map<std::string, int> perFormat;
        for (const std::string& name : corpus.names) {
            auto source = corpus.opener->open(name);
            VtfInfo info;
            if (!source || ReadVtfInfo(*source, info) != VtfError::None || info.fileSize > (6u << 20)) continue;
            int& taken = perFormat[GetFormatInfo(info.format)->name];
            if (taken >= 2) continue;
            taken++;
            std::vector<uint8_t> bytes(static_cast<size_t>(source->size()));
            source->readAt(0, bytes.data(), bytes.size());
            checkRangedReads(bytes, name.c_str());
            files++;
        }
    }
    std::printf("  %d files checked\n", files);
}

// ---------------------------------------------------------------- malformed files

enum class Outcome { Refused, AcceptedConsistent, AcceptedBad };

// A file the reader accepts must have a layout inside the file and mips it can read without error.
Outcome classify(const std::vector<uint8_t>& bytes) {
    MemorySource source(bytes);
    VtfInfo info;
    if (ReadVtfInfo(source, info) != VtfError::None) return Outcome::Refused;
    if (info.imageEnd > info.fileSize || info.imageOffset > info.imageEnd || info.mips < 1 || info.mips > kMaxMipLevels ||
        info.width == 0 || info.height == 0 || info.width > kMaxDimension || info.height > kMaxDimension || info.frames == 0)
        return Outcome::AcceptedBad;
    std::vector<uint8_t> data;
    if (ReadVtfMips(source, info, 0, static_cast<int>(info.mips) - 1, data) != VtfError::None) return Outcome::AcceptedBad;
    if (info.lowResBytes && ReadVtfLowRes(source, info, data) != VtfError::None) return Outcome::AcceptedBad;
    return Outcome::AcceptedConsistent;
}

void testMalformed() {
    std::printf("\n[E] malformed files\n");
    std::mt19937 rng(7);
    uint64_t refused = 0, accepted = 0, bad = 0;
    auto run = [&](const std::vector<uint8_t>& bytes, const char* what, bool mustRefuse) {
        const Outcome outcome = classify(bytes);
        if (outcome == Outcome::Refused) refused++;
        else if (outcome == Outcome::AcceptedConsistent) accepted++;
        else bad++;
        check(outcome != Outcome::AcceptedBad, "%s: accepted with an inconsistent layout", what);
        if (mustRefuse) check(outcome == Outcome::Refused, "%s: accepted", what);
    };
    SyntheticSpec specs[3];
    specs[0].format = ImageFormat::Dxt5;
    specs[1].minor = 5;
    specs[1].lowRes = true;
    specs[1].format = ImageFormat::Bgra8888;
    specs[2].cube = true;
    specs[2].format = ImageFormat::Dxt1;
    specs[2].width = specs[2].height = 8;
    for (const SyntheticSpec& spec : specs) {
        const Synthetic s = buildSynthetic(spec);
        run(s.file, "intact", false);
        check(classify(s.file) == Outcome::AcceptedConsistent, "an intact synthetic file was refused");
        // every prefix is refused: the image data is missing
        for (size_t length = 0; length < s.file.size(); length++) run(std::vector<uint8_t>(s.file.begin(), s.file.begin() + static_cast<ptrdiff_t>(length)), "truncated", true);
        // every header byte set to a few extreme values
        for (size_t at = 0; at < 100 && at < s.file.size(); at++)
            for (int value : {0x00, 0x01, 0x7F, 0x80, 0xFF}) {
                std::vector<uint8_t> copy = s.file;
                copy[at] = static_cast<uint8_t>(value);
                run(copy, "byte changed", false);
            }
        // random changes anywhere in the header and the resource table
        for (int i = 0; i < 20000; i++) {
            std::vector<uint8_t> copy = s.file;
            const int changes = 1 + static_cast<int>(rng() % 4);
            for (int c = 0; c < changes; c++) copy[rng() % std::min<size_t>(copy.size(), 128)] = static_cast<uint8_t>(rng());
            run(copy, "random header change", false);
        }
        // trailing bytes are harmless
        std::vector<uint8_t> longer = s.file;
        longer.insert(longer.end(), 100, 0);
        check(classify(longer) == Outcome::AcceptedConsistent, "trailing bytes made a file unreadable");
    }
    // specific attacks on a 7.3 file
    SyntheticSpec modern;
    modern.minor = 3;
    const Synthetic base = buildSynthetic(modern);
    auto patch32 = [&](size_t at, uint32_t value) {
        std::vector<uint8_t> copy = base.file;
        put32(copy, at, value);
        return copy;
    };
    run(patch32(68, 0xFFFFFFFFu), "resource count 2^32-1", true);
    run(patch32(68, 33), "resource count 33", true);
    run(patch32(68, 0), "no resources", true);
    run(patch32(92, 0xFFFFFFFFu), "image offset 2^32-1", true);
    run(patch32(92, 0), "image offset in the header", true);
    run(patch32(12, 0xFFFFFFF0u), "header size 2^32-16", true);
    run(patch32(12, 4), "header size 4", true);
    run(patch32(4, 8), "major version 8", true);
    run(patch32(8, 9), "minor version 9", true);
    {
        std::vector<uint8_t> copy = base.file;
        put16(copy, 16, 65535);
        put16(copy, 18, 65535);
        run(copy, "65535x65535", true);
        copy = base.file;
        put16(copy, 24, 65535);
        run(copy, "65535 frames", true);
        copy = base.file;
        copy[56] = 255;
        run(copy, "255 mips", true);
        copy = base.file;
        put32(copy, 52, 7);
        run(copy, "palette format", true);
        copy = base.file;
        put32(copy, 52, 0x7FFFFFFF);
        run(copy, "format 2^31-1", true);
        copy = base.file;
        put32(copy, 20, 0xFFFFFFFFu);
        run(copy, "every flag", false);
        copy = base.file;
        std::memcpy(copy.data(), "XTF\0", 4);
        run(copy, "bad signature", true);
        copy = base.file;
        put32(copy, 88, VtfResourceTag::Lod);
        run(copy, "image resource replaced", true);
        copy = base.file;
        put32(copy, 80, VtfResourceTag::Image);
        put32(copy, 84, 96);
        run(copy, "duplicate image resource", true);
    }
    std::printf("  %llu refused, %llu accepted consistent, %llu accepted with a bad layout\n", static_cast<unsigned long long>(refused),
                static_cast<unsigned long long>(accepted), static_cast<unsigned long long>(bad));
}

// ---------------------------------------------------------------- tests that need a GPU

struct Rig {
    Gpu& gpu;
    GpuUploader uploader;
    MemoryOpener memory;
    std::unique_ptr<TextureSystem> system;
    bool (*integerHdr)() = nullptr;

    explicit Rig(Gpu& g) : gpu(g) {}
    bool start(const FileOpener& files, uint64_t budget = 16ull << 20, int picmip = 0) {
        if (!uploader.create(gpu.device.Get(), 8ull << 20)) return false;
        TextureSystemConfig config;
        config.core = G64CoreGet();
        config.device = gpu.device.Get();
        config.uploader = &uploader;
        config.files = &files;
        config.frameUploadBudget = budget;
        config.picmip = picmip;
        config.integerHdr = integerHdr;
        system = TextureSystem::create(config);
        return system != nullptr;
    }
    ~Rig() {
        if (system) system->waitForIdle(5000);
        system.reset();
    }
};

std::vector<SyntheticSpec> allFormatSpecs() {
    std::vector<SyntheticSpec> specs;
    uint32_t seed = 100;
    for (int f = 0; f < static_cast<int>(ImageFormat::Count); f++) {
        const ImageFormat format = static_cast<ImageFormat>(f);
        const FormatInfo* info = GetFormatInfo(format);
        if (!info || !info->inVtf) continue;
        for (auto [w, h] : {std::pair<uint32_t, uint32_t>{37, 21}, {16, 16}, {4, 8}}) {
            SyntheticSpec spec;
            spec.format = format;
            spec.width = w;
            spec.height = h;
            spec.seed = seed++;
            specs.push_back(spec);
        }
    }
    return specs;
}

void testSyntheticFormats(Gpu& gpu) {
    std::printf("\n[D] every format through the streaming path and the GPU\n");
    Rig rig(gpu);
    std::vector<SyntheticSpec> specs = allFormatSpecs();
    std::vector<Synthetic> files;
    std::vector<std::string> names;
    for (size_t i = 0; i < specs.size(); i++) {
        files.push_back(buildSynthetic(specs[i]));
        names.push_back("materials/synthetic/f" + std::to_string(i) + ".vtf");
        rig.memory.add(names.back(), files.back().file);
    }
    // extra shapes: odd and tiny sizes, mip counts, animation, cube, volume, big mips, newer versions, thumbnails
    auto add = [&](SyntheticSpec spec) {
        files.push_back(buildSynthetic(spec));
        names.push_back("materials/synthetic/x" + std::to_string(names.size()) + ".vtf");
        rig.memory.add(names.back(), files.back().file);
        specs.push_back(spec);
    };
    for (ImageFormat f : {ImageFormat::Dxt1, ImageFormat::Dxt3, ImageFormat::Dxt5, ImageFormat::Ati1n, ImageFormat::Ati2n})
        for (auto [w, h] : {std::pair<uint32_t, uint32_t>{1, 1}, {2, 2}, {3, 3}, {5, 5}, {7, 13}, {128, 64}}) {
            SyntheticSpec s;
            s.format = f; s.width = w; s.height = h; s.seed = 900 + w;
            add(s);
        }
    for (ImageFormat f : {ImageFormat::Dxt1, ImageFormat::Bgra8888, ImageFormat::Rgba16161616F, ImageFormat::Rgb888}) {
        SyntheticSpec cube; cube.format = f; cube.cube = true; cube.width = cube.height = 32; cube.seed = 77;
        add(cube);
        SyntheticSpec volume; volume.format = f; volume.depth = 8; volume.width = volume.height = 16; volume.seed = 78;
        add(volume);
        SyntheticSpec animated; animated.format = f; animated.frames = 3; animated.width = 32; animated.height = 8; animated.seed = 79;
        add(animated);
    }
    for (int minor : {0, 1, 2, 3, 4, 5}) {
        SyntheticSpec s; s.minor = minor; s.format = ImageFormat::Dxt5; s.width = 64; s.height = 64; s.lowRes = true; s.seed = 500 + static_cast<uint32_t>(minor);
        add(s);
    }
    {
        SyntheticSpec big; big.format = ImageFormat::Bgra8888; big.width = big.height = 256; big.seed = 31;     // mips above the tail limit
        add(big);
        SyntheticSpec big2; big2.format = ImageFormat::Dxt5; big2.width = 1024; big2.height = 512; big2.seed = 32;
        add(big2);
        SyntheticSpec partial; partial.format = ImageFormat::Bgra8888; partial.width = partial.height = 64; partial.mips = 3; partial.seed = 33;   // fewer mips than the full chain
        add(partial);
        SyntheticSpec cubeBig; cubeBig.format = ImageFormat::Dxt1; cubeBig.cube = true; cubeBig.width = cubeBig.height = 128; cubeBig.seed = 34;
        add(cubeBig);
    }
    if (!rig.start(rig.memory)) { check(false, "texture system did not start"); return; }
    std::vector<Texture*> textures;
    for (const std::string& name : names) textures.push_back(rig.system->loadFile(name.substr(10), "Textures"));
    int frames = 0;
    check(settle(*rig.system, textures, 8000, &frames), "textures did not settle");
    Tally tally;
    std::map<std::string, int> okPerFormat;
    int failed = 0;
    for (size_t i = 0; i < textures.size(); i++) {
        char label[96];
        const SyntheticSpec& spec = specs[i];
        std::snprintf(label, sizeof label, "%s %ux%ux%u%s%s v7.%d", GetFormatInfo(spec.format)->name, spec.width, spec.height, spec.depth, spec.cube ? " cube" : "",
                      spec.frames > 1 ? " anim" : "", spec.minor);
        if (textures[i]->state() != TextureState::Full) {
            check(false, "%s: state %d", label, static_cast<int>(textures[i]->state()));
            failed++;
            continue;
        }
        if (verifyTexture(gpu, *textures[i], expectFromSynthetic(files[i], spec), tally, label)) okPerFormat[GetFormatInfo(spec.format)->name]++;
        else failed++;
    }
    std::printf("  %zu textures settled in %d frames; %llu mips read back, %llu pixels compared, %llu block bytes identical\n", textures.size(), frames,
                static_cast<unsigned long long>(tally.mips), static_cast<unsigned long long>(tally.pixels), static_cast<unsigned long long>(tally.blockBytes));
    std::printf("  largest difference gpu vs reference %.6f, decoder vs reference %.6f; %d textures failed\n", tally.maxError, tally.maxDecodeError, failed);
    for (auto& [format, count] : okPerFormat) std::printf("    %-16s %d textures verified\n", format.c_str(), count);
}

void testCorpusTextures(Gpu& gpu, Corpus& corpus) {
    std::printf("\n[F] real files through the streaming path and the GPU\n");
    if (!corpus.available) { std::printf("  game files not found: skipped\n"); return; }
    struct Pick { std::string name; uint64_t size; };
    std::map<std::string, std::vector<Pick>> groups;
    for (const std::string& name : corpus.names) {
        auto source = corpus.opener->open(name);
        VtfInfo info;
        if (!source || ReadVtfInfo(*source, info) != VtfError::None) continue;
        std::string key = GetFormatInfo(info.format)->name;
        if (info.isCubeMap()) key += " cube";
        if (info.depth > 1) key += " volume";
        if (info.frames > 1) key += " animated";
        groups[key].push_back({name, info.fileSize});
    }
    std::vector<std::string> chosen;
    for (auto& [key, picks] : groups) {
        std::sort(picks.begin(), picks.end(), [](const Pick& a, const Pick& b) { return a.size < b.size; });
        chosen.push_back(picks[0].name);
        if (picks.size() > 2) chosen.push_back(picks[picks.size() / 2].name);
        for (auto it = picks.rbegin(); it != picks.rend(); ++it)
            if (it->size <= (6u << 20)) { chosen.push_back(it->name); break; }
    }
    std::sort(chosen.begin(), chosen.end());
    chosen.erase(std::unique(chosen.begin(), chosen.end()), chosen.end());
    Rig rig(gpu);
    if (!rig.start(*corpus.opener)) { check(false, "texture system did not start"); return; }
    std::vector<Texture*> textures;
    for (const std::string& name : chosen) textures.push_back(rig.system->loadFile(name.substr(10), "Textures"));
    int frames = 0;
    const double start = nowMs();
    check(settle(*rig.system, textures, 120000, &frames), "textures did not settle");
    const double loadMs = nowMs() - start;
    Tally tally;
    uint64_t fileBytes = 0;
    int verified = 0;
    for (size_t i = 0; i < textures.size(); i++) {
        if (textures[i]->state() != TextureState::Full) { check(false, "%s: state %d", chosen[i].c_str(), static_cast<int>(textures[i]->state())); continue; }
        auto source = corpus.opener->open(chosen[i]);
        std::vector<uint8_t> bytes(static_cast<size_t>(source->size()));
        source->readAt(0, bytes.data(), bytes.size());
        fileBytes += bytes.size();
        VtfInfo info;
        MemorySource memory(bytes);
        ReadVtfInfo(memory, info);
        if (verifyTexture(gpu, *textures[i], expectFromFile(bytes, info), tally, chosen[i].c_str())) verified++;
    }
    std::printf("  %zu files (%.1f MiB) from %zu format/shape groups loaded in %.0f ms over %d frames, %d verified\n", chosen.size(),
                static_cast<double>(fileBytes) / (1 << 20), groups.size(), loadMs, frames, verified);
    std::printf("  %llu mips read back, %llu pixels compared, %llu block bytes identical; max difference gpu %.6f, decoder %.6f\n",
                static_cast<unsigned long long>(tally.mips), static_cast<unsigned long long>(tally.pixels), static_cast<unsigned long long>(tally.blockBytes),
                tally.maxError, tally.maxDecodeError);
    const TextureStats stats = rig.system->stats();
    std::printf("  stats: %llu loaded, %llu failed, %llu mips, %.1f MiB uploaded, %llu deferred\n", static_cast<unsigned long long>(stats.texturesLoaded),
                static_cast<unsigned long long>(stats.texturesFailed), static_cast<unsigned long long>(stats.mipsUploaded),
                static_cast<double>(stats.bytesUploaded) / (1 << 20), static_cast<unsigned long long>(stats.jobsDeferred));
}

// Streaming behaviour: a small budget spreads a texture's mips over several frames, picmip drops the top mips.
void testStreaming(Gpu& gpu) {
    std::printf("\n[G] streaming order, budget and picmip\n");
    check(GameMipCount(256, 256, 1, 0) == 4 && GameMipCount(2048, 256, 1, 0) == 4 && GameMipCount(32, 512, 1, 0) == 1 &&
              GameMipCount(256, 256, 1, VtfFlag::AllMips) == 9 && GameMipCount(256, 256, 1, VtfFlag::NoMip) == 1,
          "mip chains end at 32 texels, as the game's");
    SyntheticSpec spec;
    spec.format = ImageFormat::Bgra8888;
    spec.width = spec.height = 512;
    spec.seed = 5;
    const Synthetic file = buildSynthetic(spec);
    {
        Rig rig(gpu);
        rig.memory.add("materials/stream/big.vtf", file.file);
        if (!rig.start(rig.memory, 64 << 10)) { check(false, "start"); return; }
        Texture* texture = rig.system->loadFile("stream/big", "Textures");
        std::set<int> seen;
        int frames = 0;
        bool standInFirst = true;
        const TextureView first = texture->view();
        standInFirst = first.standIn;
        uint32_t lastFirstMip = 99;
        bool monotonic = true;
        for (uint64_t f = 1; f < 5000 && texture->state() != TextureState::Full; f++) {
            rig.system->beginFrame(f);
            rig.system->pump();
            seen.insert(static_cast<int>(texture->state()));
            const TextureView v = texture->view();
            if (!v.standIn) {
                if (v.firstMip > lastFirstMip) monotonic = false;
                lastFirstMip = v.firstMip;
            }
            frames = static_cast<int>(f);
            Sleep(1);
        }
        check(texture->state() == TextureState::Full, "512x512 with a 64 KiB budget did not finish");
        check(standInFirst, "the first view was not a stand-in");
        check(monotonic, "the resident mip level got less detailed while loading");
        check(frames > 3, "a 64 KiB budget finished in %d frames", frames);
        std::printf("  64 KiB budget: Full after %d frames; states seen:", frames);
        for (int s : seen) std::printf(" %d", s);
        std::printf("; first view was %s\n", standInFirst ? "the stand-in" : "real data");
        Tally tally;
        verifyTexture(gpu, *texture, expectFromSynthetic(file, spec), tally, "budgeted");
    }
    {
        Rig rig(gpu);
        rig.memory.add("materials/stream/big.vtf", file.file);
        if (!rig.start(rig.memory, 16 << 20, 2)) { check(false, "start"); return; }
        Texture* texture = rig.system->loadFile("stream/big", "Textures");
        settle(*rig.system, {texture}, 20000);
        const TextureProps& p = texture->props();
        check(p.baseMip == 2 && p.actualWidth == 128 && p.mappingWidth == 512, "picmip 2: base %u, actual %u, mapping %u", p.baseMip, p.actualWidth, p.mappingWidth);
        Tally tally;
        verifyTexture(gpu, *texture, expectFromSynthetic(file, spec), tally, "picmip 2");
        std::printf("  picmip 2: %ux%u of %ux%u, %llu mips verified\n", p.actualWidth, p.actualHeight, p.mappingWidth, p.mappingHeight, static_cast<unsigned long long>(tally.mips));

        // Back to picmip 0 in game: the texture keeps drawing its picmip 2 contents until the full one is read and put in place.
        rig.system->setPicmip(0);
        check(texture->props().actualWidth == 128 && !texture->view().standIn, "after setPicmip the old contents still draw");
        uint64_t frame = 1000;
        for (; frame < 6000 && !rig.system->replacementsReady(); frame++) {
            rig.system->beginFrame(frame);
            Sleep(1);
        }
        check(rig.system->replacementsReady(), "the replacement read at picmip 0 finished");
        check(texture->props().actualWidth == 128, "the texture changes only when the replacement is applied");
        rig.system->applyReplacements();
        const TextureProps& full = texture->props();
        check(full.baseMip == 0 && full.actualWidth == 512 && texture->state() == TextureState::Full, "picmip 0 again: base %u, actual %u",
              full.baseMip, full.actualWidth);
        Tally fullTally;
        verifyTexture(gpu, *texture, expectFromSynthetic(file, spec), fullTally, "picmip 0 again");
        check(!rig.system->replacementsReady(), "nothing left to apply");
        rig.system->setPicmip(0);
        check(!rig.system->replacementsReady(), "the same picmip again reads nothing");
        std::printf("  picmip 2 to 0 in game: %ux%u after %llu frames, %llu mips verified\n", full.actualWidth, full.actualHeight,
                    static_cast<unsigned long long>(frame - 1000), static_cast<unsigned long long>(fullTally.mips));
    }
}

bool g_integerHdr = false;

// Reads the first texel of the largest mip back as floats through the synthetic file's own bytes: what the GPU holds must be the
// file's halves, or a sixteenth of them (clamped to 0..16, cut to 1/65536) with integer HDR.
void testIntegerHdr(Gpu& gpu) {
    std::printf("\n[J] half float textures and integer HDR\n");
    const auto scaled = [](float value) {
        uint16_t half = FloatToHalf(value);
        ScaleHalvesToIntegerHdr(reinterpret_cast<uint8_t*>(&half), sizeof half);
        return HalfToFloat(half);
    };
    for (const auto& [value, expected] : {std::pair<float, float>{0.0f, 0.0f}, {1.0f, 1.0f / 16}, {0.5f, 1.0f / 32}, {8.0f, 0.5f}, {-3.0f, 0.0f},
                                          {16.0f, 65504.0f / 65536}, {1000.0f, 65504.0f / 65536}, {1.0f / 8192, 0.0f}})
        check(scaled(value) == expected, "%g is held as %g, stock holds %g", value, scaled(value), expected);

    SyntheticSpec spec;
    spec.format = ImageFormat::Rgba16161616F;
    spec.cube = true;
    spec.width = spec.height = 64;
    spec.seed = 4711;
    const Synthetic file = buildSynthetic(spec);
    Synthetic dimmed = file;
    for (std::vector<uint8_t>& mip : dimmed.mipData) ScaleHalvesToIntegerHdr(mip.data(), mip.size());
    Rig rig(gpu);
    rig.integerHdr = [] { return g_integerHdr; };
    rig.memory.add("materials/maps/c1_2_3.hdr.vtf", file.file);
    if (!rig.start(rig.memory)) { check(false, "start"); return; }
    Tally tally;
    Texture* cube = rig.system->loadFile("maps/c1_2_3.hdr", "CubeMap textures");
    check(settle(*rig.system, {cube}, 10000), "did not settle");
    verifyTexture(gpu, *cube, expectFromSynthetic(file, spec), tally, "without HDR");
    uint64_t frame = rig.system->frame();
    for (const bool integerHdr : {true, false}) {
        g_integerHdr = integerHdr;
        for (int i = 0; i < 5000 && !rig.system->replacementsReady(); i++) {
            rig.system->beginFrame(++frame);
            Sleep(1);
        }
        check(rig.system->replacementsReady(), "a change of the HDR type reads the cubemap again");
        rig.system->applyReplacements();
        verifyTexture(gpu, *cube, expectFromSynthetic(integerHdr ? dimmed : file, spec), tally, integerHdr ? "integer HDR" : "without HDR again");
    }
    std::printf("  a sixteenth with integer HDR, the file's halves without, %llu mips verified\n", static_cast<unsigned long long>(tally.mips));
}

void testMissingFile(Gpu& gpu) {
    std::printf("\n[I] missing and broken files\n");
    Rig rig(gpu);
    SyntheticSpec spec;
    const Synthetic file = buildSynthetic(spec);
    std::vector<uint8_t> truncated(file.file.begin(), file.file.begin() + static_cast<ptrdiff_t>(file.file.size() / 2));
    rig.memory.add("materials/broken/truncated.vtf", truncated);
    if (!rig.start(rig.memory)) { check(false, "start"); return; }
    Texture* missing = rig.system->loadFile("does/not/exist", "Textures");
    Texture* broken = rig.system->loadFile("broken/truncated", "Textures");
    check(settle(*rig.system, {missing, broken}, 10000), "did not settle");
    for (Texture* t : {missing, broken}) {
        check(t->state() == TextureState::Failed, "%s: state %d", t->name().c_str(), static_cast<int>(t->state()));
        const TextureView v = t->view();
        check(v.gpu == rig.system->standIn(StandInKind::Error).gpu && v.standIn, "%s: not showing the error texture", t->name().c_str());
        TextureFront* front = TextureFront::of(*rig.system, t);
        check(front->IsError(), "%s: IsError is false", t->name().c_str());
        check(front->GetActualWidth() > 0, "%s: a failed texture has no size", t->name().c_str());
    }
    check(rig.system->stats().texturesFailed == 2, "failed count %llu", static_cast<unsigned long long>(rig.system->stats().texturesFailed));
    // asking again for the same name gives the same object
    Texture* again = rig.system->loadFile("does/not/exist", "Textures");
    check(again == missing, "the same name made a second texture");
    std::printf("  both refused; the error stand-in is shown; a repeated name is shared\n");
}

// Stock destroys the textures nobody holds when it has unloaded materials, and reads a file again at the next use of its name.
// A texture somebody holds stays what it is, also when files are mounted, until it is told to read its file again.
void testLifetime(Gpu& gpu) {
    std::printf("\n[K] removed, mounted and read again\n");
    struct Gone final : Texture::Front {
        bool gone = false;
        void textureDestroyed() override { gone = true; }
    } heldGone, unheldGone;
    Rig rig(gpu);
    SyntheticSpec spec;
    spec.width = spec.height = 32;
    spec.seed = 61;
    const Synthetic first = buildSynthetic(spec);
    spec.seed = 62;
    const Synthetic second = buildSynthetic(spec);
    for (const char* name : {"materials/life/held.vtf", "materials/life/unheld.vtf", "materials/life/kept.vtf"}) rig.memory.add(name, first.file);
    if (!rig.start(rig.memory)) { check(false, "start"); return; }
    TextureSystem& system = *rig.system;
    constexpr int kFramesToFree = 8;   // more than a removed texture waits for the GPU's frames
    const auto runFrames = [&](int count) {
        uint64_t frame = system.frame();
        for (int i = 0; i < count; i++) system.beginFrame(++frame);
    };
    Tally tally;

    Texture* held = system.loadFile("life/held", "Textures");
    Texture* unheld = system.loadFile("life/unheld", "Textures");
    Texture* kept = system.loadFile("life/kept", "Textures");
    check(settle(system, {held, unheld, kept}, 10000), "did not settle");
    held->adoptFront(&heldGone);
    unheld->adoptFront(&unheldGone);
    system.release(unheld);
    system.release(kept);
    Texture* same = system.loadFile("life/unheld", "Textures");
    check(same == unheld, "a name gave another texture though nothing was removed or mounted");
    system.release(same);

    // removed: gone from the names at once, freed some frames later, and never taken back
    system.removeUnused();
    check(unheld->removed() && kept->removed() && !held->removed(), "removeUnused did not remove just the textures nobody holds");
    check(system.findLoaded("life/unheld") == nullptr && system.findLoaded("life/held") == held, "the names do not follow the removal");
    Texture* anew = system.loadFile("life/unheld", "Textures");
    check(anew != unheld, "a removed texture was taken back");
    kept->addRef();   // through a pointer somebody kept without a reference
    runFrames(kFramesToFree);
    check(unheldGone.gone && !heldGone.gone, "the removed texture was not freed, or the held one was");
    check(!kept->removed() && system.findLoaded("life/kept") == kept && kept->state() == TextureState::Full, "a removed texture that got a reference did not stay");
    check(settle(system, {anew}, 10000) && anew->state() == TextureState::Full && system.findLoaded("life/unheld") == anew, "the name of a removed texture did not read its file again");
    verifyTexture(gpu, *anew, expectFromSynthetic(first, spec), tally, "read anew");

    // mounted: a failed texture nobody holds is read anew at its next use, a held one stays
    Texture* missing = system.loadFile("life/late", "Textures");
    Texture* heldMissing = system.loadFile("life/later", "Textures");
    check(settle(system, {missing, heldMissing}, 10000) && missing->state() == TextureState::Failed && heldMissing->state() == TextureState::Failed, "a missing file did not fail");
    system.release(missing);
    rig.memory.add("materials/life/late.vtf", second.file);
    rig.memory.add("materials/life/later.vtf", second.file);
    Texture* stillMissing = system.loadFile("life/late", "Textures");
    check(stillMissing == missing, "a failed texture was read again though nothing was mounted");
    system.release(stillMissing);
    system.noteMount();
    Texture* mounted = system.loadFile("life/late", "Textures");
    Texture* heldSame = system.loadFile("life/later", "Textures");
    check(mounted != missing && heldSame == heldMissing, "a mount did not replace just the texture nobody holds");
    system.release(heldSame);
    check(settle(system, {mounted}, 10000) && mounted->state() == TextureState::Full, "the file that came with the mount was not read");
    verifyTexture(gpu, *mounted, expectFromSynthetic(second, spec), tally, "after the mount");

    // read again: a held texture takes its file as it is now, one that failed too
    rig.memory.add("materials/life/held.vtf", second.file);
    const size_t picked = system.reread([&](const Texture& texture) { return &texture == held || &texture == heldMissing; });
    check(picked == 2 && held->state() == TextureState::Full && heldMissing->state() == TextureState::Failed, "reread picked %llu textures, or changed one before its file was read",
          static_cast<unsigned long long>(picked));
    for (int i = 0; i < 5000 && !system.replacementsReady(); i++) {
        runFrames(1);
        Sleep(1);
    }
    check(system.replacementsReady(), "the files were not read again");
    system.applyReplacements();
    check(heldMissing->state() == TextureState::Full, "a failed texture stayed failed when its file was read again");
    verifyTexture(gpu, *held, expectFromSynthetic(second, spec), tally, "read again");
    verifyTexture(gpu, *heldMissing, expectFromSynthetic(second, spec), tally, "failed, then read again");
    check(system.reread([](const Texture&) { return false; }) == 0, "reread picked a texture nobody asked for");
    std::printf("  removed textures go and are read anew, held ones stay; a mount and a reread take the files as they are; %llu mips verified\n",
                static_cast<unsigned long long>(tally.mips));
}

// A load removes thousands of textures at once. The driver takes a fraction of a millisecond to free one: none of that may be the
// game thread's.
void testMassRemoval(Gpu& gpu) {
    std::printf("\n[K] a map's worth of textures removed at once\n");
    constexpr int kTextures = 1500, kFrames = 400;
    Rig rig(gpu);
    SyntheticSpec spec;
    spec.width = spec.height = 128;
    spec.seed = 63;
    const Synthetic file = buildSynthetic(spec);
    for (int i = 0; i < kTextures; i++) rig.memory.add("materials/mass/" + std::to_string(i) + ".vtf", file.file);
    if (!rig.start(rig.memory, 1ull << 30)) { check(false, "start"); return; }
    TextureSystem& system = *rig.system;
    std::vector<Texture*> textures;
    for (int i = 0; i < kTextures; i++) textures.push_back(system.loadFile("mass/" + std::to_string(i), "Textures"));
    if (!settle(system, textures, 60000)) { check(false, "did not settle"); return; }
    for (Texture* texture : textures) system.release(texture);
    system.removeUnused();
    double total = 0, worst = 0;
    uint64_t frame = system.frame();
    for (int i = 0; i < kFrames; i++) {
        const auto before = std::chrono::steady_clock::now();
        system.beginFrame(++frame);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before).count();
        total += ms;
        worst = (std::max)(worst, ms);
        Sleep(4);
    }
    std::printf("  %d textures: %.1f ms of the game thread in %d frames, %.2f ms in the longest\n", kTextures, total, kFrames, worst);
    check(total / kTextures < 0.02, "the game thread spent %.3f ms per removed texture", total / kTextures);
}

// The slots of ITexture, read from the vtable by index as client.dll's compiled calls do.
template <class R, class... A>
R callSlot(void* object, int slot, A... args) {
    void** table = *static_cast<void***>(object);
    return reinterpret_cast<R (*)(void*, A...)>(table[slot])(object, args...);
}

void testFronts(Gpu& gpu) {
    std::printf("\n[A] ITexture and IVTFTexture slots\n");
    Rig rig(gpu);
    SyntheticSpec spec;
    spec.minor = 3;
    spec.lowRes = true;
    spec.width = spec.height = 16;
    spec.format = ImageFormat::Dxt5;
    spec.flags = VtfFlag::EightBitAlpha | VtfFlag::NoMip;
    spec.mips = 1;
    spec.seed = 8;
    const Synthetic file = buildSynthetic(spec);
    rig.memory.add("materials/front/a.vtf", file.file);
    SyntheticSpec plain = spec;
    plain.minor = 2;
    plain.lowRes = false;
    plain.flags = 0;
    plain.mips = 0;
    rig.memory.add("materials/front/b.vtf", buildSynthetic(plain).file);
    if (!rig.start(rig.memory)) { check(false, "start"); return; }
    Texture* a = rig.system->loadFile("front/a", "Textures");
    Texture* b = rig.system->loadFile("front/b", "Textures");
    settle(*rig.system, {a, b}, 10000);
    gmod::ITexture* ta = TextureFront::of(*rig.system, a);
    gmod::ITexture* tb = TextureFront::of(*rig.system, b);
    check(std::strcmp(callSlot<const char*>(ta, 0), "front/a") == 0, "slot 0 GetName");
    check(callSlot<int>(ta, 1) == 16 && callSlot<int>(ta, 2) == 16, "slots 1,2 mapping size");
    check(callSlot<int>(ta, 3) == 16 && callSlot<int>(ta, 4) == 16, "slots 3,4 actual size");
    check(callSlot<int>(ta, 5) == 1, "slot 5 frames");
    check(callSlot<bool>(ta, 6) && !callSlot<bool>(tb, 6), "slot 6 IsTranslucent");
    check(!callSlot<bool>(ta, 7) && callSlot<bool>(tb, 7), "slot 7 IsMipmapped");
    float color[3] = {};
    callSlot<void, float, float, float*>(ta, 8, 0.0f, 0.0f, color);
    const uint8_t* lowRes = file.file.data() + 96;
    check(std::fabs(color[0] - lowRes[0] / 255.0f) < 1e-4f && std::fabs(color[1] - lowRes[1] / 255.0f) < 1e-4f && std::fabs(color[2] - lowRes[2] / 255.0f) < 1e-4f,
          "slot 8 low-res sample %.3f %.3f %.3f", color[0], color[1], color[2]);
    callSlot<void, float, float, float*>(tb, 8, 0.0f, 0.0f, color);
    check(color[0] == 255.0f && color[1] == 255.0f && color[2] == 0.0f, "slot 8 without a thumbnail: %.1f %.1f %.1f", color[0], color[1], color[2]);
    size_t bytes = 0;
    void* lod = callSlot<void*, uint32_t, size_t*>(ta, 9, VtfResourceTag::Lod, &bytes);
    check(lod == nullptr || bytes == 4, "slot 9 resource size %zu", bytes);
    check(callSlot<int>(ta, 14) > 0, "slot 14 video memory");
    check(!callSlot<bool>(ta, 15), "slot 15 IsError");
    check(!callSlot<bool>(ta, 16) && callSlot<int>(ta, 17) == 1 && callSlot<int>(ta, 18) == 1, "slots 16-18 volume");
    check(callSlot<ImageFormat>(ta, 19) == ImageFormat::Dxt5, "slot 19 format");
    check(callSlot<int>(ta, 20) == 0, "slot 20 normal decode mode");
    check(!callSlot<bool>(ta, 21) && !callSlot<bool>(ta, 22) && !callSlot<bool>(ta, 23) && !callSlot<bool>(ta, 24), "slots 21-24");
    check(callSlot<unsigned>(ta, 27) == static_cast<unsigned>(VtfFlag::EightBitAlpha | VtfFlag::NoMip | VtfFlag::NoLod), "slot 27 flags %x", callSlot<unsigned>(ta, 27));
    // reference counting: stock removes an unreferenced texture on DeleteIfUnreferenced
    const int32_t refs = a->refCount();
    callSlot<void>(ta, 10);
    check(a->refCount() == refs + 1, "slot 10 IncrementReferenceCount");
    callSlot<void>(ta, 11);
    check(a->refCount() == refs, "slot 11 DecrementReferenceCount");
    std::printf("  ITexture: 30 slots called through the vtable\n");

    // IVTFTexture: Init, set a pattern, mips, convert, sizes
    ScratchVtf scratch;
    gmod::IVTFTexture* vtf = &scratch;
    check(callSlot<bool, int, int, int, ImageFormat, int, int, int>(vtf, 1, 16, 8, 1, ImageFormat::Bgra8888, 0, 1, -1), "slot 1 Init");
    check(callSlot<int>(vtf, 14) == 16 && callSlot<int>(vtf, 15) == 8 && callSlot<int>(vtf, 16) == 1, "slots 14-16 size");
    check(callSlot<int>(vtf, 17) == 5, "slot 17 MipCount %d", callSlot<int>(vtf, 17));
    check(callSlot<ImageFormat>(vtf, 20) == ImageFormat::Bgra8888 && callSlot<int>(vtf, 21) == 1 && callSlot<int>(vtf, 22) == 1, "slots 20-22");
    check(callSlot<int>(vtf, 33, 0) == 16 * 8 * 4, "slot 33 ComputeMipSize");
    check(callSlot<int>(vtf, 36) == (16 * 8 + 8 * 4 + 4 * 2 + 2 * 1 + 1 * 1) * 4, "slot 36 ComputeTotalSize %d", callSlot<int>(vtf, 36));
    uint8_t* base = callSlot<uint8_t*>(vtf, 39);
    uint8_t* viaMip = callSlot<uint8_t*, int, int, int>(vtf, 38, 0, 0, 0);
    uint8_t* viaXyz = callSlot<uint8_t*, int, int, int, int, int, int>(vtf, 37, 0, 0, 1, 2, 2, 0);
    check(base == viaMip && base == scratch.ImageData(0, 0, 0), "slots 38/39 ImageData overloads");
    check(viaXyz != nullptr && viaXyz == scratch.ImageData(0, 0, 1, 2, 2, 0), "slot 37 ImageData with coordinates");
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 16; x++) {
            uint8_t* px = scratch.ImageData(0, 0, 0, x, y, 0);
            px[0] = static_cast<uint8_t>(x * 16); px[1] = static_cast<uint8_t>(y * 32); px[2] = 100; px[3] = 255;
        }
    callSlot<void>(vtf, 45);   // GenerateMipmaps
    const uint8_t* m1 = scratch.ImageData(0, 0, 1);
    const int expectB = (0 * 16 + 1 * 16 + 0 * 16 + 1 * 16) / 4;   // mean of the 2x2 block at (0,0)
    check(std::abs(m1[0] - expectB) <= 1 && m1[2] == 100, "slot 45 GenerateMipmaps: %d vs %d", m1[0], expectB);
    callSlot<void, ImageFormat, bool>(vtf, 41, ImageFormat::Rgba8888, false);
    check(scratch.Format() == ImageFormat::Rgba8888 && scratch.ImageData(0, 0, 0, 3, 2, 0)[0] == 100 && scratch.ImageData(0, 0, 0, 3, 2, 0)[2] == 48,
          "slot 41 ConvertImageFormat to RGBA");
    std::printf("  IVTFTexture: slots 1, 14-17, 20-22, 33, 36-39, 41, 45 called through the vtable\n");
}

struct Gradient final : gmod::ITextureRegenerator {
    int phase = 0;
    int calls = 0;
    gmod::ITexture* seen = nullptr;
    void RegenerateTextureBits(gmod::ITexture* texture, gmod::IVTFTexture* vtf, gmod::Rect* rect) override {
        const double begin = nowMs();
        seen = texture;
        calls++;
        const int w = vtf->Width(), h = vtf->Height();
        for (int y = rect->y; y < rect->y + rect->height; y++) {
            uint8_t* row = vtf->ImageData(0, 0, 0, 0, y, 0);
            for (int x = rect->x; x < rect->x + rect->width; x++) {
                row[x * 4 + 0] = static_cast<uint8_t>(x + phase);
                row[x * 4 + 1] = static_cast<uint8_t>(y);
                row[x * 4 + 2] = static_cast<uint8_t>(phase);
                row[x * 4 + 3] = 255;
            }
        }
        (void)w; (void)h;
        fillMs += nowMs() - begin;
    }
    void Release() override { released = true; }
    bool released = false;
    double fillMs = 0;
};

void testProceduralAndRenderTargets(Gpu& gpu) {
    std::printf("\n[H] procedural textures, regenerators and render targets\n");
    MemoryOpener none;
    Rig rig(gpu);
    if (!rig.start(none)) { check(false, "start"); return; }
    TextureSystem& system = *rig.system;

    // a regenerated 1024x1024 texture, as vguimatsurface and client.dll make
    Texture* tex = system.createProcedural("regen", "Procedural", 1024, 1024, ImageFormat::Bgra8888, VtfFlag::NoMip | VtfFlag::ClampS | VtfFlag::ClampT);
    check(tex != nullptr, "createProcedural");
    if (!tex) return;
    TextureFront* front = TextureFront::of(system, tex);
    Gradient gradient;
    front->SetTextureRegenerator(&gradient);
    constexpr int kRuns = 200;
    std::vector<double> times;
    for (int i = 0; i < kRuns; i++) {
        gradient.phase = i;
        const double begin = nowMs();
        front->Download(nullptr, 0);
        times.push_back(nowMs() - begin);
        system.beginFrame(static_cast<uint64_t>(i) + 1);
        system.pump();
    }
    std::sort(times.begin(), times.end());
    double sum = 0;
    for (double t : times) sum += t;
    std::printf("  regenerate+upload 1024x1024 BGRA8888: mean %.3f ms (of which the test regenerator's own fill %.3f ms), median %.3f ms, p95 %.3f ms, max %.3f ms (%d runs)\n",
                sum / kRuns, gradient.fillMs / kRuns, times[kRuns / 2], times[kRuns * 95 / 100], times.back(), kRuns);
    check(gradient.seen == front && gradient.calls == kRuns, "the regenerator got %d calls and saw the front: %d", gradient.calls, gradient.seen == front);
    rig.uploader.waitIdle();
    system.pump();
    {
        const TextureView v = tex->view();
        std::vector<uint8_t> raw;
        check(v.gpu && !v.standIn && readback(gpu, *v.gpu, 0, 0, raw), "the regenerated texture has no data");
        bool same = raw.size() == 1024u * 1024u * 4u;
        const int last = kRuns - 1;
        for (int y = 0; y < 1024 && same; y += 37)
            for (int x = 0; x < 1024 && same; x += 29) {
                const uint8_t* px = raw.data() + (static_cast<size_t>(y) * 1024 + static_cast<size_t>(x)) * 4;
                same = px[0] == static_cast<uint8_t>(x + last) && px[1] == static_cast<uint8_t>(y) && px[2] == static_cast<uint8_t>(last) && px[3] == 255;
            }
        check(same, "the last regeneration is not what is on the GPU");
    }
    // a sub-rect update keeps the rest
    gradient.phase = 77;
    gmod::Rect rect = {100, 200, 50, 40};
    front->Download(&rect, 0);
    rig.uploader.waitIdle();
    {
        std::vector<uint8_t> raw;
        readback(gpu, *tex->view().gpu, 0, 0, raw);
        const uint8_t* inside = raw.data() + (210u * 1024 + 110) * 4;
        const uint8_t* outside = raw.data() + (10u * 1024 + 10) * 4;
        check(inside[2] == 77 && outside[2] == kRuns - 1, "sub-rect: inside phase %d, outside phase %d", inside[2], outside[2]);
        // every pixel of the rectangle and none beside it
        const auto phaseAt = [&](int x, int y) { return raw[(static_cast<size_t>(y) * 1024 + static_cast<size_t>(x)) * 4 + 2]; };
        bool edges = raw.size() == 1024u * 1024u * 4u;
        for (int x = 100; x < 150 && edges; x++) edges = phaseAt(x, 200) == 77 && phaseAt(x, 239) == 77 && phaseAt(x, 199) == kRuns - 1 && phaseAt(x, 240) == kRuns - 1;
        for (int y = 200; y < 240 && edges; y++) edges = phaseAt(100, y) == 77 && phaseAt(149, y) == 77 && phaseAt(99, y) == kRuns - 1 && phaseAt(150, y) == kRuns - 1;
        check(edges, "sub-rect: the rectangle is not where it was asked for");
        if (edges) {
            const uint8_t* last = raw.data() + (239u * 1024 + 149) * 4;
            check(last[0] == static_cast<uint8_t>(149 + 77) && last[1] == 239, "sub-rect: the last pixel holds %d,%d", last[0], last[1]);
        }
    }
    front->SetTextureRegenerator(nullptr);
    check(gradient.released, "replacing a regenerator did not release it");

    // a page of characters: the first rectangle takes the whole image along, the ones after it go up alone
    if (Texture* page = system.createProcedural("page", "Procedural", 256, 256, ImageFormat::Bgra8888, VtfFlag::NoMip)) {
        TextureFront* pageFront = TextureFront::of(system, page);
        Gradient glyphs;
        glyphs.phase = 9;
        pageFront->SetTextureRegenerator(&glyphs);
        const uint64_t before = rig.uploader.uploadedBytes();
        gmod::Rect first = {16, 16, 8, 8};
        pageFront->Download(&first, 0);
        const uint64_t firstBytes = rig.uploader.uploadedBytes() - before;
        gmod::Rect second = {32, 48, 8, 12};
        pageFront->Download(&second, 0);
        const uint64_t secondBytes = rig.uploader.uploadedBytes() - before - firstBytes;
        check(firstBytes >= 256u * 256u * 4u && secondBytes > 0 && secondBytes <= 12u * 256u, "a page's first rectangle uploaded %llu bytes, its second %llu",
              static_cast<unsigned long long>(firstBytes), static_cast<unsigned long long>(secondBytes));
        rig.uploader.waitIdle();
        system.pump();
        std::vector<uint8_t> raw;
        const bool read = readback(gpu, *page->view().gpu, 0, 0, raw) && raw.size() == 256u * 256u * 4u;
        check(read && raw[(20u * 256 + 20) * 4 + 2] == 9 && raw[(59u * 256 + 39) * 4 + 2] == 9 && raw[(59u * 256 + 39) * 4 + 1] == 59 && raw[(60u * 256 + 39) * 4 + 2] == 0,
              "a page's rectangles are not on the GPU");
        pageFront->SetTextureRegenerator(nullptr);
    } else {
        check(false, "createProcedural of a page");
    }

    // collected submissions: the rectangles of a frame wait for one submission, and the texture counts as busy until then
    {
        Rig collecting(gpu);
        if (!collecting.start(none)) { check(false, "start of the collecting system"); return; }
        collecting.system->collectSubmissions();
        Texture* page = collecting.system->createProcedural("page", "Procedural", 256, 256, ImageFormat::Bgra8888, VtfFlag::NoMip);
        Texture* other = collecting.system->createProcedural("other", "Procedural", 64, 64, ImageFormat::Bgra8888, VtfFlag::NoMip);
        check(page && other, "createProcedural in the collecting system");
        if (!page || !other) return;
        TextureFront* pageFront = TextureFront::of(*collecting.system, page);
        Gradient glyphs;
        glyphs.phase = 5;
        pageFront->SetTextureRegenerator(&glyphs);
        pageFront->Download(nullptr, 0);   // the whole image is submitted at once
        check(collecting.system->waitForIdle(5000), "the whole image was not applied");
        const uint64_t submitted = collecting.uploader.lastSubmitted();
        glyphs.phase = 6;
        for (int i = 0; i < 20; i++) {
            gmod::Rect rect = {i * 10, 100, 8, 8};
            pageFront->Download(&rect, 0);
        }
        check(collecting.uploader.lastSubmitted() == submitted, "20 rectangles were submitted one by one");
        check(!other->swapContents(*page), "a texture with collected copies was swapped");
        const bool hadCopies = collecting.system->submitCollected();
        check(hadCopies && collecting.uploader.lastSubmitted() == submitted + 1, "the collected rectangles took %llu submissions",
              static_cast<unsigned long long>(collecting.uploader.lastSubmitted() - submitted));
        check(!collecting.system->submitCollected() && collecting.uploader.lastSubmitted() == submitted + 1, "a second call with nothing collected submitted again");
        collecting.system->awaitCollected();
        check(collecting.system->waitForIdle(5000), "the collected copies were not applied");
        std::vector<uint8_t> raw;
        const bool read = readback(gpu, *page->view().gpu, 0, 0, raw) && raw.size() == 256u * 256u * 4u;
        bool same = read;
        for (int i = 0; i < 20 && same; i++) same = raw[(104u * 256 + static_cast<size_t>(i) * 10 + 4) * 4 + 2] == 6 && raw[(104u * 256 + static_cast<size_t>(i) * 10 + 9) * 4 + 2] == 5;
        check(same, "the collected rectangles are not on the GPU");
        // a wait for one texture's uploads takes the collected ones along
        glyphs.phase = 7;
        gmod::Rect rect = {0, 200, 8, 8};
        pageFront->Download(&rect, 0);
        collecting.system->finishUploads(*page);
        check(readback(gpu, *page->view().gpu, 0, 0, raw) && raw.size() == 256u * 256u * 4u && raw[(204u * 256 + 4) * 4 + 2] == 7, "finishUploads left a collected rectangle behind");
        check(page->swapContents(*other) && other->swapContents(*page), "a texture whose copies were applied could not be swapped");
        pageFront->SetTextureRegenerator(nullptr);
    }

    // a texture from bits, restored by Download
    std::vector<uint8_t> bits;
    for (int mip = 0; mip < 4; mip++) for (int i = 0; i < (8 >> mip) * (8 >> mip) * 4; i++) bits.push_back(static_cast<uint8_t>(i * 7 + mip));
    Texture* fromBits = system.createFromBits("bits", "Procedural", 8, 8, 4, ImageFormat::Bgra8888, bits.data(), bits.size(), 0);
    check(fromBits != nullptr, "createFromBits");
    if (fromBits) {
        rig.uploader.waitIdle();
        system.pump();
        std::vector<uint8_t> raw;
        check(readback(gpu, *fromBits->view().gpu, 1, 0, raw) && raw.size() == 4 * 4 * 4 && std::memcmp(raw.data(), bits.data() + 8 * 8 * 4, raw.size()) == 0, "mip 1 of the bits");
        TextureFront::of(system, fromBits)->Download(nullptr, 0);
        rig.uploader.waitIdle();
        check(readback(gpu, *fromBits->view().gpu, 3, 0, raw) && raw.size() == 4 && std::memcmp(raw.data(), bits.data() + bits.size() - 4, 4) == 0, "mip 3 of the bits after Download");
    }
    // too few bytes are refused
    check(system.createFromBits("short", "Procedural", 8, 8, 4, ImageFormat::Bgra8888, bits.data(), 100, 0) == nullptr, "short bits were accepted");

    // render targets
    system.onBackBufferResized(1920, 1080);
    RenderTargetDesc desc;
    desc.width = 1024;
    desc.height = 1024;
    desc.sizeMode = RenderTargetSize::Literal;
    desc.format = ImageFormat::Bgra8888;
    desc.depth = RenderTargetDepth::Separate;
    Texture* rt = system.createRenderTarget("_rt_Test", "RenderTargets", desc);
    check(rt && rt->props().actualWidth == 1024 && rt->view().gpu && rt->depthTexture(), "literal render target with its own depth");
    desc.sizeMode = RenderTargetSize::FullFrameBuffer;
    desc.depth = RenderTargetDepth::Shared;
    Texture* full = system.createRenderTarget("_rt_FullFrameFB", "RenderTargets", desc);
    check(full && full->props().actualWidth == 1920 && full->props().actualHeight == 1080, "full frame target is %ux%u", full ? full->props().actualWidth : 0, full ? full->props().actualHeight : 0);
    const uint32_t versionBefore = full ? full->view().version : 0;
    system.onBackBufferResized(1280, 720);
    check(full && full->props().actualWidth == 1280 && full->props().actualHeight == 720 && full->view().version != versionBefore, "the target followed the back buffer");
    check(rt && rt->props().actualWidth == 1024, "a literal target changed with the back buffer");
    // a target asked for by name before it is made (stock's _rt_FullScreen at start): the early texture becomes the target
    {
        Texture* early = system.loadFile("_rt_Early", "RenderTargets");
        early->waitForHeader();
        system.waitForIdle(5000);   // the failed chain's last step ends after the header is marked ready
        const bool failedFirst = early->state() == TextureState::Failed;
        desc.sizeMode = RenderTargetSize::Literal;
        desc.width = desc.height = 64;
        desc.depth = RenderTargetDepth::None;
        Texture* made = system.createRenderTarget("_RT_EARLY", "RenderTargets", desc);
        check(failedFirst && made == early && early->isRenderTarget() && early->props().actualWidth == 64 && early->view().gpu &&
                  system.findLoaded("_rt_early") == early,
              "a render target named before it is made: the texture already handed out becomes the target");
        desc.depth = RenderTargetDepth::Shared;
    }
    desc.sizeMode = RenderTargetSize::Default;
    desc.width = desc.height = 4096;
    Texture* clamped = system.createRenderTarget("_rt_Big", "RenderTargets", desc);
    check(clamped && clamped->props().actualWidth == 512 && clamped->props().actualHeight == 512,
          "a default-size target of 4096x4096 is %ux%u on a 1280x720 back buffer (stock halves it as a whole: 512x512)",
          clamped ? clamped->props().actualWidth : 0, clamped ? clamped->props().actualHeight : 0);
    desc.sizeMode = RenderTargetSize::Offscreen;
    desc.width = 2048;
    desc.height = 512;
    Texture* offscreen = system.createRenderTarget("_rt_Off", "RenderTargets", desc);
    check(offscreen && offscreen->props().actualWidth == 1024 && offscreen->props().actualHeight == 256, "an offscreen target is halved as a whole until both sides fit");
    desc.sizeMode = RenderTargetSize::Hdr;
    Texture* quarter = system.createRenderTarget("_rt_Quarter", "RenderTargets", desc);
    check(quarter && quarter->props().actualWidth == 320 && quarter->props().actualHeight == 180, "an HDR target is a quarter of the back buffer each way");
    desc.sizeMode = RenderTargetSize::Literal;
    desc.width = desc.height = 256;
    desc.depth = RenderTargetDepth::Only;
    desc.format = ImageFormat::NvDst24;
    Texture* depthOnly = system.createRenderTarget("_rt_Depth", "RenderTargets", desc);
    check(depthOnly && depthOnly->view().gpu && depthOnly->view().gpu->desc().depthStencil, "depth-only target");
    // The client's flashlight shadow maps: a depth format with MATERIAL_RT_DEPTH_NONE is a depth buffer, as stock makes it.
    for (ImageFormat f : {ImageFormat::NvDst16, ImageFormat::NvDst24, ImageFormat::NvIntz, ImageFormat::AtiDst24}) {
        desc.depth = RenderTargetDepth::None;
        desc.format = f;
        char name[40];
        std::snprintf(name, sizeof name, "_rt_ShadowDepthTexture_%d", static_cast<int>(f));
        Texture* shadow = system.createRenderTarget(name, "RenderTargets", desc);
        const GpuTexture* buffer = shadow ? shadow->view().gpu : nullptr;
        check(buffer && buffer->desc().depthStencil && !buffer->desc().renderTarget && !shadow->depthTexture() && shadow->props().format == f &&
                  (shadow->props().flags & (VtfFlag::DepthRenderTarget | VtfFlag::NoDepthBuffer)) == VtfFlag::NoDepthBuffer,   // the flags are stock's (0x3E866)
              "a target of depth format %d without a depth buffer is itself a depth buffer", static_cast<int>(f));
    }
    int formatsOk = 0, formatsTried = 0;
    for (ImageFormat f : {ImageFormat::Rgba8888, ImageFormat::Bgra8888, ImageFormat::Rgba16161616F, ImageFormat::Rgba16161616, ImageFormat::R32F, ImageFormat::Rgba32323232F,
                          ImageFormat::A8, ImageFormat::I8, ImageFormat::Rgb323232F, ImageFormat::Dxt1, ImageFormat::NvNull}) {
        desc.depth = RenderTargetDepth::None;
        desc.format = f;
        char name[32];
        std::snprintf(name, sizeof name, "_rt_f%d", static_cast<int>(f));
        Texture* t = system.createRenderTarget(name, "RenderTargets", desc);
        formatsTried++;
        if (t && (f == ImageFormat::NvNull || (t->view().gpu && t->view().gpu->resource()))) formatsOk++;
        else check(false, "render target format %s", GetFormatInfo(f)->name);
    }
    // descriptors for the views the renderer will write
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4};
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    gpu.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&rtvHeap));
    if (rt) rt->view().gpu->writeRtv(gpu.device.Get(), rtvHeap->GetCPUDescriptorHandleForHeapStart());
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    ComPtr<ID3D12DescriptorHeap> dsvHeap;
    gpu.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&dsvHeap));
    if (rt && rt->depthTexture()) rt->depthTexture()->writeDsv(gpu.device.Get(), dsvHeap->GetCPUDescriptorHandleForHeapStart());
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> srvHeap;
    gpu.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&srvHeap));
    const UINT step = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap->GetCPUDescriptorHandleForHeapStart();
    for (Texture* t : {tex, fromBits, rt, full}) {
        if (t && t->view().gpu) t->view().gpu->writeSrv(gpu.device.Get(), h, t->view().firstMip, false);
        h.ptr += step;
    }
    std::printf("  render targets: %d of %d formats made, sizes follow the back buffer, depth modes made; views written without debug layer messages\n", formatsOk, formatsTried);
}

void reportDebugMessages(Gpu& gpu, const char* stage) {
    if (!gpu.info) return;
    const UINT64 count = gpu.info->GetNumStoredMessages();
    int errors = 0, warnings = 0;
    std::set<std::string> distinct;
    for (UINT64 i = 0; i < count; i++) {
        SIZE_T length = 0;
        gpu.info->GetMessage(i, nullptr, &length);
        std::vector<uint8_t> storage(length);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        gpu.info->GetMessage(i, message, &length);
        if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) errors++;
        else if (message->Severity == D3D12_MESSAGE_SEVERITY_WARNING) warnings++;
        else continue;
        if (distinct.size() < 8) distinct.insert(message->pDescription);
    }
    std::printf("  debug layer after %s: %d errors, %d warnings\n", stage, errors, warnings);
    for (const std::string& text : distinct) std::printf("    %.300s\n", text.c_str());
    check(errors == 0, "the D3D12 debug layer reported %d errors after %s", errors, stage);
    gpu.info->ClearStoredMessages();
}

}   // namespace

int main(int argc, char** argv) {
    const G64Core* core = G64CoreGet();
    core->LogOpen(L"obj\\texturetest-core.log");
    bool skipCorpus = false;
    std::string only;
    for (int i = 1; i < argc; i++) { if (std::strcmp(argv[i], "--no-corpus") == 0 || std::strcmp(argv[i], "--no-game") == 0) skipCorpus = true;
        else if (std::strncmp(argv[i], "--only=", 7) == 0) only = argv[i] + 7; }
    std::printf("texturetest\n");
    Corpus corpus;
    if (!skipCorpus) mountCorpus(corpus);

    const auto wanted = [&](char letter) { return only.empty() || only.find(letter) != std::string::npos; };
    if (wanted('B')) testCorpusScan(corpus);
    if (wanted('C')) testRangedReads(corpus);
    if (wanted('E')) testMalformed();

    int adaptersTried = 0, adaptersRun = 0;
    for (bool warp : {true, false}) {
        if (only.find("gpu") == std::string::npos && !only.empty() && only.find_first_of("ADFGHIJK") == std::string::npos) break;
        ++adaptersTried;
        Gpu gpu;
        if (!createGpu(warp, gpu)) { std::printf("\n== %s adapter: not available\n", warp ? "WARP" : "hardware"); continue; }
        ++adaptersRun;
        std::printf("\n== %s: %ls (debug layer %s)\n", warp ? "WARP" : "hardware", gpu.name.c_str(), gpu.debugLayer ? "on" : "off");
        if (wanted('A')) { testFronts(gpu); reportDebugMessages(gpu, "front tests"); }
        if (wanted('D')) { testSyntheticFormats(gpu); reportDebugMessages(gpu, "synthetic formats"); }
        if (wanted('F')) { testCorpusTextures(gpu, corpus); reportDebugMessages(gpu, "real files"); }
        if (wanted('G')) { testStreaming(gpu); reportDebugMessages(gpu, "streaming"); }
        if (wanted('I')) testMissingFile(gpu);
        if (wanted('J')) testIntegerHdr(gpu);
        if (wanted('K')) { testLifetime(gpu); testMassRemoval(gpu); reportDebugMessages(gpu, "removal and rereads"); }
        if (wanted('H')) { testProceduralAndRenderTargets(gpu); reportDebugMessages(gpu, "render targets"); }
        if (warp && !only.empty() && only.find("hw") == std::string::npos) break;
    }
    core->LogFlush();
    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    // A run that left out what it is for must not pass for a full one: the sections over the game's files without the game, unless
    // the caller asked for that, and the adapter sections without any adapter. One adapter of the two is enough, and the other is
    // named as skipped.
    constexpr int kExitSkipped = 3;
    const bool corpusSkipped = !corpus.available && (wanted('B') || wanted('C') || (wanted('F') && adaptersRun > 0));
    const bool noAdapter = adaptersTried > 0 && adaptersRun == 0;
    if (corpusSkipped && skipCorpus) std::printf("the sections over the game's files were left out as asked: skipped\n");
    if (adaptersRun > 0 && adaptersRun < adaptersTried) std::printf("%d of %d adapters ran, the sections of the other were skipped\n", adaptersRun, adaptersTried);
    if (g_failures) return 1;
    if ((corpusSkipped && !skipCorpus) || noAdapter) {
        std::printf("%s: exit code %d\n", noAdapter ? "no graphics adapter was available" : "the game's files were not found", kExitSkipped);
        return kExitSkipped;
    }
    return 0;
}
