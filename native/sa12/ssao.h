// Screen-space ambient occlusion of the scene (gfx_ssao), by ground-truth ambient occlusion
// (GTAO, Jimenez et al. 2016, "Practical Realtime Strategies for Accurate Indirect Occlusion"),
// written from the paper. It reads the scene's depth buffer, rebuilds the view-space position and
// normal of each pixel from it, and darkens the finished picture by the occlusion it finds. It runs
// before the interface is drawn (shaderapi12.cpp: FinishScene), so the interface is not touched.
// Included by draw.h.
//
// The occlusion and its blur are made at half the back buffer's size in each direction (a quarter of the
// pixels): ambient occlusion is smooth, and the last pass reads it back with weights from the depth of
// the full-size picture, so it does not leak over the edges of surfaces. Passes:
//   1. occlusion: per pixel, two slice directions (rotated per pixel) with six steps to each side
//                 find the horizon on both sides of the pixel; the visible arc of the cosine-weighted
//                 hemisphere around the normal is the pixel's visibility. A slice of an open surface does
//                 not add up to 1 (only the mean over all directions does), so each pixel's sum is divided
//                 by what the same slices give with nothing in front: flat surfaces come out as exactly 1,
//                 without the noise (and the bias of clamping it) that a pixel's two directions would give;
//   2. blur:      the noise of the rotation is averaged out by a depth-aware blur, in two passes
//                 (across, then down);
//   3. apply:     at full size, the result is raised to Power and the picture multiplied by it, as light
//                 (the factor is converted from linear to the back buffer's gamma).
// Pixels of the sky (the depth buffer's far value) and of the view model are not darkened and do not
// occlude their neighbours. The view model is drawn into the front of the depth range (viewrender.cpp:
// DepthRange(0, 0.1)); the caller gives the end of that range as the viewport of those draws set it,
// 0 when no view model was drawn. A scene surface whose depth falls inside that range (closer than
// about 1.1 times the near plane) is taken for the view model too.
#pragma once
#include <cmath>
#include <cstdint>
#include "fullscreen.h"
#include "frame.h"
#include "mesh.h"

namespace sa12
{
// The perspective projection of the scene, in Direct3D layout (row vectors): what turns a depth
// value back into a distance in front of the camera, and a pixel into a direction.
struct SceneProjection
{
    float xScale = 0, yScale = 0;       // m00, m11
    float zScale = 0, zBias = 0;        // m22, m32
    float wFromZ = 0;                   // m23: +1 or -1, the sign of the distance in w
    bool Valid() const { return xScale != 0 && yScale != 0 && wFromZ != 0 && zScale != 0; }
    // The distances of the planes and the vertical field of view in radians, for a valid projection. A projection without a far
    // plane gets one past every map.
    float NearPlane() const { return -wFromZ * zBias / zScale; }
    float FarPlane() const
    {
        constexpr float Farthest = 1e6f;
        const float distance = -wFromZ * zBias / (zScale - wFromZ);
        return distance > 0 && distance < Farthest ? distance : Farthest;
    }
    float VerticalFov() const { return 2.0f * atanf(1.0f / fabsf(yScale)); }
    static SceneProjection Of(const float (*m)[4]) { return { m[0][0], m[1][1], m[2][2], m[3][2], m[2][3] }; }
};

// A depth buffer the pass reads: the resource, the format of its shader resource view and the
// state it is in (it is put back in that state afterwards).
struct DepthSource
{
    ID3D12Resource* resource = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
};

class AmbientOcclusion
{
public:
    // The size of the world the effect looks at, in Source units (1 unit is about 1.9 cm), and how
    // strongly occlusion darkens. Occlusion is raised to Power before it is applied: a power above 1
    // keeps lightly occluded surfaces close to their colour and darkens the corners.
    static constexpr float Radius = 48.0f, Strength = 0.85f, Power = 1.4f;
    // The largest search radius, as a share of the picture's height, and the smallest one (in pixels)
    // that is worth searching.
    static constexpr float MaxRadiusShare = 0.12f, MinRadiusPixels = 1.5f;

    uint64_t passes = 0;                // frames darkened
    const std::string& Error() const { return fx.error; }
    bool Made() const { return fx.Made(); }

    // Darkens the back buffer by the occlusion of the scene's depth. The back buffer ends in the
    // render target state. Binds its own descriptor heap, root signature and targets, so the caller
    // must set its own again.
    // viewModelDepth is in the stock convention (the end of the game's depth range); reversed: the buffer is a
    // reversed one (depth.h) and its values are 1 minus the stock ones. False with Error() empty and a valid projection:
    // the passes are still being made (PassMaker) and the frame goes without.
    bool Apply(Frame& f, Retire& retire, const SceneProjection& proj, const DepthSource& depth, float viewModelDepth, bool reversed)
    {
        if (!proj.Valid() || !maker.Ready(f.dev.Get(), fx, MakePasses)) return false;
        if (!srvHeap && !MakeHeaps(f.dev.Get())) return false;
        if (width != f.width || height != f.height)
            if (!MakeTargets(f, retire)) return false;
        ID3D12GraphicsCommandList* l = f.List();
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = depth.format; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
        f.dev->CreateShaderResourceView(depth.resource, &sd, srvCpu);
        const bool convert = depth.state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (convert) Transition(l, { { depth.resource, depth.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } });

        const Constants values = ConstantsFor(proj, f.height, viewModelDepth, reversed);
        fx.Begin(l, srvHeap.Get(), halfWidth, halfHeight);
        const D3D12_RESOURCE_STATES shaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, target = D3D12_RESOURCE_STATE_RENDER_TARGET;
        Transition(l, { { ao.Get(), shaderRead, target } });
        fx.Draw(l, Occlusion, aoRtv, Table(DepthSrv), Table(OcclusionSrv), &values);
        Transition(l, { { ao.Get(), target, shaderRead }, { blurred.Get(), shaderRead, target } });
        fx.Draw(l, BlurAcross, blurredRtv, Table(DepthSrv), Table(OcclusionSrv), &values);
        Transition(l, { { blurred.Get(), target, shaderRead }, { ao.Get(), shaderRead, target } });
        fx.Draw(l, BlurDown, aoRtv, Table(DepthSrv), Table(BlurredSrv), &values);
        Transition(l, { { ao.Get(), target, shaderRead } });
        f.BackTo(target);
        fx.SetTargetSize(l, width, height);
        fx.Draw(l, Multiply, f.Rtv(), Table(DepthSrv), Table(OcclusionSrv), &values);
        if (convert) Transition(l, { { depth.resource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, depth.state } });
        passes++;
        return true;
    }

    // The passes now, waiting for the worker (the tests' on-demand occlusion).
    bool MakePassesNow(ID3D12Device* dev) { return maker.ReadyNow(dev, fx, MakePasses); }

    // Before the device's objects are released.
    void Release()
    {
        maker.Release(); fx.Release();
        srvHeap.Reset(); rtvHeap.Reset(); ao.Reset(); blurred.Reset();
        width = height = halfWidth = halfHeight = 0;
    }

private:
    enum Pass { Occlusion, BlurAcross, BlurDown, Multiply, Passes };
    enum View { DepthSrv, OcclusionSrv, BlurredSrv, Views };

    // The root constants, as the shader's cbuffer reads them.
    struct Constants
    {
        float invTanX, invTanY, depthA, depthB;
        float radius, strength, falloffMul, falloffAdd;
        float pixelsPerUnit, maxRadiusPixels, minRadiusPixels, power;
        float viewModelDepth;
        float depthSign, depthBase;     // a stock depth is depthBase + depthSign * the value in the buffer
    };

    FullscreenPasses fx;
    PassMaker maker;
    ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap;
    // the two single-channel pictures, in the shader resource state between frames
    ComPtr<ID3D12Resource> ao, blurred;
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu{}, aoRtv{}, blurredRtv{};
    D3D12_GPU_DESCRIPTOR_HANDLE srvStart{};
    UINT srvStep = 0;
    UINT width = 0, height = 0, halfWidth = 0, halfHeight = 0;       // the back buffer's size and the pictures'

    static constexpr DXGI_FORMAT OcclusionFormat = DXGI_FORMAT_R8_UNORM, BackFormat = DXGI_FORMAT_B8G8R8A8_UNORM;

    D3D12_GPU_DESCRIPTOR_HANDLE Table(View v) const { D3D12_GPU_DESCRIPTOR_HANDLE h = srvStart; h.ptr += UINT64(v) * srvStep; return h; }

    // A depth value d is m22 / m23 + m32 / w, so the distance in front of the camera is w = m32 / (d - m22 / m23).
    static Constants ConstantsFor(const SceneProjection& p, UINT h, float viewModelDepth, bool reversed)
    {
        // the weight of a sample falls from 1 to 0 over the outer 60% of the radius
        constexpr float FalloffShare = 0.6f;
        const float falloffRange = FalloffShare * Radius, falloffFrom = Radius - falloffRange;
        Constants c;
        c.invTanX = 1.0f / p.xScale; c.invTanY = 1.0f / p.yScale;
        c.depthA = p.zScale / p.wFromZ; c.depthB = p.zBias;
        c.radius = Radius; c.strength = Strength;
        c.falloffMul = -1.0f / falloffRange; c.falloffAdd = falloffFrom / falloffRange + 1.0f;
        c.pixelsPerUnit = 0.5f * float(h) * std::fabs(p.yScale);
        c.maxRadiusPixels = MaxRadiusShare * float(h); c.minRadiusPixels = MinRadiusPixels;
        c.power = Power;
        c.viewModelDepth = viewModelDepth;
        c.depthSign = reversed ? -1.0f : 1.0f; c.depthBase = reversed ? 1.0f : 0.0f;
        return c;
    }

    static bool MakePasses(ID3D12Device* dev, FullscreenPasses& fx)
    {
        std::string source = FullscreenVertexShader();
        source += Source();
        return fx.Init(dev, source.c_str(), sizeof(Constants) / 4, "ambient occlusion") &&
               fx.AddPass(dev, Occlusion, "psOcclusion", OcclusionFormat, PassBlend::Replace) &&
               fx.AddPass(dev, BlurAcross, "psBlurAcross", OcclusionFormat, PassBlend::Replace) &&
               fx.AddPass(dev, BlurDown, "psBlurDown", OcclusionFormat, PassBlend::Replace) &&
               fx.AddPass(dev, Multiply, "psApply", BackFormat, PassBlend::Multiply);
    }
    bool MakeHeaps(ID3D12Device* dev)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, Views, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)))) return fx.Fail("descriptor heap not made");
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) return fx.Fail("descriptor heap not made");
        srvCpu = srvHeap->GetCPUDescriptorHandleForHeapStart();
        srvStart = srvHeap->GetGPUDescriptorHandleForHeapStart();
        srvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        aoRtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        blurredRtv = aoRtv; blurredRtv.ptr += dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        return true;
    }

    // The two pictures at the back buffer's size; the old ones go to the retire list because frames
    // in flight may still read them. The depth view (slot 0) is written on every frame.
    bool MakeTargets(Frame& f, Retire& retire)
    {
        ID3D12Device* dev = f.dev.Get();
        retire.Add(std::move(ao), f.Pending()); retire.Add(std::move(blurred), f.Pending());
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        halfWidth = (f.width + 1) / 2; halfHeight = (f.height + 1) / 2;
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, halfWidth, halfHeight, 1, 1, OcclusionFormat, { 1, 0 },
                                D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
        auto make = [&](ComPtr<ID3D12Resource>& picture)
        {
            return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&picture)));
        };
        if (!make(ao) || !make(blurred)) return fx.Fail("pictures not made");
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = OcclusionFormat; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = srvCpu;
        cpu.ptr += srvStep; dev->CreateShaderResourceView(ao.Get(), &sd, cpu);
        cpu.ptr += srvStep; dev->CreateShaderResourceView(blurred.Get(), &sd, cpu);
        dev->CreateRenderTargetView(ao.Get(), nullptr, aoRtv);
        dev->CreateRenderTargetView(blurred.Get(), nullptr, blurredRtv);
        width = f.width; height = f.height;
        return true;
    }

    static const char* Source()
    {
        return R"hlsl(
cbuffer Params : register(b0)
{
    float2 invTan;          // 1 / m00, 1 / m11: a pixel's direction from its place on the screen
    float depthA, depthB;   // the distance in front of the camera is depthB / (stock depth - depthA)
    float radius, strength, falloffMul, falloffAdd;
    float pixelsPerUnit;    // pixels a unit covers at distance 1
    float maxRadiusPixels, minRadiusPixels, power;
    float viewModelDepth;   // the end of the view model's depth range; 0: no view model this frame
    float depthSign, depthBase;     // stock depth = depthBase + depthSign * buffer value (reversed buffer: 1 - value)
};
Texture2D<float> depthTex : register(t0);
Texture2D<float> aoTex : register(t1);

static const float Pi = 3.14159265;
static const int Slices = 2, Steps = 6;
static const float TangentBias = 0.12;       // radians
static const float MinStepPixels = 1.3;      // the first sample is not on the pixel itself
static const int BlurRadius = 2;
static const float BlurDepthTolerance = 0.03;    // share of the distance within which pixels blur together

int2 Size() { uint w, h; depthTex.GetDimensions(w, h); return int2(w, h); }
int2 OcclusionSize() { uint w, h; aoTex.GetDimensions(w, h); return int2(w, h); }

// the view-space position of a pixel (x right, y up, z away from the camera); ok is false for the sky
// (the far value the buffer is cleared to), the view model and anything else that is not scene surface
float3 ViewPosition(int2 p, out bool ok)
{
    int2 size = Size();
    float raw = depthTex.Load(int3(clamp(p, int2(0, 0), size - 1), 0));
    float d = depthBase + depthSign * raw;
    ok = d > viewModelDepth && d < 1.0;
    // not through d: 1 - raw rounds away the far distances a reversed buffer keeps
    float w = depthB / (depthSign * raw + (depthBase - depthA));
    float2 ndc = float2((p.x + 0.5) / size.x * 2.0 - 1.0, 1.0 - (p.y + 0.5) / size.y * 2.0);
    return float3(ndc * invTan * w, w);
}

bool OnScreen(int2 p) { int2 size = Size(); return all(p >= 0) && all(p < size); }

// the normal from the neighbours, taking on each axis the side that is closer in depth, so that it
// does not bend over the edge of a surface
float3 ViewNormal(int2 p, float3 centre)
{
    bool ok;
    float3 left = ViewPosition(p + int2(-1, 0), ok), right = ViewPosition(p + int2(1, 0), ok);
    float3 up = ViewPosition(p + int2(0, -1), ok), down = ViewPosition(p + int2(0, 1), ok);
    float3 across = abs(right.z - centre.z) < abs(left.z - centre.z) ? right - centre : centre - left;
    float3 upward = abs(up.z - centre.z) < abs(down.z - centre.z) ? up - centre : centre - down;
    return normalize(cross(upward, across));
}

// interleaved gradient noise (Jimenez 2014): a different value per pixel with a regular pattern
float Noise(float2 pixel, float2 offset)
{
    return frac(52.9829189 * frac(dot(pixel + offset, float2(0.06711056, 0.00583715))));
}

// a horizon (as a cosine) turned away from the view direction by TangentBias: a sample has to rise above the
// surface's own plane by that angle to count, which covers the depth buffer's rounding on flat ground
float LowerHorizon(float horizonCos)
{
    return horizonCos * cos(TangentBias) - sqrt(saturate(1.0 - horizonCos * horizonCos)) * sin(TangentBias);
}

float psOcclusion(float4 pos : SV_Position) : SV_Target
{
    int2 p = int2(pos.xy) * 2;           // the picture has half the size: the pixel of the full picture it stands for
    bool ok;
    float3 centre = ViewPosition(p, ok);
    if (!ok) return 1.0;
    float radiusPixels = min(radius * pixelsPerUnit / centre.z, maxRadiusPixels);
    if (radiusPixels < minRadiusPixels) return 1.0;
    float3 normal = ViewNormal(p, centre);
    float3 toCamera = normalize(-centre);
    float rotation = Noise(pos.xy, float2(0, 0)), jitter = Noise(pos.xy, float2(5.588238, 5.588238));
    float2 centrePixel = float2(p) + 0.5;

    float visibility = 0.0, unoccluded = 0.0;      // what the slices see, and what they would see of a surface with nothing in front
    [unroll] for (int slice = 0; slice < Slices; slice++)
    {
        float phi = (slice + rotation) * Pi / Slices;
        float2 direction = float2(cos(phi), sin(phi));
        float3 sliceDirection = float3(direction, 0.0);
        float3 ortho = sliceDirection - dot(sliceDirection, toCamera) * toCamera;
        float3 axis = normalize(cross(ortho, toCamera));
        float3 projected = normal - axis * dot(normal, axis);
        float projectedLength = length(projected);
        float cosNormal = saturate(dot(projected, toCamera) / projectedLength);
        float n = sign(dot(ortho, projected)) * acos(cosNormal);

        // the horizons start at the tangent plane's, the lowest a sample can leave them
        float low0 = cos(n + 0.5 * Pi), low1 = cos(n - 0.5 * Pi);
        float horizon0 = low0, horizon1 = low1;
        float2 screenStep = float2(direction.x, -direction.y);       // the screen's y runs down
        [unroll] for (int step = 0; step < Steps; step++)
        {
            float t = (step + jitter) / Steps;
            float2 offset = screenStep * (t * t * radiusPixels + MinStepPixels);
            bool ok0, ok1;
            int2 sample0 = int2(floor(centrePixel + offset)), sample1 = int2(floor(centrePixel - offset));
            float3 d0 = ViewPosition(sample0, ok0) - centre;
            float3 d1 = ViewPosition(sample1, ok1) - centre;
            ok0 = ok0 && OnScreen(sample0); ok1 = ok1 && OnScreen(sample1);     // nothing is known beyond the picture
            // a sample is a whole pixel, so it is a little off the slice's plane; only what lies in the
            // plane belongs to the slice (without this, a flat wall shows occlusion from the rounding)
            d0 -= axis * dot(d0, axis); d1 -= axis * dot(d1, axis);
            float len0 = max(length(d0), 1e-4), len1 = max(length(d1), 1e-4);
            float w0 = ok0 ? saturate(len0 * falloffMul + falloffAdd) : 0.0;
            float w1 = ok1 ? saturate(len1 * falloffMul + falloffAdd) : 0.0;
            horizon0 = max(horizon0, lerp(low0, LowerHorizon(dot(d0 / len0, toCamera)), w0));
            horizon1 = max(horizon1, lerp(low1, LowerHorizon(dot(d1 / len1, toCamera)), w1));
        }
        float h0 = -acos(horizon1), h1 = acos(horizon0);
        h0 = n + clamp(h0 - n, -0.5 * Pi, 0.5 * Pi);
        h1 = n + clamp(h1 - n, -0.5 * Pi, 0.5 * Pi);
        float arc0 = (cosNormal + 2.0 * h0 * sin(n) - cos(2.0 * h0 - n)) * 0.25;
        float arc1 = (cosNormal + 2.0 * h1 * sin(n) - cos(2.0 * h1 - n)) * 0.25;
        visibility += projectedLength * (arc0 + arc1);
        unoccluded += projectedLength * (cos(n) + n * sin(n));
    }
    return saturate(visibility / unoccluded);
}

// the distance in front of the camera of a pixel of the half-size pictures, and whether it is surface
float PictureDistance(int2 q, out bool ok)
{
    return ViewPosition(clamp(q, int2(0, 0), OcclusionSize() - 1) * 2, ok).z;
}

// a blur along one axis of the half-size picture that does not cross depth edges
float Blur(int2 p, int2 axis)
{
    bool ok;
    float centre = PictureDistance(p, ok);
    if (!ok) return 1.0;
    int2 last = OcclusionSize() - 1;
    float sum = aoTex.Load(int3(p, 0)), weights = 1.0;
    [unroll] for (int i = -BlurRadius; i <= BlurRadius; i++)
    {
        if (i == 0) continue;
        int2 q = p + axis * i;
        float other = PictureDistance(q, ok);
        float w = ok ? saturate(1.0 - abs(other - centre) / (BlurDepthTolerance * centre)) * (1.0 - abs(i) / (BlurRadius + 1.0)) : 0.0;
        sum += w * aoTex.Load(int3(clamp(q, int2(0, 0), last), 0));
        weights += w;
    }
    return sum / weights;
}

float psBlurAcross(float4 pos : SV_Position) : SV_Target { return Blur(int2(pos.xy), int2(1, 0)); }
float psBlurDown(float4 pos : SV_Position) : SV_Target { return Blur(int2(pos.xy), int2(0, 1)); }

// the occlusion at a full-size pixel: its four neighbours in the half-size picture, weighted by distance
// and by how close in depth they are to the pixel, so that occlusion does not spill over an edge
float OcclusionAt(int2 p, float distance)
{
    int2 last = OcclusionSize() - 1;
    float2 at = (float2(p) + 0.5) * 0.5 - 0.5;
    int2 first = int2(floor(at));
    float2 fraction = at - first;
    float sum = 0.0, weights = 0.0;
    [unroll] for (int i = 0; i < 4; i++)
    {
        int2 corner = int2(i & 1, i >> 1);
        int2 q = clamp(first + corner, int2(0, 0), last);
        bool ok;
        float other = PictureDistance(q, ok);
        float w = (corner.x ? fraction.x : 1.0 - fraction.x) * (corner.y ? fraction.y : 1.0 - fraction.y);
        w *= ok ? saturate(1.0 - abs(other - distance) / (BlurDepthTolerance * distance)) + 1e-3 : 0.0;
        sum += w * aoTex.Load(int3(q, 0));
        weights += w;
    }
    return weights > 0.0 ? sum / weights : 1.0;
}

// the picture is multiplied: occlusion is a share of the light, and the back buffer holds gamma-encoded values
float4 psApply(float4 pos : SV_Position) : SV_Target
{
    int2 p = int2(pos.xy);
    bool ok;
    float3 centre = ViewPosition(p, ok);
    float visibility = ok ? OcclusionAt(p, centre.z) : 1.0;
    float factor = lerp(1.0, pow(saturate(visibility), power), strength);
    return float4(pow(factor, 1.0 / 2.2).xxx, 1.0);
}
)hlsl";
    }
};
}
