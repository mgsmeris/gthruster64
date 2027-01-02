// GPU time per pass of a frame (docs/gpu-passes.md): timestamps on the frame's lists where the kind of work changes. The spans
// between them, added up per kind once the GPU is past the frame, are the frame's GPU time and what each pass has of it.
//
// Every list gets a timestamp where it opens and one where it closes, on every frame; those between are written on sampled frames
// only (GpuTimer::Detail). A timestamp is written when the work before it has finished, so work that overlaps on the GPU is counted
// once, to the pass that finishes later, and a list's spans add up to the list's time exactly. Time the GPU sat idle between two
// submissions of a frame is in no span. A parallel run's workers stamp their own lists (PassRecorder), which are added to the frame
// in list order once the run is kept. Included by frame.h.
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace sa12
{
using Microsoft::WRL::ComPtr;

enum class GpuPass : uint8_t
{
    World, StaticProps, Models, Decals, Water, Translucents, ViewModel, Sky,    // the scene, drawn into the back buffer
    Shadows, RenderTargets,                                                     // drawn elsewhere
    PostEffects, Interface,
    SkyCoverage, Occluders, AmbientOcclusion, ToneCurve, AntiAliasing, HdrOutput,   // this renderer's own passes
    FrameGeneration,                                                            // what a generated frame needs of the game's own: motion, picture copies
    Copies,                                                                     // clears, copies and resolves the engine asks for
    Other,                                                                      // not recognised; what a list does before its first draw
    Count
};
constexpr size_t GpuPassCount = size_t(GpuPass::Count);

inline const char* NameOf(GpuPass p)
{
    static const char* const names[GpuPassCount] = { "world", "static props", "models", "decals", "water", "translucents", "view model", "sky", "shadow maps",
        "render targets", "engine post effects", "interface", "sky coverage", "occluder capture", "ambient occlusion", "tone curve", "anti-aliasing", "HDR output",
        "frame generation", "clears and copies", "other" };
    return names[size_t(p)];
}

// ---- which pass a draw belongs to

// What the name of a vertex shader says about the material: the lightmapped shaders draw the world's surfaces, the vertex-lit ones models.
enum class ShaderUse : uint8_t { Unknown, World, Model, VertexLitOrUnlit, Water, Sky };
inline ShaderUse UseOfShader(const char* vertexShader)
{
    static const struct { const char* prefix; ShaderUse use; } known[] = {
        { "lightmapped", ShaderUse::World }, { "world", ShaderUse::World }, { "water", ShaderUse::Water }, { "sky", ShaderUse::Sky },
        { "vertexlit_and_unlit", ShaderUse::VertexLitOrUnlit }, { "skin", ShaderUse::Model }, { "eye", ShaderUse::Model }, { "teeth", ShaderUse::Model },
        { "flesh", ShaderUse::Model } };
    for (const auto& k : known)
        if (!_strnicmp(vertexShader, k.prefix, strlen(k.prefix))) return k.use;
    return ShaderUse::Unknown;
}

// The 3D skybox's view: CSkyboxView::DrawInternal (viewrender.cpp) gives it this near and far plane, no other view of the engine.
// m22, m32, m23: of the projection in Direct3D layout, stock depth (0 near, 1 far).
inline bool IsSkyboxProjection(float m22, float m32, float m23)
{
    constexpr float SkyNear = 2.0f, SkyFar = 1.732050807569f * 32768.0f;       // MAX_TRACE_LENGTH
    constexpr float NearTolerance = 0.001f, FarTolerance = 0.01f;              // shares; the far plane is a small difference in m22
    if (m23 == 0.0f) return false;
    const float a = m22 / m23;                  // depth = a + m32 / distance
    if (a == 0.0f || a == 1.0f) return false;
    const float nearPlane = -m32 / a, farPlane = m32 / (1.0f - a);
    const auto close = [](float v, float want, float tolerance) { return v > want * (1.0f - tolerance) && v < want * (1.0f + tolerance); };
    return close(nearPlane, SkyNear, NearTolerance) && close(farPlane, SkyFar, FarTolerance);
}

struct DrawTraits
{
    enum Projection : uint8_t { Perspective, Orthographic, Identity };
    Projection projection = Perspective;
    bool backBuffer = true;             // the colour target is the back buffer
    bool shadowMap = false;             // it draws into a depth texture that shaders compare against, or with the shadow maps' bias
    bool sceneFinished = false;         // the interface has begun
    bool skyboxView = false;            // IsSkyboxProjection
    bool compressedDepth = false;       // the view model's depth range
    bool staticProp = false;            // marked by the studio renderer
    bool decalOffset = false;           // the decals' depth bias
    bool blended = false;
    bool skinnedVertices = false, normals = false;
    ShaderUse shader = ShaderUse::Unknown;
};
inline GpuPass PassOf(const DrawTraits& d)
{
    if (d.shadowMap) return GpuPass::Shadows;
    if (d.projection == DrawTraits::Identity) return GpuPass::PostEffects;
    if (!d.backBuffer) return GpuPass::RenderTargets;
    if (d.projection == DrawTraits::Orthographic || d.sceneFinished) return GpuPass::Interface;
    if (d.compressedDepth) return GpuPass::ViewModel;
    if (d.skyboxView || d.shader == ShaderUse::Sky) return GpuPass::Sky;
    if (d.staticProp) return GpuPass::StaticProps;
    if (d.decalOffset) return GpuPass::Decals;
    if (d.shader == ShaderUse::Water) return GpuPass::Water;
    if (d.blended) return GpuPass::Translucents;
    if (d.shader == ShaderUse::World) return GpuPass::World;
    if (d.skinnedVertices || d.shader == ShaderUse::Model || (d.shader == ShaderUse::VertexLitOrUnlit && d.normals)) return GpuPass::Models;
    return GpuPass::Other;
}

// ---- the timestamps

// Added up over the sampled frames since the device was made.
struct GpuPassTotals
{
    uint64_t ticks[GpuPassCount] = {}, draws[GpuPassCount] = {};
    uint64_t frames = 0;                // frames the two above are of
    uint64_t shaded[GpuPassCount] = {}; // pixel shader invocations
    uint64_t shadedFrames = 0;          // frames `shaded` is of
    uint64_t truncated = 0;             // lists that ran out of timestamps: the rest of each is in Other, or in nothing
};

struct PassMark { uint32_t stamp; GpuPass pass; };      // pass Count: the list's end

class PassRecorder;

// The query heaps, the marks of the frames in flight and the totals. The render thread's, but for Claim.
class GpuTimer
{
public:
    static constexpr UINT Slots = 3;                    // Frame::Frames
    static constexpr uint32_t StampsPerFrame = 2048, StampsPerBlock = 32, NoBlock = ~0u;
    enum class Detail { Lists, Passes, Shading };       // Shading: also counts the pixels shaded, and its times go to no pass
    // Every which frame has its passes timed, and every which its pixels counted; 0: none.
    uint32_t passesEvery = 8, shadingEvery = 64;

    struct FrameTime { uint64_t ticks = 0; bool valid = false; };

    // False: the device cannot time (or has no memory for it), and nothing below records anything.
    bool Make(ID3D12Device* dev, ID3D12CommandQueue* queue)
    {
        Release();
        UINT64 f = 0;
        if (FAILED(queue->GetTimestampFrequency(&f)) || !f) return false;
        const D3D12_QUERY_HEAP_DESC sd{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Slots * StampsPerFrame, 0 };
        const D3D12_QUERY_HEAP_DESC pd{ D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, Slots * StampsPerFrame, 0 };
        if (FAILED(dev->CreateQueryHeap(&sd, IID_PPV_ARGS(&stamps))) || !MakeReadback(dev, StampBytes, stampReadback)) { Release(); return false; }
        if (FAILED(dev->CreateQueryHeap(&pd, IID_PPV_ARGS(&statistics))) || !MakeReadback(dev, StatisticsBytes, statisticsReadback))
        {
            statistics.Reset(); statisticsReadback.Reset();
        }
        frequency = f;
        return true;
    }
    void Release()
    {
        stamps.Reset(); statistics.Reset(); stampReadback.Reset(); statisticsReadback.Reset();
        for (FrameMarks& f : frames) f = FrameMarks{};
        claimed.store(0, std::memory_order_relaxed);
        detail = Detail::Lists;
        frequency = 0;
    }
    uint64_t Frequency() const { return frequency; }

    // A new frame starts in slot `s`; the GPU is past the frame the slot held, whose time is returned.
    FrameTime Begin(UINT s, uint64_t frameNumber, bool deviceAlive)
    {
        const FrameTime t = deviceAlive ? Read(s) : FrameTime{};
        slot = s;
        frames[s].marks.clear();
        memset(frames[s].draws, 0, sizeof frames[s].draws);
        frames[s].resolved = false;
        claimed.store(0, std::memory_order_relaxed);
        const auto due = [frameNumber](uint32_t every) { return every && frameNumber % every == 0; };
        detail = statistics && due(shadingEvery) ? Detail::Shading : due(passesEvery) ? Detail::Passes : Detail::Lists;
        frames[s].detail = detail;
        return t;
    }
    // The frame being recorded is not submitted whole: none of it is read.
    void DropFrame() { frames[slot].marks.clear(); }
    // At the end of the frame's last list, after its marks were added.
    void Resolve(ID3D12GraphicsCommandList* l)
    {
        FrameMarks& f = frames[slot];
        if (!frequency || f.marks.empty()) return;
        for (size_t i = 0; i < f.marks.size();)
        {
            size_t end = i + 1;
            while (end < f.marks.size() && f.marks[end].stamp == f.marks[end - 1].stamp + 1) end++;
            const uint32_t first = f.marks[i].stamp;
            l->ResolveQueryData(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, UINT(end - i), stampReadback.Get(), UINT64(first) * StampBytes);
            i = end;
        }
        if (f.detail == Detail::Shading)
            for (const PassMark& m : f.marks)
                if (m.pass != GpuPass::Count)
                    l->ResolveQueryData(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, m.stamp, 1, statisticsReadback.Get(), UINT64(m.stamp) * StatisticsBytes);
        f.resolved = true;
    }

    GpuPassTotals totals;

private:
    friend class PassRecorder;
    static constexpr UINT StampBytes = sizeof(uint64_t), StatisticsBytes = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
    struct FrameMarks
    {
        std::vector<PassMark> marks;            // of the frame's lists, in the order they are submitted
        uint32_t draws[GpuPassCount] = {};
        Detail detail = Detail::Lists;
        bool resolved = false;
    };
    ComPtr<ID3D12QueryHeap> stamps, statistics;
    ComPtr<ID3D12Resource> stampReadback, statisticsReadback;
    FrameMarks frames[Slots];
    std::atomic<uint32_t> claimed{ 0 };         // of the frame's timestamps, by any recording thread
    UINT slot = 0;
    Detail detail = Detail::Lists;
    uint64_t frequency = 0;

    static bool MakeReadback(ID3D12Device* dev, UINT bytesPerStamp, ComPtr<ID3D12Resource>& out)
    {
        const D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
        const D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, UINT64(Slots) * StampsPerFrame * bytesPerStamp, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                                      D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
        return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&out)));
    }

    // The first of StampsPerBlock timestamps of the frame, for one recording thread.
    uint32_t Claim()
    {
        const uint32_t at = claimed.fetch_add(StampsPerBlock, std::memory_order_relaxed);
        return at + StampsPerBlock <= StampsPerFrame ? slot * StampsPerFrame + at : NoBlock;
    }

    FrameTime Read(UINT s)
    {
        const FrameMarks& f = frames[s];
        FrameTime time;
        if (!f.resolved || f.marks.empty()) return time;
        const SIZE_T first = SIZE_T(s) * StampsPerFrame;
        const D3D12_RANGE range{ first * StampBytes, (first + StampsPerFrame) * StampBytes }, none{ 0, 0 };
        void* mapped = nullptr;
        if (FAILED(stampReadback->Map(0, &range, &mapped))) return time;
        const uint64_t* at = static_cast<const uint64_t*>(mapped);
        uint64_t ticks[GpuPassCount] = {};
        bool sane = true;
        for (size_t i = 0; i + 1 < f.marks.size() && sane; i++)
        {
            if (f.marks[i].pass == GpuPass::Count) continue;
            const uint64_t from = at[f.marks[i].stamp], to = at[f.marks[i + 1].stamp];
            sane = to >= from;
            ticks[size_t(f.marks[i].pass)] += to - from;
            time.ticks += to - from;
        }
        stampReadback->Unmap(0, &none);
        time.valid = sane && time.ticks < frequency;    // a second or more of GPU work is a bad read, not a frame
        if (!time.valid) return time;
        if (f.detail == Detail::Passes)
        {
            for (size_t p = 0; p < GpuPassCount; p++) { totals.ticks[p] += ticks[p]; totals.draws[p] += f.draws[p]; }
            totals.frames++;
        }
        else if (f.detail == Detail::Shading) ReadShading(f, first);
        return time;
    }
    void ReadShading(const FrameMarks& f, SIZE_T first)
    {
        const D3D12_RANGE range{ first * StatisticsBytes, (first + StampsPerFrame) * StatisticsBytes }, none{ 0, 0 };
        void* mapped = nullptr;
        if (FAILED(statisticsReadback->Map(0, &range, &mapped))) return;
        const auto* at = static_cast<const D3D12_QUERY_DATA_PIPELINE_STATISTICS*>(mapped);
        for (const PassMark& m : f.marks)
            if (m.pass != GpuPass::Count) totals.shaded[size_t(m.pass)] += at[m.stamp].PSInvocations;
        statisticsReadback->Unmap(0, &none);
        totals.shadedFrames++;
    }
};

// One recording thread's marks on its open list: the render thread's (Frame) or a worker's (Renderer).
class PassRecorder
{
public:
    // A list was opened. It is in pass Other until a draw or a pass says otherwise.
    void Open(GpuTimer& t, ID3D12GraphicsCommandList* l)
    {
        Drop();
        if (!t.frequency) return;
        timer = &t;
        detail = t.detail;
        if (!TakeBlock()) { truncated = true; return; }
        current = GpuPass::Other;
        Stamp(l, current);
    }
    // The passes of this list are told apart (a sampled frame).
    bool Detailed() const { return Timing() && detail != GpuTimer::Detail::Lists; }
    // What is recorded from here on belongs to `p`.
    void Enter(ID3D12GraphicsCommandList* l, GpuPass p)
    {
        if (p == current || !Detailed() || truncated) return;
        // the last two are kept: one for the change to Other, one for the end of the list
        if (left <= Kept && !TakeBlock()) { truncated = true; p = GpuPass::Other; }
        EndSpan(l);
        current = p;
        Stamp(l, p);
    }
    void CountDraw() { draws[size_t(current)]++; }
    // Before the list is closed.
    void Close(ID3D12GraphicsCommandList* l)
    {
        if (!Timing()) return;
        EndSpan(l);
        Stamp(l, GpuPass::Count);
    }
    // The list's marks join the frame's: it is submitted after every list whose marks were added before.
    void AddTo(GpuTimer& t)
    {
        GpuTimer::FrameMarks& f = t.frames[t.slot];
        f.marks.insert(f.marks.end(), marks.begin(), marks.end());
        for (size_t p = 0; p < GpuPassCount; p++) f.draws[p] += draws[p];
        t.totals.truncated += truncated;
        Drop();
    }
    // The list is not submitted.
    void Drop()
    {
        marks.clear();
        memset(draws, 0, sizeof draws);
        left = 0; truncated = false;
        timer = nullptr;
    }

private:
    static constexpr uint32_t Kept = 2;
    GpuTimer* timer = nullptr;
    GpuTimer::Detail detail = GpuTimer::Detail::Lists;
    std::vector<PassMark> marks;
    uint32_t draws[GpuPassCount] = {};
    uint32_t next = 0, left = 0;                // the thread's block of timestamps
    GpuPass current = GpuPass::Other;
    bool truncated = false;

    bool Timing() const { return !marks.empty(); }
    bool TakeBlock()
    {
        const uint32_t block = timer->Claim();
        if (block == GpuTimer::NoBlock) return false;
        next = block; left = GpuTimer::StampsPerBlock;
        return true;
    }
    void Stamp(ID3D12GraphicsCommandList* l, GpuPass p)
    {
        l->EndQuery(timer->stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, next);
        if (detail == GpuTimer::Detail::Shading && p != GpuPass::Count) l->BeginQuery(timer->statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, next);
        marks.push_back({ next, p });
        next++; left--;
    }
    void EndSpan(ID3D12GraphicsCommandList* l)
    {
        if (detail == GpuTimer::Detail::Shading) l->EndQuery(timer->statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, marks.back().stamp);
    }
};

// The log's line for what `now` has over `before`: each pass's milliseconds, draws and pixels shaded per pixel of the screen.
inline std::string DescribePasses(const GpuPassTotals& now, const GpuPassTotals& before, uint64_t frequency, uint64_t screenPixels)
{
    const uint64_t frames = now.frames - before.frames, shadedFrames = now.shadedFrames - before.shadedFrames;
    if (!frames || !frequency || !screenPixels) return {};
    char part[160];
    snprintf(part, sizeof part, "GPU passes over %llu sampled frames (ms, draws, pixels shaded per screen pixel):", static_cast<unsigned long long>(frames));
    std::string line = part;
    double sum = 0;
    for (size_t p = 0; p < GpuPassCount; p++)
    {
        const double ms = double(now.ticks[p] - before.ticks[p]) * 1000.0 / double(frequency) / double(frames);
        const double draws = double(now.draws[p] - before.draws[p]) / double(frames);
        const double shaded = shadedFrames ? double(now.shaded[p] - before.shaded[p]) / double(shadedFrames) / double(screenPixels) : 0.0;
        sum += ms;
        constexpr double ShownMs = 0.005;
        if (ms < ShownMs && draws == 0.0) continue;
        snprintf(part, sizeof part, " %s %.2f/%.0f/%.2f,", NameOf(GpuPass(p)), ms, draws, shaded);
        line += part;
    }
    snprintf(part, sizeof part, " all %.2f ms", sum);
    line += part;
    if (now.truncated != before.truncated)
    {
        snprintf(part, sizeof part, "; %llu lists had too many changes", static_cast<unsigned long long>(now.truncated - before.truncated));
        line += part;
    }
    return line;
}
}   // namespace sa12
