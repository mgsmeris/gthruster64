// Pixels of the 3D skybox that the main view covers are not shaded (gfx_sky_coverage, docs/skybox-coverage.md).
//
// The engine draws the 3D skybox first, clears the depth buffer and draws the main view over it: wherever the main view has a wall,
// the skybox's pixels are lost. From the skybox's first draw on the frame's lists are held back (Frame::BeginHold). Once the main
// view's world is recorded, a list is made that goes to the GPU before the skybox: it finds the pixels that world covers and gives them
// the near plane's depth. The skybox's depth test then rejects its pixels there. No draw of the game is left out, changed or moved.
//
// Why the picture stays the same. A draw is taken as cover only when it comes after a clear of the whole depth buffer that follows
// the skybox, and overwrites every pixel it passes on: opaque, no alpha or stencil test, no discard, its own depth from the
// rasteriser, nearer-or-equal. Such a draw covers a pixel, or fails the test there because an earlier draw since the clear wrote a
// nearer depth. When that one overwrote the colour too, nothing of the skybox is left in the pixel either way. When it did not (a
// blended or colourless depth write), the skybox shows. So the front list first draws those writers at their own depth; the covering
// draws then mark, in the stencil, each sample where they are not behind one. The game draws one such writer in every frame, right
// after the clear: the map's sky brushes (engine/writez), which reach behind nearly every wall. The list needs the depth buffer
// cleared and the stencil zero before the skybox, and leaves both so where nothing covers; without that there is no hold.
// What the skybox would have left in a covered pixel can so be seen only by something that reads the picture or the depth buffer
// before the covering draw: each of those ends the hold, with the draws taken until then. The hold ends with none, and the frame is
// drawn as ever, when a draw before the clear uses the stencil or lends the depth buffer to another target.
//
// The game counts the pixels of sprites and of the sun against the skybox's depth, at the end of its view. The area of each draw that
// is counted is taken out of the cover again, whatever its depth: there the skybox is drawn whole, and the count is what it would be.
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
    // What a draw of the front list is for, in the order of the rounds: a depth of the main view that leaves the skybox's colour, a
    // cover, or an area where nothing is to cover.
    enum class Part : uint8_t { Depth, Cover, Uncover };
    // A screen-filling triangle without inputs, and its root signature (Renderer::MakeBlit).
    struct Triangle { ID3D12RootSignature* root; const std::vector<uint8_t>* vs; UINT constants; };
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
        Part part = Part::Cover;
    };
    // Index or vertex ranges, as CPrimList has them (which the SDK declares after this header's users).
    struct Range { uint32_t first, count; };

    static constexpr size_t MostDraws = 1024;       // of the front list; the hold ends there
    static constexpr UINT CoveredStencil = 1;       // what a covering draw marks

    bool enabled = false;                           // gfx_sky_coverage
    // since the device was made
    uint64_t skies = 0, masked = 0, coverDraws = 0, takenOut = 0;
    uint64_t madeLate = 0;                          // pipelines of the marks that Prepare had not made
    std::string lastWhy;                            // what ended the last hold

    Phase At() const { return phase; }
    bool Watching() const { return phase != Phase::Done; }
    void StartFrame() { Clear(); phase = enabled ? Phase::Off : Phase::Done; depthFar = stencilZero = false; }

    // ---- the render thread's
    // Makes the pipeline a mask needs over a depth buffer of this kind, ahead of the first one.
    void Prepare(ID3D12Device* dev, const Triangle& screenTriangle, DXGI_FORMAT depthFormat, UINT samples)
    {
        if (screenTriangle.root) MakeNearPipeline(dev, screenTriangle, depthFormat, samples);
    }
    void Begin(Frame& f, ID3D12RootSignature* rootSignature, const Triangle& screenTriangle)
    {
        frame = &f; root = rootSignature; triangle = screenTriangle;
        Clear();
        skies++;
        const bool ready = depthFar && stencilZero && triangle.root;
        if (!ready) lastWhy = triangle.root ? "the depth and stencil buffer was not clear before the skybox" : "no screen triangle";
        phase = ready && f.BeginHold(*this) ? Phase::Sky : Phase::Done;
    }
    // The scene's whole depth buffer, or its stencil, was cleared. After the skybox: what it left there is gone.
    void Cleared(bool depth, bool stencil)
    {
        if (phase == Phase::Off) { depthFar = depthFar || depth; stencilZero = stencilZero || stencil; }
        else if (phase == Phase::Sky && depth) phase = Phase::Main;
    }
    // Something was drawn into it before the skybox.
    void Dirtied(bool depth, bool stencil) { depthFar = depthFar && !depth; stencilZero = stencilZero && !stencil; }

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
        if (!slice.draws.empty()) { dsv = slice.dsv; dsvFormat = slice.dsvFormat; dsvSamples = slice.dsvSamples; }
        hasCover = hasCover || slice.hasCover;
        endWhy = slice.endWhy ? slice.endWhy : draws.size() >= MostDraws ? "enough draws" : nullptr;
    }
    // The hold is to end, for this reason.
    const char* Ended() const { return endWhy; }

    // ---- both, for each draw
    void SkyDraw(uint8_t traits, bool writesAlpha, bool writesDepth, bool stencil)
    {
        if (!(traits & (CoverageSceneColor | CoverageSceneDepth))) return;
        if (phase == Phase::Off && !skyDrawn && !(traits & CoverageSkyView) && (traits & CoverageSceneDepth) && writesDepth) End("depth was drawn before the skybox");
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
    void Add(Draw d, D3D12_CPU_DESCRIPTOR_HANDLE depth, DXGI_FORMAT format, UINT samples, const PrimList* lists, int n)
    {
        if (d.part == Part::Uncover) d.viewport.MinDepth = d.viewport.MaxDepth = ToBufferDepth(StockFarDepth, IsReversedDepth(format));
        d.firstPrim = uint32_t(ranges.size()); d.primCount = uint32_t(n);
        for (int i = 0; i < n; i++) ranges.push_back({ uint32_t(lists[i].m_FirstIndex), uint32_t((std::max)(int(lists[i].m_NumIndices), 0)) });
        dsv = depth; dsvFormat = format; dsvSamples = samples;
        hasCover = hasCover || d.part == Part::Cover;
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
        nearPipelines.clear();
        triangle = {};
    }

private:
    Frame* frame = nullptr;
    ID3D12RootSignature* root = nullptr;
    Triangle triangle{};
    bool depthFar = false, stencilZero = false;     // the scene's buffer, before the skybox
    Phase phase = Phase::Done;
    bool skyDrawn = false, skyWritesAlpha = false, hasCover = false;
    const char* endWhy = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
    UINT dsvSamples = 1;
    std::vector<Draw> draws;
    std::vector<Range> ranges;
    ComPtr<ID3D12CommandAllocator> alloc[Frame::Frames];    // the front lists', by frame slot
    ComPtr<ID3D12GraphicsCommandList> list;
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> nearPipelines;    // NearPipeline's, by format and samples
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
        ID3D12PipelineState* const toNear = hasCover ? NearPipeline() : nullptr;
        if (!toNear || !OpenList()) return nullptr;
        ID3D12GraphicsCommandList* l = list.Get();
        marks.Open(frame->timer, l);
        marks.Enter(l, GpuPass::SkyCoverage);
        l->SetGraphicsRootSignature(root);
        l->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
        l->OMSetStencilRef(CoveredStencil);
        RecordRound(l, Part::Depth);
        RecordRound(l, Part::Cover);
        l->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, ToBufferDepth(StockFarDepth, IsReversedDepth(dsvFormat)), 0, 0, nullptr);
        MarksToNear(l, toNear);
        l->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_STENCIL, 0.0f, 0, 0, nullptr);
        l->SetGraphicsRootSignature(root);
        RecordRound(l, Part::Uncover);
        marks.Close(l);
        marks.AddTo(frame->timer);
        if (FAILED(l->Close())) { list.Reset(); return nullptr; }
        masked++;
        return l;
    }
    // The near plane's depth in every sample a covering draw marked.
    void MarksToNear(ID3D12GraphicsCommandList* l, ID3D12PipelineState* toNear)
    {
        constexpr float WholeTarget = float(D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION);
        const float nearDepth = ToBufferDepth(0.0f, IsReversedDepth(dsvFormat));
        const D3D12_VIEWPORT viewport{ 0, 0, WholeTarget, WholeTarget, nearDepth, nearDepth };
        const D3D12_RECT scissor{ 0, 0, LONG(WholeTarget), LONG(WholeTarget) };
        l->SetGraphicsRootSignature(triangle.root);
        const std::vector<uint32_t> unused(triangle.constants);
        l->SetGraphicsRoot32BitConstants(0, triangle.constants, unused.data(), 0);
        l->SetPipelineState(toNear);
        l->RSSetViewports(1, &viewport);
        l->RSSetScissorRects(1, &scissor);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        marks.CountDraw();
        l->DrawInstanced(3, 1, 0, 0);
    }
    // Null when it cannot be made (a depth buffer without stencil).
    ID3D12PipelineState* NearPipeline()
    {
        const auto at = nearPipelines.find(NearKey(dsvFormat, dsvSamples));
        if (at != nearPipelines.end() && at->second) return at->second.Get();
        madeLate++;
        return MakeNearPipeline(frame->dev.Get(), triangle, dsvFormat, dsvSamples);
    }
    static uint64_t NearKey(DXGI_FORMAT format, UINT samples) { return uint64_t(format) << 32 | samples; }
    ID3D12PipelineState* MakeNearPipeline(ID3D12Device* dev, const Triangle& screen, DXGI_FORMAT format, UINT samples)
    {
        ComPtr<ID3D12PipelineState>& made = nearPipelines[NearKey(format, samples)];
        if (made) return made.Get();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = screen.root;
        d.VS = { screen.vs->data(), screen.vs->size() };
        d.SampleMask = ~0u;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.DepthStencilState.DepthEnable = d.DepthStencilState.StencilEnable = TRUE;
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        d.DepthStencilState.StencilReadMask = 0xFF;
        d.DepthStencilState.FrontFace = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_EQUAL };
        d.DepthStencilState.BackFace = d.DepthStencilState.FrontFace;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.DSVFormat = format;
        d.SampleDesc.Count = samples;
        if (FAILED(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&made)))) lastWhy = "the pipeline of the marks was not made";
        return made.Get();
    }
    void RecordRound(ID3D12GraphicsCommandList* l, Part part)
    {
        const Draw* last = nullptr;
        for (const Draw& d : draws)
        {
            if (d.part != part) continue;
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
            (part == Part::Cover ? coverDraws : takenOut)++;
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
