// Offline test of g64shaders.dll.
//
//   g64shaderstest [--sdk <stdshaders dir>] [--dump <dir>] [--case <name>]
//
// Every case is one material drawn twice into a 64x64 target on the WARP adapter:
//   - ours: the material goes through the DLL (Prepare, PlanDraw, the DXIL of the pack) and its
//     own root signature;
//   - the reference: the stock shader. The SDK's fxc sources are compiled with the combos the
//     stock C++ would pick (vs_2_0 and ps_2_b, which is what the stock engine builds), the
//     bytecode goes through sm3hlsl.h to Shader Model 5 (the same path the sa12 backend runs the
//     game's shaders on, checked against Direct3D 9 by shadereq), and the constants are the
//     registers the SDK's helper .cpp files fill, written out here from the VMT values.
// Both read the same vertex buffer and the same textures. The images are compared in 8 bit:
// a case passes when at most 0.2% of the pixels differ by more than 3 in a channel and none by
// more than 8.
//
// The test also checks that every combo Prepare and PlanDraw reach for the cases is in the pack,
// and that the ABI structs have the sizes the HLSL expects.
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include <fstream>
#include <iterator>
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>
#include "../g64shaders.h"
#include "../../sm3hlsl.h"

using Microsoft::WRL::ComPtr;

namespace
{
constexpr UINT TargetSize = 64;
constexpr size_t MaxDraws = 16;
constexpr float EyePos[3] = { 0.2f, -0.3f, -2.0f };
constexpr float LightmapScale = 1.5f;
constexpr float WaterTime = 3.7f;   // the frame's current time, which scrolls the water

void Check(HRESULT hr, const char* what)
{
    if (FAILED(hr))
    {
        char text[160];
        std::snprintf(text, sizeof(text), "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
        throw std::runtime_error(text);
    }
}

// ---------------------------------------------------------------------------- scene data

// What the frame and the pass choose that no material does: fog, destination alpha uses, HDR, and
// the draw's skinning and vertex lighting.
struct Environment
{
    enum class Fog { Off, Range, Height };
    Fog fog = Fog::Off;
    bool depthToAlpha = false;
    bool waterFogToAlpha = false;
    bool hdr = false;
    bool skinned = false;
    int dynamicLights = 0;
    bool staticLight = false;
    bool noAmbient = false;        // the model's ambient cube is empty (AMBIENT_LIGHT 0 of the bump shaders)
    bool flashlight = false;       // the draw is the flashlight pass of the material
    bool flashlightShadows = false;
    bool flashlightNoLambert = false;
    bool noSpecular = false;       // mat_specular 0: no environment maps
};

// The test flashlight, as the stock registers hold it. The matrix registers c24 to c27 each hold the
// coefficients of one output component of mul(float4(position, 1), matrix); the shadow tweaks are
// filter size / map size, shadow attenuation and the noise offset; the screen scale tiles the noise map.
constexpr float FlashlightMatrixRegisters[4][4] = {
    { 0.45f, 0, 0.2f, 0.5f }, { 0, -0.45f, 0.1f, 0.5f }, { 0, 0, 0.3f, 0.25f }, { 0, 0, 0.15f, 1.0f },
};
constexpr float FlashlightPosition[3] = { 0.3f, -0.2f, -1.5f };
constexpr float FlashlightAttenuation[4] = { 0.5f, 0.4f, 0.3f, 3.0f };
constexpr float FlashlightColor[3] = { 0.8f, 0.7f, 0.9f };
constexpr float FlashlightShadowTweaks[4] = { 0.02f, 0.2f, 0.13f, 0.27f };
constexpr float FlashlightScreenScale[2] = { 2.0f, 1.5f };
constexpr float FlashlightNoLambertValue = 2.0f;

constexpr float FogEndOverRange = 0.4f, WaterPlaneZ = 0.5f, FogMaxDensity = 0.9f, RangeFogOverRange = 2.5f, HeightFogOverRange = 8.0f;
constexpr float FogColorLinear[3] = { 0.7f, 0.3f, 0.2f };
constexpr float DestAlphaDepthScale = 1.2f;

void FogParamsOf(const Environment& env, float (&out)[4])
{
    if (env.fog == Environment::Fog::Off)
    {
        out[0] = out[1] = out[2] = out[3] = 0.0f;
        return;
    }
    out[0] = FogEndOverRange;
    out[1] = WaterPlaneZ;
    out[2] = FogMaxDensity;
    out[3] = env.fog == Environment::Fog::Height ? HeightFogOverRange : RangeFogOverRange;
}


struct Vertex
{
    float position[3];
    float normal[3];
    uint8_t color[4];
    float uv0[2];
    float uv1[2];
    float tangentS[3];
    float tangentT[3];
    float uv2[2];
    uint8_t specular[4];          // stock COLOR1: the baked vertex lighting
    float staticLight[3];         // the same, as g64shaders reads it
    float boneWeights[4];
    uint8_t boneIndices[4];       // g64shaders: index of bone 0, 1, 2
    uint8_t boneIndicesD3D[4];    // the stock D3DCOLOR order: bytes 2, 1, 0 are bones 0, 1, 2
    float tangentUserData[4];     // the stock tangent: S and the sign of the binormal (cross(normal, S) * w is T)
    float posFlex[4];             // the stock flex stream POSITION1: w is the wrinkle weight (before the model's scale)
    // A particle card corner (spritecard_vsxx.fxc's VS_INPUT): the stock TEXCOORD0 to 7
    float card0[4], card1[4], cardParms[4], cardCorner[2], card2[4], sequence0[4], sequence1[4], sequenceParms[4];
};
constexpr UINT VertexStride = sizeof(Vertex);

// A quad over the whole target: the vertices differ in normal, colour and coordinates so that
// interpolation, lighting and reflection are all exercised.
std::array<Vertex, 6> MakeQuad()
{
    struct Corner { float x, y; uint8_t c[4]; };
    const Corner corners[4] = {
        { -1, -1, { 255, 200, 120, 255 } }, { 1, -1, { 90, 255, 160, 200 } },
        { 1, 1, { 60, 120, 255, 100 } },    { -1, 1, { 255, 255, 255, 30 } },
    };
    Vertex v[4];
    for (int i = 0; i < 4; i++)
    {
        const Corner& c = corners[i];
        const uint8_t baked[3] = { uint8_t(70 + 60 * (c.x > 0)), uint8_t(100 + 40 * (c.y > 0)), uint8_t(150 - 50 * (c.x > 0)) };
        const float weights[4][2] = { { 1.0f, 0.0f }, { 0.2f, 0.5f }, { 0.3f, 0.3f }, { 0.0f, 1.0f } };
        const float wrinkles[4] = { -0.9f, 0.4f, 0.0f, 0.7f };
        float nx = c.x * 0.45f, ny = c.y * 0.35f, nz = -1.0f;
        const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
        v[i] = { { c.x, c.y, 0.5f + 0.2f * c.x + 0.1f * c.y }, { nx / len, ny / len, nz / len }, { c.c[0], c.c[1], c.c[2], c.c[3] },
                 { (c.x + 1) * 0.5f, (1 - c.y) * 0.5f }, { (c.x + 1) * 0.5f * 0.9f + 0.05f, (1 - c.y) * 0.5f * 0.9f + 0.05f },
                 { 0.8f, 0.6f, 0 }, { -0.6f, 0.8f, 0 }, { 0.08f, 0.02f },
                 { baked[0], baked[1], baked[2], 0 }, { baked[0] / 255.0f, baked[1] / 255.0f, baked[2] / 255.0f },
                 { weights[i][0], weights[i][1], 0, 0 }, { 0, 1, 2, 0 }, { 2, 1, 0, 0 }, { 0.8f, 0.6f, 0, -1.0f },
                 { 0, 0, 0, wrinkles[i] } };
    }
    // Card data: the four corners of one particle each, with frame blend, rotation, radius and yaw varying so that the corners differ.
    const float cornerIds[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
    const float frameBlends[4] = { 0.1f, 0.5f, 0.9f, 0.3f };
    for (int i = 0; i < 4; i++)
    {
        const float parms[4] = { frameBlends[i], 0.3f * i - 0.2f, 0.55f + 0.04f * i, 0.15f * i };
        const float parms1[4] = { 0.35f + 0.1f * i, 0, 0, 0 };
        std::copy(std::begin(parms), std::end(parms), v[i].cardParms);
        std::copy(std::begin(cornerIds[i]), std::end(cornerIds[i]), v[i].cardCorner);
        std::copy(std::begin(parms1), std::end(parms1), v[i].sequenceParms);
        const float bounds[5][4] = { { 0.95f, 0.9f, 0.05f, 0.1f }, { 0.9f, 0.95f, 0.1f, 0.05f }, { 0.8f, 0.7f, 0.2f, 0.3f },
                                     { 0.7f, 0.6f, 0.3f, 0.2f }, { 0.85f, 0.9f, 0.15f, 0.1f } };
        std::copy(std::begin(bounds[0]), std::end(bounds[0]), v[i].card0);
        std::copy(std::begin(bounds[1]), std::end(bounds[1]), v[i].card1);
        std::copy(std::begin(bounds[2]), std::end(bounds[2]), v[i].card2);
        std::copy(std::begin(bounds[3]), std::end(bounds[3]), v[i].sequence0);
        std::copy(std::begin(bounds[4]), std::end(bounds[4]), v[i].sequence1);
    }
    return { v[0], v[1], v[2], v[0], v[2], v[3] };
}

struct Image
{
    UINT width, height, faces;
    std::vector<uint32_t> pixels;   // RGBA8, faces of width * height
    bool translucent;
    bool ssbump = false;
};

uint32_t Pack(int r, int g, int b, int a) { return uint32_t(r) | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (uint32_t(a) << 24); }

Image MakeImage(UINT size, UINT faces, int seed, bool alphaPattern)
{
    Image image{ size, size, faces, {}, alphaPattern };
    for (UINT f = 0; f < faces; f++)
        for (UINT y = 0; y < size; y++)
            for (UINT x = 0; x < size; x++)
            {
                const int r = int(40 + 200 * x / size) ^ (seed * 37 & 0x3F);
                const int g = int(30 + 190 * y / size) + seed * 11 % 40;
                const int b = ((x / 4 + y / 4 + f) & 1) ? 220 - seed * 20 : 60 + seed * 15;
                const int a = alphaPattern ? int(255 * x / size) : 255;
                image.pixels.push_back(Pack(std::min(r, 255), std::min(g, 255), std::clamp(b, 0, 255), a));
            }
    return image;
}

// A tangent-space normal map: a smooth bump field, encoded the way the engine stores normals.
Image MakeNormalImage(UINT size, int seed, bool alphaMask)
{
    Image image{ size, size, 1, {}, true };
    for (UINT y = 0; y < size; y++)
        for (UINT x = 0; x < size; x++)
        {
            const float u = 6.28318f * x / size, v = 6.28318f * y / size;
            float n[3] = { 0.55f * std::sin(u * seed + 0.4f * v), 0.55f * std::cos(v * seed - 0.3f * u), 1.0f };
            const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            const int a = alphaMask ? int(255 * (0.5f + 0.5f * std::sin(u + v))) : int(255 * x / size);
            image.pixels.push_back(Pack(int((n[0] / len * 0.5f + 0.5f) * 255 + 0.5f), int((n[1] / len * 0.5f + 0.5f) * 255 + 0.5f),
                                        int((n[2] / len * 0.5f + 0.5f) * 255 + 0.5f), a));
        }
    return image;
}

// A self-shadowed bump map: the weights of the three lightmaps, not a direction.
Image MakeSsbumpImage(UINT size, int seed)
{
    Image image{ size, size, 1, {}, false };
    for (UINT y = 0; y < size; y++)
        for (UINT x = 0; x < size; x++)
            image.pixels.push_back(Pack(60 + int(150 * x / size), 70 + int(130 * y / size) * seed % 140, 90 + int(100 * (x + y) / (2 * size)), 255));
    return image;
}

enum Pool : uint64_t
{
    PoolNone,
    PoolBase,          // translucent alpha ramp
    PoolBaseOpaque,
    PoolBase2,
    PoolLightmap,
    PoolEnvmap,        // cube
    PoolDetail,
    PoolEnvmapMask,
    PoolWhite,
    PoolBlack,
    PoolBump,          // normal map, alpha ramp
    PoolBump2,
    PoolBumpMask,      // normal map, alpha is the mask
    PoolSsbump,        // self-shadowed bump: lightmap weights
    PoolLightWarp,
    PoolDetailSsbump,
    PoolFlatBump,
    PoolCookie,        // the flashlight's spotlight texture
    PoolShadowDepth,   // r is the depth the flashlight's depth pass stored
    PoolNoise,         // the shadow filter's rotation: r and g are the cosine and sine of an angle
    PoolBumpSolid,     // normal map with an opaque alpha channel
    PoolNormalizeCube, // the stock signed normalisation cube map (TEXTURE_NORMALIZATION_CUBEMAP_SIGNED), read as SNORM
    PoolCount,
};

// The flashlight's depth map: a ramp with ripples, so that the shadow taps pass for part of the target and fail for the rest.
Image MakeShadowDepthImage(UINT size)
{
    Image image{ size, size, 1, {}, false };
    for (UINT y = 0; y < size; y++)
        for (UINT x = 0; x < size; x++)
        {
            const float depth = 0.25f + 0.3f * x / size + 0.08f * std::sin(12.5664f * y / size);
            image.pixels.push_back(Pack(int(depth * 255.0f + 0.5f), 0, 0, 255));
        }
    return image;
}

Image MakeRotationNoiseImage(UINT size)
{
    Image image{ size, size, 1, {}, false };
    for (UINT i = 0; i < size * size; i++)
    {
        const float angle = 6.28318f * float((i * 2654435761u) >> 8 & 0xFFFF) / 65536.0f;
        image.pixels.push_back(Pack(int((0.5f + 0.5f * std::cos(angle)) * 255.0f + 0.5f), int((0.5f + 0.5f * std::sin(angle)) * 255.0f + 0.5f), 0, 255));
    }
    return image;
}

// The direction of texel (x, y) of a cube map face, with the face order and orientation of Direct3D.
void CubeDirection(UINT face, float s, float t, float (&out)[3])
{
    switch (face)
    {
    case 0: out[0] = 1;  out[1] = -t; out[2] = -s; break;
    case 1: out[0] = -1; out[1] = -t; out[2] = s;  break;
    case 2: out[0] = s;  out[1] = 1;  out[2] = t;  break;
    case 3: out[0] = s;  out[1] = -1; out[2] = -t; break;
    case 4: out[0] = s;  out[1] = -t; out[2] = 1;  break;
    default: out[0] = -s; out[1] = -t; out[2] = -1; break;
    }
}

// What the stock engine generates for its normalisation cube map: every texel holds its own direction as a unit vector,
// stored as signed bytes.
Image MakeNormalizationCube(UINT size)
{
    Image image{ size, size, 6, {}, false };
    for (UINT face = 0; face < 6; face++)
        for (UINT y = 0; y < size; y++)
            for (UINT x = 0; x < size; x++)
            {
                float d[3];
                CubeDirection(face, 2.0f * (x + 0.5f) / size - 1.0f, 2.0f * (y + 0.5f) / size - 1.0f, d);
                const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                uint32_t texel = 0;
                for (int c = 0; c < 3; c++)
                    texel |= uint32_t(uint8_t(int8_t(std::lround(d[c] / length * 127.0f)))) << (8 * c);
                image.pixels.push_back(texel);
            }
    return image;
}

std::vector<Image> MakePool()
{
    std::vector<Image> pool(PoolCount);
    pool[PoolBase] = MakeImage(32, 1, 1, true);
    pool[PoolBaseOpaque] = MakeImage(32, 1, 2, false);
    pool[PoolBase2] = MakeImage(32, 1, 3, false);
    pool[PoolLightmap] = MakeImage(16, 1, 4, false);
    pool[PoolEnvmap] = MakeImage(8, 6, 5, false);
    pool[PoolDetail] = MakeImage(16, 1, 6, false);
    pool[PoolEnvmapMask] = MakeImage(16, 1, 7, false);
    pool[PoolBump] = MakeNormalImage(32, 1, false);
    pool[PoolBump2] = MakeNormalImage(32, 2, false);
    pool[PoolBumpMask] = MakeNormalImage(32, 3, true);
    pool[PoolSsbump] = MakeSsbumpImage(32, 1);
    pool[PoolLightWarp] = MakeImage(16, 1, 9, false);
    pool[PoolDetailSsbump] = MakeSsbumpImage(16, 2);
    pool[PoolDetailSsbump].ssbump = true;
    pool[PoolFlatBump] = { 1, 1, 1, { Pack(128, 128, 255, 255) }, false };
    pool[PoolCookie] = MakeImage(16, 1, 11, false);
    pool[PoolShadowDepth] = MakeShadowDepthImage(32);
    pool[PoolNoise] = MakeRotationNoiseImage(8);
    pool[PoolNormalizeCube] = MakeNormalizationCube(32);
    pool[PoolBumpSolid] = MakeNormalImage(32, 4, false);
    pool[PoolBumpSolid].translucent = false;
    for (uint32_t& texel : pool[PoolBumpSolid].pixels)
        texel |= 0xFF000000u;
    pool[PoolNone] = { 1, 1, 1, { 0xFFFFFFFFu }, false };
    pool[PoolWhite] = { 1, 1, 1, { 0xFFFFFFFFu }, false };
    pool[PoolBlack] = { 1, 1, 1, { 0xFF000000u }, false };
    return pool;
}

// ---------------------------------------------------------------------------- Direct3D 12

struct GpuTexture
{
    ComPtr<ID3D12Resource> resource;
    bool cube = false;
};

struct UploadSlice
{
    D3D12_GPU_VIRTUAL_ADDRESS address;
    uint8_t* data;
};

class Gpu
{
public:
    Gpu()
    {
        ComPtr<IDXGIFactory4> factory;
        Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
        ComPtr<IDXGIAdapter> warp;
        Check(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "EnumWarpAdapter");
        Check(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device)), "D3D12CreateDevice");

        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        Check(m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_queue)), "CreateCommandQueue");
        Check(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_allocator)), "CreateCommandAllocator");
        Check(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocator.Get(), nullptr, IID_PPV_ARGS(&m_list)), "CreateCommandList");
        Check(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)), "CreateFence");
        m_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        D3D12_DESCRIPTOR_HEAP_DESC rtv{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        Check(m_device->CreateDescriptorHeap(&rtv, IID_PPV_ARGS(&m_rtvHeap)), "rtv heap");
        D3D12_DESCRIPTOR_HEAP_DESC srv{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, UINT(16 * MaxDraws), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        Check(m_device->CreateDescriptorHeap(&srv, IID_PPV_ARGS(&m_srvHeap)), "srv heap");
        D3D12_DESCRIPTOR_HEAP_DESC smp{ D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, UINT(16 * MaxDraws), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        Check(m_device->CreateDescriptorHeap(&smp, IID_PPV_ARGS(&m_samplerHeap)), "sampler heap");
        m_srvStep = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        m_samplerStep = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

        m_uploadSize = 4u << 20;
        m_upload = CreateBuffer(m_uploadSize, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        Check(m_upload->Map(0, nullptr, reinterpret_cast<void**>(&m_uploadBase)), "Map upload");
    }

    ~Gpu()
    {
        if (m_event)
            CloseHandle(m_event);
    }

    ID3D12Device* Device() const { return m_device.Get(); }
    ID3D12GraphicsCommandList* List() const { return m_list.Get(); }

    ComPtr<ID3D12Resource> CreateBuffer(UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state) const
    {
        D3D12_HEAP_PROPERTIES props{ heap, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
        D3D12_RESOURCE_DESC desc{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                                  D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
        ComPtr<ID3D12Resource> buffer;
        Check(m_device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&buffer)), "CreateBuffer");
        return buffer;
    }

    UploadSlice Upload(size_t size, size_t alignment = 256)
    {
        m_uploadOffset = (m_uploadOffset + alignment - 1) & ~(alignment - 1);
        if (m_uploadOffset + size > m_uploadSize)
            throw std::runtime_error("upload ring exhausted");
        UploadSlice slice{ m_upload->GetGPUVirtualAddress() + m_uploadOffset, m_uploadBase + m_uploadOffset };
        m_uploadOffset += size;
        return slice;
    }

    void ResetUpload() { m_uploadOffset = 0; }

    GpuTexture CreateTexture(const Image& image)
    {
        GpuTexture texture;
        texture.cube = image.faces == 6;
        D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
        D3D12_RESOURCE_DESC desc{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, image.width, image.height, UINT16(image.faces), 1,
                                  DXGI_FORMAT_R8G8B8A8_TYPELESS, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE };
        Check(m_device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&texture.resource)), "CreateTexture");
        const UINT rowPitch = (image.width * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
        for (UINT face = 0; face < image.faces; face++)
        {
            UploadSlice slice = Upload(size_t(rowPitch) * image.height, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            for (UINT y = 0; y < image.height; y++)
                std::memcpy(slice.data + size_t(y) * rowPitch, &image.pixels[(size_t(face) * image.height + y) * image.width], image.width * 4);
            D3D12_TEXTURE_COPY_LOCATION dst{ texture.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            dst.SubresourceIndex = face;
            D3D12_TEXTURE_COPY_LOCATION src{ m_upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
            src.PlacedFootprint = { slice.address - m_upload->GetGPUVirtualAddress(),
                                    { DXGI_FORMAT_R8G8B8A8_UNORM, image.width, image.height, 1, rowPitch } };
            m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        Barrier(texture.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return texture;
    }

    void Barrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) const
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = { resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after };
        m_list->ResourceBarrier(1, &barrier);
    }

    void Execute()
    {
        Check(m_list->Close(), "Close");
        ID3D12CommandList* lists[] = { m_list.Get() };
        m_queue->ExecuteCommandLists(1, lists);
        Check(m_queue->Signal(m_fence.Get(), ++m_fenceValue), "Signal");
        if (m_fence->GetCompletedValue() < m_fenceValue)
        {
            Check(m_fence->SetEventOnCompletion(m_fenceValue, m_event), "SetEventOnCompletion");
            WaitForSingleObject(m_event, INFINITE);
        }
        Check(m_allocator->Reset(), "allocator Reset");
        Check(m_list->Reset(m_allocator.Get(), nullptr), "list Reset");
    }

    // Descriptor slots of draw `draw`: 16 SRVs and 16 samplers.
    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(size_t draw, UINT slot) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = m_srvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (draw * 16 + slot) * m_srvStep;
        return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(size_t draw) const
    {
        D3D12_GPU_DESCRIPTOR_HANDLE h = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += draw * 16 * m_srvStep;
        return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE SamplerCpu(size_t draw, UINT slot) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = m_samplerHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (draw * 16 + slot) * m_samplerStep;
        return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE SamplerGpu(size_t draw) const
    {
        D3D12_GPU_DESCRIPTOR_HANDLE h = m_samplerHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += draw * 16 * m_samplerStep;
        return h;
    }
    ID3D12DescriptorHeap* SrvHeap() const { return m_srvHeap.Get(); }
    ID3D12DescriptorHeap* SamplerHeap() const { return m_samplerHeap.Get(); }
    ID3D12DescriptorHeap* RtvHeap() const { return m_rtvHeap.Get(); }

    // Writes the SRV of a pool texture (sRGB or linear view; cube or 2D) and the matching sampler.
    void BindTexture(size_t draw, UINT slot, const GpuTexture& texture, bool srgb, bool cube, bool snorm = false)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = snorm ? DXGI_FORMAT_R8G8B8A8_SNORM : srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (cube && texture.cube)
        {
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            view.TextureCube = { 0, 1, 0.0f };
        }
        else
        {
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Texture2D = { 0, 1, 0, 0.0f };
        }
        m_device->CreateShaderResourceView(texture.resource.Get(), &view, SrvCpu(draw, slot));
        D3D12_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        m_device->CreateSampler(&sampler, SamplerCpu(draw, slot));
    }

private:
    ComPtr<ID3D12Device> m_device;
    ComPtr<ID3D12CommandQueue> m_queue;
    ComPtr<ID3D12CommandAllocator> m_allocator;
    ComPtr<ID3D12GraphicsCommandList> m_list;
    ComPtr<ID3D12Fence> m_fence;
    UINT64 m_fenceValue = 0;
    HANDLE m_event = nullptr;
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap, m_srvHeap, m_samplerHeap;
    UINT m_srvStep = 0, m_samplerStep = 0;
    ComPtr<ID3D12Resource> m_upload;
    uint8_t* m_uploadBase = nullptr;
    size_t m_uploadSize = 0, m_uploadOffset = 0;
};

// ---------------------------------------------------------------------------- the two ways of drawing

struct TextureUse
{
    UINT slot;           // shader register
    uint64_t pool;
    bool srgb;
    bool cube;
    bool snorm = false;   // read the bytes as signed (the stock signed normalisation cube map)
};

D3D12_BLEND_DESC BlendDesc(g64::BlendMode mode, bool alphaWrite)
{
    D3D12_BLEND_DESC desc{};
    D3D12_RENDER_TARGET_BLEND_DESC& rt = desc.RenderTarget[0];
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE |
                               (alphaWrite ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0u);
    rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.BlendEnable = mode != g64::BlendMode::None;
    switch (mode)
    {
    case g64::BlendMode::Alpha:       rt.SrcBlend = D3D12_BLEND_SRC_ALPHA; rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA; break;
    case g64::BlendMode::AlphaAdd:    rt.SrcBlend = D3D12_BLEND_SRC_ALPHA; rt.DestBlend = D3D12_BLEND_ONE; break;
    case g64::BlendMode::Add:         rt.SrcBlend = D3D12_BLEND_ONE; rt.DestBlend = D3D12_BLEND_ONE; break;
    case g64::BlendMode::InvAlphaAdd: rt.SrcBlend = D3D12_BLEND_INV_SRC_ALPHA; rt.DestBlend = D3D12_BLEND_ONE; break;
    case g64::BlendMode::PremultipliedAlpha: rt.SrcBlend = D3D12_BLEND_ONE; rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA; break;
    case g64::BlendMode::InverseAlpha: rt.SrcBlend = D3D12_BLEND_INV_SRC_ALPHA; rt.DestBlend = D3D12_BLEND_SRC_ALPHA; break;
    case g64::BlendMode::Modulate2x:  rt.SrcBlend = D3D12_BLEND_DEST_COLOR; rt.DestBlend = D3D12_BLEND_SRC_COLOR; break;
    default:                          rt.SrcBlend = D3D12_BLEND_ONE; rt.DestBlend = D3D12_BLEND_ZERO; break;
    }
    // Direct3D 9 blends the alpha channel with the colour factors.
    rt.SrcBlendAlpha = rt.SrcBlend;
    rt.DestBlendAlpha = rt.DestBlend;
    if (mode == g64::BlendMode::Modulate2x)
    {
        // Direct3D 12 takes no colour factors for the alpha channel.
        rt.SrcBlendAlpha = D3D12_BLEND_DEST_ALPHA;
        rt.DestBlendAlpha = D3D12_BLEND_SRC_ALPHA;
    }
    return desc;
}

D3D12_GRAPHICS_PIPELINE_STATE_DESC BasePipeline(ID3D12RootSignature* root, g64::BlendMode blend, bool alphaWrite, bool srgbTarget)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root;
    desc.BlendState = BlendDesc(blend, alphaWrite);
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState = { D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, 0, D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF };
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = srgbTarget ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc = { 1, 0 };
    return desc;
}

struct Target
{
    ComPtr<ID3D12Resource> texture;
    bool srgb;
};

Target CreateTarget(Gpu& gpu, bool srgb)
{
    Target target{ {}, srgb };
    D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
    D3D12_RESOURCE_DESC desc{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, TargetSize, TargetSize, 1, 1, srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM,
                              { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
    D3D12_CLEAR_VALUE clear{ desc.Format, { 0.25f, 0.4f, 0.6f, 0.5f } };
    Check(gpu.Device()->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, &clear,
                                                IID_PPV_ARGS(&target.texture)), "CreateTarget");
    return target;
}

using Pixels = std::vector<uint32_t>;

// Draws what `record` issues into a fresh target and reads it back (RGBA8 bytes as stored).
Pixels RenderTo(Gpu& gpu, bool srgbTarget, const std::function<void(ID3D12GraphicsCommandList*)>& record)
{
    Target target = CreateTarget(gpu, srgbTarget);
    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
    rtvDesc.Format = srgbTarget ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = gpu.RtvHeap()->GetCPUDescriptorHandleForHeapStart();
    gpu.Device()->CreateRenderTargetView(target.texture.Get(), &rtvDesc, rtv);

    ID3D12GraphicsCommandList* list = gpu.List();
    const float clear[4] = { 0.25f, 0.4f, 0.6f, 0.5f };
    list->ClearRenderTargetView(rtv, clear, 0, nullptr);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT viewport{ 0, 0, float(TargetSize), float(TargetSize), 0, 1 };
    D3D12_RECT scissor{ 0, 0, LONG(TargetSize), LONG(TargetSize) };
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    record(list);

    gpu.Barrier(target.texture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const UINT rowPitch = TargetSize * 4;
    static_assert(TargetSize * 4 % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0);
    ComPtr<ID3D12Resource> readback = gpu.CreateBuffer(size_t(rowPitch) * TargetSize, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{ readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
    dst.PlacedFootprint = { 0, { target.srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM, TargetSize, TargetSize, 1, rowPitch } };
    D3D12_TEXTURE_COPY_LOCATION src{ target.texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    gpu.Execute();

    Pixels pixels(size_t(TargetSize) * TargetSize);
    void* mapped = nullptr;
    D3D12_RANGE range{ 0, pixels.size() * 4 };
    Check(readback->Map(0, &range, &mapped), "Map readback");
    std::memcpy(pixels.data(), mapped, pixels.size() * 4);
    readback->Unmap(0, nullptr);
    return pixels;
}

// ---------------------------------------------------------------------------- the stock side

// Registers as sm3hlsl's constant buffers lay them out: ci, cb, then c from byte 272.
struct D9Constants
{
    int32_t ci[16][4];
    uint32_t cb;
    uint32_t padding[3];
    float c[256][4];
};
static_assert(offsetof(D9Constants, c) == 272);

struct D9Fixed
{
    float halfPixel[4];
    float alphaRef[4];
    float fog[4];
    float fogColor[4];
    float clip[6][4];
};

struct Compiled
{
    ComPtr<ID3DBlob> code;
    sm3::Info info;
};

std::string g_sdkDir;

std::string ErrorText(ID3DBlob* errors) { return errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()) : "?"; }

std::vector<D3D_SHADER_MACRO> ToMacros(const std::vector<std::string>& defines, std::vector<std::string>& names, std::vector<std::string>& values)
{
    for (const std::string& d : defines)
    {
        const size_t eq = d.find('=');
        names.push_back(d.substr(0, eq));
        values.push_back(d.substr(eq + 1));
    }
    std::vector<D3D_SHADER_MACRO> macros;
    for (size_t i = 0; i < names.size(); i++)
        macros.push_back({ names[i].c_str(), values[i].c_str() });
    macros.push_back({ nullptr, nullptr });
    return macros;
}

ComPtr<ID3DBlob> CompileFxcSource(const std::string& source, const std::vector<std::string>& defines, const char* target)
{
    std::vector<std::string> names, values;
    const std::vector<D3D_SHADER_MACRO> macros = ToMacros(defines, names, values);
    ComPtr<ID3DBlob> code, errors;
    // The name puts the source in the SDK's directory, which is where its includes are searched.
    const std::string name = g_sdkDir + "\\test_reference.fxc";
    const HRESULT hr = D3DCompile(source.data(), source.size(), name.c_str(), macros.data(), D3D_COMPILE_STANDARD_FILE_INCLUDE, "main", target, 0, 0, &code, &errors);
    if (FAILED(hr))
        throw std::runtime_error(std::string("test reference shader (") + target + "): " + ErrorText(errors.Get()));
    return code;
}

ComPtr<ID3DBlob> CompileFxc(const std::string& file, const std::vector<std::string>& defines, const char* target)
{
    std::vector<std::string> names, values;
    for (const std::string& d : defines)
    {
        const size_t eq = d.find('=');
        names.push_back(d.substr(0, eq));
        values.push_back(d.substr(eq + 1));
    }
    std::vector<D3D_SHADER_MACRO> macros;
    for (size_t i = 0; i < names.size(); i++)
        macros.push_back({ names[i].c_str(), values[i].c_str() });
    macros.push_back({ nullptr, nullptr });
    const std::wstring wide(file.begin(), file.end());
    ComPtr<ID3DBlob> code, errors;
    const HRESULT hr = D3DCompileFromFile(wide.c_str(), macros.data(), D3D_COMPILE_STANDARD_FILE_INCLUDE, "main", target, 0, 0, &code, &errors);
    if (FAILED(hr))
        throw std::runtime_error("fxc " + file + " (" + target + "): " + ErrorText(errors.Get()));
    return code;
}

// Direct3D 9 bytecode to a Shader Model 5 blob through sm3hlsl.h.
Compiled TranslateSm3(const ComPtr<ID3DBlob>& bytecode, const sm3::Options& options, const char* target)
{
    Compiled out;
    std::string hlsl, error;
    if (!sm3::Translate(static_cast<const uint32_t*>(bytecode->GetBufferPointer()), bytecode->GetBufferSize() / 4, options, hlsl, out.info, error))
        throw std::runtime_error("translate: " + error);
    ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(hlsl.data(), hlsl.size(), "translated", nullptr, nullptr, "main", target, 0, 0, &out.code, &errors);
    if (FAILED(hr))
        throw std::runtime_error("compile translated: " + ErrorText(errors.Get()));
    return out;
}

ComPtr<ID3D12RootSignature> CreateReferenceRoot(ID3D12Device* device)
{
    D3D12_DESCRIPTOR_RANGE srv{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 16, 0, 0, 0 };
    D3D12_DESCRIPTOR_RANGE smp{ D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 16, 0, 0, 0 };
    D3D12_ROOT_PARAMETER params[5]{};
    for (UINT i = 0; i < 3; i++)
    {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[i].Descriptor = { i, 0 };
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[3].DescriptorTable = { 1, &srv };
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[4].DescriptorTable = { 1, &smp };
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC desc{ 5, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
    ComPtr<ID3DBlob> blob, errors;
    Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors), "serialize reference root signature");
    ComPtr<ID3D12RootSignature> root;
    Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)), "reference root signature");
    return root;
}

// What the stock shader is given for one pass.
struct ReferencePass
{
    std::string vsFile, psFile;
    std::string vsSource;               // the vertex shader as text, used instead of vsFile when set
    std::string psSource;               // a pixel shader written for the test, used instead of psFile when set
    std::vector<std::string> vsDefines, psDefines;
    D9Constants vs{}, ps{};
    D9Fixed fixed{};
    std::vector<TextureUse> textures;   // pixel shader sampler registers
    g64::BlendMode blend = g64::BlendMode::None;
    bool alphaWrite = false;
    uint32_t alphaFunc = 0;
    float alphaRef = 0;
    bool srgbTarget = true;
    bool tangentUserData = false;   // TANGENT is the four-component tangent of the model vertex format
    bool particleCard = false;      // TEXCOORD0 to 7 are the card corner's four-component coordinates
};

void SetRegister(D9Constants& k, int reg, float x, float y, float z, float w)
{
    k.c[reg][0] = x; k.c[reg][1] = y; k.c[reg][2] = z; k.c[reg][3] = w;
}

constexpr float AmbientCube[6][4] = {
    { 0.8f, 0.3f, 0.2f, 0 }, { 0.1f, 0.4f, 0.7f, 0 }, { 0.5f, 0.5f, 0.2f, 0 },
    { 0.2f, 0.2f, 0.3f, 0 }, { 0.6f, 0.7f, 0.9f, 0 }, { 0.3f, 0.1f, 0.4f, 0 },
};

// Dynamic lights: a point light, a spot light and a directional light, in the stock LightInfo layout.
constexpr int TestLightCount = 4;
constexpr float LightingOrigin[3] = { 0.1f, -0.2f, 0.3f };
constexpr float TestLights[TestLightCount][5][4] = {
    { { 0.9f, 0.7f, 0.5f, 0 }, { 0, 0, 0, 0 }, { 0.4f, 0.3f, -1.0f, 0 }, { 0, 0, 0, 0 }, { 1.0f, 0.2f, 0.1f, 0 } },
    { { 0.3f, 0.6f, 0.9f, 0 }, { 0.1f, -0.2f, 0.9746f, 1 }, { -0.3f, 0.2f, -1.5f, 0 }, { 1.5f, 0.9f, 0.6f, 3.3333f }, { 1.0f, 0.1f, 0.05f, 0 } },
    { { 0.5f, 0.4f, 0.2f, 1 }, { -0.5f, 0.3f, 0.8124f, 0 }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, { 1.0f, 0, 0, 0 } },
    { { 0.6f, 0.2f, 0.4f, 0 }, { 0, 0, 0, 0 }, { 0.5f, -0.4f, -0.9f, 0 }, { 0, 0, 0, 0 }, { 1.0f, 0.3f, 0.1f, 0 } },
};

// Bones as the stock cModel registers hold them: register r of bone b gives output component r from
// (x, y, z, 1). Bone 0 is the identity, so an unskinned draw is unaffected.
constexpr float TestBones[3][3][4] = {
    { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } },
    { { 0.96f, 0.28f, 0, 0.05f }, { -0.28f, 0.96f, 0, -0.04f }, { 0, 0, 1, 0.02f } },
    { { 1.1f, 0, 0.1f, -0.03f }, { 0, 0.9f, 0, 0.06f }, { 0, 0.1f, 1.0f, -0.02f } },
};

// The vertex shader registers every stock shader reads: c0 and c1 of common_vs_fxc.h, the eye,
// the identity view projection, cModel[0] at c58 (identity), the fog parameters (no fog) and the ambient cube.
void SetCommonVertexConstants(D9Constants& vs)
{
    SetRegister(vs, 0, 0.0f, 1.0f, 2.0f, 0.5f);
    SetRegister(vs, 1, 1.0f / 2.2f, 0.0f, 1.0f / 3.0f, 0.0f);
    SetRegister(vs, 2, EyePos[0], EyePos[1], EyePos[2], -1000.0f);
    for (int base : { 4, 8 })
        for (int i = 0; i < 4; i++)
            SetRegister(vs, base + i, i == 0, i == 1, i == 2, i == 3);
    SetRegister(vs, 12, 0, 0, 1, 0);
    SetRegister(vs, 13, 0, 0, 1, 0);
    SetRegister(vs, 16, 0, 0, 0, 0);
    for (int i = 0; i < 6; i++)
        SetRegister(vs, 21 + i, AmbientCube[i][0], AmbientCube[i][1], AmbientCube[i][2], 0);
    for (int b = 0; b < 3; b++)
        for (int r = 0; r < 3; r++)
            SetRegister(vs, 58 + 3 * b + r, TestBones[b][r][0], TestBones[b][r][1], TestBones[b][r][2], TestBones[b][r][3]);
    for (int l = 0; l < TestLightCount; l++)
        for (int k = 0; k < 5; k++)
            SetRegister(vs, 27 + 5 * l + k, TestLights[l][k][0], TestLights[l][k][1], TestLights[l][k][2], TestLights[l][k][3]);
}

// ---------------------------------------------------------------------------- drawing both ways

struct Scene
{
    Gpu& gpu;
    g64::IShaderLibrary& library;
    ComPtr<ID3D12RootSignature> referenceRoot;
    std::vector<GpuTexture> textures;
    std::vector<Image> images;
    D3D12_VERTEX_BUFFER_VIEW vertices{};
    std::string dump;
};

void FillDescriptors(Scene& scene, size_t draw, const std::vector<TextureUse>& uses)
{
    for (UINT slot = 0; slot < 16; slot++)
        scene.gpu.BindTexture(draw, slot, scene.textures[PoolWhite], false, false);
    for (const TextureUse& use : uses)
        scene.gpu.BindTexture(draw, use.slot, scene.textures[use.pool], use.srgb, use.cube, use.snorm);
}

D3D12_GPU_VIRTUAL_ADDRESS UploadBytes(Gpu& gpu, const void* data, size_t size)
{
    UploadSlice slice = gpu.Upload(size);
    std::memcpy(slice.data, data, size);
    return slice.address;
}

void InputElementsFor(uint32_t attributes, std::vector<D3D12_INPUT_ELEMENT_DESC>& out)
{
    auto add = [&](const char* name, UINT index, DXGI_FORMAT format, UINT offset) {
        out.push_back({ name, index, format, 0, offset, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
    };
    if (attributes & g64::VertexPosition) add("POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, offsetof(Vertex, position));
    if (attributes & g64::VertexNormal) add("NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, offsetof(Vertex, normal));
    if (attributes & g64::VertexColor) add("COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, color));
    if (attributes & g64::VertexTexCoord0) add("TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, offsetof(Vertex, uv0));
    if (attributes & g64::VertexTexCoord1) add("TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, offsetof(Vertex, uv1));
    if (attributes & g64::VertexTexCoord2) add("TEXCOORD", 2, DXGI_FORMAT_R32G32_FLOAT, offsetof(Vertex, uv2));
    if (attributes & g64::VertexTangentS) add("TANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, offsetof(Vertex, tangentS));
    if (attributes & g64::VertexTangentT) add("BINORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, offsetof(Vertex, tangentT));
    if (attributes & g64::VertexWrinkle) add("TEXCOORD", 3, DXGI_FORMAT_R32_FLOAT, offsetof(Vertex, posFlex) + 3 * sizeof(float));
    if (attributes & g64::VertexStaticLight) add("COLOR", 1, DXGI_FORMAT_R32G32B32_FLOAT, offsetof(Vertex, staticLight));
    if (attributes & g64::VertexParticleCard)
    {
        add("TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, offsetof(Vertex, card0));
        add("TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, offsetof(Vertex, card1));
        add("TEXCOORD", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, offsetof(Vertex, cardParms));
        add("TEXCOORD", 3, DXGI_FORMAT_R32G32_FLOAT, offsetof(Vertex, cardCorner));
        add("TEXCOORD", 4, DXGI_FORMAT_R32G32B32A32_FLOAT, offsetof(Vertex, card2));
    }
    if (attributes & g64::VertexParticleSecondSequence)
    {
        add("TEXCOORD", 5, DXGI_FORMAT_R32G32B32A32_FLOAT, offsetof(Vertex, sequence0));
        add("TEXCOORD", 6, DXGI_FORMAT_R32G32B32A32_FLOAT, offsetof(Vertex, sequence1));
        add("TEXCOORD", 7, DXGI_FORMAT_R32G32B32A32_FLOAT, offsetof(Vertex, sequenceParms));
    }
    if (attributes & g64::VertexBones)
    {
        add("BLENDWEIGHT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, offsetof(Vertex, boneWeights));
        add("BLENDINDICES", 0, DXGI_FORMAT_R8G8B8A8_UINT, offsetof(Vertex, boneIndices));
    }
}

struct OurResult
{
    Pixels pixels;
    std::vector<std::string> problems;
    uint32_t passCount = 0;
    g64::BlendMode firstBlend = g64::BlendMode::None;
    bool firstAlphaWrite = false;
};

OurResult DrawOurs(Scene& scene, const g64::IShader& shader, const g64::MaterialParams& params, const g64::ShaderConfig& config,
                   const g64::DrawVariant& variant, const Environment& env, bool srgbTarget)
{
    OurResult result;
    g64::PreparedMaterial material;
    if (!(env.flashlight ? shader.PrepareFlashlight(params, config, material) : shader.Prepare(params, config, material)))
    {
        result.problems.push_back("Prepare refused the material");
        return result;
    }
    result.passCount = material.passCount;
    result.firstBlend = material.passes[0].state.blend;
    result.firstAlphaWrite = material.passes[0].state.alphaWrite;

    const auto blob = scene.library.RootSignature();
    if (blob.empty())
    {
        result.problems.push_back("the pack has no root signature");
        return result;
    }
    ComPtr<ID3D12RootSignature> root;
    Check(scene.gpu.Device()->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&root)), "CreateRootSignature");

    g64::FrameConstants frame{};
    for (int i = 0; i < 4; i++)
        (&frame.viewProj.row[i].x)[i] = 1.0f;
    frame.eyePosWaterZ = { EyePos[0], EyePos[1], EyePos[2], -1000.0f };
    frame.lightScale = { 1.0f, LightmapScale, 1.0f, 1.0f };
    float fogParams[4];
    FogParamsOf(env, fogParams);
    frame.fogParams = { fogParams[0], fogParams[1], fogParams[2], fogParams[3] };
    frame.fogColor = { FogColorLinear[0], FogColorLinear[1], FogColorLinear[2], DestAlphaDepthScale };
    for (int i = 0; i < 3; i++)
        (&frame.viewAxes[i].x)[i] = 1.0f;
    frame.viewport = { 1, 1, 0, 0 };
    frame.time = { WaterTime, 0, 0, 0 };
    g64::ObjectConstants object{};
    for (int i = 0; i < 4; i++)
        (&object.world.row[i].x)[i] = 1.0f;
    object.entityColor = { 1, 1, 1, 1 };
    object.drawState.x = env.fog == Environment::Fog::Height ? G64_FOG_HEIGHT : G64_FOG_RANGE;
    object.drawState.y = env.depthToAlpha ? 1 : 0;
    object.drawState.z = env.waterFogToAlpha ? 1 : 0;
    g64::LightingConstants lighting{};
    for (int i = 0; i < 6; i++)
        lighting.ambientCube[i] = { AmbientCube[i][0], AmbientCube[i][1], AmbientCube[i][2], 0 };
    g64::FlashlightConstants flashlight{};
    for (int row = 0; row < 4; row++)
        flashlight.worldToTexture.row[row] = { FlashlightMatrixRegisters[0][row], FlashlightMatrixRegisters[1][row],
                                               FlashlightMatrixRegisters[2][row], FlashlightMatrixRegisters[3][row] };
    flashlight.color = { FlashlightColor[0], FlashlightColor[1], FlashlightColor[2], env.flashlightNoLambert ? FlashlightNoLambertValue : 0.0f };
    flashlight.position = { FlashlightPosition[0], FlashlightPosition[1], FlashlightPosition[2], 1.0f };
    flashlight.attenuation = { FlashlightAttenuation[0], FlashlightAttenuation[1], FlashlightAttenuation[2], FlashlightAttenuation[3] };
    flashlight.shadowTweaks = { FlashlightShadowTweaks[0], FlashlightShadowTweaks[1], FlashlightShadowTweaks[2], FlashlightShadowTweaks[3] };
    flashlight.screenScale = { FlashlightScreenScale[0], FlashlightScreenScale[1], 0, 0 };
    flashlight.state = { env.flashlightShadows ? 1u : 0u, 0, 0, 0 };
    g64::BoneConstants bones{};
    for (int b = 0; b < 3; b++)
        for (int r = 0; r < 3; r++)
            bones.bones[b * 3 + r] = { TestBones[b][r][0], TestBones[b][r][1], TestBones[b][r][2], TestBones[b][r][3] };
    for (int l = 0; l < TestLightCount; l++)
    {
        const auto& in = TestLights[l];
        lighting.lights[l] = { { in[0][0], in[0][1], in[0][2], in[0][3] }, { in[1][0], in[1][1], in[1][2], in[1][3] },
                               { in[2][0], in[2][1], in[2][2], in[2][3] }, { in[3][0], in[3][1], in[3][2], in[3][3] },
                               { in[4][0], in[4][1], in[4][2], in[4][3] } };
    }
    lighting.lightState = { uint32_t(env.dynamicLights), env.noAmbient ? 0u : 1u, 0, 0 };
    lighting.lightingOrigin = { LightingOrigin[0], LightingOrigin[1], LightingOrigin[2], 0 };

    std::vector<ComPtr<ID3D12PipelineState>> pipelines;
    result.pixels = RenderTo(scene.gpu, srgbTarget, [&](ID3D12GraphicsCommandList* list) {
        for (uint32_t p = 0; p < material.passCount; p++)
        {
            const g64::PreparedPass& pass = material.passes[p];
            const g64::DrawPlan plan = shader.PlanDraw(pass, variant);
            const auto vs = scene.library.Bytecode(pass.program, g64::Stage::Vertex, plan.combo);
            const auto ps = scene.library.Bytecode(pass.program, g64::Stage::Pixel, plan.combo);
            if (vs.empty() || ps.empty())
            {
                result.problems.push_back("combo " + std::to_string(plan.combo) + " is not in the pack");
                return;
            }
            std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
            InputElementsFor(plan.vertexAttributes, elements);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = BasePipeline(root.Get(), pass.state.blend, pass.state.alphaWrite, srgbTarget);
            desc.VS = { vs.data(), vs.size() };
            desc.PS = { ps.data(), ps.size() };
            desc.InputLayout = { elements.data(), UINT(elements.size()) };
            ComPtr<ID3D12PipelineState> pso;
            Check(scene.gpu.Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)), "CreateGraphicsPipelineState (ours)");
            pipelines.push_back(pso);

            std::vector<TextureUse> uses;
            for (uint32_t t = 0; t < pass.textureCount; t++)
            {
                const g64::TextureBinding& b = pass.textures[t];
                uint64_t pool = b.texture + b.frame;   // the pool holds frame n of a texture right after it
                if (b.texture == 0)
                {
                    switch (b.standard)
                    {
                    case g64::StandardTexture::Black: pool = PoolBlack; break;
                    case g64::StandardTexture::Lightmap: pool = PoolLightmap; break;
                    case g64::StandardTexture::FlatNormal: pool = PoolFlatBump; break;
                    case g64::StandardTexture::FrameBufferDepth: pool = PoolBase; break;   // its alpha ramp stands in for the scene depth
                    case g64::StandardTexture::FrameBuffer: pool = PoolBase2; break;
                    default: pool = PoolWhite; break;
                    }
                }
                uses.push_back({ b.slot, pool, b.srgbRead, b.cube });
            }
            if (pass.flashlight)
            {
                uses.push_back({ G64_FLASHLIGHT_TEXTURE_NOISE, PoolNoise, false, false });
                uses.push_back({ G64_FLASHLIGHT_TEXTURE_SHADOW_DEPTH, PoolShadowDepth, false, false });
                uses.push_back({ G64_FLASHLIGHT_TEXTURE_COOKIE, PoolCookie, true, false });
            }
            FillDescriptors(scene, p, uses);

            list->SetGraphicsRootSignature(root.Get());
            list->SetPipelineState(pso.Get());
            ID3D12DescriptorHeap* heaps[] = { scene.gpu.SrvHeap(), scene.gpu.SamplerHeap() };
            list->SetDescriptorHeaps(2, heaps);
            list->SetGraphicsRootConstantBufferView(0, UploadBytes(scene.gpu, &frame, sizeof(frame)));
            object.drawState.w = pass.state.fog == g64::FogMode::Black ? 1 : pass.state.fog == g64::FogMode::Grey ? 2 : 0;
            list->SetGraphicsRootConstantBufferView(1, UploadBytes(scene.gpu, &object, sizeof(object)));
            list->SetGraphicsRootConstantBufferView(2, UploadBytes(scene.gpu, pass.constants, std::max<size_t>(pass.constantBytes, 16)));
            list->SetGraphicsRootConstantBufferView(3, UploadBytes(scene.gpu, &lighting, sizeof(lighting)));
            list->SetGraphicsRootConstantBufferView(4, UploadBytes(scene.gpu, &bones, sizeof(bones)));
            list->SetGraphicsRootDescriptorTable(5, scene.gpu.SrvGpu(p));
            list->SetGraphicsRootDescriptorTable(6, scene.gpu.SamplerGpu(p));
            list->SetGraphicsRootConstantBufferView(7, UploadBytes(scene.gpu, &flashlight, sizeof(flashlight)));
            list->IASetVertexBuffers(0, 1, &scene.vertices);
            list->DrawInstanced(6, 1, 0, 0);
        }
    });
    return result;
}

Pixels DrawReference(Scene& scene, const std::vector<ReferencePass>& passes)
{
    std::vector<ComPtr<ID3D12PipelineState>> pipelines;
    return RenderTo(scene.gpu, passes[0].srgbTarget, [&](ID3D12GraphicsCommandList* list) {
        for (size_t p = 0; p < passes.size(); p++)
        {
            const ReferencePass& pass = passes[p];
            std::vector<std::string> vsDefines = pass.vsDefines, psDefines = pass.psDefines;
            vsDefines.push_back("SHADER_MODEL_VS_2_0=1");
            psDefines.push_back("SHADER_MODEL_PS_2_B=1");
            const Compiled vs = TranslateSm3(pass.vsSource.empty() ? CompileFxc(g_sdkDir + "\\" + pass.vsFile, vsDefines, "vs_2_0")
                                                                   : CompileFxcSource(pass.vsSource, vsDefines, "vs_2_0"), {}, "vs_5_0");
            sm3::Options psOptions;
            psOptions.alphaFunc = pass.alphaFunc;
            const Compiled ps = TranslateSm3(pass.psSource.empty() ? CompileFxc(g_sdkDir + "\\" + pass.psFile, psDefines, "ps_2_b")
                                                                   : CompileFxcSource(pass.psSource, psDefines, "ps_2_b"), psOptions, "ps_5_0");

            std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
            for (const sm3::Input& in : vs.info.inputs)
            {
                const char* name = sm3::detail::Usage[in.usage];
                const UINT index = UINT(in.index);
                const std::string n = name;
                auto add = [&](DXGI_FORMAT format, UINT offset) {
                    elements.push_back({ name, index, format, 0, offset, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
                };
                if (n == "POSITION" && index == 1) add(DXGI_FORMAT_R32G32B32A32_FLOAT, offsetof(Vertex, posFlex));
                else if (n == "POSITION") add(DXGI_FORMAT_R32G32B32_FLOAT, offsetof(Vertex, position));
                else if (n == "NORMAL") add(DXGI_FORMAT_R32G32B32_FLOAT, offsetof(Vertex, normal));
                else if (n == "COLOR" && index == 0) add(DXGI_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, color));
                else if (n == "COLOR" && index == 1) add(DXGI_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, specular));
                else if (n == "BLENDWEIGHT") add(DXGI_FORMAT_R32G32B32A32_FLOAT, offsetof(Vertex, boneWeights));
                else if (n == "BLENDINDICES") add(DXGI_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, boneIndicesD3D));
                else if (n == "TEXCOORD" && pass.particleCard)
                {
                    static constexpr size_t offsets[8] = { offsetof(Vertex, card0), offsetof(Vertex, card1), offsetof(Vertex, cardParms), offsetof(Vertex, cardCorner),
                                                           offsetof(Vertex, card2), offsetof(Vertex, sequence0), offsetof(Vertex, sequence1), offsetof(Vertex, sequenceParms) };
                    add(index == 3 ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT, UINT(offsets[index]));
                }
                else if (n == "TEXCOORD" && index == 0) add(DXGI_FORMAT_R32G32_FLOAT, offsetof(Vertex, uv0));
                else if (n == "TEXCOORD" && index == 1) add(DXGI_FORMAT_R32G32_FLOAT, offsetof(Vertex, uv1));
                else if (n == "TEXCOORD" && index == 2) add(DXGI_FORMAT_R32G32_FLOAT, offsetof(Vertex, uv2));
                else if (n == "TANGENT" && pass.tangentUserData) add(DXGI_FORMAT_R32G32B32A32_FLOAT, offsetof(Vertex, tangentUserData));
                else if (n == "TANGENT") add(DXGI_FORMAT_R32G32B32_FLOAT, offsetof(Vertex, tangentS));
                else if (n == "BINORMAL") add(DXGI_FORMAT_R32G32B32_FLOAT, offsetof(Vertex, tangentT));
                else throw std::runtime_error("reference vertex input " + n + std::to_string(index) + " has no data");
            }

            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = BasePipeline(scene.referenceRoot.Get(), pass.blend, pass.alphaWrite, pass.srgbTarget);
            desc.VS = { vs.code->GetBufferPointer(), vs.code->GetBufferSize() };
            desc.PS = { ps.code->GetBufferPointer(), ps.code->GetBufferSize() };
            desc.InputLayout = { elements.data(), UINT(elements.size()) };
            ComPtr<ID3D12PipelineState> pso;
            Check(scene.gpu.Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)), "CreateGraphicsPipelineState (reference)");
            pipelines.push_back(pso);

            const size_t draw = MaxDraws / 2 + p;
            FillDescriptors(scene, draw, pass.textures);
            D9Fixed fixed = pass.fixed;
            fixed.alphaRef[0] = pass.alphaRef;

            list->SetGraphicsRootSignature(scene.referenceRoot.Get());
            list->SetPipelineState(pso.Get());
            ID3D12DescriptorHeap* heaps[] = { scene.gpu.SrvHeap(), scene.gpu.SamplerHeap() };
            list->SetDescriptorHeaps(2, heaps);
            list->SetGraphicsRootConstantBufferView(0, UploadBytes(scene.gpu, &pass.vs, sizeof(pass.vs)));
            list->SetGraphicsRootConstantBufferView(1, UploadBytes(scene.gpu, &pass.ps, sizeof(pass.ps)));
            list->SetGraphicsRootConstantBufferView(2, UploadBytes(scene.gpu, &fixed, sizeof(fixed)));
            list->SetGraphicsRootDescriptorTable(3, scene.gpu.SrvGpu(draw));
            list->SetGraphicsRootDescriptorTable(4, scene.gpu.SamplerGpu(draw));
            list->IASetVertexBuffers(0, 1, &scene.vertices);
            list->DrawInstanced(6, 1, 0, 0);
        }
    });
}

// ---------------------------------------------------------------------------- materials

void SetParam(g64::MaterialParams& params, const char* name, std::initializer_list<float> values)
{
    const size_t index = params.Find(name);
    if (index == g64::MaterialParams::NotFound)
        throw std::runtime_error(std::string("no parameter ") + name);
    g64::ParamValue& value = params[index];
    size_t i = 0;
    for (float v : values)
        value.v[i++] = v;
    value.defined = true;
}

void SetTransform(g64::MaterialParams& params, const char* name, const float (&t)[8])
{
    SetParam(params, name, { t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7] });
}

void SetTexture(g64::MaterialParams& params, const char* name, uint64_t pool, const std::vector<Image>& images)
{
    const size_t index = params.Find(name);
    if (index == g64::MaterialParams::NotFound)
        throw std::runtime_error(std::string("no parameter ") + name);
    g64::ParamValue& value = params[index];
    value.texture = pool;
    value.textureTranslucent = images[pool].translucent;
    value.textureSsbump = images[pool].ssbump;
    value.textureWidth = images[pool].width;
    value.textureHeight = images[pool].height;
    value.defined = true;
}

const float IdentityTransform[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };

bool IsIdentity(const float (&t)[8]) { return std::memcmp(t, IdentityTransform, sizeof(t)) == 0; }

std::string Flag(const char* name, bool value) { return std::string(name) + "=" + (value ? "1" : "0"); }

float Linear(float v) { return std::pow(v, 2.2f); }

// The pixel shader fog registers of the stock shaders: where each puts the fog parameters, the fog colour (black
// for the additive passes) and the water fog and depth alpha controls.
void SetReferenceFog(ReferencePass& r, const Environment& env, int fogParamsRegister, bool fogToBlack)
{
    float params[4];
    FogParamsOf(env, params);
    SetRegister(r.ps, fogParamsRegister, params[0], params[1], params[2], params[3]);
    const bool black = fogToBlack;
    SetRegister(r.ps, 29, black ? 0.0f : FogColorLinear[0], black ? 0.0f : FogColorLinear[1], black ? 0.0f : FogColorLinear[2], DestAlphaDepthScale);
    SetRegister(r.vs, 16, params[0], params[1], params[2], params[3]);
}

std::string DefineValue(const char* name, int value) { return std::string(name) + "=" + std::to_string(value); }

bool BlendIsAdditive(g64::BlendMode blend) { return blend == g64::BlendMode::AlphaAdd || blend == g64::BlendMode::Add; }

struct LightmappedSpec
{
    std::string name;
    const char* shader = "LightmappedGeneric";
    uint64_t base = PoolBaseOpaque, base2 = 0, detail = 0, envmap = 0, envmapMask = 0;
    uint64_t bump = 0, bump2 = 0, bumpMask = 0, lightWarp = 0;
    bool ssbump = false, normalMapAlphaEnvmapMask = false, baseNoEnvmap = false, base2NoEnvmap = false;
    bool baseAlphaEnvmapMask = false, selfIllum = false, vertexColor = false, alphaTest = false, additive = false;
    int detailMode = 0;
    float bumpTransform[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };
    float bump2Transform[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };
    float color[3] = { 1, 1, 1 };
    float alpha = 1;
    float alpha2 = 1;
    float envmapTint[3] = { 1, 1, 1 };
    float envmapContrast = 0, envmapSaturation = 1, fresnel = 1;
    float selfIllumTint[3] = { 1, 1, 1 };
    float detailScale = 4, detailBlend = 1, detailTint[3] = { 1, 1, 1 };
    float transform[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };
    float maskTransform[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };
    g64::BlendMode expectBlend = g64::BlendMode::None;
    Environment env;
};

g64::MaterialParams LightmappedParams(const g64::IShader& shader, const LightmappedSpec& s, const std::vector<Image>& images)
{
    g64::MaterialParams p(shader.Params());
    SetTexture(p, "basetexture", s.base, images);
    if (s.base2) SetTexture(p, "basetexture2", s.base2, images);
    if (s.detail) SetTexture(p, "detail", s.detail, images);
    if (s.envmap) SetTexture(p, "envmap", s.envmap, images);
    if (s.envmapMask) SetTexture(p, "envmapmask", s.envmapMask, images);
    if (s.bump) SetTexture(p, "bumpmap", s.bump, images);
    if (s.bump2) SetTexture(p, "bumpmap2", s.bump2, images);
    if (s.bumpMask) SetTexture(p, "bumpmask", s.bumpMask, images);
    if (s.lightWarp) SetTexture(p, "lightwarptexture", s.lightWarp, images);
    SetParam(p, "ssbump", { s.ssbump ? 1.0f : 0.0f });
    SetParam(p, "normalmapalphaenvmapmask", { s.normalMapAlphaEnvmapMask ? 1.0f : 0.0f });
    SetParam(p, "basetexturenoenvmap", { s.baseNoEnvmap ? 1.0f : 0.0f });
    SetParam(p, "basetexture2noenvmap", { s.base2NoEnvmap ? 1.0f : 0.0f });
    if (!IsIdentity(s.bumpTransform)) SetTransform(p, "bumptransform", s.bumpTransform);
    if (!IsIdentity(s.bump2Transform)) SetTransform(p, "bumptransform2", s.bump2Transform);
    SetParam(p, "color", { s.color[0], s.color[1], s.color[2] });
    SetParam(p, "alpha", { s.alpha });
    SetParam(p, "alpha2", { s.alpha2 });
    SetParam(p, "envmaptint", { s.envmapTint[0], s.envmapTint[1], s.envmapTint[2] });
    SetParam(p, "envmapcontrast", { s.envmapContrast });
    SetParam(p, "envmapsaturation", { s.envmapSaturation });
    SetParam(p, "fresnelreflection", { s.fresnel });
    SetParam(p, "selfillumtint", { s.selfIllumTint[0], s.selfIllumTint[1], s.selfIllumTint[2] });
    SetParam(p, "detailscale", { s.detailScale });
    SetParam(p, "detailblendfactor", { s.detailBlend });
    SetParam(p, "detailblendmode", { float(s.detailMode) });
    SetParam(p, "detailtint", { s.detailTint[0], s.detailTint[1], s.detailTint[2] });
    SetParam(p, "selfillum", { s.selfIllum ? 1.0f : 0.0f });
    SetParam(p, "basealphaenvmapmask", { s.baseAlphaEnvmapMask ? 1.0f : 0.0f });
    SetParam(p, "vertexcolor", { s.vertexColor ? 1.0f : 0.0f });
    SetParam(p, "alphatest", { s.alphaTest ? 1.0f : 0.0f });
    SetParam(p, "additive", { s.additive ? 1.0f : 0.0f });
    if (!IsIdentity(s.transform)) SetTransform(p, "basetexturetransform", s.transform);
    if (!IsIdentity(s.maskTransform)) SetTransform(p, "envmapmasktransform", s.maskTransform);
    return p;
}

// The flashlight registers of the stock pixel shaders and its three textures (noise, cookie, depth).
void SetReferenceFlashlight(ReferencePass& r, const Environment& env, int shadowTweaksRegister, int attenuationRegister, int colorRegister,
                            int screenScaleRegister, int noiseSampler, int cookieSampler, int depthSampler)
{
    SetRegister(r.ps, shadowTweaksRegister, FlashlightShadowTweaks[0], FlashlightShadowTweaks[1], FlashlightShadowTweaks[2], FlashlightShadowTweaks[3]);
    SetRegister(r.ps, attenuationRegister, FlashlightAttenuation[0], FlashlightAttenuation[1], FlashlightAttenuation[2], FlashlightAttenuation[3]);
    SetRegister(r.ps, attenuationRegister + 1, FlashlightPosition[0], FlashlightPosition[1], FlashlightPosition[2], 1.0f);
    for (int k = 0; k < 4; k++)
        SetRegister(r.ps, attenuationRegister + 2 + k, FlashlightMatrixRegisters[k][0], FlashlightMatrixRegisters[k][1], FlashlightMatrixRegisters[k][2], FlashlightMatrixRegisters[k][3]);
    SetRegister(r.ps, colorRegister, FlashlightColor[0], FlashlightColor[1], FlashlightColor[2], env.flashlightNoLambert ? FlashlightNoLambertValue : 0.0f);
    SetRegister(r.ps, screenScaleRegister, FlashlightScreenScale[0], FlashlightScreenScale[1], 0, 0);
    r.textures.push_back({ UINT(noiseSampler), PoolNoise, false, false });
    r.textures.push_back({ UINT(cookieSampler), PoolCookie, true, false });
    r.textures.push_back({ UINT(depthSampler), PoolShadowDepth, false, false });
}

// The pixel shader that the stock flashlight pass of lightmapped materials runs is not in the SDK. This one is
// written from the stock vertex shader's outputs and the stock DoFlashlight of common_flashlight_fxc.h: base
// texture (blended with the second one, combined with the detail), times the flashlight.
std::string WorldFlashlightPixelSource()
{
    return std::string("#include \"common_ps_fxc.h\"\n#include \"common_flashlight_fxc.h\"\n") + R"(
const float4 g_DetailTint_Blend : register(c0);
const float4 g_Modulation : register(c1);
const float4 g_ShadowTweaks : register(c2);
const float4 g_FlashlightAttenuationFactors : register(c13);
const float3 g_FlashlightPos : register(c14);
sampler SpotSampler : register(s0);
sampler BaseSampler : register(s1);
sampler NormalSampler : register(s3);
sampler Base2Sampler : register(s4);
sampler RandRotSampler : register(s5);
sampler DepthSampler : register(s7);
sampler DetailSampler : register(s8);

struct PS_INPUT
{
    float4 spotTexCoord : TEXCOORD0;
    float2 baseTexCoord : TEXCOORD1;
#if NORMALMAP
    float3 tangentPosToLightVector : TEXCOORD2;
    float2 normalMapTexCoord : TEXCOORD3;
#else
    float3 worldPosToLightVector : TEXCOORD2;
    float3 normal : TEXCOORD3;
#endif
    float2 detailCoords : TEXCOORD4;
    float4 worldPos_worldTransition : TEXCOORD5;
    float3 vProjPos : TEXCOORD6;
};

float4 main(PS_INPUT i) : COLOR
{
    float4 baseColor = tex2D(BaseSampler, i.baseTexCoord);
#if WORLDVERTEXTRANSITION
    baseColor = lerp(baseColor, tex2D(Base2Sampler, i.baseTexCoord), i.worldPos_worldTransition.w);
#endif
#if DETAILTEXTURE
    float4 detailColor = tex2D(DetailSampler, i.detailCoords);
    detailColor.rgb *= g_DetailTint_Blend.rgb;
    baseColor = TextureCombine(baseColor, detailColor, DETAIL_BLEND_MODE, g_DetailTint_Blend.w);
#endif
    float2 screenPos = i.vProjPos.xy / i.vProjPos.z;
    float3 worldPos = i.worldPos_worldTransition.xyz;
#if NORMALMAP
    float3 tangentNormal = tex2D(NormalSampler, i.normalMapTexCoord).xyz * 2.0f - 1.0f;
    float3 flashlight = DoFlashlight(g_FlashlightPos, worldPos, i.spotTexCoord, float3(0, 0, 1), g_FlashlightAttenuationFactors.xyz,
        g_FlashlightAttenuationFactors.w, SpotSampler, DepthSampler, RandRotSampler, ATI_NOPCF, FLASHLIGHTSHADOWS, false, screenPos, false, g_ShadowTweaks, false);
    flashlight *= saturate(dot(tangentNormal, normalize(i.tangentPosToLightVector)) + flFlashlightNoLambertValue);
#else
    float3 flashlight = DoFlashlight(g_FlashlightPos, worldPos, i.spotTexCoord, normalize(i.normal), g_FlashlightAttenuationFactors.xyz,
        g_FlashlightAttenuationFactors.w, SpotSampler, DepthSampler, RandRotSampler, ATI_NOPCF, FLASHLIGHTSHADOWS, false, screenPos, false, g_ShadowTweaks, true);
#endif
    float4 result;
    result.rgb = baseColor.rgb * flashlight;
    result.a = baseColor.a * g_Modulation.a;
    return result;
}
)";
}

// The flashlight pass of lightmapped_generic: lightmappedgeneric_flashlight_vs20.fxc with the constants
// CBaseVSShader::SetFlashlightVertexShaderConstants sets.
std::vector<ReferencePass> WorldFlashlightReference(const LightmappedSpec& s, const Environment& env)
{
    ReferencePass r;
    const bool bump = s.bump != 0, base2 = s.base2 != 0, detail = s.detail != 0;
    const int detailMode = detail ? std::min(s.detailMode, 1) : 0;
    r.vsFile = "lightmappedgeneric_flashlight_vs20.fxc";
    r.psSource = WorldFlashlightPixelSource();
    r.vsDefines = { Flag("NORMALMAP", bump), Flag("WORLDVERTEXTRANSITION", base2), "SEAMLESS=0", Flag("DETAIL", detail), "DOWATERFOG=0", "COMPRESSED_VERTS=0" };
    r.psDefines = { Flag("NORMALMAP", bump), Flag("WORLDVERTEXTRANSITION", base2), Flag("DETAILTEXTURE", detail), DefineValue("DETAIL_BLEND_MODE", detailMode),
                    Flag("FLASHLIGHTSHADOWS", env.flashlightShadows) };

    SetCommonVertexConstants(r.vs);
    SetRegister(r.vs, 48, FlashlightPosition[0], FlashlightPosition[1], FlashlightPosition[2], 1.0f / (0.6f * FlashlightAttenuation[3] - FlashlightAttenuation[3]));
    for (int k = 0; k < 4; k++)
        SetRegister(r.vs, 49 + k, FlashlightMatrixRegisters[k][0], FlashlightMatrixRegisters[k][1], FlashlightMatrixRegisters[k][2], FlashlightMatrixRegisters[k][3]);
    SetRegister(r.vs, 53, FlashlightAttenuation[0], FlashlightAttenuation[1], FlashlightAttenuation[2], FlashlightAttenuation[3]);
    SetRegister(r.vs, 54, s.transform[0], s.transform[1], s.transform[2], s.transform[3]);
    SetRegister(r.vs, 55, s.transform[4], s.transform[5], s.transform[6], s.transform[7]);
    const float (&second)[8] = detail ? s.transform : s.bumpTransform;
    const float scale = detail ? s.detailScale : 1.0f;
    SetRegister(r.vs, 56, second[0] * scale, second[1] * scale, second[2], second[3] * scale);
    SetRegister(r.vs, 57, second[4] * scale, second[5] * scale, second[6], second[7] * scale);

    SetRegister(r.ps, 0, s.detailTint[0], s.detailTint[1], s.detailTint[2], s.detailBlend);
    SetRegister(r.ps, 1, 1, 1, 1, s.alpha);
    SetRegister(r.ps, 14, FlashlightPosition[0], FlashlightPosition[1], FlashlightPosition[2], 1.0f);
    SetReferenceFlashlight(r, env, 2, 13, 28, 31, 5, 0, 7);
    SetReferenceFog(r, env, 21, true);

    r.textures.push_back({ 1, s.base, true, false });
    if (base2) r.textures.push_back({ 4, s.base2, true, false });
    if (bump) r.textures.push_back({ 3, s.bump, false, false });
    if (detail) r.textures.push_back({ 8, s.detail, detailMode != 0, false });
    r.blend = s.expectBlend;
    r.alphaWrite = false;
    if (s.alphaTest)
    {
        r.alphaFunc = 7;
        r.alphaRef = 0.7f;
    }
    return { r };
}

// lightmappedgeneric_dx9_helper.cpp, written out for the materials the test uses.
std::vector<ReferencePass> LightmappedReference(const LightmappedSpec& s, const Environment& env)
{
    if (env.flashlight)
        return WorldFlashlightReference(s, env);
    ReferencePass r;
    r.vsFile = "lightmappedgeneric_vs20.fxc";
    r.psFile = "lightmappedgeneric_ps2x.fxc";
    const bool hasEnvmap = s.envmap != 0, hasMask = hasEnvmap && s.envmapMask != 0, hasBase2 = s.base2 != 0, hasDetail = s.detail != 0;
    const bool hasBump = s.bump != 0, hasBump2 = hasBump && s.bump2 != 0, hasWarp = s.lightWarp != 0;
    const bool hasBumpMask = hasBump && hasBump2 && s.bumpMask != 0 && !s.selfIllum && !hasDetail && !hasBase2 && !s.baseNoEnvmap;
    const bool hasNormalAlphaMask = s.normalMapAlphaEnvmapMask;
    const int detailMode = hasDetail ? (s.detailMode == 10 ? (hasBump ? 10 : 11) : s.detailMode) : 0;
    const bool vsFast = IsIdentity(s.transform) && IsIdentity(s.maskTransform) && IsIdentity(s.bumpTransform) && IsIdentity(s.bump2Transform) && !hasDetail;
    const bool usingContrast = hasEnvmap && s.envmapContrast != 0 && s.envmapContrast != 1 && s.envmapSaturation != 1;
    const bool usingFresnel = hasEnvmap && s.fresnel != 1;
    const bool usingSelfIllumTint = s.selfIllum && (s.selfIllumTint[0] != 1 || s.selfIllumTint[1] != 1 || s.selfIllumTint[2] != 1);
    const bool psFast = !(usingContrast || usingFresnel || usingSelfIllumTint);
    r.vsDefines = { Flag("ENVMAP_MASK", hasMask), Flag("TANGENTSPACE", hasEnvmap), Flag("BUMPMAP", hasBump), Flag("DIFFUSEBUMPMAP", hasBump), Flag("VERTEXCOLOR", s.vertexColor),
                    Flag("VERTEXALPHATEXBLENDFACTOR", hasBase2 || hasBump2), "RELIEF_MAPPING=0", "SEAMLESS=0", Flag("BUMPMASK", hasBumpMask), "FLASHLIGHT=0",
                    Flag("FASTPATH", vsFast), "DOWATERFOG=0", "LIGHTING_PREVIEW=0" };
    r.psDefines = { Flag("BASETEXTURE2", hasBase2), Flag("DETAILTEXTURE", hasDetail), DefineValue("BUMPMAP", hasBump ? (s.ssbump ? 2 : 1) : 0), Flag("BUMPMAP2", hasBump2),
                    Flag("BUMPMASK", hasBumpMask), Flag("DIFFUSEBUMPMAP", hasBump),
                    Flag("CUBEMAP", hasEnvmap), Flag("ENVMAPMASK", hasMask), Flag("BASEALPHAENVMAPMASK", s.baseAlphaEnvmapMask),
                    Flag("SELFILLUM", s.selfIllum), Flag("NORMALMAPALPHAENVMAPMASK", hasNormalAlphaMask), Flag("BASETEXTURENOENVMAP", s.baseNoEnvmap),
                    Flag("BASETEXTURE2NOENVMAP", s.base2NoEnvmap),
                    Flag("WARPLIGHTING", hasWarp), "FANCY_BLENDING=0", "MASKEDBLENDING=0", "RELIEF_MAPPING=0", "SEAMLESS=0", "OUTLINE=0", "SOFTEDGES=0",
                    "NORMAL_DECODE_MODE=0", "NORMALMASK_DECODE_MODE=0", "DETAIL_BLEND_MODE=" + std::to_string(detailMode), "FLASHLIGHT=0",
                    Flag("FASTPATH", psFast), Flag("FASTPATHENVMAPCONTRAST", psFast && s.envmapContrast == 1), Flag("WRITEWATERFOGTODESTALPHA", env.waterFogToAlpha),
                    DefineValue("PIXELFOGTYPE", env.fog == Environment::Fog::Height ? 1 : 0), "LIGHTING_PREVIEW=0", Flag("WRITE_DEPTH_TO_DESTALPHA", env.depthToAlpha),
                    "CONVERT_TO_SRGB=0" };

    SetCommonVertexConstants(r.vs);
    SetRegister(r.vs, 47, s.color[0] * LightmapScale, s.color[1] * LightmapScale, s.color[2] * LightmapScale, s.alpha);
    SetRegister(r.vs, 48, s.transform[0], s.transform[1], s.transform[2], s.transform[3]);
    SetRegister(r.vs, 49, s.transform[4], s.transform[5], s.transform[6], s.transform[7]);
    if (hasDetail)
    {
        SetRegister(r.vs, 50, s.transform[0] * s.detailScale, s.transform[1] * s.detailScale, s.transform[2], s.transform[3] * s.detailScale);
        SetRegister(r.vs, 51, s.transform[4] * s.detailScale, s.transform[5] * s.detailScale, s.transform[6], s.transform[7] * s.detailScale);
    }
    else
    {
        SetRegister(r.vs, 50, s.bumpTransform[0], s.bumpTransform[1], s.bumpTransform[2], s.bumpTransform[3]);
        SetRegister(r.vs, 51, s.bumpTransform[4], s.bumpTransform[5], s.bumpTransform[6], s.bumpTransform[7]);
    }
    const float(&maskOrBump2)[8] = (s.envmapMask != 0) ? s.maskTransform : s.bump2Transform;
    SetRegister(r.vs, 52, maskOrBump2[0], maskOrBump2[1], maskOrBump2[2], maskOrBump2[3]);
    SetRegister(r.vs, 53, maskOrBump2[4], maskOrBump2[5], maskOrBump2[6], maskOrBump2[7]);

    SetRegister(r.ps, 0, s.envmapTint[0], s.envmapTint[1], s.envmapTint[2], 1);
    if (!psFast)
    {
        SetRegister(r.ps, 2, s.envmapContrast, s.envmapContrast, s.envmapContrast, 0);
        SetRegister(r.ps, 3, s.envmapSaturation, s.envmapSaturation, s.envmapSaturation, 0);
        SetRegister(r.ps, 4, 0, 0, 1 - s.fresnel, s.fresnel);
        SetRegister(r.ps, 7, s.selfIllumTint[0], s.selfIllumTint[1], s.selfIllumTint[2], 1);
    }
    SetRegister(r.ps, 8, s.detailTint[0], s.detailTint[1], s.detailTint[2], s.detailBlend);
    SetRegister(r.ps, 10, EyePos[0], EyePos[1], EyePos[2], 0);
    SetRegister(r.ps, 12, s.color[0] * LightmapScale, s.color[1] * LightmapScale, s.color[2] * LightmapScale, s.alpha * s.alpha2);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetReferenceFog(r, env, 11, BlendIsAdditive(s.expectBlend));

    r.textures.push_back({ 0, s.base, true, false });
    r.textures.push_back({ 1, PoolLightmap, !env.hdr, false });
    if (hasEnvmap) r.textures.push_back({ 2, s.envmap, !env.hdr, true });
    if (hasBase2) r.textures.push_back({ 7, s.base2, true, false });
    if (hasDetail) r.textures.push_back({ 12, s.detail, s.detailMode == 1, false });
    if (hasMask) r.textures.push_back({ 5, s.envmapMask, false, false });
    if (hasBump) r.textures.push_back({ 4, s.bump, false, false });
    if (hasBump2) r.textures.push_back({ 5, s.bump2, false, false });
    if (hasBumpMask) r.textures.push_back({ 8, s.bumpMask, false, false });
    if (hasWarp) r.textures.push_back({ 6, s.lightWarp, false, false });

    r.blend = s.expectBlend;
    r.alphaWrite = s.expectBlend != g64::BlendMode::Alpha && s.expectBlend != g64::BlendMode::AlphaAdd && !s.alphaTest;
    if (s.alphaTest)
    {
        r.alphaFunc = 7;   // D3DCMP_GREATEREQUAL
        r.alphaRef = 0.7f;
    }
    return { r };
}

struct WorldTwoTextureSpec
{
    std::string name;
    uint64_t base = PoolBaseOpaque, detail = PoolBase, bump = 0;
    bool detailAlphaMask = false, noDiffuseBump = false, selfIllum = false, vertexColor = false, alphaTest = false, additive = false;
    float alpha = 1, detailScale = 4, selfIllumTint[3] = { 1, 1, 1 };
    float transform[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };
    g64::BlendMode expectBlend = g64::BlendMode::None;
    Environment env;
};

g64::MaterialParams WorldTwoTextureParams(const g64::IShader& shader, const WorldTwoTextureSpec& s, const std::vector<Image>& images)
{
    g64::MaterialParams p(shader.Params());
    SetTexture(p, "basetexture", s.base, images);
    SetTexture(p, "detail", s.detail, images);
    if (s.bump) SetTexture(p, "bumpmap", s.bump, images);
    SetParam(p, "detail_alpha_mask_base_texture", { s.detailAlphaMask ? 1.0f : 0.0f });
    SetParam(p, "nodiffusebumplighting", { s.noDiffuseBump ? 1.0f : 0.0f });
    SetParam(p, "selfillum", { s.selfIllum ? 1.0f : 0.0f });
    SetParam(p, "selfillumtint", { s.selfIllumTint[0], s.selfIllumTint[1], s.selfIllumTint[2] });
    SetParam(p, "vertexcolor", { s.vertexColor ? 1.0f : 0.0f });
    SetParam(p, "alphatest", { s.alphaTest ? 1.0f : 0.0f });
    SetParam(p, "additive", { s.additive ? 1.0f : 0.0f });
    SetParam(p, "alpha", { s.alpha });
    SetParam(p, "detailscale", { s.detailScale });
    if (!IsIdentity(s.transform)) SetTransform(p, "basetexturetransform", s.transform);
    return p;
}

// worldtwotextureblend.cpp (DrawPass without the flashlight): lightmappedgeneric_vs20.fxc with worldtwotextureblend_ps2x.fxc.
std::vector<ReferencePass> WorldTwoTextureReference(const WorldTwoTextureSpec& s)
{
    ReferencePass r;
    r.vsFile = "lightmappedgeneric_vs20.fxc";
    r.psFile = "worldtwotextureblend_ps2x.fxc";
    const bool hasBump = s.bump != 0, hasDiffuseBump = hasBump && !s.noDiffuseBump;
    r.vsDefines = { "ENVMAP_MASK=0", "TANGENTSPACE=0", Flag("BUMPMAP", hasBump), Flag("DIFFUSEBUMPMAP", hasDiffuseBump), Flag("VERTEXCOLOR", s.vertexColor),
                    "VERTEXALPHATEXBLENDFACTOR=0", "RELIEF_MAPPING=0", "SEAMLESS=0", "BUMPMASK=0", "FLASHLIGHT=0", "FASTPATH=0", "DOWATERFOG=0", "LIGHTING_PREVIEW=0" };
    r.psDefines = { "DETAILTEXTURE=1", Flag("BUMPMAP", hasBump), Flag("DIFFUSEBUMPMAP", hasDiffuseBump), Flag("VERTEXCOLOR", s.vertexColor), Flag("SELFILLUM", s.selfIllum),
                    Flag("DETAIL_ALPHA_MASK_BASE_TEXTURE", s.detailAlphaMask), "FLASHLIGHT=0", "SEAMLESS=0", "FLASHLIGHTDEPTHFILTERMODE=0", "FLASHLIGHTSHADOWS=0",
                    Flag("WRITEWATERFOGTODESTALPHA", s.env.waterFogToAlpha), DefineValue("PIXELFOGTYPE", s.env.fog == Environment::Fog::Height ? 1 : 0),
                    Flag("WRITE_DEPTH_TO_DESTALPHA", s.env.depthToAlpha), "CONVERT_TO_SRGB=0" };
    SetCommonVertexConstants(r.vs);
    SetRegister(r.vs, 47, 1, 1, 1, s.alpha);
    SetRegister(r.vs, 48, s.transform[0], s.transform[1], s.transform[2], s.transform[3]);
    SetRegister(r.vs, 49, s.transform[4], s.transform[5], s.transform[6], s.transform[7]);
    SetRegister(r.vs, 50, s.transform[0] * s.detailScale, s.transform[1] * s.detailScale, s.transform[2], s.transform[3] * s.detailScale);
    SetRegister(r.vs, 51, s.transform[4] * s.detailScale, s.transform[5] * s.detailScale, s.transform[6], s.transform[7] * s.detailScale);
    SetRegister(r.ps, 7, Linear(s.selfIllumTint[0]), Linear(s.selfIllumTint[1]), Linear(s.selfIllumTint[2]), 1);
    SetRegister(r.ps, 10, EyePos[0], EyePos[1], EyePos[2], 0);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetReferenceFog(r, s.env, 11, BlendIsAdditive(s.expectBlend));
    r.textures.push_back({ 0, s.base, true, false });
    r.textures.push_back({ 1, PoolLightmap, !s.env.hdr, false });
    r.textures.push_back({ 3, s.detail, false, false });
    if (hasBump) r.textures.push_back({ 4, s.bump, false, false });
    r.blend = s.expectBlend;
    r.alphaWrite = s.expectBlend != g64::BlendMode::Alpha && s.expectBlend != g64::BlendMode::AlphaAdd && !s.alphaTest;
    if (s.alphaTest)
    {
        r.alphaFunc = 7;
        r.alphaRef = 0.7f;
    }
    return { r };
}

struct GenericSpec
{
    std::string name;
    bool vertexLit = false;
    uint64_t base = PoolBaseOpaque, detail = 0, envmap = 0, envmapMask = 0;
    bool baseAlphaEnvmapMask = false, selfIllum = false, vertexColor = false, alphaTest = false, additive = false, halfLambert = false, blendTintByBaseAlpha = false;
    uint64_t bump = 0, lightWarp = 0;   // a normal map or a light warp sends the material down the bump path
    bool normalMapAlphaEnvmapMask = false, selfIllumFresnel = false;
    float fresnelMinMaxExp[3] = { 0, 1, 1 };
    // the phong shader: a material that sets phong and has a normal map (or a base alpha phong mask) goes down this path
    bool phong = false, phongTintSet = false, fresnelRangesSet = false, rimLight = false, rimMask = false;
    bool baseAlphaPhongMask = false, invertPhongMask = false, phongAlbedoTint = false;
    uint64_t phongExponentTexture = 0, phongWarp = 0;
    uint64_t wrinkle = 0, stretch = 0, bumpWrinkle = 0, bumpStretch = 0;   // the skin shader's wrinkle maps
    float phongExponent = 0, phongExponentFactor = 0, phongBoost = 1, phongTint[3] = { 0, 0, 0 }, fresnelRanges[3] = { 0, 0.5f, 1 };
    float rimExponent = 4, rimBoost = 1, envmapFresnel = 0;
    int detailMode = 0;
    float color[3] = { 1, 1, 1 };
    float alpha = 1;
    float envmapTint[3] = { 1, 1, 1 };
    float envmapContrast = 0, envmapSaturation = 1, tintReplace = 0;
    float selfIllumTint[3] = { 1, 1, 1 };
    float detailScale = 4, detailBlend = 1, detailTint[3] = { 1, 1, 1 };
    float transform[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };
    float hdrScale = 1;
    g64::BlendMode expectBlend = g64::BlendMode::None;
    Environment env;
};

g64::MaterialParams GenericParams(const g64::IShader& shader, const GenericSpec& s, const std::vector<Image>& images)
{
    g64::MaterialParams p(shader.Params());
    SetTexture(p, "basetexture", s.base, images);
    if (s.detail) SetTexture(p, "detail", s.detail, images);
    if (s.envmap) SetTexture(p, "envmap", s.envmap, images);
    if (s.envmapMask) SetTexture(p, "envmapmask", s.envmapMask, images);
    if (s.bump) SetTexture(p, "bumpmap", s.bump, images);
    if (s.lightWarp) SetTexture(p, "lightwarptexture", s.lightWarp, images);
    if (s.phongExponentTexture) SetTexture(p, "phongexponenttexture", s.phongExponentTexture, images);
    if (s.phongWarp) SetTexture(p, "phongwarptexture", s.phongWarp, images);
    if (s.wrinkle) SetTexture(p, "compress", s.wrinkle, images);
    if (s.stretch) SetTexture(p, "stretch", s.stretch, images);
    if (s.bumpWrinkle) SetTexture(p, "bumpcompress", s.bumpWrinkle, images);
    if (s.bumpStretch) SetTexture(p, "bumpstretch", s.bumpStretch, images);
    if (s.phong)
    {
        SetParam(p, "phong", { 1.0f });
        if (s.phongExponent != 0) SetParam(p, "phongexponent", { s.phongExponent });
        if (s.phongExponentFactor != 0) SetParam(p, "phongexponentfactor", { s.phongExponentFactor });
        if (s.phongTintSet) SetParam(p, "phongtint", { s.phongTint[0], s.phongTint[1], s.phongTint[2] });
        if (s.fresnelRangesSet) SetParam(p, "phongfresnelranges", { s.fresnelRanges[0], s.fresnelRanges[1], s.fresnelRanges[2] });
        SetParam(p, "phongboost", { s.phongBoost });
        SetParam(p, "phongalbedotint", { s.phongAlbedoTint ? 1.0f : 0.0f });
        SetParam(p, "basemapalphaphongmask", { s.baseAlphaPhongMask ? 1.0f : 0.0f });
        SetParam(p, "invertphongmask", { s.invertPhongMask ? 1.0f : 0.0f });
        SetParam(p, "rimlight", { s.rimLight ? 1.0f : 0.0f });
        SetParam(p, "rimmask", { s.rimMask ? 1.0f : 0.0f });
        if (s.rimLight) SetParam(p, "rimlightexponent", { s.rimExponent });
        if (s.rimLight) SetParam(p, "rimlightboost", { s.rimBoost });
        if (s.envmapFresnel != 0) SetParam(p, "envmapfresnel", { s.envmapFresnel });
    }
    SetParam(p, "normalmapalphaenvmapmask", { s.normalMapAlphaEnvmapMask ? 1.0f : 0.0f });
    SetParam(p, "selfillumfresnel", { s.selfIllumFresnel ? 1.0f : 0.0f });
    SetParam(p, "selfillumfresnelminmaxexp", { s.fresnelMinMaxExp[0], s.fresnelMinMaxExp[1], s.fresnelMinMaxExp[2] });
    SetParam(p, "color", { s.color[0], s.color[1], s.color[2] });
    SetParam(p, "alpha", { s.alpha });
    SetParam(p, "envmaptint", { s.envmapTint[0], s.envmapTint[1], s.envmapTint[2] });
    SetParam(p, "envmapcontrast", { s.envmapContrast });
    SetParam(p, "envmapsaturation", { s.envmapSaturation });
    SetParam(p, "tintreplacesbasecolor", { s.tintReplace });
    SetParam(p, "selfillumtint", { s.selfIllumTint[0], s.selfIllumTint[1], s.selfIllumTint[2] });
    SetParam(p, "detailscale", { s.detailScale });
    SetParam(p, "detailblendfactor", { s.detailBlend });
    SetParam(p, "detailblendmode", { float(s.detailMode) });
    SetParam(p, "detailtint", { s.detailTint[0], s.detailTint[1], s.detailTint[2] });
    SetParam(p, "selfillum", { s.selfIllum ? 1.0f : 0.0f });
    SetParam(p, "basealphaenvmapmask", { s.baseAlphaEnvmapMask ? 1.0f : 0.0f });
    SetParam(p, "vertexcolor", { s.vertexColor ? 1.0f : 0.0f });
    SetParam(p, "alphatest", { s.alphaTest ? 1.0f : 0.0f });
    SetParam(p, "halflambert", { s.halfLambert ? 1.0f : 0.0f });
    SetParam(p, "additive", { s.additive ? 1.0f : 0.0f });
    SetParam(p, "blendtintbybasealpha", { s.blendTintByBaseAlpha ? 1.0f : 0.0f });
    SetParam(p, "hdrcolorscale", { s.hdrScale });
    if (!IsIdentity(s.transform)) SetTransform(p, "basetexturetransform", s.transform);
    return p;
}

// vertexlitgeneric_dx9_helper.cpp, written out for the materials the test uses.
std::vector<ReferencePass> GenericReference(const GenericSpec& s, const Environment& env)
{
    ReferencePass r;
    r.vsFile = "vertexlit_and_unlit_generic_vs20.fxc";
    r.psFile = "vertexlit_and_unlit_generic_ps2x.fxc";
    const bool hasEnvmap = s.envmap != 0 && !env.flashlight, hasMask = hasEnvmap && s.envmapMask != 0, hasDetail = s.detail != 0;
    const bool vertexColor = !s.vertexLit && s.vertexColor;
    r.vsDefines = { Flag("VERTEXCOLOR", vertexColor), Flag("CUBEMAP", hasEnvmap), Flag("HALFLAMBERT", s.halfLambert), Flag("FLASHLIGHT", env.flashlight), "SEAMLESS_BASE=0",
                    "SEAMLESS_DETAIL=0", "SEPARATE_DETAIL_UVS=0", "DECAL=0", "USE_STATIC_CONTROL_FLOW=0", "DONT_GAMMA_CONVERT_VERTEX_COLOR=0",
                    "COMPRESSED_VERTS=0", Flag("DYNAMIC_LIGHT", s.vertexLit && !vertexColor && env.dynamicLights > 0), Flag("STATIC_LIGHT_VERTEX", s.vertexLit && !vertexColor && env.staticLight),
                    "STATIC_LIGHT_LIGHTMAP=0", "DOWATERFOG=0", Flag("SKINNING", env.skinned), "LIGHTING_PREVIEW=0", "MORPHING=0",
                    DefineValue("NUM_LIGHTS", s.vertexLit ? env.dynamicLights : 0) };
    r.psDefines = { Flag("DETAILTEXTURE", hasDetail), Flag("CUBEMAP", hasEnvmap), Flag("DIFFUSELIGHTING", s.vertexLit), Flag("ENVMAPMASK", hasMask),
                    Flag("BASEALPHAENVMAPMASK", s.baseAlphaEnvmapMask), Flag("SELFILLUM", s.selfIllum && s.vertexLit && !env.flashlight), Flag("VERTEXCOLOR", vertexColor),
                    Flag("FLASHLIGHT", env.flashlight), "SELFILLUM_ENVMAPMASK_ALPHA=0", "DETAIL_BLEND_MODE=" + std::to_string(hasDetail ? s.detailMode : 0),
                    "SEAMLESS_BASE=0", "SEAMLESS_DETAIL=0", "DISTANCEALPHA=0", "DISTANCEALPHAFROMDETAIL=0", "SOFT_MASK=0", "OUTLINE=0", "OUTER_GLOW=0",
                    DefineValue("FLASHLIGHTDEPTHFILTERMODE", env.flashlight ? 1 : 0), "DEPTHBLEND=0", Flag("BLENDTINTBYBASEALPHA", s.blendTintByBaseAlpha), "SRGB_INPUT_ADAPTER=0",
                    "CUBEMAP_SPHERE_LEGACY=0", "PIXELFOGTYPE=0", "LIGHTING_PREVIEW=0", Flag("FLASHLIGHTSHADOWS", env.flashlight && env.flashlightShadows), "STATIC_LIGHT_LIGHTMAP=0", "DEBUG_LUXELS=0",
                    "WRITEWATERFOGTODESTALPHA=0", "WRITE_DEPTH_TO_DESTALPHA=0", "CONVERT_TO_SRGB=0" };

    SetCommonVertexConstants(r.vs);
    SetRegister(r.vs, 47, 1, 1, 1, s.alpha);
    SetRegister(r.vs, 48, s.transform[0], s.transform[1], s.transform[2], s.transform[3]);
    SetRegister(r.vs, 49, s.transform[4], s.transform[5], s.transform[6], s.transform[7]);
    SetRegister(r.vs, 52, s.transform[0] * s.detailScale, s.transform[1] * s.detailScale, s.transform[2], s.transform[3] * s.detailScale);
    SetRegister(r.vs, 53, s.transform[4] * s.detailScale, s.transform[5] * s.detailScale, s.transform[6], s.transform[7] * s.detailScale);

    SetRegister(r.ps, 0, Linear(s.envmapTint[0]), Linear(s.envmapTint[1]), Linear(s.envmapTint[2]), s.tintReplace);
    const float hdrScale = env.hdr ? s.hdrScale : 1.0f;
    SetRegister(r.ps, 1, Linear(s.color[0]) * hdrScale, Linear(s.color[1]) * hdrScale, Linear(s.color[2]) * hdrScale, s.alpha);
    SetRegister(r.ps, 2, s.envmapContrast, s.envmapContrast, s.envmapContrast, 0);
    SetRegister(r.ps, 3, s.envmapSaturation, s.envmapSaturation, s.envmapSaturation, 0);
    SetRegister(r.ps, 4, s.selfIllumTint[0], s.selfIllumTint[1], s.selfIllumTint[2], s.detailBlend);
    SetRegister(r.ps, 10, Linear(s.detailTint[0]), Linear(s.detailTint[1]), Linear(s.detailTint[2]), 0);
    const bool heightFog = env.fog == Environment::Fog::Height;
    SetRegister(r.ps, 12, heightFog ? 1.0f : 0.0f, env.depthToAlpha ? 1.0f : 0.0f, env.waterFogToAlpha ? 1.0f : 0.0f, 0);
    SetRegister(r.ps, 20, EyePos[0], EyePos[1], EyePos[2], 0);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetReferenceFog(r, env, 21, BlendIsAdditive(s.expectBlend));

    r.textures.push_back({ 0, s.base, true, false });
    if (env.flashlight)
        SetReferenceFlashlight(r, env, 2, 22, 28, 31, 6, 7, 8);
    if (hasEnvmap) r.textures.push_back({ 1, s.envmap, !env.hdr, true });
    if (hasDetail) r.textures.push_back({ 2, s.detail, s.detailMode != 0, false });
    if (hasMask) r.textures.push_back({ 4, s.envmapMask, false, false });

    r.blend = s.expectBlend;
    r.alphaWrite = !env.flashlight && s.expectBlend != g64::BlendMode::Alpha && s.expectBlend != g64::BlendMode::AlphaAdd && !s.alphaTest;
    if (s.alphaTest && !env.flashlight)
    {
        r.alphaFunc = 7;
        r.alphaRef = 0.7f;
    }
    return { r };
}

// The pixel shader's light constants as CommitPixelShaderLighting packs them: colour and position of
// three lights in c13 to c18, the fourth in the w components. A directional light sits far along its direction.
void SetReferencePixelLights(D9Constants& ps, int count)
{
    float packed[6][4] = {};
    for (int l = 0; l < count; l++)
    {
        const auto& in = TestLights[l];
        float position[3] = { in[2][0], in[2][1], in[2][2] };
        if (in[0][3] != 0)
            for (int k = 0; k < 3; k++)
                position[k] = LightingOrigin[k] - in[1][k] * 10000.0f;
        if (l < 3)
        {
            for (int k = 0; k < 3; k++)
            {
                packed[l * 2][k] = in[0][k];
                packed[l * 2 + 1][k] = position[k];
            }
        }
        else
        {
            packed[0][3] = in[0][0]; packed[1][3] = in[0][1]; packed[2][3] = in[0][2];
            packed[3][3] = position[0]; packed[4][3] = position[1]; packed[5][3] = position[2];
        }
    }
    for (int r = 0; r < 6; r++)
        SetRegister(ps, 13 + r, packed[r][0], packed[r][1], packed[r][2], packed[r][3]);
}

// vertexlitgeneric_dx9_helper.cpp, bump branch, written out for the materials the test uses.
std::vector<ReferencePass> BumpReference(const GenericSpec& s, const Environment& env)
{
    ReferencePass r;
    r.vsFile = "vertexlit_and_unlit_generic_bump_vs20.fxc";
    r.psFile = "vertexlit_and_unlit_generic_bump_ps2x.fxc";
    r.tangentUserData = true;
    const bool lit = !env.flashlight;   // the flashlight pass has no environment map, self-illumination or light warp
    const bool hasEnvmap = s.envmap != 0 && lit, hasDetail = s.detail != 0;
    const bool selfIllum = s.selfIllum && lit;
    const bool fresnel = selfIllum && s.selfIllumFresnel && !hasDetail;
    r.vsDefines = { Flag("HALFLAMBERT", s.halfLambert), "USE_WITH_2B=1", "DECAL=0", Flag("FLASHLIGHT", env.flashlight), "USE_STATIC_CONTROL_FLOW=0", "COMPRESSED_VERTS=0",
                    "DOWATERFOG=0", Flag("SKINNING", env.skinned), "MORPHING=0", DefineValue("NUM_LIGHTS", env.dynamicLights) };
    r.psDefines = { Flag("CUBEMAP", hasEnvmap), "DIFFUSELIGHTING=1", Flag("LIGHTWARPTEXTURE", s.lightWarp && !fresnel && lit), Flag("SELFILLUM", selfIllum),
                    Flag("SELFILLUMFRESNEL", fresnel), Flag("NORMALMAPALPHAENVMAPMASK", s.normalMapAlphaEnvmapMask && hasEnvmap && !fresnel),
                    Flag("HALFLAMBERT", s.halfLambert), Flag("FLASHLIGHT", env.flashlight), Flag("DETAILTEXTURE", hasDetail),
                    "DETAIL_BLEND_MODE=" + std::to_string(hasDetail ? s.detailMode : 0), DefineValue("FLASHLIGHTDEPTHFILTERMODE", env.flashlight ? 1 : 0),
                    Flag("BLENDTINTBYBASEALPHA", s.blendTintByBaseAlpha && !selfIllum), DefineValue("NUM_LIGHTS", env.dynamicLights),
                    Flag("AMBIENT_LIGHT", !env.noAmbient), Flag("FLASHLIGHTSHADOWS", env.flashlight && env.flashlightShadows), "PIXELFOGTYPE=0", "WRITEWATERFOGTODESTALPHA=0" };

    SetCommonVertexConstants(r.vs);
    SetRegister(r.vs, 48, s.transform[0], s.transform[1], s.transform[2], s.transform[3]);
    SetRegister(r.vs, 49, s.transform[4], s.transform[5], s.transform[6], s.transform[7]);
    SetRegister(r.vs, 52, s.transform[0] * s.detailScale, s.transform[1] * s.detailScale, s.transform[2], s.transform[3] * s.detailScale);
    SetRegister(r.vs, 53, s.transform[4] * s.detailScale, s.transform[5] * s.detailScale, s.transform[6], s.transform[7] * s.detailScale);

    SetRegister(r.ps, 0, Linear(s.envmapTint[0]), Linear(s.envmapTint[1]), Linear(s.envmapTint[2]), s.tintReplace);
    const float hdrScale = env.hdr ? s.hdrScale : 1.0f;
    SetRegister(r.ps, 1, Linear(s.color[0]) * hdrScale, Linear(s.color[1]) * hdrScale, Linear(s.color[2]) * hdrScale, s.alpha);
    SetRegister(r.ps, 2, s.envmapContrast, s.envmapContrast, s.envmapContrast, s.envmapContrast);
    SetRegister(r.ps, 3, s.envmapSaturation, s.envmapSaturation, s.envmapSaturation, 0);
    SetRegister(r.ps, 4, s.selfIllumTint[0], s.selfIllumTint[1], s.selfIllumTint[2], s.detailBlend);
    for (int i = 0; i < 6; i++)
        SetRegister(r.ps, 5 + i, AmbientCube[i][0], AmbientCube[i][1], AmbientCube[i][2], 0);
    const float bias = s.fresnelMinMaxExp[1] != 0 ? s.fresnelMinMaxExp[0] / s.fresnelMinMaxExp[1] : 0;
    SetRegister(r.ps, 11, 1.0f - bias, bias, s.fresnelMinMaxExp[2], s.fresnelMinMaxExp[1]);
    const bool heightFog = env.fog == Environment::Fog::Height;
    SetRegister(r.ps, 12, heightFog ? 1.0f : 0.0f, env.depthToAlpha ? 1.0f : 0.0f, env.waterFogToAlpha ? 1.0f : 0.0f, 0);
    SetReferencePixelLights(r.ps, env.dynamicLights);
    SetRegister(r.ps, 20, EyePos[0], EyePos[1], EyePos[2], 0);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetReferenceFog(r, env, 21, BlendIsAdditive(s.expectBlend));

    r.textures.push_back({ 0, s.base, true, false });
    if (hasEnvmap) r.textures.push_back({ 1, s.envmap, !env.hdr, true });
    if (hasDetail) r.textures.push_back({ 2, s.detail, s.detailMode != 0, false });
    r.textures.push_back({ 3, s.bump ? s.bump : PoolFlatBump, false, false });
    if (s.lightWarp && !fresnel && lit) r.textures.push_back({ 9, s.lightWarp, false, false });
    if (env.flashlight)
        SetReferenceFlashlight(r, env, 2, 22, 28, 31, 6, 7, 8);

    r.blend = s.expectBlend;
    r.alphaWrite = lit && s.expectBlend != g64::BlendMode::Alpha && s.expectBlend != g64::BlendMode::AlphaAdd && !s.alphaTest;
    if (s.alphaTest && lit)
    {
        r.alphaFunc = 7;
        r.alphaRef = 0.7f;
    }
    return { r };
}
// skin_dx9_helper.cpp, both passes, written out for the materials the test uses.
std::vector<ReferencePass> SkinReference(const GenericSpec& s, const Environment& env)
{
    ReferencePass r;
    r.vsFile = "skin_vs20.fxc";
    r.psFile = "skin_ps20b.fxc";
    r.tangentUserData = true;
    const bool lit = !env.flashlight;   // the flashlight pass has no environment map, self-illumination, light warp or rim light
    const bool hasEnvmap = s.envmap != 0 && lit, hasDetail = s.detail != 0, hasBump = s.bump != 0, hasExponentMap = s.phongExponentTexture != 0;
    const bool baseTranslucent = s.base == PoolBase;
    const bool selfIllum = s.selfIllum && (baseTranslucent || s.selfIllumFresnel) && lit;
    const bool fresnel = selfIllum && s.selfIllumFresnel;
    const bool blendTint = s.blendTintByBaseAlpha && !selfIllum;
    const bool phongTintMap = hasExponentMap && s.phongAlbedoTint;
    const bool fastPath = !hasBump && !hasExponentMap && !phongTintMap && !s.phongWarp && !(s.rimLight && lit) && !hasDetail &&
                          (s.baseAlphaPhongMask || !baseTranslucent) && !selfIllum && !blendTint;
    const bool baseWrinkle = s.wrinkle && s.stretch, bumpWrinkle = hasBump && s.bumpWrinkle && s.bumpStretch;
    const bool wrinkleMap = baseWrinkle || bumpWrinkle;
    const bool heightFog = env.fog == Environment::Fog::Height;
    r.vsDefines = { "DECAL=0", "USE_STATIC_CONTROL_FLOW=0", "COMPRESSED_VERTS=0", "DOWATERFOG=0", Flag("SKINNING", env.skinned), "LIGHTING_PREVIEW=0",
                    "MORPHING=0", DefineValue("NUM_LIGHTS", env.dynamicLights) };
    r.psDefines = { "CONVERT_TO_SRGB=0", Flag("CUBEMAP", hasEnvmap), Flag("SELFILLUM", selfIllum), Flag("SELFILLUMFRESNEL", fresnel), Flag("FLASHLIGHT", env.flashlight),
                    Flag("LIGHTWARPTEXTURE", s.lightWarp && lit), Flag("PHONGWARPTEXTURE", s.phongWarp), Flag("WRINKLEMAP", wrinkleMap),
                    "DETAIL_BLEND_MODE=" + std::to_string(hasDetail ? s.detailMode : 0), Flag("DETAILTEXTURE", hasDetail), Flag("RIMLIGHT", s.rimLight && lit),
                    DefineValue("FLASHLIGHTDEPTHFILTERMODE", env.flashlight ? 1 : 0), Flag("FASTPATH_NOBUMP", fastPath), Flag("BLENDTINTBYBASEALPHA", blendTint),
                    Flag("WRITEWATERFOGTODESTALPHA", heightFog && env.waterFogToAlpha), Flag("PIXELFOGTYPE", heightFog), DefineValue("NUM_LIGHTS", env.dynamicLights),
                    Flag("WRITE_DEPTH_TO_DESTALPHA", env.depthToAlpha), Flag("FLASHLIGHTSHADOWS", env.flashlight && env.flashlightShadows), Flag("PHONG_USE_EXPONENT_FACTOR", s.phongExponentFactor != 0) };

    SetCommonVertexConstants(r.vs);
    SetRegister(r.vs, 3, 0, 1, 0, 0);   // cFlexScale: no position deltas, the wrinkle weight unscaled
    SetRegister(r.vs, 48, s.transform[0], s.transform[1], s.transform[2], s.transform[3]);
    SetRegister(r.vs, 49, s.transform[4], s.transform[5], s.transform[6], s.transform[7]);
    SetRegister(r.vs, 52, s.transform[0] * s.detailScale, s.transform[1] * s.detailScale, s.transform[2], s.transform[3] * s.detailScale);
    SetRegister(r.vs, 53, s.transform[4] * s.detailScale, s.transform[5] * s.detailScale, s.transform[6], s.transform[7] * s.detailScale);

    SetRegister(r.ps, 0, s.selfIllumTint[0], s.selfIllumTint[1], s.selfIllumTint[2], s.detailBlend);
    SetRegister(r.ps, 1, Linear(s.color[0]), Linear(s.color[1]), Linear(s.color[2]), s.alpha);
    SetRegister(r.ps, 2, s.envmapTint[0], s.envmapTint[1], s.envmapTint[2], s.normalMapAlphaEnvmapMask ? 1.0f : 0.0f);
    const float bias = s.fresnelMinMaxExp[1] != 0 ? s.fresnelMinMaxExp[0] / s.fresnelMinMaxExp[1] : 0;
    SetRegister(r.ps, 3, 1.0f - bias, bias, s.fresnelMinMaxExp[2], s.fresnelMinMaxExp[1]);
    for (int i = 0; i < 6; i++)
        SetRegister(r.ps, 4 + i, env.noAmbient ? 0.0f : AmbientCube[i][0], env.noAmbient ? 0.0f : AmbientCube[i][1], env.noAmbient ? 0.0f : AmbientCube[i][2], 0);
    SetRegister(r.ps, 10, s.envmapFresnel, 0, 0, 0);
    float exponent = -1.0f;
    if (s.phongExponentFactor != 0) exponent = s.phongExponentFactor;
    else if (s.phongExponent > 0) exponent = s.phongExponent;
    SetRegister(r.ps, 11, EyePos[0], EyePos[1], EyePos[2], exponent);
    SetReferencePixelLights(r.ps, env.dynamicLights);
    // SetReferencePixelLights writes c13 to c18; the skin shader keeps its lights at c20 to c25.
    for (int k = 0; k < 6; k++)
    {
        std::memcpy(r.ps.c[20 + k], r.ps.c[13 + k], sizeof(r.ps.c[0]));
        std::memset(r.ps.c[13 + k], 0, sizeof(r.ps.c[0]));
    }
    SetRegister(r.ps, 13, s.rimMask ? 1.0f : 0.0f, 0, 0, 0);
    SetRegister(r.ps, 14, 0, 0, 0, s.rimLight ? s.rimBoost : 1.0f);
    float ranges[3] = { 1.0f, 0.5f, 1.0f };
    if (s.fresnelRangesSet)
    {
        ranges[0] = (s.fresnelRanges[1] - s.fresnelRanges[0]) * 2;
        ranges[1] = s.fresnelRanges[1];
        ranges[2] = (s.fresnelRanges[2] - s.fresnelRanges[1]) * 2;
    }
    SetRegister(r.ps, 19, ranges[0], ranges[1], ranges[2], s.phongBoost);
    float tint[3] = { 1, 1, 1 };
    if (s.phongTintSet) std::memcpy(tint, s.phongTint, sizeof(tint));
    if (tint[0] == 0 && tint[1] == 0 && tint[2] == 0)
    {
        tint[0] = phongTintMap ? -1.0f : 1.0f;
        tint[1] = tint[2] = 1.0f;
    }
    SetRegister(r.ps, 26, tint[0], tint[1], tint[2], s.rimLight ? std::max(s.rimExponent, 1.0f) : 4.0f);
    SetRegister(r.ps, 27, s.baseAlphaPhongMask ? 1.0f : 0.0f, 0, s.tintReplace, s.invertPhongMask ? 1.0f : 0.0f);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetReferenceFog(r, env, 12, BlendIsAdditive(s.expectBlend));

    r.textures.push_back({ 0, s.base, true, false });
    if (s.phongWarp) r.textures.push_back({ 1, s.phongWarp, false, false });
    if (s.lightWarp && lit) r.textures.push_back({ 2, s.lightWarp, false, false });
    r.textures.push_back({ 3, hasBump ? s.bump : PoolFlatBump, false, false });
    if (!fastPath) r.textures.push_back({ 7, hasExponentMap ? s.phongExponentTexture : PoolWhite, false, false });
    if (wrinkleMap)
    {
        r.textures.push_back({ 9, baseWrinkle ? s.wrinkle : s.base, true, false });
        r.textures.push_back({ 10, baseWrinkle ? s.stretch : s.base, true, false });
        r.textures.push_back({ 11, bumpWrinkle ? s.bumpWrinkle : (hasBump ? s.bump : PoolFlatBump), false, false });
        r.textures.push_back({ 12, bumpWrinkle ? s.bumpStretch : (hasBump ? s.bump : PoolFlatBump), false, false });
    }
    if (hasEnvmap) r.textures.push_back({ 8, s.envmap, !env.hdr, true });
    if (hasDetail) r.textures.push_back({ 13, s.detail, s.detailMode != 0, false });
    if (selfIllum && !fresnel) r.textures.push_back({ 14, PoolBlack, false, false });

    r.blend = s.expectBlend;
    if (env.flashlight)
        SetReferenceFlashlight(r, env, 2, 13, 28, 31, 5, 6, 4);
    r.alphaWrite = lit && s.expectBlend != g64::BlendMode::Alpha && s.expectBlend != g64::BlendMode::AlphaAdd && !s.alphaTest;
    if (s.alphaTest && lit)
    {
        r.alphaFunc = 7;
        r.alphaRef = 0.7f;
    }
    return { r };
}
struct SpriteSpec
{
    std::string name;
    int renderMode = 2;   // 0 normal, 2 trans texture, 3 glow, 5 trans add, 7 trans add frame blend, 8 trans alpha add
    float frame = 0;
    bool noSrgb = true;
    float color[3] = { 1, 1, 1 };
    float alpha = 1;
    float hdrScale = 1;
    Environment env;
};

g64::MaterialParams SpriteParams(const g64::IShader& shader, const SpriteSpec& s, const std::vector<Image>& images)
{
    g64::MaterialParams p(shader.Params());
    SetTexture(p, "basetexture", PoolBase, images);
    SetParam(p, "spriterendermode", { float(s.renderMode) });
    SetParam(p, "nosrgb", { s.noSrgb ? 1.0f : 0.0f });
    SetParam(p, "color", { s.color[0], s.color[1], s.color[2] });
    SetParam(p, "alpha", { s.alpha });
    SetParam(p, "hdrcolorscale", { s.hdrScale });
    SetParam(p, "frame", { s.frame });
    p[p.Find("basetexture")].textureFrames = 2;
    return p;
}

// One pass of sprite_dx9.cpp: the shader combos, the constant colour and the state of a render mode.
ReferencePass SpritePass(const SpriteSpec& s, bool vertexColor, bool constantColor, const float (&constant)[4], g64::BlendMode blend, uint64_t texture)
{
    ReferencePass r;
    r.vsFile = "sprite_vs20.fxc";
    r.psFile = "sprite_ps2x.fxc";
    const bool srgb = !s.noSrgb;
    r.vsDefines = { Flag("VERTEXCOLOR", vertexColor), Flag("SRGB", srgb), "DOWATERFOG=0" };
    r.psDefines = { "CONVERT_TO_SRGB=0", Flag("VERTEXCOLOR", vertexColor), Flag("CONSTANTCOLOR", constantColor), DefineValue("HDRTYPE", s.env.hdr ? 2 : 0),
                    Flag("SRGB", srgb), "SRGB_OUTPUT_ADAPTER=0", Flag("HDRENABLED", s.env.hdr),
                    DefineValue("PIXELFOGTYPE", s.env.fog == Environment::Fog::Height ? 1 : 0) };
    SetCommonVertexConstants(r.vs);
    SetRegister(r.ps, 0, constant[0], constant[1], constant[2], constant[3]);
    const float hdrScale = s.env.hdr ? (srgb ? Linear(s.hdrScale) : s.hdrScale) : 1.0f;
    SetRegister(r.ps, 1, hdrScale, 0, 0, 0);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetRegister(r.ps, 11, EyePos[0], EyePos[1], EyePos[2], 0);
    SetReferenceFog(r, s.env, 12, BlendIsAdditive(blend) || blend == g64::BlendMode::InvAlphaAdd);
    r.textures.push_back({ 0, texture, srgb, false });
    r.srgbTarget = srgb;
    r.blend = blend;
    r.alphaWrite = false;
    return r;
}

// sprite_dx9.cpp for the render modes the test uses.
std::vector<ReferencePass> SpriteReference(const SpriteSpec& s)
{
    using g64::BlendMode;
    const bool srgb = !s.noSrgb;
    auto channel = [&](float v) { return srgb ? Linear(v) : v; };
    const float color[4] = { channel(s.color[0]), channel(s.color[1]), channel(s.color[2]), s.alpha };
    const float none[4] = {};
    switch (s.renderMode)
    {
    case 0:
        return { SpritePass(s, false, false, none, BlendMode::None, PoolBase) };
    case 2:
        return { SpritePass(s, true, false, none, BlendMode::Alpha, PoolBase) };
    case 3:
        return { SpritePass(s, true, false, none, BlendMode::AlphaAdd, PoolBase) };
    case 5:
        return { SpritePass(s, false, true, color, BlendMode::AlphaAdd, PoolBase) };
    case 8:
        return { SpritePass(s, true, false, none, BlendMode::Alpha, PoolBase), SpritePass(s, true, false, none, BlendMode::InvAlphaAdd, PoolBase) };
    default:   // 7, the frame blend: the frame and the next one, weighted by the fraction of $frame
    {
        const float fraction = s.frame - std::floor(s.frame);
        const float first = s.alpha * (1.0f - fraction), second = s.alpha * fraction;
        const float firstColor[4] = { channel(first), channel(first), channel(first), 1.0f };
        const float secondColor[4] = { channel(second), channel(second), channel(second), 1.0f };
        return { SpritePass(s, false, true, firstColor, BlendMode::AlphaAdd, PoolBase), SpritePass(s, false, true, secondColor, BlendMode::AlphaAdd, PoolBase + 1) };
    }
    }
}

// DecalModulate has no source in the SDK. Our reading: the sprite shaders with the vertex colour and the constant colour,
// without the light scale (the test's is 1), blended as destination times source twice, with fog fading toward grey.
struct DecalSpec
{
    std::string name;
    bool vertexColor = false;
    float color[3] = { 1, 1, 1 };
    float alpha = 1;
    float frame = 0;
    Environment env;
};

g64::MaterialParams DecalParams(const g64::IShader& shader, const DecalSpec& s, const std::vector<Image>& images)
{
    g64::MaterialParams p(shader.Params());
    SetTexture(p, "basetexture", PoolBase, images);
    SetParam(p, "vertexcolor", { s.vertexColor ? 1.0f : 0.0f });
    SetParam(p, "color", { s.color[0], s.color[1], s.color[2] });
    SetParam(p, "alpha", { s.alpha });
    SetParam(p, "frame", { s.frame });
    p[p.Find("basetexture")].textureFrames = 2;
    return p;
}

std::vector<ReferencePass> DecalReference(const DecalSpec& s)
{
    ReferencePass r;
    r.vsFile = "sprite_vs20.fxc";
    r.psFile = "sprite_ps2x.fxc";
    r.vsDefines = { Flag("VERTEXCOLOR", s.vertexColor), "SRGB=1", "DOWATERFOG=0" };
    r.psDefines = { "CONVERT_TO_SRGB=0", Flag("VERTEXCOLOR", s.vertexColor), "CONSTANTCOLOR=1", "HDRTYPE=0", "SRGB=1", "SRGB_OUTPUT_ADAPTER=0", "HDRENABLED=0",
                    DefineValue("PIXELFOGTYPE", s.env.fog == Environment::Fog::Height ? 1 : 0) };
    SetCommonVertexConstants(r.vs);
    SetRegister(r.ps, 0, Linear(s.color[0]), Linear(s.color[1]), Linear(s.color[2]), s.alpha);
    SetRegister(r.ps, 1, 1.0f, 0, 0, 0);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetRegister(r.ps, 11, EyePos[0], EyePos[1], EyePos[2], 0);
    SetReferenceFog(r, s.env, 12, false);
    SetRegister(r.ps, 29, 0.5f, 0.5f, 0.5f, DestAlphaDepthScale);
    r.textures.push_back({ 0, PoolBase + (unsigned(s.frame) % 2), true, false });
    r.srgbTarget = true;
    r.blend = g64::BlendMode::Modulate2x;
    r.alphaWrite = false;
    return { r };
}

struct SpriteCardSpec
{
    std::string name;
    int orientation = 0;
    bool dual = false, extractGreenAlpha = false, colorRamp = false, depthBlend = false, blendFrames = true, additive = false, addOverBlend = false;
    bool maxLuminance = false;
    int blendMode = 0;
    float zoom = 0, addBase2 = 0, addSelf = 0, overbright = 1, depthScale = 50;
    float minSize = 0, maxSize = 20, startFade = 10, endFade = 20, maxDistance = 100000, farFadeInterval = 400;
    g64::BlendMode expectBlend = g64::BlendMode::Alpha;
    Environment env;
};

g64::MaterialParams SpriteCardParams(const g64::IShader& shader, const SpriteCardSpec& s, const std::vector<Image>& images)
{
    g64::MaterialParams p(shader.Params());
    SetTexture(p, "basetexture", PoolBase, images);
    if (s.colorRamp)
        SetTexture(p, "ramptexture", PoolDetail, images);
    SetParam(p, "orientation", { float(s.orientation) });
    SetParam(p, "dualsequence", { s.dual ? 1.0f : 0.0f });
    SetParam(p, "sequence_blend_mode", { float(s.blendMode) });
    SetParam(p, "extractgreenalpha", { s.extractGreenAlpha ? 1.0f : 0.0f });
    SetParam(p, "depthblend", { s.depthBlend ? 1.0f : 0.0f });
    SetParam(p, "depthblendscale", { s.depthScale });
    SetParam(p, "blendframes", { s.blendFrames ? 1.0f : 0.0f });
    SetParam(p, "additive", { s.additive ? 1.0f : 0.0f });
    SetParam(p, "addoverblend", { s.addOverBlend ? 1.0f : 0.0f });
    SetParam(p, "maxlumframeblend1", { s.maxLuminance ? 1.0f : 0.0f });
    SetParam(p, "zoomanimateseq2", { s.zoom });
    SetParam(p, "addbasetexture2", { s.addBase2 });
    SetParam(p, "addself", { s.addSelf });
    SetParam(p, "overbrightfactor", { s.overbright });
    SetParam(p, "minsize", { s.minSize });
    SetParam(p, "maxsize", { s.maxSize });
    SetParam(p, "startfadesize", { s.startFade });
    SetParam(p, "endfadesize", { s.endFade });
    SetParam(p, "maxdistance", { s.maxDistance });
    SetParam(p, "farfadeinterval", { s.farFadeInterval });
    return p;
}

// spritecard.cpp: spritecard_vsxx.fxc and spritecard_ps2x.fxc with the stock combos and the registers of its DYNAMIC_STATE.
std::vector<ReferencePass> SpriteCardReference(const SpriteCardSpec& s)
{
    ReferencePass r;
    r.vsFile = "spritecard_vsxx.fxc";
    r.psFile = "spritecard_ps2x.fxc";
    r.particleCard = true;
    const bool addSelf = s.addSelf != 0, addBase2 = s.addBase2 != 0;
    r.vsDefines = { Flag("ZOOM_ANIMATE_SEQ2", s.zoom > 1.0f), Flag("DUALSEQUENCE", s.dual), Flag("EXTRACTGREENALPHA", s.extractGreenAlpha), "USE_INSTANCING=0",
                    DefineValue("ORIENTATION", s.orientation), "DOWATERFOG=0" };
    r.psDefines = { "CONVERT_TO_SRGB=0", Flag("DUALSEQUENCE", s.dual), DefineValue("SEQUENCE_BLEND_MODE", s.dual ? s.blendMode : 0), Flag("ADDBASETEXTURE2", addBase2),
                    Flag("MAXLUMFRAMEBLEND1", s.maxLuminance), Flag("MAXLUMFRAMEBLEND2", s.dual && s.maxLuminance), Flag("EXTRACTGREENALPHA", s.extractGreenAlpha),
                    Flag("COLORRAMP", s.colorRamp), Flag("ANIMBLEND", s.blendFrames), Flag("ADDSELF", addSelf), Flag("DEPTHBLEND", s.depthBlend), "SRGB_OUTPUT_ADAPTER=0" };
    SetCommonVertexConstants(r.vs);
    for (int column = 0; column < 3; column++)
        SetRegister(r.vs, 48 + column, column == 0, column == 1, column == 2, 0);   // cModelView, identity
    for (int column = 0; column < 4; column++)
        SetRegister(r.vs, 51 + column, column == 0, column == 1, column == 2, column == 3);   // cProj, identity
    const float zoomScale = s.zoom > 1.0f ? 1.0f / s.zoom : 0.0f;
    SetRegister(r.vs, 55, 0.5f * (1.0f + zoomScale), zoomScale, 0, 0);
    SetRegister(r.vs, 56, s.minSize, s.maxSize, s.startFade, s.endFade);
    const float farFadeStart = std::max(1.0f, s.maxDistance - s.farFadeInterval);
    SetRegister(r.vs, 57, farFadeStart, 1.0f / (s.maxDistance - farFadeStart), 0, 0);
    SetRegister(r.vs, 14, 1, 1, 0, 0);
    SetRegister(r.ps, 0, s.addBase2, s.overbright, s.addSelf, 0);
    SetRegister(r.ps, 2, s.depthScale, 0, 0, 0);
    SetRegister(r.ps, 29, 0, 0, 0, DestAlphaDepthScale);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    r.textures.push_back({ 0, PoolBase, !s.extractGreenAlpha, false });
    if (s.colorRamp)
        r.textures.push_back({ 1, PoolDetail, true, false });
    if (s.depthBlend)
        r.textures.push_back({ 2, PoolBase, false, false });
    r.blend = s.expectBlend;
    if (!addBase2 && !addSelf)
    {
        r.alphaFunc = 5;
        r.alphaRef = 0.01f;
    }
    return { r };
}

struct SkySpec
{
    std::string name;
    float color[3] = { 1, 1, 1 };
    float transform[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };
    Environment env;
};

g64::MaterialParams SkyParams(const g64::IShader& shader, const SkySpec& s, const std::vector<Image>& images)
{
    g64::MaterialParams p(shader.Params());
    SetTexture(p, "basetexture", PoolBase, images);
    SetParam(p, "color", { s.color[0], s.color[1], s.color[2] });
    if (!IsIdentity(s.transform)) SetTransform(p, "basetexturetransform", s.transform);
    return p;
}

// sky_dx9.cpp: sky_vs20.fxc and sky_ps2x.fxc with the texel offsets zero.
std::vector<ReferencePass> SkyReference(const SkySpec& s)
{
    ReferencePass r;
    r.vsFile = "sky_vs20.fxc";
    r.psFile = "sky_ps2x.fxc";
    r.vsDefines = { "DOWATERFOG=0", "COMPRESSED_VERTS=0" };
    r.psDefines = { "CONVERT_TO_SRGB=0", Flag("WRITE_DEPTH_TO_DESTALPHA", s.env.depthToAlpha) };
    SetCommonVertexConstants(r.vs);
    SetRegister(r.vs, 48, 0, 0, 0, 0);
    SetRegister(r.vs, 49, s.transform[0], s.transform[1], s.transform[2], s.transform[3]);
    SetRegister(r.vs, 50, s.transform[4], s.transform[5], s.transform[6], s.transform[7]);
    SetRegister(r.ps, 0, s.color[0], s.color[1], s.color[2], 1);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetRegister(r.ps, 29, 0, 0, 0, DestAlphaDepthScale);
    r.textures.push_back({ 0, PoolBase, true, false });
    r.alphaWrite = true;
    return { r };
}

// Sky_HDR_DX9: sky_hdr_dx9.cpp. A compressed texture (method A) takes sky_vs20.fxc with its texel offsets and
// sky_hdr_compressed_rgbs_ps2x.fxc; a plain HDR texture is the sky of sky_dx9.cpp.
struct SkyHdrSpec
{
    std::string name;
    bool compressed = false;
    uint64_t texture = PoolBase;
    float color[3] = { 1, 1, 1 };
    float transform[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };
    Environment env;
};

g64::MaterialParams SkyHdrParams(const g64::IShader& shader, const SkyHdrSpec& s, const std::vector<Image>& images)
{
    g64::MaterialParams p(shader.Params());
    SetTexture(p, s.compressed ? "hdrcompressedtexture" : "hdrbasetexture", s.texture, images);
    SetParam(p, "color", { s.color[0], s.color[1], s.color[2] });
    if (!IsIdentity(s.transform)) SetTransform(p, "basetexturetransform", s.transform);
    return p;
}

std::vector<ReferencePass> SkyHdrReference(const SkyHdrSpec& s, const std::vector<Image>& images)
{
    if (!s.compressed)
    {
        SkySpec plain;
        plain.color[0] = s.color[0]; plain.color[1] = s.color[1]; plain.color[2] = s.color[2];
        std::memcpy(plain.transform, s.transform, sizeof(plain.transform));
        plain.env = s.env;
        return SkyReference(plain);
    }
    ReferencePass r;
    r.vsFile = "sky_vs20.fxc";
    r.psFile = "sky_hdr_compressed_rgbs_ps2x.fxc";
    r.vsDefines = { "DOWATERFOG=0", "COMPRESSED_VERTS=0" };
    r.psDefines = { "CONVERT_TO_SRGB=0", Flag("WRITE_DEPTH_TO_DESTALPHA", s.env.depthToAlpha) };
    SetCommonVertexConstants(r.vs);
    const float width = float(images[s.texture].width), height = float(images[s.texture].height);
    const float fudge = 0.01f / std::max(width, height);
    SetRegister(r.vs, 48, 0.5f / width - fudge, 0.5f / height - fudge, width, height);
    SetRegister(r.vs, 49, s.transform[0], s.transform[1], s.transform[2], s.transform[3]);
    SetRegister(r.vs, 50, s.transform[4], s.transform[5], s.transform[6], s.transform[7]);
    SetRegister(r.ps, 0, s.color[0] * 8.0f, s.color[1] * 8.0f, s.color[2] * 8.0f, 1);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetRegister(r.ps, 29, 0, 0, 0, DestAlphaDepthScale);
    r.textures.push_back({ 0, s.texture, false, false });
    r.alphaWrite = true;
    return { r };
}


// Water: water.cpp. The expensive pass is Water_vs20.fxc with water_ps2x.fxc, the cheap one WaterCheap_vs20.fxc with WaterCheap_ps2x.fxc.
struct WaterSpec
{
    std::string name;
    bool reflect = false, refract = false, base = false, aboveWater = true, blurry = false;
    bool forceCheap = false, envmap = false, noFresnel = false;
    float scroll1[3] = { 0, 0, 0 }, scroll2[3] = { 0, 0, 0 };
    float reflectAmount = 0.8f, refractAmount = 0.06f, reflectBlend = 0.9f;
    float refractTint[3] = { 0.9f, 0.8f, 1.0f }, reflectTint[3] = { 0.7f, 0.9f, 0.8f }, fogColor[3] = { 0.1f, 0.4f, 0.5f };
    float fogStart = 0.25f, fogEnd = 0.7f, cheapStart = 2.0f, cheapEnd = 3.2f;
    float bumpTransform[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };
    float tolerance = 8;           // the largest difference allowed (the cube map normalisation of the unblended cheap pass needs more)
    Environment env;
    // The passes the stock draw code makes: the expensive one, the cheap one over it
    bool ExpensivePass() const { return !forceCheap && (reflect || refract); }
    bool CheapPass() const { return !reflect && envmap; }
};

g64::MaterialParams WaterParams(const g64::IShader& shader, const WaterSpec& s, const std::vector<Image>& images)
{
    g64::MaterialParams p(shader.Params());
    if (s.refract) SetTexture(p, "refracttexture", PoolBase, images);
    if (s.reflect) SetTexture(p, "reflecttexture", PoolBaseOpaque, images);
    if (s.base) SetTexture(p, "basetexture", PoolBase2, images);
    if (s.envmap) SetTexture(p, "envmap", PoolEnvmap, images);
    SetTexture(p, "normalmap", PoolBump, images);
    SetParam(p, "forcecheap", { s.forceCheap ? 1.0f : 0.0f });
    SetParam(p, "abovewater", { s.aboveWater ? 1.0f : 0.0f });
    SetParam(p, "blurrefract", { s.blurry ? 1.0f : 0.0f });
    SetParam(p, "nofresnel", { s.noFresnel ? 1.0f : 0.0f });
    SetParam(p, "reflectamount", { s.reflectAmount });
    SetParam(p, "refractamount", { s.refractAmount });
    SetParam(p, "reflectblendfactor", { s.reflectBlend });
    SetParam(p, "refracttint", { s.refractTint[0], s.refractTint[1], s.refractTint[2] });
    SetParam(p, "reflecttint", { s.reflectTint[0], s.reflectTint[1], s.reflectTint[2] });
    SetParam(p, "fogcolor", { s.fogColor[0], s.fogColor[1], s.fogColor[2] });
    SetParam(p, "fogstart", { s.fogStart });
    SetParam(p, "fogend", { s.fogEnd });
    SetParam(p, "cheapwaterstartdistance", { s.cheapStart });
    SetParam(p, "cheapwaterenddistance", { s.cheapEnd });
    SetParam(p, "scroll1", { s.scroll1[0], s.scroll1[1], s.scroll1[2] });
    SetParam(p, "scroll2", { s.scroll2[0], s.scroll2[1], s.scroll2[2] });
    if (!IsIdentity(s.bumpTransform)) SetTransform(p, "bumptransform", s.bumpTransform);
    return p;
}

// The vertex shader constants both water vertex shaders read: the bump transform (c49, c50) and the scroll offsets (c51).
void SetWaterVertexConstants(ReferencePass& r, const WaterSpec& s)
{
    SetCommonVertexConstants(r.vs);
    SetRegister(r.vs, 49, s.bumpTransform[0], s.bumpTransform[1], s.bumpTransform[2], s.bumpTransform[3]);
    SetRegister(r.vs, 50, s.bumpTransform[4], s.bumpTransform[5], s.bumpTransform[6], s.bumpTransform[7]);
    SetRegister(r.vs, 51, WaterTime * s.scroll1[0], WaterTime * s.scroll1[1], WaterTime * s.scroll2[0], WaterTime * s.scroll2[1]);
}

ReferencePass WaterExpensiveReference(const WaterSpec& s)
{
    ReferencePass r;
    r.vsFile = "Water_vs20.fxc";
    r.psFile = "water_ps2x.fxc";
    const bool multi = std::fabs(s.scroll1[0]) > 0.0f && !s.base;
    r.vsDefines = { Flag("BASETEXTURE", s.base), Flag("MULTITEXTURE", multi), "COMPRESSED_VERTS=0", "DOWATERFOG=0" };
    r.psDefines = { Flag("BASETEXTURE", s.base), Flag("MULTITEXTURE", multi), Flag("REFLECT", s.reflect), Flag("REFRACT", s.refract),
                    Flag("ABOVEWATER", s.aboveWater), Flag("BLURRY_REFRACT", s.blurry && s.refract), "NORMAL_DECODE_MODE=0", "CONVERT_TO_SRGB=0",
                    DefineValue("PIXELFOGTYPE", s.env.fog == Environment::Fog::Height ? 1 : 0), Flag("WRITE_DEPTH_TO_DESTALPHA", s.env.depthToAlpha) };
    SetWaterVertexConstants(r, s);
    SetRegister(r.ps, 1, Linear(s.refractTint[0]), Linear(s.refractTint[1]), Linear(s.refractTint[2]), 1);
    SetRegister(r.ps, 4, Linear(s.reflectTint[0]), Linear(s.reflectTint[1]), Linear(s.reflectTint[2]), 1);
    SetRegister(r.ps, 5, s.reflectAmount, s.reflectAmount, s.refractAmount, s.refractAmount);
    SetRegister(r.ps, 6, Linear(s.fogColor[0]), Linear(s.fogColor[1]), Linear(s.fogColor[2]), 1);
    SetRegister(r.ps, 7, s.fogStart, s.fogEnd - s.fogStart, 1, 0);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetReferenceFog(r, s.env, 8, false);
    if (s.refract) r.textures.push_back({ 0, PoolBase, true, false });
    if (s.base)
    {
        r.textures.push_back({ 1, PoolBase2, true, false });
        r.textures.push_back({ 3, PoolLightmap, !s.env.hdr, false });
    }
    if (s.reflect) r.textures.push_back({ 2, PoolBaseOpaque, true, false });
    r.textures.push_back({ 4, PoolBump, false, false });
    r.alphaWrite = true;
    return r;
}

ReferencePass WaterCheapReference(const WaterSpec& s)
{
    ReferencePass r;
    r.vsFile = "WaterCheap_vs20.fxc";
    r.psFile = "WaterCheap_ps2x.fxc";
    const bool blend = !s.forceCheap, refractAlpha = blend && s.refract;
    const bool multi = std::fabs(s.scroll1[0]) > 0.0f;
    r.vsDefines = { Flag("BLEND", refractAlpha), "COMPRESSED_VERTS=0", "DOWATERFOG=0" };
    r.psDefines = { Flag("MULTITEXTURE", multi), Flag("FRESNEL", !s.noFresnel), Flag("BLEND", blend), Flag("REFRACTALPHA", s.refract),
                    DefineValue("HDRTYPE", s.env.hdr ? 2 : 0), "NORMAL_DECODE_MODE=0", "CONVERT_TO_SRGB=0", Flag("HDRENABLED", s.env.hdr),
                    DefineValue("PIXELFOGTYPE", s.env.fog == Environment::Fog::Height ? 1 : 0) };
    SetWaterVertexConstants(r, s);
    SetRegister(r.ps, 0, s.fogColor[0], s.fogColor[1], s.fogColor[2], 0);
    const float delta = s.cheapEnd - s.cheapStart;
    SetRegister(r.ps, 1, s.cheapStart, s.cheapEnd, 1.0f / delta, s.cheapStart / delta);
    const float tint = s.env.noSpecular ? 0.0f : 1.0f;
    SetRegister(r.ps, 2, s.reflectTint[0] * tint, s.reflectTint[1] * tint, s.reflectTint[2] * tint, s.reflectBlend);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetReferenceFog(r, s.env, 3, false);
    r.textures.push_back({ 0, PoolEnvmap, false, true });
    r.textures.push_back({ 1, PoolBump, false, false });
    if (blend && s.refract) r.textures.push_back({ 2, PoolBase, false, false });
    r.textures.push_back({ 6, PoolNormalizeCube, false, true, true });
    r.blend = blend ? g64::BlendMode::Alpha : g64::BlendMode::None;
    r.srgbTarget = s.env.hdr;
    return r;
}

std::vector<ReferencePass> WaterReference(const WaterSpec& s)
{
    std::vector<ReferencePass> passes;
    if (s.ExpensivePass())
        passes.push_back(WaterExpensiveReference(s));
    if (s.CheapPass())
        passes.push_back(WaterCheapReference(s));
    return passes;
}

// Refract: refract.cpp and refract_dx9_helper.cpp. Without a $basetexture the stock shader refracts the frame buffer copy.
struct RefractSpec
{
    std::string name;
    uint64_t normalMap = PoolBumpSolid, base = 0;
    bool model = false, normal2 = false, blur = false, fade = false, envmap = false, tintTexture = false, masked = false;
    bool colorModulate = false, additive = false;
    float amount = 0.08f, tint[3] = { 0.8f, 0.9f, 1.0f }, envmapTint[3] = { 0.9f, 0.7f, 1.0f }, contrast = 0, saturation = 1, alpha = 1;
    float bumpTransform[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };
    float bumpTransform2[8] = { 1, 0, 0, 0, 0, 1, 0, 0 };
    g64::BlendMode expectBlend = g64::BlendMode::None;
    Environment env;
};

g64::MaterialParams RefractParams(const g64::IShader& shader, const RefractSpec& s, const std::vector<Image>& images)
{
    g64::MaterialParams p(shader.Params());
    SetTexture(p, "normalmap", s.normalMap, images);
    if (s.normal2) SetTexture(p, "normalmap2", PoolBump2, images);
    if (s.base) SetTexture(p, "basetexture", s.base, images);
    if (s.envmap) SetTexture(p, "envmap", PoolEnvmap, images);
    if (s.tintTexture) SetTexture(p, "refracttinttexture", PoolDetail, images);
    SetParam(p, "model", { s.model ? 1.0f : 0.0f });
    SetParam(p, "bluramount", { s.blur ? 1.0f : 0.0f });
    SetParam(p, "fadeoutonsilhouette", { s.fade ? 1.0f : 0.0f });
    SetParam(p, "masked", { s.masked ? 1.0f : 0.0f });
    SetParam(p, "vertexcolormodulate", { s.colorModulate ? 1.0f : 0.0f });
    SetParam(p, "additive", { s.additive ? 1.0f : 0.0f });
    SetParam(p, "refractamount", { s.amount });
    SetParam(p, "refracttint", { s.tint[0], s.tint[1], s.tint[2] });
    SetParam(p, "envmaptint", { s.envmapTint[0], s.envmapTint[1], s.envmapTint[2] });
    SetParam(p, "envmapcontrast", { s.contrast });
    SetParam(p, "envmapsaturation", { s.saturation });
    SetParam(p, "alpha", { s.alpha });
    if (!IsIdentity(s.bumpTransform)) SetTransform(p, "bumptransform", s.bumpTransform);
    if (!IsIdentity(s.bumpTransform2)) SetTransform(p, "bumptransform2", s.bumpTransform2);
    return p;
}

std::vector<ReferencePass> RefractReference(const RefractSpec& s)
{
    ReferencePass r;
    r.vsFile = "Refract_vs20.fxc";
    r.psFile = "refract_ps2x.fxc";
    r.tangentUserData = s.model;
    r.vsDefines = { Flag("MODEL", s.model), Flag("COLORMODULATE", s.colorModulate), Flag("SKINNING", s.model && s.env.skinned), "COMPRESSED_VERTS=0", "DOWATERFOG=0" };
    r.psDefines = { Flag("BLUR", s.blur), Flag("FADEOUTONSILHOUETTE", s.fade), Flag("CUBEMAP", s.envmap), Flag("REFRACTTINTTEXTURE", s.tintTexture),
                    Flag("MASKED", s.masked), Flag("COLORMODULATE", s.colorModulate), Flag("SECONDARY_NORMAL", s.normal2), "NORMAL_DECODE_MODE=0",
                    "SHADER_SRGB_READ=0", "CONVERT_TO_SRGB=0", DefineValue("PIXELFOGTYPE", s.env.fog == Environment::Fog::Height ? 1 : 0),
                    Flag("WRITE_DEPTH_TO_DESTALPHA", s.env.depthToAlpha) };
    SetCommonVertexConstants(r.vs);
    for (int k = 0; k < 2; k++)
    {
        SetRegister(r.vs, 49 + k, s.bumpTransform[4 * k], s.bumpTransform[4 * k + 1], s.bumpTransform[4 * k + 2], s.bumpTransform[4 * k + 3]);
        SetRegister(r.vs, 51 + k, s.bumpTransform2[4 * k], s.bumpTransform2[4 * k + 1], s.bumpTransform2[4 * k + 2], s.bumpTransform2[4 * k + 3]);
    }
    SetRegister(r.ps, 0, Linear(s.envmapTint[0]), Linear(s.envmapTint[1]), Linear(s.envmapTint[2]), 1);
    SetRegister(r.ps, 1, Linear(s.tint[0]), Linear(s.tint[1]), Linear(s.tint[2]), 1);
    SetRegister(r.ps, 2, s.contrast, s.contrast, s.contrast, s.contrast);
    SetRegister(r.ps, 3, s.saturation, s.saturation, s.saturation, s.saturation);
    SetRegister(r.ps, 5, s.amount, s.amount, 0, 0);
    SetRegister(r.ps, 11, EyePos[0], EyePos[1], EyePos[2], 0);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetReferenceFog(r, s.env, 12, BlendIsAdditive(s.expectBlend));
    r.textures.push_back({ 2, s.base ? s.base : PoolBase2, true, false });
    r.textures.push_back({ 3, s.normalMap, false, false });
    if (s.normal2) r.textures.push_back({ 1, PoolBump2, false, false });
    if (s.envmap) r.textures.push_back({ 4, PoolEnvmap, true, true });
    if (s.tintTexture) r.textures.push_back({ 5, PoolDetail, true, false });
    r.blend = s.expectBlend;
    // The destination alpha is written when neither the normal map, the base texture nor the mask uses the alpha channel.
    r.alphaWrite = s.normalMap != PoolBump && s.base != PoolBase && !s.masked;
    return { r };
}

// Eyes: eyes.cpp and eyes_dx8_dx9_helper.cpp. The glint damping is the stock CPU value for the test's ambient cube.
struct EyesSpec
{
    std::string name;
    bool halfLambert = false;
    float eyeOrigin[3] = { 0.1f, 0.0f, 0.2f }, eyeUp[3] = { 0.0f, 0.3f, 0.95f };
    float irisU[4] = { 0.7f, 0.1f, 0.0f, 0.5f }, irisV[4] = { 0.0f, 0.6f, 0.2f, 0.5f };
    float glintU[4] = { 0.5f, 0.0f, 0.2f, 0.3f }, glintV[4] = { 0.1f, 0.4f, 0.0f, 0.4f };
    Environment env;
};

g64::MaterialParams EyesParams(const g64::IShader& shader, const EyesSpec& s, const std::vector<Image>& images)
{
    g64::MaterialParams p(shader.Params());
    SetTexture(p, "basetexture", PoolBaseOpaque, images);
    SetTexture(p, "iris", PoolBase, images);
    SetTexture(p, "glint", PoolBase2, images);
    SetParam(p, "halflambert", { s.halfLambert ? 1.0f : 0.0f });
    SetParam(p, "eyeorigin", { s.eyeOrigin[0], s.eyeOrigin[1], s.eyeOrigin[2] });
    SetParam(p, "eyeup", { s.eyeUp[0], s.eyeUp[1], s.eyeUp[2] });
    SetParam(p, "irisu", { s.irisU[0], s.irisU[1], s.irisU[2], s.irisU[3] });
    SetParam(p, "irisv", { s.irisV[0], s.irisV[1], s.irisV[2], s.irisV[3] });
    SetParam(p, "glintu", { s.glintU[0], s.glintU[1], s.glintU[2], s.glintU[3] });
    SetParam(p, "glintv", { s.glintV[0], s.glintV[1], s.glintV[2], s.glintV[3] });
    return p;
}

std::vector<ReferencePass> EyesReference(const EyesSpec& s)
{
    ReferencePass r;
    // The SDK does not ship vortwarp_vs20_helper.h, which only adds the intro warp (INTRO 0 here): the shared vertex code stands in for it.
    r.vsFile = "Eyes_vs20.fxc";
    std::ifstream file(g_sdkDir + "\\Eyes_vs20.fxc", std::ios::binary);
    r.vsSource.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    const std::string helperInclude = "#include \"vortwarp_vs20_helper.h\"";
    r.vsSource.replace(r.vsSource.find(helperInclude), helperInclude.size(), "#include \"common_vs_fxc.h\"");
    r.psFile = "eyes_ps2x.fxc";
    r.vsDefines = { "INTRO=0", Flag("HALFLAMBERT", s.halfLambert), "USE_STATIC_CONTROL_FLOW=0", "COMPRESSED_VERTS=0", Flag("SKINNING", s.env.skinned),
                    "DOWATERFOG=0", Flag("DYNAMIC_LIGHT", s.env.dynamicLights > 0), Flag("STATIC_LIGHT", s.env.staticLight), DefineValue("NUM_LIGHTS", s.env.dynamicLights) };
    r.psDefines = { DefineValue("PIXELFOGTYPE", s.env.fog == Environment::Fog::Height ? 1 : 0), Flag("WRITE_DEPTH_TO_DESTALPHA", s.env.depthToAlpha) };
    SetCommonVertexConstants(r.vs);
    SetRegister(r.vs, 48, s.eyeOrigin[0], s.eyeOrigin[1], s.eyeOrigin[2], 0);
    SetRegister(r.vs, 49, s.eyeUp[0], s.eyeUp[1], s.eyeUp[2], 0);
    SetRegister(r.vs, 50, s.irisU[0], s.irisU[1], s.irisU[2], s.irisU[3]);
    SetRegister(r.vs, 51, s.irisV[0], s.irisV[1], s.irisV[2], s.irisV[3]);
    SetRegister(r.vs, 52, s.glintU[0], s.glintU[1], s.glintU[2], s.glintU[3]);
    SetRegister(r.vs, 53, s.glintV[0], s.glintV[1], s.glintV[2], s.glintV[3]);

    // GetAmbientLightCubeLuminance and the smoothing of the helper
    float luminance = 0;
    for (const auto& face : AmbientCube)
        luminance += face[0] * 0.3f + face[1] * 0.59f + face[2] * 0.11f;
    float damping = std::clamp(luminance / 6.0f, 0.0f, 1.0f);
    if (damping > 0.01f)
        damping = 1.0f;
    else
    {
        const float t = std::clamp(damping / 0.01f, 0.0f, 1.0f);
        damping *= t * t * (3.0f - 2.0f * t);
    }
    SetRegister(r.ps, 0, 0, damping, 0, 0);
    SetRegister(r.ps, 11, EyePos[0], EyePos[1], EyePos[2], 0);
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetReferenceFog(r, s.env, 12, false);
    r.textures.push_back({ 0, PoolBaseOpaque, true, false });
    r.textures.push_back({ 1, PoolBase, true, false });
    r.textures.push_back({ 2, PoolBase2, false, false });
    r.alphaWrite = true;
    return { r };
}

// EyeRefract: eye_refract.cpp and eye_refract_helper.cpp. The SDK does not ship vortwarp_vs20_helper.h (see EyesReference).
struct EyeRefractSpec
{
    std::string name;
    bool halfLambert = false, raytrace = true, texKill = true;
    float eyeOrigin[3] = { 0.1f, 0.0f, 0.2f };
    float irisU[4] = { 0.0f, 0.9f, 0.1f, 0.4f }, irisV[4] = { 0.0f, 0.1f, 0.9f, 0.5f };
    float dilation = 0.6f, glossiness = 0.8f, parallax = 0.25f, corneaBump = 1.2f, radius = 1.4f;
    float occlusionColor[3] = { 0.4f, 0.5f, 0.6f };
    Environment env;
};

g64::MaterialParams EyeRefractParams(const g64::IShader& shader, const EyeRefractSpec& s, const std::vector<Image>& images)
{
    g64::MaterialParams p(shader.Params());
    SetTexture(p, "iris", PoolBase, images);
    SetTexture(p, "corneatexture", PoolBump, images);
    SetTexture(p, "ambientoccltexture", PoolDetail, images);
    SetTexture(p, "envmap", PoolEnvmap, images);
    SetParam(p, "halflambert", { s.halfLambert ? 1.0f : 0.0f });
    SetParam(p, "raytracesphere", { s.raytrace ? 1.0f : 0.0f });
    SetParam(p, "spheretexkillcombo", { s.texKill ? 1.0f : 0.0f });
    SetParam(p, "eyeorigin", { s.eyeOrigin[0], s.eyeOrigin[1], s.eyeOrigin[2] });
    SetParam(p, "irisu", { s.irisU[0], s.irisU[1], s.irisU[2], s.irisU[3] });
    SetParam(p, "irisv", { s.irisV[0], s.irisV[1], s.irisV[2], s.irisV[3] });
    SetParam(p, "dilation", { s.dilation });
    SetParam(p, "glossiness", { s.glossiness });
    SetParam(p, "parallaxstrength", { s.parallax });
    SetParam(p, "corneabumpstrength", { s.corneaBump });
    SetParam(p, "eyeballradius", { s.radius });
    SetParam(p, "ambientocclcolor", { s.occlusionColor[0], s.occlusionColor[1], s.occlusionColor[2] });
    return p;
}

std::vector<ReferencePass> EyeRefractReference(const EyeRefractSpec& s)
{
    ReferencePass r;
    r.vsFile = "eye_refract_vs20.fxc";
    std::ifstream file(g_sdkDir + "\\eye_refract_vs20.fxc", std::ios::binary);
    r.vsSource.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    const std::string helperInclude = "#include \"vortwarp_vs20_helper.h\"";
    r.vsSource.replace(r.vsSource.find(helperInclude), helperInclude.size(), "#include \"common_vs_fxc.h\"");
    r.psFile = "eye_refract_ps2x.fxc";
    r.vsDefines = { "INTRO=0", Flag("HALFLAMBERT", s.halfLambert), "FLASHLIGHT=0", "LIGHTWARPTEXTURE=0", "USE_STATIC_CONTROL_FLOW=0", "COMPRESSED_VERTS=0",
                    Flag("SKINNING", s.env.skinned), "DOWATERFOG=0", Flag("DYNAMIC_LIGHT", s.env.dynamicLights > 0), Flag("STATIC_LIGHT", s.env.staticLight),
                    DefineValue("NUM_LIGHTS", s.env.dynamicLights), "MORPHING=0" };
    r.psDefines = { "FLASHLIGHT=0", "LIGHTWARPTEXTURE=0", Flag("SPHERETEXKILLCOMBO", s.raytrace && s.texKill), Flag("RAYTRACESPHERE", s.raytrace),
                    "FLASHLIGHTDEPTHFILTERMODE=0", DefineValue("NUM_LIGHTS", s.env.dynamicLights), "FLASHLIGHTSHADOWS=0" };
    SetCommonVertexConstants(r.vs);
    SetRegister(r.vs, 48, s.eyeOrigin[0], s.eyeOrigin[1], s.eyeOrigin[2], 0);
    SetRegister(r.vs, 50, s.irisU[0], s.irisU[1], s.irisU[2], s.irisU[3]);
    SetRegister(r.vs, 51, s.irisV[0], s.irisV[1], s.irisV[2], s.irisV[3]);

    float luminance = 0;
    for (const auto& face : AmbientCube)
        luminance += face[0] * 0.3f + face[1] * 0.59f + face[2] * 0.11f;
    const float averageAmbient = std::clamp(luminance / 6.0f, 0.0f, 1.0f);
    SetRegister(r.ps, 0, s.dilation, s.glossiness, averageAmbient, s.corneaBump);
    SetRegister(r.ps, 1, s.eyeOrigin[0], s.eyeOrigin[1], s.eyeOrigin[2], 0);
    SetRegister(r.ps, 2, s.irisU[0], s.irisU[1], s.irisU[2], s.irisU[3]);
    SetRegister(r.ps, 3, s.irisV[0], s.irisV[1], s.irisV[2], s.irisV[3]);
    SetRegister(r.ps, 4, EyePos[0], EyePos[1], EyePos[2], 0);
    SetRegister(r.ps, 5, s.occlusionColor[0], s.occlusionColor[1], s.occlusionColor[2], 0);
    SetRegister(r.ps, 6, 1, s.radius, 1, s.parallax);
    SetRegister(r.ps, 10, s.env.fog == Environment::Fog::Height ? 1.0f : 0.0f, 0, 0, 0);
    SetReferencePixelLights(r.ps, s.env.dynamicLights);
    // SetReferencePixelLights writes c13 to c18; this shader keeps its lights at c20 to c25.
    for (int k = 0; k < 6; k++)
    {
        std::memcpy(r.ps.c[20 + k], r.ps.c[13 + k], sizeof(r.ps.c[0]));
        std::memset(r.ps.c[13 + k], 0, sizeof(r.ps.c[0]));
    }
    SetRegister(r.ps, 30, 1, LightmapScale, 1, 1);
    SetReferenceFog(r, s.env, 12, false);
    r.textures.push_back({ 0, PoolBump, false, false });
    r.textures.push_back({ 1, PoolBase, true, false });
    r.textures.push_back({ 2, PoolEnvmap, true, true });
    r.textures.push_back({ 3, PoolDetail, true, false });
    r.alphaWrite = false;
    return { r };
}

// ---------------------------------------------------------------------------- comparison

struct Comparison
{
    size_t over = 0;
    int worst = 0;
    size_t worstIndex = 0;
};

Comparison Compare(const Pixels& a, const Pixels& b, int tolerance)
{
    Comparison c;
    for (size_t i = 0; i < a.size(); i++)
        for (int ch = 0; ch < 4; ch++)
        {
            const int d = std::abs(int((a[i] >> (8 * ch)) & 0xFF) - int((b[i] >> (8 * ch)) & 0xFF));
            if (d > tolerance)
                c.over++;
            if (d > c.worst)
            {
                c.worst = d;
                c.worstIndex = i;
            }
        }
    return c;
}

void DumpPpm(const std::string& dir, const std::string& name, const Pixels& pixels)
{
    if (dir.empty())
        return;
    FILE* f = std::fopen((dir + "\\" + name + ".ppm").c_str(), "wb");
    if (!f)
        return;
    std::fprintf(f, "P6\n%u %u\n255\n", TargetSize, TargetSize);
    for (uint32_t p : pixels)
    {
        const uint8_t rgb[3] = { uint8_t(p), uint8_t(p >> 8), uint8_t(p >> 16) };
        std::fwrite(rgb, 1, 3, f);
    }
    std::fclose(f);
}

struct Outcome
{
    bool ok = false;
    std::string text;
};

Outcome RunComparison(Scene& scene, const std::string& name, const g64::IShader& shader, const g64::MaterialParams& params,
                      const std::vector<ReferencePass>& reference, g64::BlendMode expectBlend, const Environment& env, int maxDifference)
{
    Outcome outcome;
    try
    {
        g64::ShaderConfig config{};
        config.hdrEnabled = env.hdr;
        config.useSpecular = !env.noSpecular;
        g64::DrawVariant variant{};
        variant.skinned = env.skinned;
        variant.dynamicLights = env.dynamicLights > 0;
        variant.staticVertexLighting = env.staticLight;
        scene.gpu.ResetUpload();
        OurResult ours = DrawOurs(scene, shader, params, config, variant, env, true);
        for (const std::string& p : ours.problems)
            outcome.text += p + "; ";
        if (!ours.problems.empty())
            return outcome;
        scene.gpu.ResetUpload();
        const Pixels ref = DrawReference(scene, reference);
        if (ours.passCount != reference.size())
            outcome.text += "passes " + std::to_string(ours.passCount) + " expected " + std::to_string(reference.size()) + "; ";
        if (ours.firstBlend != expectBlend)
            outcome.text += "blend " + std::to_string(int(ours.firstBlend)) + " expected " + std::to_string(int(expectBlend)) + "; ";
        if (ours.firstAlphaWrite != reference[0].alphaWrite)
            outcome.text += "alpha write differs; ";
        const Comparison c = Compare(ours.pixels, ref, 3);
        const size_t samples = ref.size() * 4;
        char line[160];
        std::snprintf(line, sizeof(line), "worst %d at (%zu,%zu), %zu of %zu samples over 3", c.worst, c.worstIndex % TargetSize, c.worstIndex / TargetSize, c.over, samples);
        outcome.text += line;
        outcome.ok = outcome.text.find(';') == std::string::npos && c.worst <= maxDifference && c.over * 500 <= samples;
        DumpPpm(scene.dump, name + "_ours", ours.pixels);
        DumpPpm(scene.dump, name + "_ref", ref);
    }
    catch (const std::exception& e)
    {
        outcome.text = e.what();
    }
    return outcome;
}

bool CheckAbi()
{
    bool ok = true;
    auto expect = [&](const char* what, size_t actual, size_t wanted) {
        if (actual != wanted)
        {
            std::printf("FAIL abi %s: %zu, HLSL expects %zu\n", what, actual, wanted);
            ok = false;
        }
    };
    expect("FrameConstants", sizeof(g64::FrameConstants), 128 + 64 + 16);
    expect("ObjectConstants", sizeof(g64::ObjectConstants), 96);
    expect("SpriteMaterial", sizeof(g64::SpriteMaterial), 48);
    expect("LightmappedMaterial", sizeof(g64::LightmappedMaterial), 16 * 16);
    expect("GenericMaterial", sizeof(g64::GenericMaterial), 16 * 12);
    expect("WaterMaterial", sizeof(g64::WaterMaterial), 16 * 7);
    expect("WaterCheapMaterial", sizeof(g64::WaterCheapMaterial), 16 * 4);
    expect("RefractMaterial", sizeof(g64::RefractMaterial), 16 * 7);
    expect("EyesMaterial", sizeof(g64::EyesMaterial), 16 * 7);
    expect("EyeRefractMaterial", sizeof(g64::EyeRefractMaterial), 16 * 7);
    expect("SkyHdrCompressedMaterial", sizeof(g64::SkyHdrCompressedMaterial), 16 * 4);
    expect("DecalModulateMaterial", sizeof(g64::DecalModulateMaterial), 32);
    return ok;
}

std::string Directory(const std::string& path) { return path.substr(0, path.find_last_of("\\/")); }
}   // namespace

int main(int argc, char** argv)
{
    char exePath[MAX_PATH];
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    const std::string exeDir = Directory(exePath);
    g_sdkDir = exeDir + "\\..\\..\\..\\..\\sdk2013\\mp\\src\\materialsystem\\stdshaders";
    std::string dump, only;
    for (int i = 1; i + 1 < argc; i += 2)
    {
        const std::string flag = argv[i];
        if (flag == "--sdk") g_sdkDir = argv[i + 1];
        else if (flag == "--dump") dump = argv[i + 1];
        else if (flag == "--case") only = argv[i + 1];
    }
    if (!CheckAbi())
        return 1;

    int failures = 0;
    try
    {
        HMODULE dll = LoadLibraryA((exeDir + "\\g64shaders.dll").c_str());
        if (!dll)
            throw std::runtime_error("cannot load g64shaders.dll");
        const auto create = reinterpret_cast<g64::IShaderLibrary* (*)()>(GetProcAddress(dll, "G64CreateShaderLibrary"));
        if (!create)
            throw std::runtime_error("G64CreateShaderLibrary is not exported");
        g64::IShaderLibrary* library = create();
        if (!library || library->RootSignature().empty())
            throw std::runtime_error("the library has no pack");

        Gpu gpu;
        Scene scene{ gpu, *library, CreateReferenceRoot(gpu.Device()), {}, MakePool(), {}, dump };
        for (const Image& image : scene.images)
            scene.textures.push_back(gpu.CreateTexture(image));
        const auto quad = MakeQuad();
        ComPtr<ID3D12Resource> vertexBuffer = gpu.CreateBuffer(sizeof(quad), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped = nullptr;
        Check(vertexBuffer->Map(0, nullptr, &mapped), "Map vertices");
        std::memcpy(mapped, quad.data(), sizeof(quad));
        vertexBuffer->Unmap(0, nullptr);
        scene.vertices = { vertexBuffer->GetGPUVirtualAddress(), sizeof(quad), VertexStride };
        gpu.Execute();
        gpu.ResetUpload();

        using g64::BlendMode;
        auto run = [&](const std::string& name, const char* shaderName, const g64::MaterialParams& params, const std::vector<ReferencePass>& ref, BlendMode blend,
                        const Environment& env, int maxDifference = 8) {
            if (!only.empty() && only != name)
                return;
            const g64::IShader* shader = library->Find(shaderName);
            const Outcome o = shader ? RunComparison(scene, name, *shader, params, ref, blend, env, maxDifference) : Outcome{ false, "shader not found" };
            std::printf("%s %s: %s\n", o.ok ? "ok  " : "FAIL", name.c_str(), o.text.c_str());
            failures += o.ok ? 0 : 1;
        };

        {
            std::vector<SpriteSpec> specs(10);
            specs[0].name = "sprite_normal_gamma"; specs[0].renderMode = 0;
            specs[1].name = "sprite_glow_srgb"; specs[1].renderMode = 3; specs[1].noSrgb = false;
            specs[2].name = "sprite_transadd_const"; specs[2].renderMode = 5; specs[2].noSrgb = false;
            specs[2].color[0] = 0.6f; specs[2].color[2] = 0.3f; specs[2].alpha = 0.7f;
            specs[3].name = "sprite_range_fog"; specs[3].renderMode = 2; specs[3].noSrgb = false; specs[3].env.fog = Environment::Fog::Range;
            specs[4].name = "sprite_glow_height_fog_black"; specs[4].renderMode = 3; specs[4].noSrgb = false; specs[4].env.fog = Environment::Fog::Height;
            specs[5].name = "sprite_hdr_srgb"; specs[5].renderMode = 2; specs[5].noSrgb = false; specs[5].env.hdr = true; specs[5].hdrScale = 0.6f;
            specs[6].name = "sprite_hdr_gamma_range_fog"; specs[6].renderMode = 0; specs[6].env.hdr = true; specs[6].hdrScale = 0.8f; specs[6].env.fog = Environment::Fog::Range;
            specs[7].name = "sprite_alphaadd_two_pass"; specs[7].renderMode = 8; specs[7].noSrgb = false; specs[7].env.fog = Environment::Fog::Range;
            specs[8].name = "sprite_frameblend"; specs[8].renderMode = 7; specs[8].noSrgb = false; specs[8].frame = 0.3f; specs[8].alpha = 0.9f;
            specs[9].name = "sprite_frameblend_hdr_fog"; specs[9].renderMode = 7; specs[9].noSrgb = false; specs[9].frame = 0.75f; specs[9].alpha = 0.8f;
            specs[9].env.hdr = true; specs[9].hdrScale = 0.7f; specs[9].env.fog = Environment::Fog::Height;
            {
                std::vector<SkySpec> skies(3);
                skies[0].name = "sky_plain";
                skies[1].name = "sky_color_transform"; skies[1].color[0] = 0.5f; skies[1].color[2] = 0.8f; skies[1].transform[0] = 2; skies[1].transform[3] = 0.25f;
                skies[2].name = "sky_depth_alpha"; skies[2].env.depthToAlpha = true;
                const g64::IShader& sky = *library->Find("Sky");
                for (const SkySpec& k : skies)
                    run(k.name, "Sky", SkyParams(sky, k, scene.images), SkyReference(k), BlendMode::None, k.env);
            }

            {
                std::vector<SkyHdrSpec> hdrSkies(4);
                hdrSkies[0].name = "skyhdr_base_texture"; hdrSkies[0].color[0] = 0.7f; hdrSkies[0].transform[0] = 1.5f;
                hdrSkies[1].name = "skyhdr_compressed"; hdrSkies[1].compressed = true; hdrSkies[1].texture = PoolBase2;
                hdrSkies[2].name = "skyhdr_compressed_color_transform_depth"; hdrSkies[2].compressed = true; hdrSkies[2].texture = PoolBase2;
                hdrSkies[2].color[1] = 0.6f; hdrSkies[2].transform[0] = 1.7f; hdrSkies[2].transform[3] = 0.13f; hdrSkies[2].transform[5] = 0.8f; hdrSkies[2].env.depthToAlpha = true;
                hdrSkies[3].name = "skyhdr_compressed_translucent_texels"; hdrSkies[3].compressed = true; hdrSkies[3].texture = PoolBase;
                const g64::IShader& skyHdr = *library->Find("Sky_HDR_DX9");
                for (SkyHdrSpec& k : hdrSkies)
                {
                    k.env.hdr = true;
                    run(k.name, "Sky_HDR_DX9", SkyHdrParams(skyHdr, k, scene.images), SkyHdrReference(k, scene.images), BlendMode::None, k.env);
                }
            }
            const g64::IShader& sprite = *library->Find("Sprite");
            for (const SpriteSpec& s : specs)
                run(s.name, "Sprite", SpriteParams(sprite, s, scene.images), SpriteReference(s), s.renderMode == 0 ? BlendMode::None : (s.renderMode == 2 || s.renderMode == 8) ? BlendMode::Alpha : BlendMode::AlphaAdd, s.env);
        }

        {
            std::vector<DecalSpec> decals(4);
            decals[0].name = "decal_modulate_plain";
            decals[1].name = "decal_modulate_vertex_color_tint"; decals[1].vertexColor = true; decals[1].color[0] = 0.6f; decals[1].color[2] = 0.8f; decals[1].alpha = 0.7f;
            decals[2].name = "decal_modulate_range_fog_second_frame"; decals[2].env.fog = Environment::Fog::Range; decals[2].frame = 1;
            decals[3].name = "decal_modulate_height_fog_vertex_color"; decals[3].vertexColor = true; decals[3].env.fog = Environment::Fog::Height;
            const g64::IShader& decal = *library->Find("DecalModulate");
            for (const DecalSpec& d : decals)
                run(d.name, "DecalModulate", DecalParams(decal, d, scene.images), DecalReference(d), BlendMode::Modulate2x, d.env);
        }

        {
            std::vector<SpriteCardSpec> cards;
            SpriteCardSpec c;
            c.name = "card_plain";
            cards.push_back(c);
            c = {}; c.name = "card_additive_noblend"; c.additive = true; c.blendFrames = false; c.expectBlend = BlendMode::AlphaAdd; cards.push_back(c);
            c = {}; c.name = "card_addself"; c.addSelf = 0.6f; c.overbright = 1.5f; c.expectBlend = BlendMode::PremultipliedAlpha; cards.push_back(c);
            c = {}; c.name = "card_addoverblend"; c.addOverBlend = true; c.expectBlend = BlendMode::PremultipliedAlpha; cards.push_back(c);
            c = {}; c.name = "card_addbase2"; c.addBase2 = 0.5f; c.overbright = 1.3f; c.expectBlend = BlendMode::PremultipliedAlpha; cards.push_back(c);
            c = {}; c.name = "card_addbase2_ramp"; c.addBase2 = 0.4f; c.colorRamp = true; c.expectBlend = BlendMode::PremultipliedAlpha; cards.push_back(c);
            c = {}; c.name = "card_ramp_depthblend"; c.colorRamp = true; c.depthBlend = true; c.depthScale = 30; cards.push_back(c);
            c = {}; c.name = "card_depthblend_additive"; c.depthBlend = true; c.additive = true; c.overbright = 2; c.expectBlend = BlendMode::AlphaAdd; cards.push_back(c);
            c = {}; c.name = "card_extractgreenalpha"; c.extractGreenAlpha = true; cards.push_back(c);
            c = {}; c.name = "card_extractgreenalpha_addbase2"; c.extractGreenAlpha = true; c.addBase2 = 0.7f; c.expectBlend = BlendMode::PremultipliedAlpha; cards.push_back(c);
            c = {}; c.name = "card_maxluminance"; c.maxLuminance = true; cards.push_back(c);
            c = {}; c.name = "card_dual_average"; c.dual = true; cards.push_back(c);
            c = {}; c.name = "card_dual_alphamask_zoom"; c.dual = true; c.blendMode = 1; c.zoom = 2.0f; cards.push_back(c);
            c = {}; c.name = "card_dual_over_luminance"; c.dual = true; c.blendMode = 2; c.maxLuminance = true; c.addSelf = 0.3f; c.expectBlend = BlendMode::PremultipliedAlpha; cards.push_back(c);
            c = {}; c.name = "card_orientation_z"; c.orientation = 1; cards.push_back(c);
            c = {}; c.name = "card_orientation_z_near"; c.orientation = 1; c.minSize = 0.6f; cards.push_back(c);
            c = {}; c.name = "card_orientation_ground"; c.orientation = 2; cards.push_back(c);
            c = {}; c.name = "card_size_fade"; c.startFade = 0.22f; c.endFade = 0.3f; cards.push_back(c);
            c = {}; c.name = "card_far_fade_max_size"; c.maxDistance = 3.0f; c.farFadeInterval = 1.0f; c.maxSize = 0.2f; cards.push_back(c);
            const g64::IShader& card = *library->Find("SpriteCard");
            for (const SpriteCardSpec& spec : cards)
                run(spec.name, "SpriteCard", SpriteCardParams(card, spec, scene.images), SpriteCardReference(spec), spec.expectBlend, spec.env);
        }

        {
            std::vector<WorldTwoTextureSpec> blends;
            WorldTwoTextureSpec w;
            w.name = "wttb_plain"; blends.push_back(w);
            w = {}; w.name = "wttb_detail_alpha_mask"; w.detailAlphaMask = true; blends.push_back(w);
            w = {}; w.name = "wttb_bump_diffuse"; w.detailAlphaMask = true; w.bump = PoolBump; blends.push_back(w);
            w = {}; w.name = "wttb_bump_nodiffuse_transform"; w.detailAlphaMask = true; w.bump = PoolBump; w.noDiffuseBump = true; w.transform[0] = 1.5f; w.transform[3] = 0.1f; blends.push_back(w);
            w = {}; w.name = "wttb_selfillum_tint"; w.base = PoolBase; w.selfIllum = true; w.selfIllumTint[1] = 0.6f; w.selfIllumTint[2] = 0.3f; w.expectBlend = BlendMode::Alpha; blends.push_back(w);
            w = {}; w.name = "wttb_vertexcolor_alpha"; w.vertexColor = true; w.alpha = 0.7f; w.expectBlend = BlendMode::Alpha; blends.push_back(w);
            w = {}; w.name = "wttb_alphatest"; w.base = PoolBase; w.alphaTest = true; blends.push_back(w);
            w = {}; w.name = "wttb_scale_range_fog_depth"; w.detailScale = 2; w.transform[0] = 2; w.transform[5] = 1.5f; w.env.fog = Environment::Fog::Range; w.env.depthToAlpha = true; blends.push_back(w);
            w = {}; w.name = "wttb_additive_height_fog"; w.additive = true; w.expectBlend = BlendMode::Add; w.env.fog = Environment::Fog::Height; w.env.waterFogToAlpha = true; blends.push_back(w);
            w = {}; w.name = "wttb_hdr_lightmap_bump"; w.detailAlphaMask = true; w.bump = PoolBump; w.env.hdr = true; blends.push_back(w);
            const g64::IShader& blend = *library->Find("WorldTwoTextureBlend");
            for (const WorldTwoTextureSpec& spec : blends)
                run(spec.name, "WorldTwoTextureBlend", WorldTwoTextureParams(blend, spec, scene.images), WorldTwoTextureReference(spec), spec.expectBlend, spec.env);
        }


        {
            std::vector<WaterSpec> waters;
            WaterSpec w;
            using g64::BlendMode;
            w.name = "water_refract_reflect"; w.reflect = true; w.refract = true; waters.push_back(w);
            w = {}; w.name = "water_refract_only_below_surface"; w.refract = true; w.aboveWater = false; w.env.fog = Environment::Fog::Range; waters.push_back(w);
            w = {}; w.name = "water_blurry_refraction"; w.reflect = true; w.refract = true; w.blurry = true; waters.push_back(w);
            w = {}; w.name = "water_scrolling_normals"; w.reflect = true; w.refract = true; w.scroll1[0] = 0.05f; w.scroll1[1] = -0.03f; w.scroll2[0] = 0.02f; w.scroll2[1] = 0.04f; waters.push_back(w);
            w = {}; w.name = "water_base_reflect_lightmap"; w.reflect = true; w.base = true; waters.push_back(w);
            w = {}; w.name = "water_base_refract_reflect_hdr"; w.reflect = true; w.refract = true; w.base = true; w.env.hdr = true; waters.push_back(w);
            w = {}; w.name = "water_range_fog_depth_alpha"; w.reflect = true; w.refract = true; w.env.fog = Environment::Fog::Range; w.env.depthToAlpha = true; waters.push_back(w);
            w = {}; w.name = "water_height_fog_no_fog_factor"; w.reflect = true; w.refract = true; w.env.fog = Environment::Fog::Height; waters.push_back(w);
            w = {}; w.name = "water_bump_transform_amounts"; w.reflect = true; w.refract = true; w.bumpTransform[0] = 2.5f; w.bumpTransform[5] = 1.5f; w.bumpTransform[7] = 0.2f;
            w.reflectAmount = 1.2f; w.refractAmount = 0.2f; waters.push_back(w);
            w = {}; w.name = "water_refract_envmap_blend_fade"; w.refract = true; w.envmap = true; w.env.hdr = true; waters.push_back(w);
            w = {}; w.name = "water_expensive_over_cheap_scroll_fog"; w.refract = true; w.envmap = true; w.env.hdr = true; w.scroll1[0] = 0.04f; w.scroll2[1] = 0.03f;
            w.env.fog = Environment::Fog::Range; waters.push_back(w);
            w = {}; w.name = "water_cheap_blend_no_refraction"; w.envmap = true; w.env.hdr = true; w.noFresnel = true; waters.push_back(w);
            w = {}; w.name = "water_cheap_blend_no_specular"; w.envmap = true; w.env.hdr = true; w.env.noSpecular = true; waters.push_back(w);
            // The unblended cheap pass reads the eye vector from the 8 bit normalisation cube map; ours is exact.
            w = {}; w.name = "water_cheap_only_hdr"; w.envmap = true; w.forceCheap = true; w.env.hdr = true; w.tolerance = 6; waters.push_back(w);
            w = {}; w.name = "water_cheap_only_ldr_gamma"; w.envmap = true; w.forceCheap = true; w.tolerance = 6; waters.push_back(w);
            w = {}; w.name = "water_cheap_only_nofresnel_scroll_fog"; w.envmap = true; w.forceCheap = true; w.noFresnel = true; w.scroll1[0] = 0.05f; w.scroll1[1] = 0.02f;
            w.env.hdr = true; w.env.fog = Environment::Fog::Range; w.tolerance = 6; waters.push_back(w);
            const g64::IShader& water = *library->Find("Water");
            for (const WaterSpec& spec : waters)
                run(spec.name, "Water", WaterParams(water, spec, scene.images), WaterReference(spec),
                    spec.ExpensivePass() ? BlendMode::None : (spec.forceCheap ? BlendMode::None : BlendMode::Alpha), spec.env, int(spec.tolerance));
        }


        {
            std::vector<RefractSpec> refractions;
            RefractSpec f;
            using g64::BlendMode;
            f.name = "refract_plain_solid_normal"; refractions.push_back(f);
            f = {}; f.name = "refract_translucent_normal_fade_fog"; f.normalMap = PoolBump; f.fade = true; f.expectBlend = BlendMode::Alpha; f.env.fog = Environment::Fog::Range; refractions.push_back(f);
            f = {}; f.name = "refract_blur_fade_depth_alpha"; f.blur = true; f.fade = true; f.env.depthToAlpha = true; refractions.push_back(f);
            f = {}; f.name = "refract_envmap_second_normal"; f.normalMap = PoolBump; f.envmap = true; f.normal2 = true; f.contrast = 0.6f; f.saturation = 0.4f;
            f.bumpTransform[0] = 2; f.bumpTransform2[5] = 1.5f; f.bumpTransform2[7] = 0.1f; refractions.push_back(f);
            f = {}; f.name = "refract_tint_texture_vertex_modulate"; f.normalMap = PoolBump; f.tintTexture = true; f.colorModulate = true; f.base = PoolBase;
            f.expectBlend = BlendMode::Alpha; refractions.push_back(f);
            f = {}; f.name = "refract_masked"; f.masked = true; f.base = PoolBase; f.expectBlend = BlendMode::InverseAlpha; f.env.fog = Environment::Fog::Range; refractions.push_back(f);
            f = {}; f.name = "refract_model"; f.model = true; f.fade = true; refractions.push_back(f);
            f = {}; f.name = "refract_model_skinned_envmap"; f.model = true; f.env.skinned = true; f.envmap = true; f.fade = true; f.normal2 = true; refractions.push_back(f);
            f = {}; f.name = "refract_model_skinned_plain"; f.model = true; f.env.skinned = true; refractions.push_back(f);
            f = {}; f.name = "refract_model_skinned_fade"; f.model = true; f.env.skinned = true; f.fade = true; refractions.push_back(f);
            f = {}; f.name = "refract_model_skinned_envmap_only"; f.model = true; f.env.skinned = true; f.envmap = true; refractions.push_back(f);
            f = {}; f.name = "refract_model_envmap_only"; f.model = true; f.envmap = true; refractions.push_back(f);
            f = {}; f.name = "refract_additive_height_fog"; f.normalMap = PoolBump; f.additive = true; f.expectBlend = BlendMode::AlphaAdd; f.env.fog = Environment::Fog::Height; refractions.push_back(f);
            const g64::IShader& refract = *library->Find("Refract");
            for (const RefractSpec& spec : refractions)
                run(spec.name, "Refract", RefractParams(refract, spec, scene.images), RefractReference(spec), spec.expectBlend, spec.env);
        }


        {
            std::vector<EyesSpec> eyes;
            EyesSpec e;
            e.name = "eyes_static_light"; e.env.staticLight = true; eyes.push_back(e);
            e = {}; e.name = "eyes_dynamic_lights_halflambert"; e.halfLambert = true; e.env.dynamicLights = 3; eyes.push_back(e);
            e = {}; e.name = "eyes_skinned_lit_range_fog"; e.env.skinned = true; e.env.dynamicLights = 2; e.env.staticLight = true; e.env.fog = Environment::Fog::Range; eyes.push_back(e);
            e = {}; e.name = "eyes_height_fog_depth_alpha"; e.env.fog = Environment::Fog::Height; e.env.depthToAlpha = true; e.env.dynamicLights = 1; eyes.push_back(e);
            const g64::IShader& eyeShader = *library->Find("Eyes");
            for (const EyesSpec& spec : eyes)
                run(spec.name, "Eyes", EyesParams(eyeShader, spec, scene.images), EyesReference(spec), g64::BlendMode::None, spec.env);
        }


        {
            std::vector<EyeRefractSpec> eyeRefractions;
            EyeRefractSpec e;
            e.name = "eyerefract_raytrace_ambient"; eyeRefractions.push_back(e);
            e = {}; e.name = "eyerefract_lights_halflambert"; e.halfLambert = true; e.env.dynamicLights = 3; eyeRefractions.push_back(e);
            e = {}; e.name = "eyerefract_four_lights_static"; e.env.dynamicLights = 4; e.env.staticLight = true; eyeRefractions.push_back(e);
            e = {}; e.name = "eyerefract_no_raytrace_skinned"; e.raytrace = false; e.texKill = false; e.env.skinned = true; e.env.dynamicLights = 2; eyeRefractions.push_back(e);
            e = {}; e.name = "eyerefract_raytrace_no_texkill_range_fog"; e.texKill = false; e.env.fog = Environment::Fog::Range; e.env.dynamicLights = 1; eyeRefractions.push_back(e);
            e = {}; e.name = "eyerefract_height_fog"; e.env.fog = Environment::Fog::Height; e.env.dynamicLights = 2; e.dilation = 0.2f; eyeRefractions.push_back(e);
            const g64::IShader& eyeRefract = *library->Find("EyeRefract");
            for (const EyeRefractSpec& spec : eyeRefractions)
                run(spec.name, "EyeRefract", EyeRefractParams(eyeRefract, spec, scene.images), EyeRefractReference(spec), g64::BlendMode::None, spec.env);
        }

        {
            std::vector<LightmappedSpec> specs;
            LightmappedSpec s;
            s.name = "lmg_plain";
            specs.push_back(s);
            s = {}; s.name = "wvt_base2_detail"; s.shader = "WorldVertexTransition"; s.base2 = PoolBase2; s.vertexColor = true; s.detail = PoolDetail;
            s.detailTint[0] = 0.9f; s.detailTint[2] = 0.8f; s.transform[0] = 1.5f; s.transform[3] = 0.1f; s.transform[5] = 1.5f; s.transform[7] = -0.2f;
            specs.push_back(s);
            s = {}; s.name = "lmg_envmap_mask_contrast"; s.envmap = PoolEnvmap; s.envmapMask = PoolEnvmapMask; s.envmapContrast = 0.7f; s.envmapSaturation = 0.5f;
            s.fresnel = 0.4f; s.envmapTint[0] = 0.8f; s.envmapTint[1] = 0.9f; s.maskTransform[0] = 2; s.maskTransform[5] = 2;
            specs.push_back(s);
            s = {}; s.name = "lmg_envmap_fast"; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f;
            specs.push_back(s);
            s = {}; s.name = "lmg_selfillum_tint"; s.base = PoolBase; s.selfIllum = true; s.selfIllumTint[1] = 0.6f; s.selfIllumTint[2] = 0.3f; s.expectBlend = BlendMode::Alpha;
            specs.push_back(s);
            s = {}; s.name = "lmg_translucent_vertexcolor"; s.alpha = 0.6f; s.alpha2 = 0.8f; s.vertexColor = true; s.color[1] = 0.8f; s.color[2] = 0.7f; s.expectBlend = BlendMode::Alpha;
            specs.push_back(s);
            s = {}; s.name = "lmg_alphatest"; s.base = PoolBase; s.alphaTest = true;
            specs.push_back(s);
            s = {}; s.name = "lmg_detail_additive"; s.detail = PoolDetail; s.detailMode = 1; s.detailBlend = 0.5f; s.detailScale = 2;
            specs.push_back(s);
            s = {}; s.name = "lmg_baseenvmapmask"; s.base = PoolBase; s.envmap = PoolEnvmap; s.baseAlphaEnvmapMask = true; s.expectBlend = BlendMode::Alpha;
            specs.push_back(s);
            s = {}; s.name = "lmg_range_fog"; s.env.fog = Environment::Fog::Range;
            specs.push_back(s);
            s = {}; s.name = "lmg_height_fog_water_alpha"; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f; s.env.fog = Environment::Fog::Height; s.env.waterFogToAlpha = true;
            specs.push_back(s);
            s = {}; s.name = "lmg_depth_alpha_range_fog"; s.env.fog = Environment::Fog::Range; s.env.depthToAlpha = true;
            specs.push_back(s);
            s = {}; s.name = "lmg_additive_fog_black"; s.additive = true; s.expectBlend = BlendMode::Add; s.env.fog = Environment::Fog::Range;
            specs.push_back(s);
            s = {}; s.name = "lmg_hdr_envmap"; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f; s.env.hdr = true;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump", s.bump = PoolBump;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump_envmap", s.bump = PoolBump; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump_envmap_mask", s.bump = PoolBump; s.envmap = PoolEnvmap; s.envmapMask = PoolEnvmapMask; s.envmapContrast = 0.6f; s.envmapSaturation = 0.5f;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump_normalalpha_mask", s.bump = PoolBump; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f; s.normalMapAlphaEnvmapMask = true;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump_basenoenvmap", s.bump = PoolBump; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f; s.normalMapAlphaEnvmapMask = true; s.baseNoEnvmap = true;
            specs.push_back(s);
            s = {}; s.name = "lmg_ssbump", s.bump = PoolSsbump; s.ssbump = true;
            specs.push_back(s);
            s = {}; s.name = "lmg_ssbump_envmap", s.bump = PoolSsbump; s.ssbump = true; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump_transforms", s.bump = PoolBump; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f; s.transform[0] = 2; s.transform[5] = 1.5f; s.transform[3] = 0.1f; s.bumpTransform[0] = 3; s.bumpTransform[5] = 3; s.bumpTransform[7] = 0.25f;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump_detail", s.bump = PoolBump; s.detail = PoolDetail; s.detailMode = 1; s.detailBlend = 0.5f; s.detailScale = 2; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump_detail_ssbump", s.bump = PoolBump; s.detail = PoolDetailSsbump; s.detailMode = 10; s.detailScale = 2;
            specs.push_back(s);
            s = {}; s.name = "lmg_detail_ssbump_nobump", s.detail = PoolDetailSsbump; s.detailMode = 10; s.detailScale = 2;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump2_vertex_transition", s.shader = "WorldVertexTransition"; s.base2 = PoolBase2; s.bump = PoolBump; s.bump2 = PoolBump2; s.bumpTransform[0] = 2; s.bump2Transform[5] = 2; s.bump2Transform[7] = 0.2f;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump2_only", s.bump = PoolBump; s.bump2 = PoolBump2; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump2_base2_noenvmap", s.shader = "WorldVertexTransition"; s.base2 = PoolBase2; s.bump = PoolBump; s.bump2 = PoolBump2; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f; s.normalMapAlphaEnvmapMask = true; s.base2NoEnvmap = true;
            specs.push_back(s);
            s = {}; s.name = "lmg_bumpmask", s.bump = PoolBump; s.bump2 = PoolBump2; s.bumpMask = PoolBumpMask; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f; s.bump2Transform[0] = 2; s.bump2Transform[5] = 2;
            specs.push_back(s);
            s = {}; s.name = "lmg_ssbump_bump2", s.bump = PoolSsbump; s.bump2 = PoolSsbump; s.ssbump = true; s.shader = "WorldVertexTransition"; s.base2 = PoolBase2;
            specs.push_back(s);
            s = {}; s.name = "lmg_lightwarp", s.lightWarp = PoolLightWarp;
            specs.push_back(s);
            s = {}; s.name = "lmg_lightwarp_bump", s.lightWarp = PoolLightWarp; s.bump = PoolBump; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump_fog_depth_hdr", s.bump = PoolBump; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f; s.env.fog = Environment::Fog::Range; s.env.depthToAlpha = true; s.env.hdr = true;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump_selfillum_translucent", s.base = PoolBase; s.bump = PoolBump; s.selfIllum = true; s.selfIllumTint[1] = 0.6f; s.expectBlend = BlendMode::Alpha;
            specs.push_back(s);
            s = {}; s.name = "lmg_bump_vertexcolor_alpha", s.bump = PoolBump; s.vertexColor = true; s.alpha = 0.7f; s.expectBlend = BlendMode::Alpha; s.env.fog = Environment::Fog::Height;
            specs.push_back(s);
            // flashlight passes of the lightmapped shaders
            s = {}; s.name = "flash_lmg"; s.expectBlend = BlendMode::Add; s.env.flashlight = true;
            specs.push_back(s);
            s = {}; s.name = "flash_lmg_shadows_translucent"; s.base = PoolBase; s.expectBlend = BlendMode::AlphaAdd; s.env.flashlight = true; s.env.flashlightShadows = true;
            specs.push_back(s);
            s = {}; s.name = "flash_lmg_bump"; s.bump = PoolBump; s.expectBlend = BlendMode::Add; s.env.flashlight = true; s.bumpTransform[0] = 2; s.bumpTransform[5] = 2;
            specs.push_back(s);
            s = {}; s.name = "flash_lmg_bump_shadows_nolambert"; s.bump = PoolBump; s.expectBlend = BlendMode::Add; s.env.flashlight = true; s.env.flashlightShadows = true;
            s.env.flashlightNoLambert = true;
            specs.push_back(s);
            s = {}; s.name = "flash_wvt_base2_detail"; s.shader = "WorldVertexTransition"; s.base2 = PoolBase2; s.detail = PoolDetail; s.detailMode = 1; s.detailBlend = 0.6f;
            s.detailScale = 2; s.transform[0] = 1.5f; s.transform[3] = 0.1f; s.expectBlend = BlendMode::Add; s.env.flashlight = true;
            specs.push_back(s);
            s = {}; s.name = "flash_wvt_bump_detail_mod2x_shadows"; s.shader = "WorldVertexTransition"; s.base2 = PoolBase2; s.bump = PoolBump; s.detail = PoolDetail;
            s.detailMode = 0; s.expectBlend = BlendMode::Add; s.env.flashlight = true; s.env.flashlightShadows = true;
            specs.push_back(s);
            s = {}; s.name = "flash_lmg_alphatest_additive_ignores_envmap"; s.base = PoolBase; s.alphaTest = true; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f;
            s.expectBlend = BlendMode::AlphaAdd; s.env.flashlight = true;
            specs.push_back(s);
            s = {}; s.name = "flash_lmg_alpha"; s.alpha = 0.6f; s.expectBlend = BlendMode::AlphaAdd; s.env.flashlight = true;
            specs.push_back(s);
            for (const LightmappedSpec& spec : specs)
            {
                const g64::IShader& shader = *library->Find(spec.shader);
                run(spec.name, spec.shader, LightmappedParams(shader, spec, scene.images), LightmappedReference(spec, spec.env), spec.expectBlend, spec.env);
            }
        }

        {
            std::vector<GenericSpec> specs;
            GenericSpec s;
            s.name = "unlit_vertexcolor"; s.vertexColor = true;
            specs.push_back(s);
            s = {}; s.name = "vertexlit_translucent"; s.vertexLit = true; s.base = PoolBase; s.alpha = 0.8f; s.expectBlend = BlendMode::Alpha;
            specs.push_back(s);
            s = {}; s.name = "vertexlit_envmap_detail"; s.vertexLit = true; s.envmap = PoolEnvmap; s.envmapMask = PoolEnvmapMask; s.envmapContrast = 0.6f;
            s.envmapSaturation = 0.4f; s.detail = PoolDetail; s.detailTint[0] = 0.9f; s.detailTint[1] = 0.8f; s.transform[0] = 1.25f; s.transform[3] = 0.05f;
            specs.push_back(s);
            s = {}; s.name = "vertexlit_selfillum_halflambert"; s.vertexLit = true; s.base = PoolBase; s.selfIllum = true; s.halfLambert = true;
            s.selfIllumTint[1] = 0.7f; s.selfIllumTint[2] = 0.5f; s.expectBlend = BlendMode::Alpha;
            specs.push_back(s);
            s = {}; s.name = "unlit_alphatest_color"; s.base = PoolBase; s.alphaTest = true; s.color[0] = 0.7f; s.color[1] = 0.9f;
            specs.push_back(s);
            s = {}; s.name = "vertexlit_range_fog"; s.vertexLit = true; s.env.fog = Environment::Fog::Range; s.env.staticLight = true;
            specs.push_back(s);
            s = {}; s.name = "vertexlit_height_fog_water_alpha"; s.vertexLit = true; s.env.fog = Environment::Fog::Height; s.env.waterFogToAlpha = true; s.env.staticLight = true;
            specs.push_back(s);
            s = {}; s.name = "unlit_depth_alpha"; s.vertexColor = true; s.env.depthToAlpha = true; s.env.fog = Environment::Fog::Range;
            specs.push_back(s);
            s = {}; s.name = "vertexlit_additive_fog_black"; s.vertexLit = true; s.additive = true; s.expectBlend = BlendMode::Add; s.env.fog = Environment::Fog::Range; s.env.staticLight = true;
            specs.push_back(s);
            s = {}; s.name = "vertexlit_hdr_envmap"; s.vertexLit = true; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f; s.color[0] = 0.6f; s.hdrScale = 2.0f; s.env.hdr = true; s.env.staticLight = true;
            specs.push_back(s);
            s = {}; s.name = "vertexlit_dynamic_lights"; s.vertexLit = true; s.env.dynamicLights = 3;
            specs.push_back(s);
            s = {}; s.name = "vertexlit_dynamic_lights_halflambert"; s.vertexLit = true; s.halfLambert = true; s.env.dynamicLights = 2; s.env.staticLight = true;
            specs.push_back(s);
            s = {}; s.name = "vertexlit_static_light"; s.vertexLit = true; s.env.staticLight = true; s.color[1] = 0.8f;
            specs.push_back(s);
            s = {}; s.name = "vertexlit_skinned_lit_envmap"; s.vertexLit = true; s.envmap = PoolEnvmap; s.envmapContrast = 0.5f; s.env.skinned = true; s.env.dynamicLights = 3; s.env.staticLight = true;
            specs.push_back(s);
            s = {}; s.name = "unlit_skinned_envmap"; s.envmap = PoolEnvmap; s.env.skinned = true;
            specs.push_back(s);
            for (int mode = 2; mode <= 9; mode++)
            {
                s = {}; s.name = "vertexlit_detail_mode_" + std::to_string(mode); s.vertexLit = true; s.base = PoolBase; s.detail = PoolDetail; s.detailMode = mode;
                s.detailBlend = 0.6f; s.detailTint[1] = 0.8f; s.env.staticLight = true; s.expectBlend = BlendMode::Alpha;
                specs.push_back(s);
            }
            // vertexlit_and_unlit_generic_bump: pixel lighting with the normal map
            s = {}; s.name = "bump_ambient_only"; s.vertexLit = true; s.bump = PoolBump;
            specs.push_back(s);
            s = {}; s.name = "bump_one_light"; s.vertexLit = true; s.bump = PoolBump; s.env.dynamicLights = 1;
            specs.push_back(s);
            s = {}; s.name = "bump_three_lights_halflambert"; s.vertexLit = true; s.bump = PoolBump; s.halfLambert = true; s.env.dynamicLights = 3;
            specs.push_back(s);
            s = {}; s.name = "bump_four_lights_no_ambient"; s.vertexLit = true; s.bump = PoolBump; s.env.dynamicLights = 4; s.env.noAmbient = true;
            specs.push_back(s);
            s = {}; s.name = "bump_envmap_lights"; s.vertexLit = true; s.bump = PoolBump; s.envmap = PoolEnvmap; s.envmapContrast = 0.8f; s.envmapSaturation = 0.6f;
            s.envmapTint[0] = 0.7f; s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "bump_normalmap_alpha_envmap_mask"; s.vertexLit = true; s.bump = PoolBump; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f; s.normalMapAlphaEnvmapMask = true;
            s.env.dynamicLights = 1;
            specs.push_back(s);
            s = {}; s.name = "bump_selfillum_translucent"; s.vertexLit = true; s.base = PoolBase; s.bump = PoolBump; s.selfIllum = true; s.selfIllumTint[1] = 0.6f;
            s.expectBlend = BlendMode::Alpha; s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "bump_selfillum_fresnel"; s.vertexLit = true; s.base = PoolBase; s.bump = PoolBump; s.selfIllum = true; s.selfIllumFresnel = true;
            s.fresnelMinMaxExp[0] = 0.2f; s.fresnelMinMaxExp[1] = 1.4f; s.fresnelMinMaxExp[2] = 2.0f; s.expectBlend = BlendMode::Alpha; s.env.dynamicLights = 1;
            specs.push_back(s);
            s = {}; s.name = "bump_light_warp"; s.vertexLit = true; s.bump = PoolBump; s.lightWarp = PoolLightWarp; s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "bump_light_warp_halflambert_flat"; s.vertexLit = true; s.lightWarp = PoolLightWarp; s.halfLambert = true; s.env.dynamicLights = 1;
            specs.push_back(s);
            s = {}; s.name = "bump_detail_mod2x_transform"; s.vertexLit = true; s.bump = PoolBump; s.detail = PoolDetail; s.detailBlend = 0.7f; s.transform[0] = 1.5f; s.transform[3] = 0.1f;
            s.env.dynamicLights = 1;
            specs.push_back(s);
            for (int mode : { 1, 2, 3, 4, 5, 6 })
            {
                s = {}; s.name = "bump_detail_mode_" + std::to_string(mode); s.vertexLit = true; s.base = PoolBase; s.bump = PoolBump; s.detail = PoolDetail; s.detailMode = mode;
                s.detailBlend = 0.6f; s.expectBlend = BlendMode::Alpha; s.env.dynamicLights = 1;
                specs.push_back(s);
            }
            s = {}; s.name = "bump_blendtint_translucent"; s.vertexLit = true; s.base = PoolBase; s.bump = PoolBump; s.blendTintByBaseAlpha = true; s.color[0] = 0.5f; s.tintReplace = 0.3f;
            s.env.dynamicLights = 1;
            specs.push_back(s);
            s = {}; s.name = "bump_alphatest"; s.vertexLit = true; s.base = PoolBase; s.bump = PoolBump; s.alphaTest = true; s.env.dynamicLights = 1;
            specs.push_back(s);
            s = {}; s.name = "bump_flashlight"; s.vertexLit = true; s.bump = PoolBump; s.expectBlend = BlendMode::Add; s.env.flashlight = true;
            specs.push_back(s);
            s = {}; s.name = "bump_flashlight_shadows_nolambert_skinned"; s.vertexLit = true; s.bump = PoolBump; s.expectBlend = BlendMode::Add; s.env.flashlight = true;
            s.env.flashlightShadows = true; s.env.flashlightNoLambert = true; s.env.skinned = true;
            specs.push_back(s);
            s = {}; s.name = "bump_flashlight_translucent_detail_fog"; s.vertexLit = true; s.base = PoolBase; s.bump = PoolBump; s.detail = PoolDetail; s.detailBlend = 0.6f;
            s.transform[0] = 1.5f; s.transform[3] = 0.1f; s.expectBlend = BlendMode::AlphaAdd; s.env.flashlight = true; s.env.fog = Environment::Fog::Range;
            specs.push_back(s);
            s = {}; s.name = "bump_flashlight_alphatest_ignores_envmap_and_lights"; s.vertexLit = true; s.base = PoolBase; s.bump = PoolBump; s.alphaTest = true; s.envmap = PoolEnvmap;
            s.expectBlend = BlendMode::AlphaAdd; s.env.flashlight = true;
            specs.push_back(s);
            s = {}; s.name = "bump_skinned_lights_envmap"; s.vertexLit = true; s.bump = PoolBump; s.envmap = PoolEnvmap; s.envmapContrast = 0.5f; s.env.skinned = true; s.env.dynamicLights = 3;
            specs.push_back(s);
            s = {}; s.name = "bump_fog_depth_hdr"; s.vertexLit = true; s.bump = PoolBump; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f; s.color[1] = 0.8f; s.hdrScale = 2.0f;
            s.env.fog = Environment::Fog::Range; s.env.depthToAlpha = true; s.env.hdr = true; s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "bump_height_fog_water_alpha"; s.vertexLit = true; s.bump = PoolBump; s.env.fog = Environment::Fog::Height; s.env.waterFogToAlpha = true; s.env.dynamicLights = 1;
            specs.push_back(s);
            s = {}; s.name = "skin_phong_bump"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 20.0f; s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "skin_wrinkle_base_and_bump"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 20.0f; s.env.dynamicLights = 2;
            s.wrinkle = PoolDetail; s.stretch = PoolBase2; s.bumpWrinkle = PoolBump2; s.bumpStretch = PoolBump;
            specs.push_back(s);
            s = {}; s.name = "skin_wrinkle_base_only"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 12.0f; s.env.dynamicLights = 1; s.env.skinned = true;
            s.wrinkle = PoolDetail; s.stretch = PoolBase2;
            specs.push_back(s);
            s = {}; s.name = "skin_wrinkle_bump_only_fast_path"; s.vertexLit = true; s.phong = true; s.baseAlphaPhongMask = true; s.base = PoolBaseOpaque; s.bump = PoolBump;
            s.bumpWrinkle = PoolBump2; s.bumpStretch = PoolBump2; s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "skin_flashlight"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 20.0f; s.expectBlend = BlendMode::Add;
            s.env.flashlight = true;
            specs.push_back(s);
            s = {}; s.name = "skin_flashlight_shadows_skinned_nolambert"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 8.0f; s.phongBoost = 2.0f;
            s.expectBlend = BlendMode::Add; s.env.flashlight = true; s.env.flashlightShadows = true; s.env.flashlightNoLambert = true; s.env.skinned = true;
            specs.push_back(s);
            s = {}; s.name = "skin_flashlight_fast_path_translucent"; s.vertexLit = true; s.phong = true; s.baseAlphaPhongMask = true; s.base = PoolBase; s.bump = PoolBump;
            s.expectBlend = BlendMode::AlphaAdd; s.env.flashlight = true; s.env.fog = Environment::Fog::Range;
            specs.push_back(s);
            s = {}; s.name = "skin_flashlight_warp_detail_exponent_map"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongWarp = PoolLightWarp; s.detail = PoolDetail;
            s.phongExponentTexture = PoolDetail; s.detailBlend = 0.5f; s.expectBlend = BlendMode::Add; s.env.flashlight = true; s.env.flashlightShadows = true;
            specs.push_back(s);
            s = {}; s.name = "skin_phong_exponent_map"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponentTexture = PoolDetail; s.env.dynamicLights = 3;
            specs.push_back(s);
            s = {}; s.name = "skin_phong_exponent_factor"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponentTexture = PoolDetail; s.phongExponentFactor = 40.0f;
            s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "skin_phong_four_lights_boost_tint"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 8.0f; s.phongBoost = 2.5f;
            s.phongTintSet = true; s.phongTint[0] = 1.0f; s.phongTint[1] = 0.5f; s.phongTint[2] = 0.3f; s.env.dynamicLights = 4;
            specs.push_back(s);
            s = {}; s.name = "skin_phong_albedo_tint_map"; s.vertexLit = true; s.base = PoolBase; s.bump = PoolBump; s.phong = true; s.phongExponentTexture = PoolDetail; s.phongAlbedoTint = true;
            s.expectBlend = BlendMode::Alpha; s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "skin_phong_fresnel_ranges"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 16.0f; s.fresnelRangesSet = true;
            s.fresnelRanges[0] = 0.1f; s.fresnelRanges[1] = 0.4f; s.fresnelRanges[2] = 0.9f; s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "skin_phong_warp"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 16.0f; s.phongWarp = PoolLightWarp; s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "skin_diffuse_warp"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 16.0f; s.lightWarp = PoolLightWarp; s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "skin_base_alpha_phong_mask_no_bump"; s.vertexLit = true; s.base = PoolBase; s.phong = true; s.phongExponent = 12.0f; s.baseAlphaPhongMask = true; s.expectBlend = BlendMode::Alpha;
            s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "skin_invert_phong_mask_envmap"; s.vertexLit = true; s.base = PoolBase; s.bump = PoolBump; s.phong = true; s.phongExponent = 12.0f; s.invertPhongMask = true;
            s.envmap = PoolEnvmap; s.envmapTint[0] = 0.8f; s.envmapFresnel = 1.0f; s.expectBlend = BlendMode::Alpha; s.env.dynamicLights = 1;
            specs.push_back(s);
            s = {}; s.name = "skin_rimlight"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 10.0f; s.rimLight = true; s.rimExponent = 3.0f; s.rimBoost = 2.0f;
            s.env.dynamicLights = 2;
            specs.push_back(s);
            s = {}; s.name = "skin_rimlight_mask"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponentTexture = PoolDetail; s.rimLight = true; s.rimMask = true;
            s.env.dynamicLights = 3;
            specs.push_back(s);
            s = {}; s.name = "skin_selfillum_fresnel"; s.vertexLit = true; s.base = PoolBase; s.bump = PoolBump; s.phong = true; s.phongExponent = 10.0f; s.selfIllum = true;
            s.selfIllumFresnel = true; s.fresnelMinMaxExp[0] = 0.2f; s.fresnelMinMaxExp[1] = 1.4f; s.fresnelMinMaxExp[2] = 2.0f; s.expectBlend = BlendMode::Alpha; s.env.dynamicLights = 1;
            specs.push_back(s);
            s = {}; s.name = "skin_detail"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 10.0f; s.detail = PoolDetail; s.detailBlend = 0.6f; s.env.dynamicLights = 1;
            specs.push_back(s);
            s = {}; s.name = "skin_blendtint"; s.vertexLit = true; s.base = PoolBase; s.bump = PoolBump; s.phong = true; s.phongExponent = 10.0f; s.blendTintByBaseAlpha = true;
            s.color[0] = 0.5f; s.tintReplace = 0.3f; s.env.dynamicLights = 1;
            specs.push_back(s);
            s = {}; s.name = "skin_no_ambient_no_lights"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 10.0f; s.rimLight = true; s.env.noAmbient = true;
            specs.push_back(s);
            s = {}; s.name = "skin_skinned_fog_depth_hdr"; s.vertexLit = true; s.bump = PoolBump; s.phong = true; s.phongExponent = 10.0f; s.env.skinned = true; s.env.dynamicLights = 3;
            s.env.fog = Environment::Fog::Range; s.env.depthToAlpha = true; s.env.hdr = true;
            specs.push_back(s);
            s = {}; s.name = "skin_alphatest"; s.vertexLit = true; s.base = PoolBase; s.bump = PoolBump; s.phong = true; s.phongExponent = 10.0f; s.alphaTest = true; s.env.dynamicLights = 1;
            specs.push_back(s);            s = {}; s.name = "bump_additive_fog_black"; s.vertexLit = true; s.bump = PoolBump; s.additive = true; s.expectBlend = BlendMode::Add; s.env.fog = Environment::Fog::Range; s.env.dynamicLights = 1;
            specs.push_back(s);
            // flashlight passes of VertexLitGeneric (the stock FLASHLIGHT combo of the generic shaders)
            s = {}; s.name = "flash_generic"; s.vertexLit = true; s.expectBlend = BlendMode::Add; s.env.flashlight = true;
            specs.push_back(s);
            s = {}; s.name = "flash_generic_shadows"; s.vertexLit = true; s.expectBlend = BlendMode::Add; s.env.flashlight = true; s.env.flashlightShadows = true;
            specs.push_back(s);
            s = {}; s.name = "flash_generic_translucent_nolambert"; s.vertexLit = true; s.base = PoolBase; s.expectBlend = BlendMode::AlphaAdd; s.env.flashlight = true;
            s.env.flashlightNoLambert = true;
            specs.push_back(s);
            s = {}; s.name = "flash_generic_detail_fog_shadows"; s.vertexLit = true; s.detail = PoolDetail; s.detailMode = 1; s.detailBlend = 0.6f; s.expectBlend = BlendMode::Add;
            s.env.flashlight = true; s.env.flashlightShadows = true; s.env.fog = Environment::Fog::Range; s.color[0] = 0.7f; s.color[2] = 0.8f;
            specs.push_back(s);
            s = {}; s.name = "flash_generic_skinned_alpha_depth"; s.vertexLit = true; s.alpha = 0.7f; s.expectBlend = BlendMode::AlphaAdd; s.env.flashlight = true;
            s.env.skinned = true; s.env.depthToAlpha = true; s.env.fog = Environment::Fog::Height;
            specs.push_back(s);
            s = {}; s.name = "flash_generic_alphatest_ignores_envmap"; s.vertexLit = true; s.base = PoolBase; s.alphaTest = true; s.envmap = PoolEnvmap; s.envmapContrast = 1.0f;
            s.expectBlend = BlendMode::AlphaAdd; s.env.flashlight = true; s.env.flashlightShadows = true;
            specs.push_back(s);
            for (const GenericSpec& spec : specs)
            {
                const char* shaderName = spec.vertexLit ? "VertexLitGeneric" : "UnlitGeneric";
                const g64::IShader& shader = *library->Find(shaderName);
                run(spec.name, shaderName, GenericParams(shader, spec, scene.images), spec.phong ? SkinReference(spec, spec.env) : spec.bump || spec.lightWarp ? BumpReference(spec, spec.env) : GenericReference(spec, spec.env), spec.expectBlend, spec.env);
            }
        }
        library->Release();
    }
    catch (const std::exception& e)
    {
        std::printf("FAIL: %s\n", e.what());
        return 1;
    }
    std::printf(failures ? "%d cases failed\n" : "all cases passed\n", failures);
    return failures ? 1 : 0;
}
