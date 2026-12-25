// Pixels of the 3D skybox that the main view covers are not shaded (gfx_sky_coverage, docs/skybox-coverage.md).
//
// The engine draws the 3D skybox first, clears the depth buffer and draws the main view over it: wherever the main view has a wall,
// the skybox's pixels are lost. From the skybox's first draw on the frame's lists are held back (Frame::BeginHold). Once the main
// view's world is recorded, a list is made that goes to the GPU before the skybox: it draws that world again, depth only, at the near
// plane's depth. The skybox's depth test then rejects its pixels there. No draw of the game is left out, changed or moved.
//
// Why the picture stays the same. A draw is taken as cover only when it comes after a clear of the whole depth buffer that follows
// the skybox, and overwrites every pixel it passes on: opaque, no alpha or stencil test, no discard, its own depth from the
// rasteriser, nearer-or-equal. Such a draw covers a pixel, or fails the test there because an earlier draw since the clear wrote a
// nearer depth. When that one overwrote the colour too, nothing of the skybox is left in the pixel either way. When it did not (a
// blended or colourless depth write), its whole area is taken out of the cover again, in a second round at the far plane's depth.
// What the skybox would have left in a covered pixel can so be seen only by something that reads the picture or the depth buffer
// before the covering draw: each of those ends the hold, with the draws taken until then. The hold ends with none, and the frame is
// drawn as ever, when a draw before the clear uses the stencil or lends the depth buffer to another target.
//
// The game counts the pixels of sprites and of the sun against the skybox's depth, at the end of its view. The area of each draw that
// is counted is taken out of the cover as well: there the skybox is drawn whole, and the count is what it would be.
//
// Destination alpha is part of the pixel: once a draw of the skybox writes it, only draws that write it too overwrite a pixel.
//
// Included by draw.h.
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "frame.h"

namespace sa12
{
// What the API knows of a draw, for the coverage. None set: not asked.
enum CoverageTraits : uint8_t
{
    CoverageSceneColor = 1,     // the back buffer (or the scene's stand-in for it) is the only colour target
    CoverageSceneDepth = 2,     // its depth buffer is the depth target
    CoverageSkyView = 4,        // the 3D skybox's projection
    CoverageWorldPlace = 8,     // the identity model matrix, and no static prop
    CoverageModel = 16,         // a static prop or a skinned mesh: the world is drawn
    CoverageCounted = 32        // an occlusion query counts its pixels
};

// Whether a pixel shader can discard: its Shader Model 5 bytecode has the instruction. True when the code cannot be read.
inline bool ShaderDiscards(const std::vector<uint8_t>& dxbc)
{
    constexpr uint32_t OpcodeMask = 0x7FF, OpDiscard = 13, OpCustomData = 53, LengthShift = 24, LengthMask = 0x7F;
    constexpr size_t ChunkCountAt = 28, ChunkOffsetsAt = 32;
    const auto word = [&](size_t at) { uint32_t w = 0; memcpy(&w, dxbc.data() + at, sizeof w); return w; };
    if (dxbc.size() < ChunkOffsetsAt || memcmp(dxbc.data(), "DXBC", 4)) return true;
    const uint32_t chunks = word(ChunkCountAt);
    if (chunks > (dxbc.size() - ChunkOffsetsAt) / 4) return true;
    for (uint32_t c = 0; c < chunks; c++)
    {
        const size_t chunk = word(ChunkOffsetsAt + 4 * size_t(c));
        if (chunk + 16 > dxbc.size()) return true;
        if (memcmp(dxbc.data() + chunk, "SHEX", 4) && memcmp(dxbc.data() + chunk, "SHDR", 4)) continue;
        // version and the length in words (with these two), then the instructions
        const size_t begin = chunk + 8, words = word(begin + 4);
        if (words < 2 || words > (dxbc.size() - begin) / 4) return true;
        for (size_t i = 2; i < words;)
        {
            const uint32_t token = word(begin + 4 * i), opcode = token & OpcodeMask;
            if (opcode == OpDiscard) return true;
            if (opcode == OpCustomData && i + 1 >= words) return true;
            const size_t length = opcode == OpCustomData ? word(begin + 4 * (i + 1)) : token >> LengthShift & LengthMask;
            if (!length) return true;
            i += length;
        }
        return false;
    }
    return true;
}

// The render thread's coverage of the frame (its hold's owner), or what a parallel run's worker notes for it in its slice.
class SkyCoverage final : public HoldOwner
{
public:
    // Off: no skybox yet. Sky: held, the depth buffer not cleared since. Main: cleared; draws are taken. Done: nothing more this frame.
    enum class Phase : uint8_t { Off, Sky, Main, Done };
    // A draw of the front list: what it needs of the draw it repeats.
    struct Draw
    {
        ID3D12PipelineState* pso = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS vertexRegisters = 0, fixedRegisters = 0;
        D3D12_VERTEX_BUFFER_VIEW vb[5]{};
        D3D12_INDEX_BUFFER_VIEW ib{};
        D3D12_VIEWPORT viewport{};
        D3D12_RECT scissor{};
        D3D12_PRIMITIVE_TOPOLOGY topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        uint32_t firstPrim = 0, primCount = 0;      // its index ranges
        bool indexed = false;
        bool covers = true;                         // false: its area is taken out of the cover
    };
    // Index or vertex ranges, as CPrimList has them (which the SDK declares after this header's users).
    struct Range { uint32_t first, count; };

    static constexpr size_t MostDraws = 1024;       // of the front list; the hold ends there

    bool enabled = false;                           // gfx_sky_coverage
    // since the device was made
    uint64_t skies = 0, masked = 0, coverDraws = 0, takenOut = 0;
    std::string lastWhy;                            // what ended the last hold

    Phase At() const { return phase; }
    bool Watching() const { return phase != Phase::Done; }
    void StartFrame() { Clear(); phase = enabled ? Phase::Off : Phase::Done; }

    // ---- the render thread's
    void Begin(Frame& f, ID3D12RootSignature* rootSignature)
    {
        frame = &f; root = rootSignature;
        Clear();
        skies++;
        phase = f.BeginHold(*this) ? Phase::Sky : Phase::Done;
    }
    // The whole depth buffer was cleared: what the skybox left there is gone.
    void DepthCleared() { if (phase == Phase::Sky) phase = Phase::Main; }

    // ---- a worker's
    void StartSlice(const SkyCoverage& home)
    {
        Clear();
        phase = home.phase; skyWritesAlpha = home.skyWritesAlpha;
    }
    // ---- the render thread's, once the run's lists are to be submitted. Begin first when a kept slice has SkyDrawn.
    bool SkyDrawn() const { return skyDrawn; }
    // The slice's notes join, in slice order.
    void Adopt(const SkyCoverage& slice)
    {
        if (phase == Phase::Done || endWhy) return;
        skyWritesAlpha = skyWritesAlpha || slice.skyWritesAlpha;
        const uint32_t base = uint32_t(ranges.size());
        ranges.insert(ranges.end(), slice.ranges.begin(), slice.ranges.end());
        for (Draw d : slice.draws)
        {
            d.firstPrim += base;
            draws.push_back(d);
        }
        dsv = slice.draws.empty() ? dsv : slice.dsv;
        hasCover = hasCover || slice.hasCover;
        endWhy = slice.endWhy ? slice.endWhy : draws.size() >= MostDraws ? "enough draws" : nullptr;
    }
    // The hold is to end, for this reason.
    const char* Ended() const { return endWhy; }

    // ---- both, for each draw
    void SkyDraw(uint8_t traits, bool writesAlpha, bool stencil)
    {
        if (!(traits & (CoverageSceneColor | CoverageSceneDepth))) return;
        skyDrawn = skyDrawn || (traits & CoverageSkyView);
        skyWritesAlpha = skyWritesAlpha || ((traits & CoverageSceneColor) && writesAlpha);
        if ((traits & CoverageSceneDepth) && !(traits & CoverageSceneColor)) End("the depth buffer was used by another target");
        else if (stencil && (traits & CoverageSceneDepth)) End("the skybox uses the stencil");
    }
    bool SkyWritesAlpha() const { return skyWritesAlpha; }
    bool HasCover() const { return hasCover; }
    bool Full() const { return draws.size() >= MostDraws; }
    void End(const char* why) { if (!endWhy) endWhy = why; }
    template <class PrimList>
    void Add(Draw d, D3D12_CPU_DESCRIPTOR_HANDLE depth, bool reversedDepth, const PrimList* lists, int n)
    {
        const float at = ToBufferDepth(d.covers ? 0.0f : StockFarDepth, reversedDepth);
        d.viewport.MinDepth = d.viewport.MaxDepth = at;
        d.firstPrim = uint32_t(ranges.size()); d.primCount = uint32_t(n);
        for (int i = 0; i < n; i++) ranges.push_back({ uint32_t(lists[i].m_FirstIndex), uint32_t((std::max)(int(lists[i].m_NumIndices), 0)) });
        dsv = depth;
        hasCover = hasCover || d.covers;
        draws.push_back(d);
    }

    // The pipelines a thread was given, by key (Renderer::CoveragePipeline).
    std::unordered_map<uint64_t, ID3D12PipelineState*> pipelines;     // null: it could not be made
    std::unordered_map<uint64_t, bool> discards;    // by the pixel shader's id
    uint64_t pipelineEpoch = 0;

    // The device goes.
    void Release()
    {
        Clear();
        phase = Phase::Done;
        list.Reset();
        for (auto& a : alloc) a.Reset();
        allocFrame = ~0ull;
        pipelines.clear(); discards.clear();
    }

private:
    Frame* frame = nullptr;
    ID3D12RootSignature* root = nullptr;
    Phase phase = Phase::Done;
    bool skyDrawn = false, skyWritesAlpha = false, hasCover = false;
    const char* endWhy = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    std::vector<Draw> draws;
    std::vector<Range> ranges;
    ComPtr<ID3D12CommandAllocator> alloc[Frame::Frames];    // the front lists', by frame slot
    ComPtr<ID3D12GraphicsCommandList> list;
    uint64_t allocFrame = ~0ull;                            // the frame the slot's allocator was started over for
    PassRecorder marks;

    void Clear()
    {
        draws.clear(); ranges.clear();
        skyDrawn = skyWritesAlpha = hasCover = false;
        endWhy = nullptr;
    }

    bool OpenList()
    {
        ComPtr<ID3D12CommandAllocator>& a = alloc[frame->slot];
        if (!a && FAILED(frame->dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
        if (allocFrame != frame->presents) { a->Reset(); allocFrame = frame->presents; }    // the GPU is past the slot's last frame
        if (list) return SUCCEEDED(list->Reset(a.Get(), nullptr));
        return SUCCEEDED(frame->dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&list)));
    }
    ID3D12CommandList* RecordFront(const char* why) override
    {
        phase = Phase::Done;
        lastWhy = why;
        if (!hasCover || !OpenList()) return nullptr;
        ID3D12GraphicsCommandList* l = list.Get();
        marks.Open(frame->timer, l);
        marks.Enter(l, GpuPass::SkyCoverage);
        l->SetGraphicsRootSignature(root);
        l->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
        RecordRound(l, true);
        RecordRound(l, false);
        marks.Close(l);
        marks.AddTo(frame->timer);
        if (FAILED(l->Close())) { list.Reset(); return nullptr; }
        masked++;
        return l;
    }
    // The covering draws, or those whose area is taken out again.
    void RecordRound(ID3D12GraphicsCommandList* l, bool covers)
    {
        const Draw* last = nullptr;
        for (const Draw& d : draws)
        {
            if (d.covers != covers) continue;
            const auto differs = [&](const auto Draw::* part) { return !last || memcmp(&(last->*part), &(d.*part), sizeof(d.*part)) != 0; };
            if (differs(&Draw::pso)) l->SetPipelineState(d.pso);
            if (differs(&Draw::viewport)) l->RSSetViewports(1, &d.viewport);
            if (differs(&Draw::scissor)) l->RSSetScissorRects(1, &d.scissor);
            if (differs(&Draw::vertexRegisters)) l->SetGraphicsRootConstantBufferView(0, d.vertexRegisters);
            if (differs(&Draw::fixedRegisters)) l->SetGraphicsRootConstantBufferView(2, d.fixedRegisters);
            if (differs(&Draw::vb)) l->IASetVertexBuffers(0, 5, d.vb);
            if (differs(&Draw::topo)) l->IASetPrimitiveTopology(d.topo);
            if (d.indexed && differs(&Draw::ib)) l->IASetIndexBuffer(&d.ib);
            last = &d;
            marks.CountDraw();
            (covers ? coverDraws : takenOut)++;
            for (uint32_t i = 0; i < d.primCount; i++)
            {
                const Range& r = ranges[d.firstPrim + i];
                if (!r.count) continue;
                if (d.indexed) l->DrawIndexedInstanced(r.count, 1, r.first, 0, 0);
                else l->DrawInstanced(r.count, 1, r.first, 0);
            }
        }
    }
};
}   // namespace sa12
