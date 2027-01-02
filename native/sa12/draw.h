// Draws of the D3D12 shader API: root signature, descriptor rings, pipeline cache, uploads and
// the per-draw commit of snapshot, shaders, constants and vertex streams. Included by
// shaderapi12.cpp after shadow.h, frame.h, shaders.h, dynamic.h and mesh.h.
#pragma once
#include <d3d12.h>
#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "aa.h"
#include "proftime.h"
#include "depth.h"
#include "msaa.h"
#include "render_scale.h"
#include "sharpen.h"
#include "ssao.h"
#include "taa.h"
#include "tonemap.h"
#include "quality.h"
#include "parallel.h"
#include "instancing.h"
#include "group_tally.h"
#include "occluders.h"
#include "sky_coverage.h"

namespace sa12
{
// Textures of a draw: 16 pixel samplers, then 4 vertex samplers, as shader-visible descriptors
// (each texture keeps its own views in the heap; each sampler state exists once).
struct TextureSet
{
    D3D12_GPU_DESCRIPTOR_HANDLE srv[20] = {};   // ptr 0: nothing bound
    D3D12_GPU_DESCRIPTOR_HANDLE smp[20] = {};
    uint8_t type[20] = {};                      // 2 = 2D, 3 = cube, 4 = volume
    uint32_t depthMask = 0;                     // pixel samplers bound to depth textures (comparison)

    // What a ps 1.x shader takes from the bound textures (sm3::Options::sm1Textures).
    uint32_t Sm1Textures() const
    {
        uint32_t bits = 0;
        for (int i = 0; i < sm3::Sm1Stages; i++)
            if (type[i] == 3 || type[i] == 4) bits |= sm3::Sm1TextureBits(i, type[i] == 3 ? sm3::Sm1TextureCube : sm3::Sm1TextureVolume);
        return bits;
    }
};
// The render targets of a draw.
struct Targets
{
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{}, dsv{};
    DXGI_FORMAT rtvFormat = DXGI_FORMAT_B8G8R8A8_UNORM, dsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    // the same colour target through an sRGB view (D3DRS_SRGBWRITEENABLE); ptr 0 when none
    D3D12_CPU_DESCRIPTOR_HANDLE rtvSrgb{};
    DXGI_FORMAT rtvSrgbFormat = DXGI_FORMAT_UNKNOWN;
    // targets 1-3 (SetRenderTargetEx), drawn to when they follow target 0 without a gap
    D3D12_CPU_DESCRIPTOR_HANDLE extra[3]{};
    DXGI_FORMAT extraFormat[3] = { DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN };
    int extraCount = 0;
    UINT width = 0, height = 0;                 // as the game knows them: the back buffer's own size also while the scene is drawn small
    float scaleX = 1.0f, scaleY = 1.0f;         // pixels drawn per pixel of width and height: below 1 for the small scene (render_scale.h)
    UINT samples = 1;                           // samples per pixel: above 1 for the multisampled scene (msaa.h)
    uint64_t key = 0;                           // changes when the targets change
};

// What the API knows at the time of a draw, besides the mesh.
struct DrawState
{
    const Snapshot* snap = nullptr;
    int vsIndex = 0, psIndex = 0;
    Constants* c = nullptr;
    float fixed[16 * 4] = {};        // D9Fixed: halfpixel, alpharef, fog, fogcolor, clip[6], bumpenv[6]
    D3D12_VIEWPORT viewport{};
    D3D12_RECT scissor{};
    bool scissorOn = false;
    bool cullCW = false;             // MATERIAL_CULLMODE_CW: mirrored rendering
    uint64_t snapHash = 0;           // of *snap, without the dynamic-only fields (stencil and alpha refs)
    const float (*ffVs)[4] = nullptr, (*ffPs)[4] = nullptr;   // fixed-function constants (ff.h)
    uint8_t ffXform = 0;             // fixed function: stages with a texture transform
    uint32_t clipMask = 0;           // user clip planes on (their clip-space planes in fixed[16..39])
    TextureSet* tex = nullptr;
    Targets* rt = nullptr;
    GpuPass pass = GpuPass::Other;   // what its GPU time is counted to (gpu_passes.h); told apart on sampled frames only
    uint8_t coverage = 0;            // CoverageTraits, while the skybox's coverage watches the frame's draws (sky_coverage.h)
};

// Everything one draw binds, resolved (Renderer::Draw): recorded at once, or held to be drawn grouped (instanced props).
struct DrawBindings
{
    ID3D12PipelineState* pso = nullptr;
    bool setsTargets = false;                    // false: the draw keeps the list's targets (no API targets were given)
    uint64_t targetKey = 0;                      // Targets::key, the sRGB view in the top bit
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[4]{}, dsv{}; // dsv ptr 0: none
    UINT rtvCount = 0;
    D3D12_VIEWPORT viewport{};
    D3D12_RECT scissor{};
    bool stencil = false;
    UINT stencilRef = 0;
    D3D12_GPU_VIRTUAL_ADDRESS cb[3]{};           // b0 vertex registers, b1 pixel registers, b2 D9Fixed
    uint32_t samplers = 0;                       // the sampler registers the shaders declare: bits 0-15 pixel, 16-19 vertex
    D3D12_GPU_DESCRIPTOR_HANDLE srv[20]{}, smp[20]{};
    D3D12_VERTEX_BUFFER_VIEW vb[5]{};
    D3D12_INDEX_BUFFER_VIEW ib{};
    bool indexed = false;
    D3D12_PRIMITIVE_TOPOLOGY topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    GpuPass pass = GpuPass::Other;               // what its GPU time is counted to
};
}  // namespace sa12
#include "impostors.h"
namespace sa12
{

// What a pipeline is made from, in plain bytes (hashed and stored as such, so it is zeroed before
// it is filled): the pass's state, the dynamic combos and their options, the vertex format,
// topology, cull mode and target formats.
// PipelineUse::shadowMask also records, in its top bit, that the shadow compares were filtered
// (gfx_soft_shadows) and, in bit 30, that the pixel shader was made for a reversed depth buffer (gfx_reversed_z):
// the warm-up then makes that shader variant. Bit 29 marks the instanced variant of a static prop's pipeline (docs/instanced-props.md).
// The samplers use the low 16 bits; bits 16-27 hold a ps 1.x shader's texture types (sm3::Options::sm1Textures).
constexpr uint32_t UseSoftShadows = 1u << 31, UseReversedZ = 1u << 30, UseInstanced = 1u << 29, UseShadowSamplers = 0xFFFF, UseSm1TexturesShift = 16;

struct PipelineUse
{
    Snapshot s;                     // as drawn: the snapshot with the overrides, without the stencil and alpha refs
    int32_t vsIndex, psIndex;       // dynamic combos (shaders)
    uint32_t clipMask, shadowMask;
    uint64_t format;                // the mesh's vertex format
    uint32_t rtf[4], dsf;           // DXGI_FORMAT
    uint8_t staticLit, topology, cullCW;
    uint8_t targets;                // colour targets in the low 4 bits; samples per pixel minus 1 in the high 4 (0 in older records)
    ff::Variant ff;                 // fixed function only
};
static_assert(std::is_trivially_copyable_v<PipelineUse>, "PipelineUse is copied as bytes");
inline uint8_t PackTargets(int nrt, UINT samples) { return uint8_t((nrt & 15) | ((samples - 1) & 15) << 4); }
inline int TargetCount(uint8_t targets) { return targets & 15; }
inline UINT TargetSamples(uint8_t targets) { return UINT(targets >> 4) + 1; }

// Moves the start of a vertex stream `offset` bytes into its buffer. A view never starts outside its resource (D3D12 does not allow it), so an
// offset below zero or past the end is refused and the stream is left as it was.
inline bool OffsetView(D3D12_VERTEX_BUFFER_VIEW& view, INT64 offset)
{
    if (offset < 0 || offset > INT64(view.SizeInBytes)) return false;
    view.BufferLocation += UINT64(offset);
    view.SizeInBytes -= UINT(offset);
    return true;
}

// A fixed-function shader pair (ff.h).
struct FfPair { std::unique_ptr<Compiled> vs, ps; };

// Where pipelines come from when the warm-up is on (warmup.h); without one the draw makes them.
struct PipelineSource
{
    enum Answer { Ready, Pending, MakeIt };
    std::atomic<uint32_t> epoch{ 1 };      // bumps when the map changes: each pipeline's next draw reports its use
    virtual ~PipelineSource() = default;
    // The pipeline of this key, waiting at most maxWaitMs for a worker to make it.
    virtual Answer Find(uint64_t key, const PipelineUse& use, double maxWaitMs, ComPtr<ID3D12PipelineState>& out) = 0;
    virtual void Used(const PipelineUse& use) = 0;
    virtual std::shared_ptr<FfPair> FixedFunction(uint64_t key, const Snapshot& s, const ff::Variant& v) = 0;
    // The scene's multisampling goes from `from` to `to` samples per pixel: the pipelines this session drew into targets
    // of the back buffer's formats (colour B8G8R8A8, depth `depthFormat`) at `from` samples are made for `to` samples.
    // Asked once a frame until it returns true: all of them are made (or could not be).
    virtual bool PrepareSamples(UINT from, UINT to, DXGI_FORMAT depthFormat) = 0;
};

// The view a frame is seen through, for generated frames (frame_generation.h): not the one of its 3D skybox, nor of a camera a script
// draws after it. Where the main view's world is announced (Sa12WorldBegins) it is the next full-depth scene draw's; in a frame
// without the announcement, the first one's.
struct MainView
{
    M4 view = M4::Identity(), viewProjection = M4::Identity();      // without the jitter (row vectors)
    SceneProjection projection;
    bool valid = false;
    bool announced = false;         // the next draw is the main view's

    // p: of a scene draw over the full depth range.
    bool Takes(const M4& p) const { return (announced || !valid) && !IsSkyboxProjection(p.m[2][2], p.m[3][2], p.m[2][3]); }
    void Set(const M4& v, const M4& p, const M4& vp)
    {
        view = v; viewProjection = vp; projection = SceneProjection::Of(p.m);
        valid = projection.Valid();
        announced = false;
    }
    // The planes, the eye and its axes in the world. View space looks along z or against it, as the sign of w in the projection says.
    void Describe(G64FgView& out) const
    {
        out.nearPlane = projection.NearPlane(); out.farPlane = projection.FarPlane(); out.verticalFov = projection.VerticalFov();
        const ImpostorCamera camera{ view };
        camera.Eye(out.eye);
        for (int i = 0; i < 3; i++)
        {
            out.right[i] = view.m[i][0];
            out.up[i] = view.m[i][1];
            out.forward[i] = projection.wFromZ * view.m[i][2];
        }
    }
};

class Renderer
{
public:
    Frame* frame = nullptr;
    ID3D12Device* dev = nullptr;
    Stream upload;
    Retire retire;
    TextureHeaps heaps;
    ColorPool colorPool;                         // static props' lighting colours, while instancing is on
    MeshHeap meshHeap;                          // the static meshes' vertex and index buffers
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12Resource> zero;                 // zeros: missing vertex inputs, no flex mesh
    D3D12_GPU_VIRTUAL_ADDRESS zeroVa = 0;
    // shader-visible descriptor rings (per frame slot thirds)
    // One shader-visible heap: null views, a small ring for blits, then the textures' own views.
    ComPtr<ID3D12DescriptorHeap> srvHeap, smpHeap;
    UINT srvSize = 0, smpSize = 0;
    static constexpr UINT SrvBlit = 8, SrvBlitPerFrame = 1024, SrvPool = 4096, SrvPoolSize = 1u << 19, SmpMax = 2048;
    UINT blitCursor = SrvBlit;
    D3D12_GPU_DESCRIPTOR_HANDLE nullSrv[5]{};    // by sampler type: 2 = 2D, 3 = cube, 4 = 3D (black textures once Device::Create made them)
    uint32_t unbound = 0;                        // samplers a shader reads that had no texture of their type (the caller clears it)
    D3D12_GPU_DESCRIPTOR_HANDLE defaultSmp{}, compareSmp{};
    std::unordered_map<uint64_t, UINT> samplerIds;
    uint32_t samplerGeneration = 0;              // bumps when the sampler heap starts over (textures' cached descriptors)
    // caches: shaders by combo and options, input layouts, pipeline states (all keyed by 64-bit hashes)
    struct ShaderSlot { uint64_t k1 = ~0ull, k2 = ~0ull; const Compiled* c = nullptr; };
    std::vector<ShaderSlot> shaderCache = std::vector<ShaderSlot>(8192);
    struct Layout { D3D12_INPUT_ELEMENT_DESC il[32]; int nil = 0; uint32_t uintIn = 0, sintIn = 0; uint64_t hash = 0; bool readsVertexId = false; };
    std::unordered_map<uint64_t, std::unique_ptr<Layout>> layouts;
    struct Pso { ComPtr<ID3D12PipelineState> p; uint32_t epoch = 0; };
    std::unordered_map<uint64_t, Pso> psos;
    PipelineSource* source = nullptr;            // shaderapi_warmup (warmup.h)
    static constexpr double PipelineBudgetMs = 2.0;   // a frame's wait for pipelines workers are making
    static constexpr double PipelineAskMs = 3.0;      // with the asking itself (hundreds missing at once): the rest is asked for next frame
    bool pipelineWaitUnlimited = false;          // offline tests: every draw is made
    double pipelineWaitedMs = 0, pipelineWaitWorstMs = 0;     // this frame; the worst frame
    uint64_t pipelineWaits = 0, pipelinesReady = 0;   // draws skipped while a worker makes the pipeline; pipelines taken from the source
    // what the list has bound (valid while generation matches the list's)
    uint64_t generation = ~0ull;
    uint64_t targetKey = ~0ull;
    ID3D12PipelineState* lastPso = nullptr;
    D3D12_GPU_DESCRIPTOR_HANDLE boundSrv[20]{}, boundSmp[20]{};
    D3D12_VIEWPORT lastVp{}; D3D12_RECT lastSc{}; UINT lastRef = ~0u;
    D3D12_VERTEX_BUFFER_VIEW lastVb[5]{};
    // the vertex ID stream (CMeshMgr's vertex ID buffer): float 0 .. VertexIds - 1, for vertex
    // shaders that read POSITION2 (hardware morphing) from a mesh without it. Stream 4 of every draw;
    // only a layout that reads it (Layout::readsVertexId) has it moved to the draw's vertices.
    static constexpr UINT VertexIds = 65536;
    ComPtr<ID3D12Resource> vertexIdBuffer;
    D3D12_VERTEX_BUFFER_VIEW vertexIdView{}; D3D12_INDEX_BUFFER_VIEW lastIb{}; D3D12_PRIMITIVE_TOPOLOGY lastTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    // A stage's last constant buffer: registers c0 .. c[regs-1] as the register file holds them
    // (and ci/cb when ints is set). A draw reuses it while the registers its shader reads are
    // unchanged; registers written since then shrink regs to the first of them.
    // block: the start of the upload block the buffer lies in (the instanced variant reads the registers there).
    struct StageCb { D3D12_GPU_VIRTUAL_ADDRESS va = 0, block = 0; uint8_t* cpu = nullptr; int regs = 0; bool ints = false; };
    StageCb vsB, psB;
    D3D12_GPU_VIRTUAL_ADDRESS boundCb[3] = {};
    // The last D9Fixed buffers made. Draws whose materials take turns (alpha test reference, fog) bind the same few contents again and
    // again: each has one buffer, so that held draws which agree in them also agree in its address (GroupKey).
    struct FixedBuffer { D3D12_GPU_VIRTUAL_ADDRESS va = 0; float values[64] = {}; };
    std::array<FixedBuffer, 4> fixedBuffers;
    size_t fixedLatest = 0;
    uint64_t uploadEpoch = 1, cbEpoch = 0;      // constant buffers in upload memory stay valid within one epoch
    // switches (gthruster-options.txt): constant buffers reused while unchanged (off: each draw
    // uploads both stages' registers); vertex-shader-only passes drawn depth and stencil only
    // textures placed in shared heaps (off: each in memory of its own)
    bool constantReuse = true, depthOnlyDraws = true, textureHeaps = true;
    // ---- instanced props (instancing.h, docs/instanced-props.md)
    bool instancing = false;                     // shaderapi_instanced_props
    bool grouping = false;                       // the draws now coming are static props' model passes (Sa12GroupDraws)
    ComPtr<ID3D12RootSignature> instancedRoot;   // the draw path's parameters, then the instanced variant's root views
    InstancedPipelines instancedPipelines;       // the home renderer's
    bool instancedRootBound = false;             // the root signature the list has (valid while generation matches)
    GroupTally groupTally;                       // why held draws are drawn alone (sampled frames)
    uint64_t heldIn = 0, instancedOut = 0, instancesDrawn = 0;   // draws held for grouping; instanced draws made, the instances they drew
    // image-quality options (quality.h); with all of them off the renderer draws as the reference does
    ImageQuality quality;
    EdgeSmoother smoother;
    SceneMultisampling msaa;
    TemporalAntiAliasing taa;
    Sharpener sharpener;
    SceneScaler scaler;
    UINT passWidth = 0, passHeight = 0;   // the picture size the passes over the scene last ran at
    AmbientOcclusion ssao;
    Tonemapper tonemapper;
    SceneProjection sceneProjection;      // of the latest scene draw to the back buffer (ShaderApi::TrackSceneBoundary)
    float viewModelDepth = 0.0f;          // the end of the depth range the view model was drawn in this frame; 0: none
    TemporalView sceneView;               // the temporal methods' view of this frame's scene (ShaderApi::TrackSceneBoundary)
    SceneMotion motion;                   // for the anti-aliasing modules and generated frames
    // generated frames (frame_generation.h): the frame's main view and the one of the frame before, and what ShaderApi's tracking saw
    MainView mainView, lastMainView;
    bool interfaceBeforeScene = false;    // in this frame
    bool sceneCoveredBefore = false;      // in the frame before, something opaque was drawn over the whole finished scene
    bool motionErrorTold = false;
    // shaderapi_occluded_props (occluders.h, docs/hiz-occlusion.md): the main view's world depth captured for the game thread
    bool occlusion = false;
    OccluderDepth occluders;
    // gfx_sky_coverage (sky_coverage.h, docs/skybox-coverage.md): the frame's, or a worker's notes for it
    SkyCoverage sky;
    InstancedPipelines coveragePipelines;        // the home renderer's: depth only, whatever the depth
    // gfx_far_impostors (impostors.h, docs/impostors.md)
    bool farImpostors = false;
    ImpostorAtlas impostors;                     // the home renderer's
    ImpostorShots impostorShots;                 // pictures this thread's draws are to be taken for
    InstancedPipelines impostorPipelines;        // the home renderer's: props' pipelines without multisampling, for the atlas
    // bumps when the back buffer's draws move between the multisampled or small targets and the back buffer: targets are looked up again
    uint64_t sceneTargetsVersion = 0;
    // the self-test's check: every draw's constant buffers compared with the register file
    bool verifyConstants = false;
    uint64_t verifyChecked = 0, verifyBad = 0;
    // counters
    uint64_t draws = 0, prims = 0, psoMade = 0, skipped = 0, depthOnly = 0, cbReused = 0, cbUploads = 0;
    enum SkipReason { SkipNoShaders, SkipFfNotCompiled, SkipVsMissing, SkipPsMissing, SkipNoPsColour, SkipPipeline, SkipNoMesh, SkipVertexIds, SkipReasons };
    uint64_t skippedBy[SkipReasons] = {};
    static const char* SkipName(int r)
    {
        static const char* const n[] = { "no shaders and no fixed-function setup", "fixed-function shaders not compiled", "vertex shader combo missing",
            "pixel shader combo missing", "no pixel shader, colour writes or alpha test on", "pipeline not made", "mesh has no buffers",
            "vertex IDs past the ID buffer" };
        return r >= 0 && r < SkipReasons ? n[r] : "?";
    }
    // render-thread timing (ProfNow ticks, proftime.h), reported every 10 s by Present
    // cumulative counters; the draw path's stages are timed once per draw call or pass (not per
    // vertex): commit is DrawMesh's transform/fog commit before the material runs, prep the pass
    // state (transforms, snapshot, clip planes), tex the targets and texture tables, record the
    // D3D12 recording (psoTicks inside it). Material code is drawMesh minus commit and passes.
    struct Prof { uint64_t drawMeshTicks = 0, recordTicks = 0, psoTicks = 0, presentTicks = 0, syncTicks = 0, cbBytes = 0,
                  commitTicks = 0, passTicks = 0, prepTicks = 0, texTicks = 0, meshCalls = 0, passes = 0; } prof;
    uint64_t shaderWaits = 0;       // draws skipped while a shader compiles in the background (not errors)
    bool shaderPending = false;     // Shader() gave nullptr for a compiling combo: the draw's Skip counts a wait
    void (*log)(const char*, ...) = nullptr;
    // a draw that is not made: logged once per reason and shader pair
    void Skip(SkipReason reason, const SnapshotTable& names, const Snapshot& s, int vsIndex, int psIndex)
    {
        if (shaderPending) { shaderPending = false; shaderWaits++; return; }
        skipped++; skippedBy[reason]++;
        const char* why = SkipName(reason);
        if (!log) return;
        static std::mutex m; static std::vector<std::string> seen;
        std::string key = std::string(why) + names.NameOf(s.vs) + "/" + names.NameOf(s.ps) + std::to_string(s.vsStatic) + "." + std::to_string(s.psStatic);
        std::lock_guard<std::mutex> g(m);
        if (seen.size() > 200 || std::find(seen.begin(), seen.end(), key) != seen.end()) return;
        seen.push_back(key);
        log("shaderapi12: draw skipped (%s): vs %s static %d dynamic %d, ps %s static %d dynamic %d", why,
            names.NameOf(s.vs), s.vsStatic, vsIndex, names.NameOf(s.ps), s.psStatic, psIndex);
    }
    std::string lastError;

    // The draw path's root parameters: b0 (vertex), b1 (pixel), b2 (both); then one single-descriptor table per sampler register:
    // pixel t0-15 at 3, pixel s0-15 at 19, vertex t0-3 at 35, vertex s0-3 at 39. Binding a texture or sampler points its table
    // at that object's own descriptor. Fills rp[0, DrawRootParams); `ranges` backs the tables.
    static constexpr int DrawRootTables = 40;
    static void DrawRootParameters(D3D12_ROOT_PARAMETER* rp, D3D12_DESCRIPTOR_RANGE (&ranges)[DrawRootTables])
    {
        for (int i = 0; i < 3; i++) { rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[i].Descriptor.ShaderRegister = UINT(i); }
        rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX; rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        for (int i = 0; i < DrawRootTables; i++)
        {
            bool vertex = i >= 32, sampler = vertex ? (i - 32) >= 4 : i >= 16;
            UINT reg = UINT(vertex ? (i - 32) % 4 : i % 16);
            ranges[i] = { sampler ? D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER : D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, reg, 0, 0 };
            rp[3 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp[3 + i].DescriptorTable = { 1, &ranges[i] };
            rp[3 + i].ShaderVisibility = vertex ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL;
        }
    }
    // shaderapi_instanced_props. Its root signature is made the first time it is turned on; if that fails it stays off.
    void SetInstancing(bool on)
    {
        if (on && !instancedRoot && !MakeInstancedRoot())
        {
            if (log) log("shaderapi12: instanced props off: their root signature could not be made");
            on = false;
        }
        if (!on) DropHeld();
        instancing = colorPool.enabled = on;
    }

    // The instanced variant's root signature: the draw path's parameters, then its register blocks, instance table and colours as root views.
    bool MakeInstancedRoot()
    {
        D3D12_DESCRIPTOR_RANGE ranges[DrawRootTables];
        D3D12_ROOT_PARAMETER rp[InstancedRootParams]{};
        DrawRootParameters(rp, ranges);
        const struct { UINT param, reg; D3D12_SHADER_VISIBILITY seen; } views[] = {
            { RootVsBlock, sm3::InstancedVsBlock, D3D12_SHADER_VISIBILITY_VERTEX }, { RootTable, sm3::InstancedTable, D3D12_SHADER_VISIBILITY_ALL },
            { RootPsBlock, sm3::InstancedPsBlock, D3D12_SHADER_VISIBILITY_PIXEL }, { RootColors, sm3::InstancedColors, D3D12_SHADER_VISIBILITY_VERTEX } };
        for (const auto& v : views)
        {
            rp[v.param].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            rp[v.param].Descriptor.ShaderRegister = v.reg;
            rp[v.param].ShaderVisibility = v.seen;
        }
        D3D12_ROOT_SIGNATURE_DESC rd{ InstancedRootParams, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
        ComPtr<ID3DBlob> b, e;
        return dev && serializeRoot && SUCCEEDED(serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e))
            && SUCCEEDED(dev->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&instancedRoot)));
    }

    const char* Init(Frame& f, PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize)
    {
        frame = &f; dev = f.dev.Get(); serializeRoot = serialize;
        upload.dev = dev;
        Stream::spares.Start(dev);
        heaps.Init(dev); retire.heaps = &heaps;
        Mesh::s_dev = dev; Mesh::s_retire = &retire; Mesh::s_colorPool = &colorPool; colorPool.dev = dev;
        meshHeap.Init(dev); retire.meshes = &meshHeap; Mesh::s_heap = &meshHeap; Mesh::s_frame = frame; Mesh::s_uploadEpoch = &uploadEpoch;
        D3D12_DESCRIPTOR_RANGE ranges[DrawRootTables];
        D3D12_ROOT_PARAMETER rp[DrawRootParams]{};
        DrawRootParameters(rp, ranges);
        D3D12_ROOT_SIGNATURE_DESC rd{ DrawRootParams, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
        ComPtr<ID3DBlob> b, e;
        if (!serialize || FAILED(serialize(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e)) ||
            FAILED(dev->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&root))))
            return "root signature not made";
        SetInstancing(instancing);
        // descriptor heaps
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, SrvPool + SrvPoolSize, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)))) return "SRV heap not made";
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, SmpMax, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&smpHeap)))) return "sampler heap not made";
        srvSize = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        smpSize = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        for (int t = 2; t <= 4; t++)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (t == 2) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1; }
            else if (t == 3) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; sd.TextureCube.MipLevels = 1; }
            else { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; sd.Texture3D.MipLevels = 1; }
            dev->CreateShaderResourceView(nullptr, &sd, SrvCpu(UINT(t)));
            nullSrv[t] = SrvGpu(UINT(t));
        }
        samplerIds.clear(); samplerGeneration++;
        D3D12_SAMPLER_DESC sd{};
        sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR; sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sd.MaxLOD = D3D12_FLOAT32_MAX; sd.MaxAnisotropy = 1; sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        defaultSmp = Sampler(sd);
        sd.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT; sd.ComparisonFunc = ShadowCompare(frame->reversedDepth);
        compareSmp = Sampler(sd);
        // the zero buffer
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 256; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&zero)))) return "zero buffer not made";
        void* p = nullptr; D3D12_RANGE none{ 0, 0 };
        zero->Map(0, &none, &p); memset(p, 0, 256); zero->Unmap(0, nullptr);
        zeroVa = zero->GetGPUVirtualAddress();
        bd.Width = VertexIds * 4;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vertexIdBuffer)))) return "vertex ID buffer not made";
        {
            float* ids = nullptr;
            vertexIdBuffer->Map(0, &none, reinterpret_cast<void**>(&ids));
            for (UINT i = 0; i < VertexIds; i++) ids[i] = float(i);
            vertexIdBuffer->Unmap(0, nullptr);
            vertexIdView = { vertexIdBuffer->GetGPUVirtualAddress(), VertexIds * 4, 4 };
        }
        BeginFrame();
        return nullptr;
    }

    void Destroy()
    {
        DropHeld();
        impostorShots.Clear(); impostorPipelines.Clear(); impostors.Release();
        sky.Release(); coveragePipelines.Clear();
        instancedPipelines.Clear(); instancedPsoCache.clear(); instancedRoot.Reset();
        psos.clear(); layouts.clear(); ffShaders.clear(); samplerIds.clear(); ClearShaderCache(); retire.Clear(); colorPool.Clear(); heaps.Destroy(); meshHeap.Destroy(); upload.Release(); Stream::spares.Stop();
        root.Reset(); readback.Reset(); zero.Reset(); vertexIdBuffer.Reset(); srvHeap.Reset(); smpHeap.Reset();
        blitRoot.Reset(); blitPsos.clear(); smoother.Release(); ssao.Release(); tonemapper.Release();
        DropRenderScale(); scaler.Release(); passWidth = passHeight = 0;
        msaa.Release(); taa.Release(); motion.Release(); mainView = lastMainView = {}; motionErrorTold = false; sharpener.Release(); occluders.Release();
        dev = nullptr; lastPso = nullptr; generation = ~0ull;
    }

    // After a present: the slot the frame records into is free again.
    void BeginFrame()
    {
        upload.Begin(frame->slot);
        retire.Collect(frame->Completed());
        taa.dlaa.Collect(frame->Completed()); taa.fsr.Collect(frame->Completed());
        occluders.Collect(frame->Completed(), frame->gpuFrequency);
        AbandonImpostorShots();
        groupTally.EndFrame();
        sky.StartFrame();
        if (farImpostors) PrepareImpostors();
        blitCursor = SrvBlit + SrvBlitPerFrame * frame->slot;
        uploadEpoch++;
        pipelineWaitWorstMs = (std::max)(pipelineWaitWorstMs, pipelineWaitedMs);
        pipelineWaitedMs = 0;
    }
    // The upload memory starts over within the frame (after a mid-frame submit).
    void UploadsRestart() { AbandonImpostorShots(); upload.Begin(frame->slot); retire.Collect(frame->Completed()); uploadEpoch++; }
    void ClearShaderCache() { for (auto& e : shaderCache) e = ShaderSlot{}; }

    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(UINT i) const { D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * srvSize; return h; }
    D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(UINT i) const { D3D12_GPU_DESCRIPTOR_HANDLE h = srvHeap->GetGPUDescriptorHandleForHeapStart(); h.ptr += UINT64(i) * srvSize; return h; }
    // The one descriptor of this sampler state (made on first use; 2048 distinct states at most).
    D3D12_GPU_DESCRIPTOR_HANDLE Sampler(const D3D12_SAMPLER_DESC& d)
    {
        uint64_t h = HashBytes(&d, sizeof d);
        if (home != this) return FromHome(homeSamplers, h, [&] { return home->Sampler(d); });
        auto it = samplerIds.find(h);
        UINT id;
        if (it != samplerIds.end()) id = it->second;
        else
        {
            if (samplerIds.size() >= SmpMax) { lastError = "more than 2048 sampler states"; return defaultSmp; }
            id = UINT(samplerIds.size());
            D3D12_CPU_DESCRIPTOR_HANDLE c = smpHeap->GetCPUDescriptorHandleForHeapStart(); c.ptr += SIZE_T(id) * smpSize;
            dev->CreateSampler(&d, c);
            samplerIds.emplace(h, id);
        }
        D3D12_GPU_DESCRIPTOR_HANDLE g = smpHeap->GetGPUDescriptorHandleForHeapStart(); g.ptr += UINT64(id) * smpSize;
        return g;
    }

    // ---- a parallel run's worker (docs/parallel-draw-recording.md): a Renderer of its own for the recording state (the bindings
    // of its list, constant buffers, the shader front cache, counters, upload memory), taking everything else from `home`. What
    // `home` makes on first use it makes for a worker too (HomeWork); the worker remembers what it was given, so that only a first
    // use on this worker takes the lock. `home` keeps what it made until its device goes.
    Renderer* home = this;
    std::unordered_map<uint64_t, const Layout*> homeLayouts;
    std::unordered_map<uint64_t, const FfPair*> homeFixedFunction;
    std::unordered_map<uint64_t, D3D12_GPU_DESCRIPTOR_HANDLE> homeSamplers;
    struct HomePso { ID3D12PipelineState* p = nullptr; uint32_t epoch = 0; };
    std::unordered_map<uint64_t, HomePso> homePsos;
    template <class T, class Make>
    static T FromHome(std::unordered_map<uint64_t, T>& given, uint64_t key, const Make& make)
    {
        if (auto it = given.find(key); it != given.end()) return it->second;
        HomeWork work;
        return given.emplace(key, make()).first->second;
    }
    ID3D12GraphicsCommandList* runList = nullptr;   // the worker's open list; null on the render thread
    uint64_t runGeneration = 0;                     // bumps whenever the worker's list is opened
    ID3D12GraphicsCommandList* RecordList() { return runList ? runList : frame->List(); }
    uint64_t ListGeneration() const { return runList ? runGeneration : frame->generation; }
    PassRecorder runMarks;                          // the worker's list's timing marks (gpu_passes.h)
    PassRecorder& Marks() { return runList ? runMarks : frame->marks; }
    // What a draw's vertex shader draws; `vs` is its interned name (snapshot.h).
    ShaderUse ShaderUseOf(int vs, const SnapshotTable& names)
    {
        if (vs < 0) return ShaderUse::Unknown;
        while (shaderUses.size() <= size_t(vs)) shaderUses.push_back(UseOfShader(names.NameOf(int(shaderUses.size()))));
        return shaderUses[size_t(vs)];
    }
    static bool Stopped() { return InRun() && t_run->hazard != nullptr; }
    // A worker takes the home renderer's shared objects and settings; called before each run, as they can change between runs.
    void ShareFrom(Renderer& h)
    {
        home = &h;
        if (dev != h.dev || samplerGeneration != h.samplerGeneration)
        {
            homeLayouts.clear(); homeFixedFunction.clear(); homeSamplers.clear(); homePsos.clear();
        }
        frame = h.frame; dev = h.dev; upload.dev = h.dev;
        root = h.root; instancedRoot = h.instancedRoot; zero = h.zero; zeroVa = h.zeroVa;
        srvHeap = h.srvHeap; smpHeap = h.smpHeap; srvSize = h.srvSize; smpSize = h.smpSize;
        memcpy(nullSrv, h.nullSrv, sizeof nullSrv);
        defaultSmp = h.defaultSmp; compareSmp = h.compareSmp; samplerGeneration = h.samplerGeneration;
        vertexIdView = h.vertexIdView;
        constantReuse = h.constantReuse; depthOnlyDraws = h.depthOnlyDraws; textureHeaps = h.textureHeaps; instancing = h.instancing;
        verifyConstants = h.verifyConstants; pipelineWaitUnlimited = h.pipelineWaitUnlimited;
        quality = h.quality; log = h.log;
        groupTally.sampling = h.groupTally.sampling;
        sky.StartSlice(h.sky);
    }
    // A run starts: the list is new and nothing in upload memory is the worker's yet for this list's constants.
    void BeginRun(ID3D12GraphicsCommandList* l)
    {
        runList = l;
        runMarks.Open(frame->timer, l);
        runGeneration++;
        uploadEpoch++;
        grouping = false;
        impostorShots.Clear();
        DropHeld();
    }
    // The counters of a kept slice go to the home renderer's (the frame report and telemetry read those).
    void MergeCountsInto(Renderer& h)
    {
        h.draws += draws; h.prims += prims; h.skipped += skipped; h.depthOnly += depthOnly;
        h.cbReused += cbReused; h.cbUploads += cbUploads; h.shaderWaits += shaderWaits;
        h.heldIn += heldIn; h.instancedOut += instancedOut; h.instancesDrawn += instancesDrawn;
        for (int r = 0; r < SkipReasons; r++) h.skippedBy[r] += skippedBy[r];
        impostorShots.MoveInto(h.impostorShots);
        groupTally.MoveInto(h.groupTally);
        h.prof.cbBytes += prof.cbBytes; h.prof.meshCalls += prof.meshCalls; h.prof.passes += prof.passes;
        ClearCounts();
    }
    void ClearCounts()
    {
        draws = prims = skipped = depthOnly = cbReused = cbUploads = shaderWaits = 0;
        heldIn = instancedOut = instancesDrawn = 0;
        memset(skippedBy, 0, sizeof skippedBy);
        prof = Prof{};
        impostorShots.Clear();
        groupTally.Clear();
    }

    static uint64_t Mix(uint64_t h, uint64_t v)
    {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h *= 0xFF51AFD7ED558CCDull; h ^= h >> 32;
        return h;
    }
    static uint64_t HashBytes(const void* p, size_t n)
    {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        uint64_t h = 0xCBF29CE484222325ull ^ n;
        size_t i = 0;
        for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, b + i, 8); h = Mix(h, w); }
        if (i < n) { uint64_t w = 0; memcpy(&w, b + i, n - i); h = Mix(h, w); }
        return h;
    }

    // Upload memory for texture pixels: much of it in one frame (map loads) is submitted early and
    // starts over. Never within a draw, whose vertices and constants would be overwritten.
    // The limit: new upload memory costs about 0.8 ms per MB (measured in the first frame of a map), the wait for the GPU to
    // copy it 0.2 ms, and each frame slot keeps the memory it once took.
    static constexpr uint64_t BulkPerSubmit = 128ull << 20;
    Alloc Bulk(uint64_t bytes, uint64_t align)
    {
        if (upload.bytesThisFrame > BulkPerSubmit) { frame->Flush(Frame::ForUploads); UploadsRestart(); }
        return upload.Take(bytes, align);
    }
    // A buffer for pixels read back at once (the caller waits for the GPU before it reads them).
    // While spawn icons are made there are several in a frame, so one of ordinary size is used again.
    ComPtr<ID3D12Resource> Readback(uint64_t bytes)
    {
        static constexpr uint64_t Keep = 8ull << 20;
        if (readback && bytes <= readback->GetDesc().Width) return readback;
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = Stream::Align(bytes, 1 << 20); rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> b;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&b)))) return nullptr;
        if (bytes <= Keep) readback = b;
        return b;
    }
    // Upload memory that stays as it is until the frame is done.
    Alloc Temp(const void* src, uint64_t bytes, uint64_t align)
    {
        Alloc a = upload.Take(bytes, align);
        if (src) memcpy(a.cpu, src, size_t(bytes));
        return a;
    }

    void Copy(GpuBuffer& dst, uint64_t offset, const void* src, uint64_t bytes)
    {
        if (!dst.res || !bytes) return;
        frame->EndHold("a mesh was written");       // a draw repeated ahead of this copy would read the buffer without it
        Alloc a = Temp(src, bytes, 4);
        auto* l = frame->List();
        D3D12_RESOURCE_STATES& state = dst.range.size ? meshHeap.State(dst.range) : dst.state;
        Transition(l, dst.res.Get(), state, D3D12_RESOURCE_STATE_COPY_DEST);
        l->CopyBufferRegion(dst.res.Get(), dst.range.offset + offset, a.block, a.offset, bytes);
        Transition(l, dst.res.Get(), state, MeshRestingState);
    }
    // A mesh buffer between copies: read as vertices and indices, and by the instanced variant's vertex shader (its colour stream).
    static constexpr D3D12_RESOURCE_STATES MeshRestingState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER
                                                           | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    static void Transition(ID3D12GraphicsCommandList* l, ID3D12Resource* buffer, D3D12_RESOURCE_STATES& state, D3D12_RESOURCE_STATES s)
    {
        if (state == s) return;
        D3D12_RESOURCE_BARRIER r{};
        r.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        r.Transition.pResource = buffer;
        r.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        r.Transition.StateBefore = state; r.Transition.StateAfter = s;
        l->ResourceBarrier(1, &r);
        state = s;
    }

    // The converted shader of a combo with these options; the shader manager is asked until it
    // has the combo. nullptr with shaderPending set while it compiles in the background.
    const Compiled* Shader(ShaderManager& shaders, const SnapshotTable& names, int name, int st, int dyn, bool pixel, const sm3::Options& o)
    {
        uint64_t k1 = (uint64_t(uint32_t(name)) << 32) | uint32_t(st);
        uint64_t k2 = Mix(Mix(uint64_t(uint32_t(dyn)) * 2 + (pixel ? 1 : 0), ShaderManager::OptionsKey(o)), 0x51);
        ShaderSlot& e = shaderCache[size_t(Mix(k1, k2) & (shaderCache.size() - 1))];
        if (e.k1 == k1 && e.k2 == k2) return e.c;
        const Compiled* c = shaders.Get(names.NameOf(name), st, dyn, pixel, o);
        if (c == ShaderManager::Pending()) { shaderPending = true; return nullptr; }
        e.k1 = k1; e.k2 = k2; e.c = c;
        return c;
    }

    // Fixed-function shader pairs (ff.h), by snapshot and draw variant.
    std::unordered_map<uint64_t, std::shared_ptr<FfPair>> ffShaders;
    static uint64_t FixedFunctionKey(uint64_t snapHash, const ff::Variant& v) { return Mix(snapHash, HashBytes(&v, sizeof v)); }
    static void MakeFixedFunction(FfPair& p, const Snapshot& s, const ff::Variant& v, ShaderManager& shaders)
    {
        sm3::Info vi, pi;
        std::string vh = ff::VertexHlsl(s, v, vi), ph = ff::PixelHlsl(s, v, pi);
        p.vs = shaders.CompileHlsl(vh, false, "fixed-function vs", vi);
        p.ps = shaders.CompileHlsl(ph, true, "fixed-function ps", pi);
    }
    const FfPair& FixedFunction(const Snapshot& s, uint64_t snapHash, const ff::Variant& v, ShaderManager& shaders)
    {
        uint64_t key = FixedFunctionKey(snapHash, v);
        if (home != this) return *FromHome(homeFixedFunction, key, [&] { return &home->FixedFunction(s, snapHash, v, shaders); });
        auto it = ffShaders.find(key);
        if (it != ffShaders.end()) return *it->second;
        std::shared_ptr<FfPair> p;
        if (source) p = source->FixedFunction(key, s, v);
        else { p = std::make_shared<FfPair>(); MakeFixedFunction(*p, s, v, shaders); }
        return *(ffShaders[key] = std::move(p));
    }

    // The input layout of a vertex shader over a vertex format: each input from its element, or zeros.
    const Layout* InputLayout(const Compiled* vs, VertexFormat_t fmt, bool staticLit)
    {
        uint64_t key = Mix(Mix(vs->id, fmt), staticLit ? 1 : 2);
        if (home != this) return FromHome(homeLayouts, key, [&] { return home->InputLayout(vs, fmt, staticLit); });
        auto it = layouts.find(key);
        if (it != layouts.end()) return it->second.get();
        return (layouts[key] = BuildLayout(vs, fmt, staticLit)).get();
    }
    static std::unique_ptr<Layout> BuildLayout(const Compiled* vs, VertexFormat_t fmt, bool staticLit)
    {
        auto L = std::make_unique<Layout>();
        Element el[32];
        int ne = VertexSpec(fmt, staticLit, el);
        static const char* const usageName[] = { "POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE", "TEXCOORD",
            "TANGENT", "BINORMAL", "TESSFACTOR", "POSITIONT", "COLOR", "FOG", "DEPTH", "SAMPLE" };
        for (auto& in : vs->info.inputs)
            for (int i = 0; i < ne; i++)
                if (el[i].usage == in.usage && el[i].index == in.index)
                {
                    if (el[i].type == T_UBYTE4) L->uintIn |= 1u << in.reg;
                    if (el[i].type == T_SHORT2 || el[i].type == T_SHORT4) L->sintIn |= 1u << in.reg;
                    break;
                }
        uint64_t h = 0x1234;
        for (auto& in : vs->info.inputs)
        {
            if (L->nil >= 32) break;
            D3D12_INPUT_ELEMENT_DESC d{ usageName[in.usage < 14 ? in.usage : 5], UINT(in.index), DXGI_FORMAT_R32G32B32A32_FLOAT, 3, 0,
                D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
            bool uintIn = (L->uintIn >> in.reg) & 1, sintIn = (L->sintIn >> in.reg) & 1;
            for (int i = 0; i < ne; i++)
                if (el[i].usage == in.usage && el[i].index == in.index)
                {
                    d.Format = DeclFormat(el[i].type); d.InputSlot = el[i].stream; d.AlignedByteOffset = el[i].offset;
                    break;
                }
            if (d.InputSlot == 3 && in.usage == 0 && in.index == 2) { d.InputSlot = VertexIdSlot; d.Format = DXGI_FORMAT_R32_FLOAT; L->readsVertexId = true; }
            else if (d.InputSlot == 3) d.Format = uintIn ? DXGI_FORMAT_R32G32B32A32_UINT : sintIn ? DXGI_FORMAT_R32G32B32A32_SINT : DXGI_FORMAT_R32G32B32A32_FLOAT;
            L->il[L->nil++] = d;
            h = Mix(h, (uint64_t(d.InputSlot) << 56) ^ (uint64_t(d.Format) << 40) ^ (uint64_t(d.AlignedByteOffset) << 16) ^ (uint64_t(in.usage) << 8) ^ d.SemanticIndex);
        }
        L->hash = h;
        return L;
    }
    // The pixel shader options of a snapshot: its alpha test, done in the shader (D3DCMPFUNC, 0: none).
    static uint32_t AlphaFunc(const Snapshot& s) { return s.alphaTest && s.alphaFunc != SHADER_ALPHAFUNC_ALWAYS ? uint32_t(s.alphaFunc) + 1 : 0; }
    // The cache key of a pipeline (rtf: four formats, unused ones unknown).
    static uint64_t PipelineKey(uint64_t snapHash, const Compiled* vs, const Compiled* ps, uint64_t layout, D3D12_PRIMITIVE_TOPOLOGY_TYPE tt,
                                bool cullCW, const DXGI_FORMAT* rtf, int nrt, DXGI_FORMAT dsf, UINT samples = 1)
    {
        uint64_t key = Mix(Mix(Mix(snapHash, vs->id), Mix(ps ? ps->id : 0x5A5A5A5Aull, layout)),
                           (uint64_t(tt) << 40) ^ (uint64_t(cullCW) << 32) ^ (uint64_t(rtf[0]) << 16) ^ uint64_t(dsf));
        if (nrt > 1) key = Mix(key, uint64_t(rtf[1]) | uint64_t(rtf[2]) << 16 | uint64_t(rtf[3]) << 32 | uint64_t(nrt) << 48);
        if (samples > 1) key = Mix(key, 0x4D53414100000000ull | samples);
        return key;
    }

    // The key of a pipeline's instanced variant, from the pipeline's own key and the variant's shaders.
    static uint64_t InstancedKey(uint64_t key, const Compiled* vs, const Compiled* ps) { return Mix(Mix(Mix(key, vs->id), ps->id), 0x1A5CE5ull); }

    // The pipeline of a draw into `pso`, null when it cannot be made. False while the warm-up still makes it: the draw is left out.
    // `use` gives the pipeline's record for the warm-up; `make` makes it here.
    template <class Use, class Make>
    bool FindPipeline(uint64_t key, const Use& use, const Make& make, ID3D12PipelineState*& pso)
    {
        const uint32_t epoch = home->source ? home->source->epoch.load(std::memory_order_relaxed) : 0;
        if (home != this)
        {
            const auto given = homePsos.find(key);
            if (given != homePsos.end() && given->second.epoch == epoch) { pso = given->second.p; return true; }
            HomeWork work;
            if (!home->FindPipeline(key, use, make, pso)) return false;
            homePsos[key] = { pso, epoch };
            return true;
        }
        auto at = psos.find(key);
        if (at == psos.end())
        {
            ComPtr<ID3D12PipelineState> made;
            PipelineSource::Answer a = PipelineSource::MakeIt;
            if (source)
            {
                if (pipelineWaitedMs >= PipelineAskMs && !pipelineWaitUnlimited) { pipelineWaits++; return false; }
                LARGE_INTEGER w0, w1, fq; QueryPerformanceCounter(&w0); QueryPerformanceFrequency(&fq);
                const uint64_t s0 = ProfNow();
                a = source->Find(key, use(), pipelineWaitUnlimited ? 1e9 : (std::max)(PipelineBudgetMs - pipelineWaitedMs, 0.0), made);
                QueryPerformanceCounter(&w1);
                prof.psoTicks += ProfNow() - s0;
                pipelineWaitedMs += double(w1.QuadPart - w0.QuadPart) * 1000.0 / double(fq.QuadPart);
                if (a == PipelineSource::Pending) { pipelineWaits++; return false; }
                if (a == PipelineSource::Ready) pipelinesReady++;
            }
            if (a == PipelineSource::MakeIt) made = make();
            at = psos.emplace(key, Pso{ std::move(made), 0 }).first;
        }
        pso = at->second.p.Get();
        if (pso && source && at->second.epoch != epoch) { at->second.epoch = epoch; source->Used(use()); }
        return true;
    }

    // One mesh draw for the current pass. Every binding is set only when it differs from the
    // list's; pipelines, layouts and shaders come from caches keyed by 64-bit hashes.
    void Draw(Mesh* mesh, const CPrimList* lists, int n, const DrawState& st, ShaderManager& shaders, const SnapshotTable& names)
    {
        const uint64_t t0 = ProfNow();
        struct End { Prof& p; uint64_t t0; ~End() { p.recordTicks += ProfNow() - t0; } } end{ prof, t0 };
        if (impostorShots.Open()) impostorShots.ExpectPass();
        const Snapshot& s = *st.snap;
        bool fixedFunction = !s.UsesShaders();
        if (fixedFunction && !s.ffUsed) { Skip(SkipNoShaders, names, s, st.vsIndex, st.psIndex); return; }
        D3D12_VERTEX_BUFFER_VIEW vb[5]{};
        D3D12_INDEX_BUFFER_VIEW ib{};
        if (!mesh->Views(vb[0], ib)) { if (!Stopped()) Skip(SkipNoMesh, names, s, st.vsIndex, st.psIndex); return; }
        Mesh* vm = mesh->vertexOverride ? mesh->vertexOverride : mesh;
        // streams 1 (static lighting colours) and 2 (flex deltas); 3 feeds inputs the mesh lacks
        // The base vertex is applied to each stream's own view and never to the draw (BaseVertexLocation stays 0): a stream's offset, as the
        // stock interface counts it, is for the vertex base + index, so its view starts at offset + base * stride, which lies inside its buffer.
        const INT64 base = mesh->DrawBaseVertex();
        if (!OffsetView(vb[0], base * INT64(vb[0].StrideInBytes))) { Skip(SkipNoMesh, names, s, st.vsIndex, st.psIndex); return; }
        bool staticLit = false;
        D3D12_GPU_VIRTUAL_ADDRESS colorBuffer = 0;      // where the colour stream's buffer starts (the instanced variant reads it there)
        Mesh* colorMesh = vm->DrawColorMesh();
        if (colorMesh && colorMesh->Vertices(vb[1]))
        {
            colorBuffer = colorMesh->dynamic ? vb[1].BufferLocation : colorMesh->VertexBufferVa();
            staticLit = OffsetView(vb[1], vm->DrawColorOffset() + base * INT64(vb[1].StrideInBytes));
        }
        if (!staticLit) vb[1] = { zeroVa, 256, 0 };
        if (!(vm->flexMesh && vm->flexMesh->Vertices(vb[2]) && OffsetView(vb[2], vm->flexOffset + base * INT64(vb[2].StrideInBytes)))) vb[2] = { zeroVa, 256, 0 };
        if (Stopped()) return;   // another thread's dynamic colour or flex mesh: the slice is not kept
        vb[3] = { zeroVa, 256, 0 };
        vb[VertexIdSlot] = vertexIdView;

        // shaders and input layout
        const Compiled *vs = nullptr, *ps = nullptr;
        const Layout* L = nullptr;
        ff::Variant v{};
        sm3::Options vo{}, po{};
        uint32_t shadowMask = 0;
        if (fixedFunction)
        {
            for (int i = 0; i < ff::Stages; i++) if (ff::StageSamples(s, i)) v.texType[i] = st.tex && st.tex->type[i] ? st.tex->type[i] : 2;
            v.xform = st.ffXform; v.clipMask = uint8_t(st.clipMask);
            v.hasColor = (vm->format & VERTEX_COLOR) || staticLit; v.hasSpecular = (vm->format & VERTEX_SPECULAR) != 0;
            const FfPair& pr = FixedFunction(s, st.snapHash, v, shaders);
            vs = pr.vs.get(); ps = pr.ps.get();
            if (!vs || vs->code.empty() || !ps || ps->code.empty()) { Skip(SkipFfNotCompiled, names, s, st.vsIndex, st.psIndex); return; }
            L = InputLayout(vs, vm->format, staticLit);
        }
        else
        {
            vo.clipMask = st.clipMask;
            vs = Shader(shaders, names, s.vs, s.vsStatic, st.vsIndex, false, vo);
            if (!vs || vs->code.empty()) { Skip(SkipVsMissing, names, s, st.vsIndex, st.psIndex); return; }
            L = InputLayout(vs, vm->format, staticLit);
            if (L->uintIn || L->sintIn)
            {
                vo.uintInputs = L->uintIn; vo.sintInputs = L->sintIn;
                vs = Shader(shaders, names, s.vs, s.vsStatic, st.vsIndex, false, vo);
            }
            if (!vs || vs->code.empty()) { Skip(SkipVsMissing, names, s, st.vsIndex, st.psIndex); return; }
            if (s.ps < 0)
            {
                // No pixel shader: D3D9 ran its fixed-function pixel stage. The materials that do
                // this (WriteZ, DepthWrite without alpha clip, Occlusion, WriteStencil: "no pixel
                // shader on Direct3D, doubles fill rate") write neither colour nor alpha and do
                // not alpha test, so only depth and stencil are made: a pipeline without one.
                bool alphaTest = s.alphaTest && s.alphaFunc != SHADER_ALPHAFUNC_ALWAYS;
                if (!depthOnlyDraws || s.colorWrite || s.alphaWrite || alphaTest) { Skip(depthOnlyDraws ? SkipNoPsColour : SkipPsMissing, names, s, st.vsIndex, st.psIndex); return; }
            }
            else
            {
                po.alphaFunc = AlphaFunc(s);
                po.shadowMask = shadowMask = st.tex ? st.tex->depthMask : 0;
                if (quality.softShadows && shadowMask) { po.softShadows = 1; shadowMask |= UseSoftShadows; }
                const bool reversed = frame->reversedDepth;
                if (reversed && shadowMask) { po.reversedZ = 1; shadowMask |= UseReversedZ; }
                po.sm1Textures = st.tex ? st.tex->Sm1Textures() : 0;   // the shader manager drops them for later models
                ps = Shader(shaders, names, s.ps, s.psStatic, st.psIndex, true, po);
                if (!ps || ps->code.empty()) { Skip(SkipPsMissing, names, s, st.vsIndex, st.psIndex); return; }
                if (ps->info.major == 1) shadowMask |= po.sm1Textures << UseSm1TexturesShift;
                if (reversed && !po.reversedZ && ps->info.writesDepth)       // a shader that writes its own depth writes it reversed
                {
                    po.reversedZ = 1; shadowMask |= UseReversedZ;
                    ps = Shader(shaders, names, s.ps, s.psStatic, st.psIndex, true, po);
                    if (!ps || ps->code.empty()) { Skip(SkipPsMissing, names, s, st.vsIndex, st.psIndex); return; }
                }
            }
        }

        // A vertex shader that reads the vertex ID (hardware morphing) gets ID 0 at the vertex its range numbers from. A morphed range numbers
        // from its own base vertex, so its stream stays inside the ID buffer wherever the range lies in the mesh. No other shader reads the
        // stream, and theirs stays at its start: a range that begins past the ID buffer's length is drawn like any other.
        if (L->readsVertexId && !OffsetView(vb[VertexIdSlot], (base - mesh->DrawVertexIdBase()) * INT64(vb[VertexIdSlot].StrideInBytes)))
        {
            Skip(SkipVertexIds, names, s, st.vsIndex, st.psIndex);
            return;
        }

        D3D12_PRIMITIVE_TOPOLOGY topo = Topology(mesh->type);
        D3D12_PRIMITIVE_TOPOLOGY_TYPE tt = topo == D3D_PRIMITIVE_TOPOLOGY_POINTLIST ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
            : (topo == D3D_PRIMITIVE_TOPOLOGY_LINELIST || topo == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP) ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
            : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        bool srgbTarget = s.srgbWrite && st.rt && st.rt->rtvSrgb.ptr;
        DXGI_FORMAT rtf[4] = { st.rt ? (srgbTarget ? st.rt->rtvSrgbFormat : st.rt->rtvFormat) : DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN };
        int nrt = rtf[0] != DXGI_FORMAT_UNKNOWN ? 1 : 0;
        if (nrt && st.rt) for (int k = 0; k < st.rt->extraCount; k++) rtf[nrt++] = st.rt->extraFormat[k];
        DXGI_FORMAT dsf = st.rt ? st.rt->dsvFormat : frame->DepthFormat();
        const UINT samples = st.rt ? st.rt->samples : 1;
        uint64_t key = PipelineKey(st.snapHash, vs, ps, L->hash, tt, st.cullCW, rtf, nrt, dsf, samples);
        auto use = [&]
        {
            PipelineUse u;
            memset(&u, 0, sizeof u);
            u.s = s; u.s.alphaRef = 0; u.s.stencilRef = 0;
            if (fixedFunction) u.ff = v;
            else { u.vsIndex = st.vsIndex; u.psIndex = ps ? st.psIndex : 0; u.clipMask = st.clipMask; u.shadowMask = shadowMask; }
            u.format = vm->format; u.staticLit = staticLit; u.topology = uint8_t(tt); u.cullCW = st.cullCW; u.targets = PackTargets(nrt, samples);
            for (int k = 0; k < nrt; k++) u.rtf[k] = uint32_t(rtf[k]);
            u.dsf = uint32_t(dsf);
            return u;
        };
        const auto make = [&] { return home->MakePipeline(s, vs, ps, L->il, L->nil, tt, st.cullCW, rtf, nrt, dsf, samples); };
        ID3D12PipelineState* pso = nullptr;
        if (!FindPipeline(key, use, make, pso)) return;
        if (!pso) { Skip(SkipPipeline, names, s, st.vsIndex, st.psIndex); return; }

        // what the draw binds
        DrawBindings b;
        b.pso = pso;
        if (st.rt)
        {
            // sRGB writes: the material's shadow state picks the sRGB view of the colour target
            b.setsTargets = true;
            b.targetKey = st.rt->key ^ (srgbTarget ? 1ull << 63 : 0);
            b.rtvCount = st.rt->rtv.ptr ? 1u + UINT(st.rt->extraCount) : 0u;
            b.rtv[0] = srgbTarget ? st.rt->rtvSrgb : st.rt->rtv;
            for (int k = 0; k < 3; k++) b.rtv[1 + k] = st.rt->extra[k];
            b.dsv = st.rt->dsv;
        }
        b.viewport = st.viewport;
        UINT tw = st.rt && st.rt->width ? st.rt->width : frame->width, th = st.rt && st.rt->height ? st.rt->height : frame->height;
        b.scissor = st.scissorOn ? st.scissor : D3D12_RECT{ 0, 0, LONG(tw), LONG(th) };
        b.stencil = s.stencil != 0; b.stencilRef = s.stencilRef;
        // constants (c starts at byte 272; ci and cb come first), uploaded when they changed
        Constants& c = *st.c;
        if (cbEpoch != uploadEpoch) { cbEpoch = uploadEpoch; fixedBuffers.fill({}); vsB = StageCb{}; psB = StageCb{}; }
        if (fixedFunction)
        {
            // the generated shaders' own constants
            static const int noInts[16][4] = {};
            b.cb[0] = ConstantBuffer(noInts, 0, st.ffVs, ff::VsConsts, true, nullptr);
            b.cb[1] = ConstantBuffer(noInts, 0, st.ffPs, ff::PsConsts, true, nullptr);
        }
        else
        {
            b.cb[0] = StageConstants(vsB, vs->info.constF, vs->info.constIB, c.vsLo, c.vsHi, c.vsIntDirty, c.vsInt, c.vsBool, c.vs);
            b.cb[1] = ps ? StageConstants(psB, ps->info.constF, ps->info.constIB, c.psLo, c.psHi, c.psIntDirty, c.psInt, c.psBool, c.ps)
                         : (psB.va ? psB.va : StageConstants(psB, 1, false, c.psLo, c.psHi, c.psIntDirty, c.psInt, c.psBool, c.ps));
            if (verifyConstants)
            {
                VerifyStage(vsB, vs->info, c.vsInt, c.vsBool, c.vs);
                if (ps) VerifyStage(psB, ps->info, c.psInt, c.psBool, c.ps);
            }
        }
        b.cb[2] = FixedConstants(st.fixed);
        static const sm3::Info noPixelShader{};
        ResolveTextures(b, st.tex, ps ? ps->info : noPixelShader, vs->info);
        memcpy(b.vb, vb, sizeof b.vb);
        b.ib = ib; b.topo = topo; b.pass = st.pass;
        b.indexed = ib.SizeInBytes && mesh->type != MATERIAL_POINTS;
        if (impostorShots.Open() && !fixedFunction && ps && n > 0 && nrt == 1 && Groupable(s))
            if (ID3D12PipelineState* atlasPso = samples == 1 ? pso : ImpostorPipeline(key, s, vs, ps, *L, tt, st.cullCW, rtf[0], dsf))
                impostorShots.Take(b, atlasPso, srgbTarget, st.rt ? st.rt->scaleX : 1.0f, st.rt ? st.rt->scaleY : 1.0f, s.alphaWrite, lists, n);

        if (st.coverage) NoteCoverage(st, vs, ps, *L, b, tt, nrt, dsf, samples, lists, n);

        // a static prop's model pass: held, to be drawn with the others of its group as one instanced draw
        if (grouping && instancing && !fixedFunction && ps && st.rt && n > 0 && b.indexed && topo == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST && Groupable(s)
            && ColorsReadable(*L, staticLit, vb[1]))
        {
            sm3::Options ivo = vo, ipo = po;
            ivo.instanced = ipo.instanced = 1;
            const bool waiting = shaderPending;      // a variant still compiling is no wait: the draw is made alone meanwhile
            const Compiled* ivs = Shader(shaders, names, s.vs, s.vsStatic, st.vsIndex, false, ivo);
            const Compiled* ips = ivs && !ivs->code.empty() ? Shader(shaders, names, s.ps, s.psStatic, st.psIndex, true, ipo) : nullptr;
            shaderPending = waiting;
            if (ips && !ips->code.empty())
            {
                const uint64_t instancedKey = InstancedKey(key, ivs, ips);
                if (ID3D12PipelineState* ip = InstancedPipeline(instancedKey, use, s, ivs, ips, *L, tt, st.cullCW, rtf, nrt, dsf, samples))
                {
                    Hold(b, ip, instancedKey, staticLit ? colorBuffer : 0, lists, n);
                    return;
                }
            }
        }
        ReleaseHeld(s.blend ? BatchEnd::BlendedDraw : BatchEnd::OtherDraw);
        Record(b, lists, n);
        draws++;
        if (!ps) depthOnly++;
    }

    // ---- instanced props (docs/instanced-props.md)
    // A static prop's model pass is held while the draws after it may join its group; they are recorded, grouped, before anything
    // else goes on the list (Frame::ReleaseHeld, the next draw that is not held, the end of a parallel run's slice).
    // The held draws are opaque and depth tested: drawn in another order they give the same picture, but for coplanar faces of two
    // props, which z-fight either way.
    static bool Groupable(const Snapshot& s)
    {
        return s.zTest && s.zWrite && (s.zFunc == SHADER_DEPTHFUNC_NEARER || s.zFunc == SHADER_DEPTHFUNC_NEAREROREQUAL) && !s.blend && s.colorWrite
            && !s.stencil && !s.alphaToCoverage && s.polyOffset == SHADER_POLYOFFSET_DISABLE && s.fill != SHADER_POLYMODE_LINE && s.fill != SHADER_POLYMODE_POINT;
    }
    // The instanced vertex shader reads COLOR1 itself: from the static lighting colours (stream 1, four bytes a vertex) or as the
    // zero stream's 0. A COLOR1 the mesh itself carries (its specular colour) it cannot read.
    static bool ColorsReadable(const Layout& L, bool staticLit, const D3D12_VERTEX_BUFFER_VIEW& colors)
    {
        for (int i = 0; i < L.nil; i++)
        {
            const D3D12_INPUT_ELEMENT_DESC& e = L.il[i];
            if (e.SemanticIndex != UINT(sm3::StaticColorIndex) || strcmp(e.SemanticName, "COLOR")) continue;
            if (e.InputSlot == ZeroSlot) return true;
            return e.InputSlot == StaticColorSlot && (!staticLit || colors.StrideInBytes == ColorVertexBytes);
        }
        return true;
    }
    // Records what is held. Each group's draws whose registers lie in the same two upload blocks are one instanced draw; a draw
    // alone is recorded as it would have been. Groups go in the order they began, each group's draws in the order they came.
    void ReleaseHeld(BatchEnd why = BatchEnd::ListWork)
    {
        if (held.empty()) return;
        if (home == this && frame->heldOwner == this) frame->releaseHeld = nullptr;
        heldGroups.clear(); heldGroupOf.clear();
        for (uint32_t i = 0; i < uint32_t(held.size()); i++)
        {
            held[i].next = NoNextHeld;
            auto [at, added] = heldGroupOf.try_emplace(held[i].group, uint32_t(heldGroups.size()));
            // the key is a hash: a draw that does not really match its group's first starts a group of its own
            if (!added && !SameGroup(held[heldGroups[at->second].first], held[i])) { at->second = uint32_t(heldGroups.size()); added = true; }
            if (added) { heldGroups.push_back({ i, i }); continue; }
            HeldGroup& g = heldGroups[at->second];
            held[g.last].next = i;
            g.last = i;
        }
        for (const HeldGroup& g : heldGroups)
            for (uint32_t i = g.first; i != NoNextHeld;)
            {
                const HeldDraw& lead = held[i];
                instanceScratch.clear();
                uint32_t j = i;
                for (; j != NoNextHeld && held[j].vsBlock == lead.vsBlock && held[j].psBlock == lead.psBlock; j = held[j].next)
                {
                    const HeldDraw& d = held[j];
                    instanceScratch.push_back({ uint32_t(d.b.cb[0] - d.vsBlock), uint32_t(d.b.cb[1] - d.psBlock), d.colorOffset, 0 });
                }
                const CPrimList* prims = heldPrims.data() + lead.firstPrim;
                if (instanceScratch.size() == 1) Record(lead.b, prims, int(lead.primCount));
                else RecordInstanced(lead, prims, int(lead.primCount));
                draws++;
                if (groupTally.sampling) groupTally.Add(TallyCall(lead, uint32_t(instanceScratch.size())));
                i = j;
            }
        if (groupTally.sampling) groupTally.EndBatch(why);
        held.clear(); heldPrims.clear();
    }
    // What is held goes unrecorded (a slice not kept, the device going).
    void DropHeld()
    {
        if (home == this && frame && frame->heldOwner == this) frame->releaseHeld = nullptr;
        held.clear(); heldPrims.clear();
    }
    static void ReleaseHeldOf(void* renderer) { static_cast<Renderer*>(renderer)->ReleaseHeld(); }

    // ---- far impostors (docs/impostors.md), on the home renderer: the pictures the draws so far were marked for go into the atlas,
    // then `pictures` are drawn into the scene.
    void DrawImpostors(const Targets& targets, const ImpostorCamera& camera, float toneScale, const impostor::Picture* pictures, uint32_t count)
    {
        TakeImpostorShots();
        if (count) frame->EndHold("far props drawn as pictures");
        if (count) draws += impostors.Draw(*frame, upload, targets, camera, toneScale, pictures, count);
        generation = ~0ull;     // the next draw sets its own root signature, heaps and targets again
    }
    // The upload memory the marked draws' registers lie in starts over: their pictures are not taken.
    void AbandonImpostorShots()
    {
        home->impostors.Fail(impostorShots);
        impostorShots.Clear();
    }
    void PrepareImpostors()
    {
        impostors.Prepare(*frame, (std::max)(msaa.Samples(), 1u), pipelineWaitUnlimited);
        if (impostors.error.empty()) return;
        if (log) log("shaderapi12: %s; far impostors are off", impostors.error.c_str());
        farImpostors = false;
    }

private:
    // vertex streams (VertexSpec, BuildLayout): 1 the static lighting colours, 3 zeros for inputs the mesh lacks, 4 the vertex IDs
    static constexpr UINT StaticColorSlot = 1, ZeroSlot = 3, VertexIdSlot = 4, ColorVertexBytes = 4;
    static constexpr uint32_t NoNextHeld = ~0u;
    struct HeldDraw
    {
        DrawBindings b;
        uint32_t firstPrim = 0, primCount = 0;      // its index ranges, in heldPrims
        uint64_t group = 0;                         // the draws of a group differ only in their registers and colour offset
        ID3D12PipelineState* instancedPso = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS vsBlock = 0, psBlock = 0;   // the upload blocks of b.cb[0] and b.cb[1]
        D3D12_GPU_VIRTUAL_ADDRESS colors = 0;       // the colour stream's buffer; 0 without one
        uint32_t colorOffset = sm3::InstancedNoColors;
        uint32_t next = NoNextHeld;                 // the next draw of its group (ReleaseHeld)
    };
    struct HeldGroup { uint32_t first, last; };
    std::vector<ShaderUse> shaderUses;              // by interned name
    std::vector<HeldDraw> held;
    std::vector<CPrimList> heldPrims;
    std::vector<HeldGroup> heldGroups;
    std::unordered_map<uint64_t, uint32_t> heldGroupOf;
    std::vector<InstanceEntry> instanceScratch;
    std::unordered_map<uint64_t, ID3D12PipelineState*> instancedPsoCache;   // null: the pipeline could not be made
    uint64_t instancedPsoEpoch = 0;

    void Hold(const DrawBindings& b, ID3D12PipelineState* instancedPso, uint64_t instancedKey, D3D12_GPU_VIRTUAL_ADDRESS colors,
              const CPrimList* lists, int n)
    {
        HeldDraw h;
        h.b = b;
        h.firstPrim = uint32_t(heldPrims.size()); h.primCount = uint32_t(n);
        heldPrims.insert(heldPrims.end(), lists, lists + n);
        h.instancedPso = instancedPso;
        h.vsBlock = vsB.block; h.psBlock = psB.block;
        h.colors = colors;
        if (colors) h.colorOffset = uint32_t(b.vb[1].BufferLocation - colors);
        h.group = GroupKey(b, instancedKey, colors, lists, n);
        if (held.empty() && home == this) { frame->releaseHeld = &Renderer::ReleaseHeldOf; frame->heldOwner = this; }
        held.push_back(h);
        heldIn++;
    }
    // Whether two held draws bind the same but their register blocks (cb[0], cb[1]) and where their colours start (vb[1]'s address).
    bool SameGroup(const HeldDraw& a, const HeldDraw& c) const
    {
        const DrawBindings &x = a.b, &y = c.b;
        const auto same = [](const auto& l, const auto& r) { return memcmp(&l, &r, sizeof l) == 0; };
        if (a.instancedPso != c.instancedPso || a.colors != c.colors || a.primCount != c.primCount || x.pso != y.pso || x.setsTargets != y.setsTargets
            || x.targetKey != y.targetKey || !same(x.rtv, y.rtv) || x.dsv.ptr != y.dsv.ptr || x.rtvCount != y.rtvCount || !same(x.viewport, y.viewport)
            || !same(x.scissor, y.scissor) || x.stencil != y.stencil || x.stencilRef != y.stencilRef || x.cb[2] != y.cb[2] || x.samplers != y.samplers
            || !same(x.srv, y.srv) || !same(x.smp, y.smp) || !same(x.vb[0], y.vb[0]) || !same(x.vb[2], y.vb[2]) || !same(x.vb[3], y.vb[3])
            || !same(x.vb[4], y.vb[4]) || x.vb[1].StrideInBytes != y.vb[1].StrideInBytes || !same(x.ib, y.ib) || x.indexed != y.indexed || x.topo != y.topo)
            return false;
        for (uint32_t k = 0; k < a.primCount; k++)
        {
            const CPrimList &p = heldPrims[a.firstPrim + k], &q = heldPrims[c.firstPrim + k];
            if (p.m_FirstIndex != q.m_FirstIndex || p.m_NumIndices != q.m_NumIndices) return false;
        }
        return true;
    }
    // What a group's draws share: everything they bind but their register blocks and where their colours start.
    static uint64_t GroupKey(const DrawBindings& b, uint64_t instancedKey, D3D12_GPU_VIRTUAL_ADDRESS colors, const CPrimList* lists, int n)
    {
        uint64_t h = Mix(Mix(instancedKey, b.targetKey), Mix(b.cb[2], b.samplers));
        h = Mix(h, HashBytes(&b.viewport, sizeof b.viewport));
        h = Mix(h, HashBytes(&b.scissor, sizeof b.scissor));
        for (int i = 0; i < 20; i++)
            if (b.samplers >> i & 1) h = Mix(Mix(h, b.srv[i].ptr), b.smp[i].ptr);
        h = Mix(h, HashBytes(&b.vb[0], sizeof b.vb[0]));
        h = Mix(h, HashBytes(&b.vb[2], 3 * sizeof b.vb[2]));
        h = Mix(h, Mix(colors, b.vb[1].StrideInBytes));
        h = Mix(h, HashBytes(&b.ib, sizeof b.ib));
        for (int i = 0; i < n; i++) h = Mix(h, uint64_t(uint32_t(lists[i].m_FirstIndex)) << 32 | uint32_t(lists[i].m_NumIndices));
        return h;
    }
    // A draw call made of `count` held draws, for the tally: GroupKey's parts, but for what draws of one kind should always share.
    GroupTally::Call TallyCall(const HeldDraw& lead, uint32_t count) const
    {
        const DrawBindings& b = lead.b;
        GroupTally::Call call;
        call.mesh = Mix(HashBytes(&b.vb[0], sizeof b.vb[0]), HashBytes(&b.ib, sizeof b.ib));
        for (uint32_t i = 0; i < lead.primCount; i++)
        {
            const CPrimList& p = heldPrims[lead.firstPrim + i];
            call.mesh = Mix(call.mesh, uint64_t(uint32_t(p.m_FirstIndex)) << 32 | uint32_t(p.m_NumIndices));
        }
        call.pipeline = Mix(reinterpret_cast<uintptr_t>(lead.instancedPso), b.targetKey);
        for (int i = 0; i < 20; i++)
            if (b.samplers >> i & 1) call.textures = Mix(Mix(call.textures, b.srv[i].ptr), b.smp[i].ptr);
        call.colors = lead.colors;
        call.draws = count;
        return call;
    }
    // The pipeline of an instanced variant pair; null until it is made (offline tests: made at once). The warm-up makes it, while the
    // map loads when it was drawn there before; without a warm-up, or when that could not, the home renderer's thread does.
    // `use` gives the record of the pipeline it is a variant of.
    template <class Use>
    ID3D12PipelineState* InstancedPipeline(uint64_t key, const Use& use, const Snapshot& s, const Compiled* vs, const Compiled* ps, const Layout& L,
        D3D12_PRIMITIVE_TOPOLOGY_TYPE tt, bool cullCW, const DXGI_FORMAT* rtf, int nrt, DXGI_FORMAT dsf, UINT samples)
    {
        InstancedPipelines& made = home->instancedPipelines;
        PipelineSource* const warm = home->source;
        // emptied when the map changes too: each pipeline's next draw reports its use
        const uint64_t epoch = made.Epoch() << 32 | (warm ? warm->epoch.load(std::memory_order_relaxed) : 0);
        if (epoch != instancedPsoEpoch) { instancedPsoCache.clear(); instancedPsoEpoch = epoch; }
        if (auto it = instancedPsoCache.find(key); it != instancedPsoCache.end()) return it->second;
        ID3D12PipelineState* p = nullptr;
        InstancedPipelines::State state = made.Find(key, p);
        const auto instancedUse = [&use] { PipelineUse u = use(); u.shadowMask |= UseInstanced; return u; };
        if (state == InstancedPipelines::State::Unknown && warm)
        {
            ComPtr<ID3D12PipelineState> ready;
            const PipelineSource::Answer a = warm->Find(key, instancedUse(), pipelineWaitUnlimited ? 1e9 : 0.0, ready);
            if (a == PipelineSource::Pending) return nullptr;
            if (a == PipelineSource::Ready) { made.Add(key, std::move(ready)); state = made.Find(key, p); }
        }
        if (state == InstancedPipelines::State::Unknown)
        {
            InstancedPipelines::Job job;
            job.key = key;
            Describe(job.desc, instancedRoot.Get(), s, vs, ps, L.il, L.nil, tt, cullCW, rtf, nrt, dsf, samples);
            job.vs = vs->code; job.ps = ps->code;
            std::copy(L.il, L.il + L.nil, job.layout);
            job.root = instancedRoot;
            made.Request(dev, std::move(job), pipelineWaitUnlimited);
            state = made.Find(key, p);
        }
        if (state == InstancedPipelines::State::Ready || state == InstancedPipelines::State::Failed)
        {
            instancedPsoCache.emplace(key, p);
            if (p && warm) warm->Used(instancedUse());
        }
        return p;
    }

    void TakeImpostorShots()
    {
        if (impostorShots.pictures.empty()) return;
        if (!impostors.Ready()) { AbandonImpostorShots(); return; }
        auto* l = frame->List();
        impostors.BeginPictures(l);
        for (const ImpostorShots::Picture& p : impostorShots.pictures)
        {
            if (!p.whole) { impostors.SetFailed(p.capture); continue; }
            impostors.ClearTile(l, p.capture);
            for (uint32_t i = p.firstShot; i < p.firstShot + p.shotCount; i++)
            {
                const ImpostorShots::Shot& shot = impostorShots.shots[i];
                DrawBindings b = shot.bindings;
                impostors.Aim(b, shot, p.capture);
                Record(b, impostorShots.prims.data() + shot.firstPrim, int(shot.primCount));
                draws++;
            }
            impostors.Store(p);
        }
        impostors.EndPictures(l);
        impostorShots.Clear();
    }
    // A multisampled draw's pipeline for the atlas, which has one sample; null until it is made.
    ID3D12PipelineState* ImpostorPipeline(uint64_t key, const Snapshot& s, const Compiled* vs, const Compiled* ps, const Layout& L,
        D3D12_PRIMITIVE_TOPOLOGY_TYPE tt, bool cullCW, DXGI_FORMAT rtf, DXGI_FORMAT dsf)
    {
        InstancedPipelines& made = home->impostorPipelines;
        ID3D12PipelineState* p = nullptr;
        if (made.Find(key, p) != InstancedPipelines::State::Unknown) return p;
        InstancedPipelines::Job job;
        job.key = key;
        Describe(job.desc, root.Get(), s, vs, ps, L.il, L.nil, tt, cullCW, &rtf, 1, dsf);
        job.vs = vs->code; job.ps = ps->code;
        std::copy(L.il, L.il + L.nil, job.layout);
        job.root = root;
        made.Request(dev, std::move(job), pipelineWaitUnlimited);
        made.Find(key, p);
        return p;
    }

    // ---- the skybox's coverage (sky_coverage.h): what this draw means to it.
    void NoteCoverage(const DrawState& st, const Compiled* vs, const Compiled* ps, const Layout& L, const DrawBindings& b,
        D3D12_PRIMITIVE_TOPOLOGY_TYPE tt, int targets, DXGI_FORMAT dsf, UINT samples, const CPrimList* lists, int n)
    {
        if (!sky.Watching() || sky.Ended()) return;
        const Snapshot& s = *st.snap;
        if (sky.At() != SkyCoverage::Phase::Main)
        {
            sky.SkyDraw(st.coverage, s.alphaWrite != 0, s.zTest && s.zWrite, b.stencil);
            if ((st.coverage & CoverageCounted) && (st.coverage & CoverageSceneDepth)) NoteArea(SkyCoverage::Part::Uncover, st, vs, L, b, tt, dsf, samples, lists, n);
        }
        else NoteMainDraw(st, vs, ps, L, b, tt, targets, dsf, samples, lists, n);
        if (sky.Ended() && home == this) frame->EndHold(sky.Ended());
    }
    void NoteMainDraw(const DrawState& st, const Compiled* vs, const Compiled* ps, const Layout& L, const DrawBindings& b,
        D3D12_PRIMITIVE_TOPOLOGY_TYPE tt, int targets, DXGI_FORMAT dsf, UINT samples, const CPrimList* lists, int n)
    {
        const Snapshot& s = *st.snap;
        if ((st.coverage & CoverageModel) || (!(st.coverage & CoverageWorldPlace) && sky.HasCover())) { sky.End("the world was drawn"); return; }
        if (!(st.coverage & CoverageSceneDepth) || !s.zTest || !s.zWrite) return;
        const bool overwrites = (st.coverage & CoverageSceneColor) && targets == 1 && ps && !s.blend && s.colorWrite && (s.alphaWrite || !sky.SkyWritesAlpha());
        const bool covers = overwrites && !s.alphaTest && !s.alphaToCoverage && !b.stencil && s.zFunc == SHADER_DEPTHFUNC_NEAREROREQUAL
            && s.polyOffset == SHADER_POLYOFFSET_DISABLE && tt == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE && !ps->info.writesDepth && !Discards(*ps);
        if (overwrites && !covers) return;      // leaves nothing of the skybox where it writes depth: no cover, and none lost
        // where a writer that is no cover is nearest the skybox shows; its depth can be repeated unless its pixel shader makes it
        const bool ownDepth = !ps || !ps->info.writesDepth;
        NoteArea(covers ? SkyCoverage::Part::Cover : ownDepth ? SkyCoverage::Part::Depth : SkyCoverage::Part::Uncover, st, vs, L, b, tt, dsf, samples, lists, n);
    }
    // Puts the draw on the front list. The list binds no textures. What covers may be left out of it; the other parts may not.
    void NoteArea(SkyCoverage::Part part, const DrawState& st, const Compiled* vs, const Layout& L, const DrawBindings& b, D3D12_PRIMITIVE_TOPOLOGY_TYPE tt,
        DXGI_FORMAT dsf, UINT samples, const CPrimList* lists, int n)
    {
        const bool repeatable = !(b.samplers >> 16) && !sky.Full();
        ID3D12PipelineState* pso = repeatable ? CoveragePipeline(part, *st.snap, vs, L, tt, st.cullCW, dsf, samples) : nullptr;
        if (!pso)
        {
            if (part != SkyCoverage::Part::Cover) sky.End(sky.Full() ? "enough draws" : "a draw that cannot be repeated");
            return;
        }
        SkyCoverage::Draw d;
        d.pso = pso;
        d.vertexRegisters = b.cb[0]; d.fixedRegisters = b.cb[2];
        memcpy(d.vb, b.vb, sizeof d.vb);
        d.ib = b.ib; d.viewport = b.viewport; d.scissor = b.scissor; d.topo = b.topo; d.indexed = b.indexed;
        d.part = part;
        sky.Add(d, b.dsv, dsf, samples, lists, n);
    }
    bool Discards(const Compiled& ps)
    {
        const auto at = sky.discards.find(ps.id);
        return at != sky.discards.end() ? at->second : sky.discards.emplace(ps.id, ShaderDiscards(ps.code)).first->second;
    }
    // The draw's vertex shader over the same triangles, without a pixel shader. For a Depth part it keeps the nearest depth, for a
    // Cover it marks the samples that are not behind one, for an Uncover it writes the viewport's depth. Null until it is made.
    ID3D12PipelineState* CoveragePipeline(SkyCoverage::Part part, const Snapshot& s, const Compiled* vs, const Layout& L, D3D12_PRIMITIVE_TOPOLOGY_TYPE tt, bool cullCW,
        DXGI_FORMAT dsf, UINT samples)
    {
        InstancedPipelines& made = home->coveragePipelines;
        if (const uint64_t e = made.Epoch(); e != sky.pipelineEpoch) { sky.pipelines.clear(); sky.pipelineEpoch = e; }
        const uint64_t key = Mix(Mix(vs->id, L.hash), uint64_t(part) << 56 | uint64_t(tt) << 48 | uint64_t(cullCW) << 40 | uint64_t(s.cull != 0) << 32 | uint64_t(s.fill) << 24
                                                          | uint64_t(samples) << 16 | uint64_t(s.polyOffset) << 8 | uint64_t(dsf));
        if (const auto at = sky.pipelines.find(key); at != sky.pipelines.end()) return at->second;
        ID3D12PipelineState* p = nullptr;
        InstancedPipelines::State state = made.Find(key, p);
        if (state == InstancedPipelines::State::Unknown)
        {
            Snapshot depthOnly = s;
            depthOnly.zTest = 1; depthOnly.zWrite = part != SkyCoverage::Part::Cover;
            depthOnly.zFunc = part == SkyCoverage::Part::Uncover ? SHADER_DEPTHFUNC_ALWAYS : SHADER_DEPTHFUNC_NEAREROREQUAL;
            depthOnly.colorWrite = depthOnly.alphaWrite = depthOnly.blend = depthOnly.alphaTest = depthOnly.alphaToCoverage = 0;
            if (part != SkyCoverage::Part::Depth) depthOnly.polyOffset = SHADER_POLYOFFSET_DISABLE;
            depthOnly.stencil = part == SkyCoverage::Part::Cover;
            depthOnly.stencilFunc = SHADER_STENCILFUNC_ALWAYS;
            depthOnly.stencilFail = depthOnly.stencilZFail = SHADER_STENCILOP_KEEP; depthOnly.stencilPass = SHADER_STENCILOP_SET_TO_REFERENCE;
            depthOnly.stencilMask = depthOnly.stencilWriteMask = 0xFF;
            InstancedPipelines::Job job;
            job.key = key;
            Describe(job.desc, root.Get(), depthOnly, vs, nullptr, L.il, L.nil, tt, cullCW, nullptr, 0, dsf, samples);
            job.vs = vs->code;
            std::copy(L.il, L.il + L.nil, job.layout);
            job.root = root;
            made.Request(dev, std::move(job), pipelineWaitUnlimited);
            state = made.Find(key, p);
        }
        if (state == InstancedPipelines::State::Ready || state == InstancedPipelines::State::Failed) sky.pipelines.emplace(key, p);
        return p;
    }

    // The list's root signature: the draw path's or the instanced variant's. Another one leaves every root argument unset.
    void BindRoot(ID3D12GraphicsCommandList* l, bool instanced)
    {
        ID3D12RootSignature* want = instanced ? instancedRoot.Get() : root.Get();
        if (generation != ListGeneration())
        {
            generation = ListGeneration();
            l->SetGraphicsRootSignature(want);
            ID3D12DescriptorHeap* h[2] = { srvHeap.Get(), smpHeap.Get() };
            l->SetDescriptorHeaps(2, h);
            lastPso = nullptr; targetKey = ~0ull; lastRef = ~0u; lastTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
            memset(&lastVp, 0, sizeof lastVp); memset(&lastSc, 0, sizeof lastSc);
            memset(lastVb, 0, sizeof lastVb); memset(&lastIb, 0, sizeof lastIb);
        }
        else if (instancedRootBound == instanced) return;
        else l->SetGraphicsRootSignature(want);
        instancedRootBound = instanced;
        memset(boundSrv, 0, sizeof boundSrv); memset(boundSmp, 0, sizeof boundSmp); memset(boundCb, 0, sizeof boundCb);
    }
    // Every binding of a draw but the root signature, each set only when it differs from the list's.
    void BindDraw(ID3D12GraphicsCommandList* l, const DrawBindings& b, ID3D12PipelineState* pso)
    {
        if (b.setsTargets && b.targetKey != targetKey)
        {
            targetKey = b.targetKey;
            l->OMSetRenderTargets(b.rtvCount, b.rtvCount ? b.rtv : nullptr, FALSE, b.dsv.ptr ? &b.dsv : nullptr);
        }
        if (pso != lastPso) { l->SetPipelineState(pso); lastPso = pso; }
        if (memcmp(&b.viewport, &lastVp, sizeof lastVp)) { l->RSSetViewports(1, &b.viewport); lastVp = b.viewport; }
        if (memcmp(&b.scissor, &lastSc, sizeof lastSc)) { l->RSSetScissorRects(1, &b.scissor); lastSc = b.scissor; }
        if (b.stencil && b.stencilRef != lastRef) { l->OMSetStencilRef(b.stencilRef); lastRef = b.stencilRef; }
        for (UINT k = 0; k < 3; k++)
            if (boundCb[k] != b.cb[k]) { l->SetGraphicsRootConstantBufferView(k, b.cb[k]); boundCb[k] = b.cb[k]; }
        for (int i = 0; i < 20; i++)
        {
            if (!(b.samplers >> i & 1)) continue;
            UINT srvParam = i < 16 ? 3 + UINT(i) : 35 + UINT(i - 16), smpParam = i < 16 ? 19 + UINT(i) : 39 + UINT(i - 16);
            if (boundSrv[i].ptr != b.srv[i].ptr) { l->SetGraphicsRootDescriptorTable(srvParam, b.srv[i]); boundSrv[i] = b.srv[i]; }
            if (boundSmp[i].ptr != b.smp[i].ptr) { l->SetGraphicsRootDescriptorTable(smpParam, b.smp[i]); boundSmp[i] = b.smp[i]; }
        }
        if (memcmp(b.vb, lastVb, sizeof lastVb)) { l->IASetVertexBuffers(0, 5, b.vb); memcpy(lastVb, b.vb, sizeof lastVb); }
        if (b.topo != lastTopo) { l->IASetPrimitiveTopology(b.topo); lastTopo = b.topo; }
        if (b.indexed && memcmp(&b.ib, &lastIb, sizeof b.ib)) { l->IASetIndexBuffer(&b.ib); lastIb = b.ib; }
    }
    void Record(const DrawBindings& b, const CPrimList* lists, int n)
    {
        auto* l = RecordList();
        Marks().Enter(l, b.pass);
        Marks().CountDraw();
        BindRoot(l, false);
        BindDraw(l, b, b.pso);
        for (int i = 0; i < n; i++)
        {
            if (lists[i].m_NumIndices <= 0) continue;
            if (b.indexed) l->DrawIndexedInstanced(UINT(lists[i].m_NumIndices), 1, UINT(lists[i].m_FirstIndex), 0, 0);
            else l->DrawInstanced(UINT(lists[i].m_NumIndices), 1, UINT(lists[i].m_FirstIndex), 0);
            prims++;
        }
    }
    // The instances in instanceScratch, drawn with `lead`'s bindings through the instanced variant.
    void RecordInstanced(const HeldDraw& lead, const CPrimList* lists, int n)
    {
        const UINT instances = UINT(instanceScratch.size());
        const Alloc table = Temp(instanceScratch.data(), sizeof(InstanceEntry) * instances, sizeof(InstanceEntry));
        auto* l = RecordList();
        Marks().Enter(l, lead.b.pass);
        Marks().CountDraw();
        BindRoot(l, true);
        BindDraw(l, lead.b, lead.instancedPso);
        l->SetGraphicsRootShaderResourceView(RootVsBlock, lead.vsBlock);
        l->SetGraphicsRootShaderResourceView(RootTable, table.va);
        l->SetGraphicsRootShaderResourceView(RootPsBlock, lead.psBlock);
        l->SetGraphicsRootShaderResourceView(RootColors, lead.colors ? lead.colors : zeroVa);
        for (int i = 0; i < n; i++)
        {
            if (lists[i].m_NumIndices <= 0) continue;
            l->DrawIndexedInstanced(UINT(lists[i].m_NumIndices), instances, UINT(lists[i].m_FirstIndex), 0, 0);
            prims++;
        }
        instancedOut++;
        instancesDrawn += instances;
    }
    // Each sampler register the shaders declare points at its texture's view and its sampler state, or at a null view of the
    // declared type and the default sampler.
    void ResolveTextures(DrawBindings& b, const TextureSet* t, const sm3::Info& psi, const sm3::Info& vsi)
    {
        for (int i = 0; i < 20; i++)
        {
            int type = i < 16 ? psi.samplerType[i] : vsi.samplerType[i - 16];
            if (!type) continue;
            b.samplers |= 1u << i;
            int want = type >= 2 && type <= 4 ? type : 2;
            bool has = t && t->srv[i].ptr && t->type[i] == want;
            if (!has) unbound |= 1u << i;
            b.srv[i] = has ? t->srv[i] : nullSrv[want];
            b.smp[i] = has ? t->smp[i] : (i < 16 && want == 2 && t && (t->depthMask >> i & 1)) ? compareSmp : defaultSmp;
        }
    }

public:

    // gfx_aa: smooths the back buffer. Its own bindings replace the draw path's.
    bool SmoothBackBuffer()
    {
        bool done = smoother.Apply(*frame, retire);
        generation = ~0ull;
        return done;
    }

    // gfx_render_scale, at the first draw of the scene: what the back buffer and its depth buffer hold goes into the small
    // targets, and the frame's draws to the back buffer with it, until FinishScene. False: drawn at full size (the scaler's
    // Error() says when that is for good).
    bool BeginRenderScale()
    {
        if (!frame->depthReadable || !scaler.Prepare(*frame, retire, quality.renderScale)) return false;
        const SceneTargets& scene = scaler.Targets();
        scaler.TakeAsTarget(frame->List());
        frame->BackTo(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        const RECT from{ 0, 0, LONG(frame->width), LONG(frame->height) }, to{ 0, 0, LONG(scene.width), LONG(scene.height) };
        if (!Blit(frame->Back(), Frame::SdrFormat, frame->width, frame->height, from, scene.rtv, Frame::SdrFormat, to, true)) return false;
        scaler.Begin(*frame);
        sceneTargetsVersion++;
        generation = ~0ull;
        return true;
    }
    void DropRenderScale()
    {
        if (!scaler.Active()) return;
        scaler.Drop(*frame);
        sceneTargetsVersion++;
        generation = ~0ull;
    }
    // The passes over the scene write their descriptors again when the picture's size changes. Between frames that comes with
    // a mode change, which waits for the GPU; a scene drawn small after one at full size, or the other way round, waits here.
    void SettlePassSize()
    {
        if (passWidth && (passWidth != frame->width || passHeight != frame->height)) frame->Idle();
        passWidth = frame->width; passHeight = frame->height;
    }
    // Before the depth buffer of the scene, or the full-size one of the other render targets, is used (SceneScaler::ShareDepth).
    void ShareDepth(SceneScaler::Holder user)
    {
        if (scaler.Holds(user)) return;
        frame->EndHold("the depth buffer was copied");
        if (scaler.ShareDepth(*frame, user)) generation = ~0ull;
    }

    // The passes over the finished scene that are on, in this order: the multisampled scene resolved
    // into the back buffer and the frame's depth buffer, ambient occlusion (from the depth buffer, so
    // before anything clears it), the HDR curve on the picture occlusion darkened, and the
    // anti-aliasing method's pass over the result. A scene drawn small gets them at its size, and is then upscaled into the back
    // buffer and sharpened there. `hdr`: the map has HDR lighting. Their own bindings
    // replace the draw path's. A pass that fails stays off; the caller reads its error.
    void FinishScene(bool hdr)
    {
        frame->EndHold("the scene ended");
        EndMultisampling();
        const bool scaledDown = scaler.Active();
        if (quality.ReadsDepth()) ShareDepth(SceneScaler::Holder::Scene);
        {
            const SceneSize sceneSize(*frame);
            RunScenePasses(hdr, scaledDown);
        }
        if (scaledDown)
        {
            scaler.Finish(*frame);
            sharpener.Apply(*frame, retire);
            sceneTargetsVersion++;
        }
        generation = ~0ull;
    }
    // The module a method runs in, null for the renderer's own methods.
    AaModuleRuntime* AaModuleOf(AaMethod m) { return m == AaMethod::Dlaa ? &taa.dlaa : m == AaMethod::Fsr ? &taa.fsr : nullptr; }
    // upscaled: the picture is sharpened after its upscaling and not here.
    void RunScenePasses(bool hdr, bool upscaled)
    {
        SettlePassSize();
        if (quality.ssao && frame->depthReadable)
        {
            frame->Mark(GpuPass::AmbientOcclusion);
            ssao.Apply(*frame, retire, sceneProjection, { frame->depth.Get(), frame->DepthReadFormat(), D3D12_RESOURCE_STATE_DEPTH_WRITE }, viewModelDepth, frame->reversedDepth);
        }
        if (quality.hdrTonemap && hdr)
        {
            frame->Mark(GpuPass::ToneCurve);
            tonemapper.Apply(*frame, retire);
        }
        if (quality.aa != AaMethod::None) frame->Mark(GpuPass::AntiAliasing);
        sceneView.viewModelDepth = viewModelDepth;
        if (sceneProjection.Valid())
        {
            sceneView.nearPlane = sceneProjection.NearPlane(); sceneView.farPlane = sceneProjection.FarPlane();
            sceneView.verticalFov = sceneProjection.VerticalFov();
        }
        switch (quality.aa)
        {
        case AaMethod::Smaa: smoother.Apply(*frame, retire); break;
        case AaMethod::Taa: taa.Apply(*frame, retire, sceneView); break;
        case AaMethod::Sharpen: if (!upscaled) sharpener.Apply(*frame, retire); break;
        case AaMethod::Dlaa: case AaMethod::Fsr: taa.ApplyModule(*AaModuleOf(quality.aa), motion, *frame, retire, sceneView); break;
        default: break;
        }
        if (quality.frameGeneration) DecideGeneration();
    }
    // Generated frames: whether one is made from this frame, now that its scene is complete, and if so the scene's depth and motion
    // handed over. The picture without the interface follows once the scene is in the back buffer (Frame::CaptureScene).
    void DecideGeneration()
    {
        FrameGeneration& generation = frame->frameGen;
        FrameGeneration::Scene scene;
        scene.finished = true;
        scene.viewValid = mainView.valid;
        scene.motionReady = mainView.valid && motion.Ready(*frame, retire);
        scene.interfaceBefore = interfaceBeforeScene; scene.coveredBefore = sceneCoveredBefore;
        G64FgView v{};
        if (mainView.valid) mainView.Describe(v);
        memcpy(scene.eye, v.eye, sizeof scene.eye); memcpy(scene.forward, v.forward, sizeof scene.forward);
        scene.verticalFov = v.verticalFov;
        if (generation.Decide(scene, true, frame->PresentsWithVsync()))
        {
            Reprojection toLast;
            const bool continues = toLast.Set(mainView.viewProjection, lastMainView.valid ? &lastMainView.viewProjection : nullptr, viewModelDepth, frame->reversedDepth);
            frame->Mark(GpuPass::FrameGeneration);
            ID3D12GraphicsCommandList* l = frame->List();
            sa12::Transition(l, { { frame->depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, SceneMotion::ReadState } });
            motion.Make(*frame, toLast);
            v.list = l;
            v.depth = frame->depth.Get(); v.motion = motion.Picture();
            v.renderWidth = frame->width; v.renderHeight = frame->height;
            v.jitterX = sceneView.jitter.pixelX; v.jitterY = sceneView.jitter.pixelY;
            v.reset = continues ? 0u : 1u;
            generation.Generate(v, frame->interfaceFree.Get());
            sa12::Transition(l, { { frame->depth.Get(), SceneMotion::ReadState, D3D12_RESOURCE_STATE_DEPTH_WRITE } });
        }
        else if (!motion.Error().empty() && !motionErrorTold)
        {
            motionErrorTold = true;
            log("shaderapi12: %s; no frames are generated", motion.Error().c_str());
        }
    }
    // The back buffer's draws go to the back buffer again, the multisampled scene resolved into it (msaa.h).
    void EndMultisampling()
    {
        if (!msaa.Active()) return;
        frame->Mark(GpuPass::AntiAliasing);
        msaa.Finish(*frame);
        sceneTargetsVersion++;
        generation = ~0ull;
    }
    // A copy or read of the back buffer within the multisampled scene: what is drawn so far is resolved into it.
    void ResolveScene()
    {
        if (!msaa.Active()) return;
        frame->Mark(GpuPass::Copies);
        msaa.ResolveColor(*frame);
    }

    // A scaled or format-converting copy: one triangle sampling src's rect into dst's rect.
    // The caller puts src in a shader resource state and dst in the render target state.
    // dstSamples: samples per pixel of dst (the multisampled scene, msaa.h).
    bool Blit(ID3D12Resource* src, DXGI_FORMAT srcFormat, UINT srcW, UINT srcH, const RECT& sr,
              D3D12_CPU_DESCRIPTOR_HANDLE dst, DXGI_FORMAT dstFormat, const RECT& dr, bool linear, UINT dstSamples = 1)
    {
        if (!blitRoot && !MakeBlit()) return false;
        ID3D12PipelineState* pso = BlitPipeline(dstFormat, dstSamples);
        if (!pso) return false;
        UINT ringStart = SrvBlit + SrvBlitPerFrame * frame->slot;
        if (blitCursor < ringStart || blitCursor >= ringStart + SrvBlitPerFrame) blitCursor = ringStart;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = SrvCpu(blitCursor);
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = SrvGpu(blitCursor);
        blitCursor++;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = srcFormat; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(src, &sd, cpu);
        float c[8] = { sr.left / float(srcW), sr.top / float(srcH), sr.right / float(srcW), sr.bottom / float(srcH), linear ? 1.0f : 0.0f, 0, 0, 0 };
        auto* l = frame->List();
        if (generation != frame->generation)
        {
            ID3D12DescriptorHeap* h[2] = { srvHeap.Get(), smpHeap.Get() };
            l->SetDescriptorHeaps(2, h);
        }
        l->SetGraphicsRootSignature(blitRoot.Get());
        l->SetPipelineState(pso);
        l->SetGraphicsRoot32BitConstants(0, 8, c, 0);
        l->SetGraphicsRootDescriptorTable(1, gpu);
        l->OMSetRenderTargets(1, &dst, FALSE, nullptr);
        D3D12_VIEWPORT v{ float(dr.left), float(dr.top), float(dr.right - dr.left), float(dr.bottom - dr.top), 0, 1 };
        D3D12_RECT sc{ dr.left, dr.top, dr.right, dr.bottom };
        l->RSSetViewports(1, &v); l->RSSetScissorRects(1, &sc);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        l->DrawInstanced(3, 1, 0, 0);
        generation = ~0ull;     // the next draw sets its own root signature, heaps and targets again
        return true;
    }

private:
    ComPtr<ID3D12RootSignature> blitRoot;
    std::vector<uint8_t> blitVs, blitPs;
    static constexpr UINT BlitConstants = 8;
    std::unordered_map<int, ComPtr<ID3D12PipelineState>> blitPsos;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serializeRoot = nullptr;
    ComPtr<ID3D12Resource> readback;

    ID3D12PipelineState* BlitPipeline(DXGI_FORMAT dstFormat, UINT samples = 1)
    {
        ComPtr<ID3D12PipelineState>& pso = blitPsos[int(dstFormat) | int(samples) << 16];
        if (!pso)
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = blitRoot.Get();
            pd.VS = { blitVs.data(), blitVs.size() }; pd.PS = { blitPs.data(), blitPs.size() };
            pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
            pd.SampleMask = ~0u;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; pd.RasterizerState.DepthClipEnable = TRUE;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1; pd.RTVFormats[0] = dstFormat; pd.SampleDesc.Count = samples;
            if (FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)))) lastError = "blit pipeline not made";
        }
        return pso.Get();
    }
    bool MakeBlit()
    {
        static const char* code =
            "Texture2D t : register(t0); SamplerState sp : register(s0); SamplerState sl : register(s1);\n"
            "cbuffer c : register(b0) { float4 r; float4 m; }\n"
            "void vs(uint id : SV_VertexID, out float4 p : SV_Position, out float2 uv : TEXCOORD0) { float2 t2 = float2((id << 1) & 2, id & 2); uv = lerp(r.xy, r.zw, t2); p = float4(t2 * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
            "float4 ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return m.x > 0.5 ? t.SampleLevel(sl, uv, 0) : t.SampleLevel(sp, uv, 0); }\n";
        HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = m ? reinterpret_cast<pD3DCompile>(GetProcAddress(m, "D3DCompile")) : nullptr;
        if (!compile || !serializeRoot) { lastError = "no compiler for the blit"; return false; }
        ID3DBlob *b = nullptr, *e = nullptr;
        if (FAILED(compile(code, strlen(code), "blit", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &b, &e))) return false;
        blitVs.assign(static_cast<uint8_t*>(b->GetBufferPointer()), static_cast<uint8_t*>(b->GetBufferPointer()) + b->GetBufferSize()); b->Release();
        if (FAILED(compile(code, strlen(code), "blit", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &b, &e))) return false;
        blitPs.assign(static_cast<uint8_t*>(b->GetBufferPointer()), static_cast<uint8_t*>(b->GetBufferPointer()) + b->GetBufferSize()); b->Release();
        D3D12_DESCRIPTOR_RANGE range{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        D3D12_ROOT_PARAMETER rp[2]{};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants = { 0, 0, BlitConstants }; rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable = { 1, &range }; rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC st[2]{};
        for (int i = 0; i < 2; i++)
        {
            st[i].Filter = i ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
            st[i].AddressU = st[i].AddressV = st[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            st[i].MaxLOD = D3D12_FLOAT32_MAX; st[i].ShaderRegister = UINT(i); st[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        D3D12_ROOT_SIGNATURE_DESC rd{ 2, rp, 2, st, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ComPtr<ID3DBlob> sb, se;
        if (FAILED(serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sb, &se)) ||
            FAILED(dev->CreateRootSignature(0, sb->GetBufferPointer(), sb->GetBufferSize(), IID_PPV_ARGS(&blitRoot))))
        { lastError = "blit root signature not made"; return false; }
        return true;
    }

    // The D9Fixed buffer with these contents: one of the last ones made, else a new one in place of the oldest.
    D3D12_GPU_VIRTUAL_ADDRESS FixedConstants(const float (&values)[64])
    {
        for (size_t back = 0; back < fixedBuffers.size(); back++)
        {
            const FixedBuffer& made = fixedBuffers[(fixedLatest + fixedBuffers.size() - back) % fixedBuffers.size()];
            if (made.va && !memcmp(made.values, values, sizeof values)) return made.va;
        }
        fixedLatest = (fixedLatest + 1) % fixedBuffers.size();
        FixedBuffer& next = fixedBuffers[fixedLatest];
        next.va = Temp(values, sizeof values, 256).va;
        memcpy(next.values, values, sizeof values);
        return next.va;
    }

    // A constant buffer: ci and cb (when the shader reads them), then c0 .. c[constF-1].
    D3D12_GPU_VIRTUAL_ADDRESS ConstantBuffer(const int (*ci)[4], uint32_t cb, const float (*cf)[4], int constF, bool ints, uint8_t** cpu,
                                             D3D12_GPU_VIRTUAL_ADDRESS* block = nullptr)
    {
        int n = constF > 0 ? constF : 1;
        uint64_t bytes = 272 + 16ull * uint64_t(n);
        Alloc a = Temp(nullptr, Stream::Align(bytes, 256), 256);
        if (ints)
        {
            memcpy(a.cpu, ci, 256);
            memcpy(a.cpu + 256, &cb, 4);
            memset(a.cpu + 260, 0, 12);
        }
        memcpy(a.cpu + 272, cf, size_t(16 * n));
        prof.cbBytes += (ints ? 272 : 0) + 16ull * uint64_t(n);
        cbUploads++;
        if (cpu) *cpu = a.cpu;
        if (block) *block = a.va - a.offset;
        return a.va;
    }

    // A stage's constants for a shader reading c0 .. c[constF-1] (and ci/cb when readsInts): the
    // last buffer when none of those registers changed since it was made, else a new one.
    D3D12_GPU_VIRTUAL_ADDRESS StageConstants(StageCb& b, int constF, bool readsInts, int& lo, int& hi, bool& intDirty,
                                             const int (*ci)[4], uint32_t cb, const float (*cf)[4])
    {
        int need = constF > 0 ? constF : 1;
        if (constantReuse && b.va && need <= b.regs && !(lo < hi && lo < need) && !(readsInts && (!b.ints || intDirty)))
        {
            // the registers written since are not read by this shader: the buffer stays valid below them
            if (lo < hi && lo < b.regs) b.regs = lo;
            if (intDirty) b.ints = false;
            lo = Constants::VsFloat; hi = 0; intDirty = false;
            cbReused++;
            return b.va;
        }
        bool ints = readsInts || !constantReuse;
        b.va = ConstantBuffer(ci, cb, cf, need, ints, &b.cpu, &b.block);
        b.regs = need; b.ints = ints;
        lo = Constants::VsFloat; hi = 0; intDirty = false;
        return b.va;
    }
    void VerifyStage(const StageCb& b, const sm3::Info& info, const int (*ci)[4], uint32_t cb, const float (*cf)[4])
    {
        verifyChecked++;
        int need = info.constF > 0 ? info.constF : 1;
        bool ok = b.cpu && b.regs >= need && !memcmp(b.cpu + 272, cf, size_t(16 * need));
        if (ok && info.constIB) ok = b.ints && !memcmp(b.cpu, ci, 256) && !memcmp(b.cpu + 256, &cb, 4);
        if (!ok) verifyBad++;
    }

    // ShaderDepthFunc_t order; the compare of a reversed buffer (depth.h) is the mirror of the stock one
    static D3D12_COMPARISON_FUNC Cmp(int f, bool reversed)
    {
        static const D3D12_COMPARISON_FUNC depth[] = { D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_EQUAL,
            D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_GREATER, D3D12_COMPARISON_FUNC_NOT_EQUAL,
            D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS };
        return reversed ? ReversedCompare(depth[f & 7]) : depth[f & 7];
    }
    static D3D12_COMPARISON_FUNC StencilCmp(int f)
    {
        static const D3D12_COMPARISON_FUNC st[] = { D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_EQUAL,
            D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_GREATER, D3D12_COMPARISON_FUNC_NOT_EQUAL,
            D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS };
        return st[f & 7];
    }
    static D3D12_STENCIL_OP StencilOp(int o)
    {
        static const D3D12_STENCIL_OP op[] = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_ZERO, D3D12_STENCIL_OP_REPLACE, D3D12_STENCIL_OP_INCR_SAT,
            D3D12_STENCIL_OP_DECR_SAT, D3D12_STENCIL_OP_INVERT, D3D12_STENCIL_OP_INCR, D3D12_STENCIL_OP_DECR };
        return op[o & 7];
    }
    static D3D12_BLEND Blend(int f, bool alpha)
    {
        switch (f)
        {
        case SHADER_BLEND_ZERO: return D3D12_BLEND_ZERO;
        case SHADER_BLEND_ONE: return D3D12_BLEND_ONE;
        case SHADER_BLEND_DST_COLOR: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
        case SHADER_BLEND_ONE_MINUS_DST_COLOR: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
        case SHADER_BLEND_SRC_ALPHA: return D3D12_BLEND_SRC_ALPHA;
        case SHADER_BLEND_ONE_MINUS_SRC_ALPHA: return D3D12_BLEND_INV_SRC_ALPHA;
        case SHADER_BLEND_DST_ALPHA: return D3D12_BLEND_DEST_ALPHA;
        case SHADER_BLEND_ONE_MINUS_DST_ALPHA: return D3D12_BLEND_INV_DEST_ALPHA;
        case SHADER_BLEND_SRC_ALPHA_SATURATE: return D3D12_BLEND_SRC_ALPHA_SAT;
        case SHADER_BLEND_SRC_COLOR: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
        case SHADER_BLEND_ONE_MINUS_SRC_COLOR: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
        default: return D3D12_BLEND_ONE;
        }
    }
    static D3D12_BLEND_OP BlendOp(int o)
    {
        static const D3D12_BLEND_OP op[] = { D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_REV_SUBTRACT, D3D12_BLEND_OP_MIN, D3D12_BLEND_OP_MAX };
        return op[o < 5 ? o : 0];
    }

public:
    // The rasterizer's depth bias of a snapshot. Direct3D 9 took the bias in depth units and the slope
    // scale as a factor; Direct3D 12 takes the bias in steps of the depth format's smallest value.
    // The reference (ApplyZBias, shaderapidx9 0x1800113a0) sets D3DRS_SLOPESCALEDEPTHBIAS and
    // D3DRS_DEPTHBIAS to 1 / value of its decal config (-0.5 and -262144: -2 and -3.8e-6) and to the
    // shadow map's SetShadowDepthBiasFactors values as given. There is no bias clamp in Direct3D 9.
    static void PolygonOffset(const Snapshot& s, DXGI_FORMAT dsf, INT& bias, FLOAT& slope)
    {
        float depthUnits = 0;
        switch (s.polyOffset)
        {
        case SHADER_POLYOFFSET_DECAL: slope = 1.0f / -0.5f; depthUnits = 1.0f / -262144.0f; break;
        case SHADER_POLYOFFSET_SHADOW_BIAS: slope = s.shadowSlopeBias; depthUnits = s.shadowDepthBias; break;
        default: return;
        }
        // 2^bits steps per 1.0 on the UNORM buffers (D16 and D24). A float buffer counts 2^(23 - exponent(z)):
        // 2^24 for depth in [0.5, 1) and finer toward 0, so a reversed buffer's bias shrinks with the distance.
        // A shadow map's surfaces are many near planes away, where that leaves next to nothing of the bias: sixteen steps for one make it
        // the stock bias, up to twice, at 16 near planes (64 units of the player's flashlight).
        constexpr double ReversedShadowSteps = 16.0;
        if (s.polyOffset == SHADER_POLYOFFSET_SHADOW_BIAS && IsReversedDepth(dsf)) depthUnits *= float(ReversedShadowSteps);
        double steps = double(depthUnits) * (dsf == DXGI_FORMAT_D16_UNORM ? 65536.0 : 16777216.0);
        // a reversed buffer (depth.h) counts a nearer surface as a larger value: the bias pushes the other way
        if (IsReversedDepth(dsf)) { steps = -steps; slope = -slope; }
        bias = INT(std::clamp(std::round(steps), double(INT_MIN), double(INT_MAX)));   // the client's factors are plain cvars
    }
    // The description of a pipeline; d is zeroed by the caller (its bytes are hashed, warmup.h).
    static void Describe(D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, ID3D12RootSignature* rootSignature, const Snapshot& s, const Compiled* vs, const Compiled* ps,
        const D3D12_INPUT_ELEMENT_DESC* il, int nil, D3D12_PRIMITIVE_TOPOLOGY_TYPE tt, bool cullCW, const DXGI_FORMAT* rtf, int nrt, DXGI_FORMAT dsf,
        UINT samples = 1)
    {
        d.pRootSignature = rootSignature;
        d.VS = { vs->code.data(), vs->code.size() };
        if (ps) d.PS = { ps->code.data(), ps->code.size() };     // none: depth and stencil only
        auto& rt = d.BlendState.RenderTarget[0];
        rt.BlendEnable = s.blend ? TRUE : FALSE;
        rt.SrcBlend = Blend(s.src, false); rt.DestBlend = Blend(s.dst, false); rt.BlendOp = BlendOp(s.op);
        if (s.blendSeparate) { rt.SrcBlendAlpha = Blend(s.srcA, true); rt.DestBlendAlpha = Blend(s.dstA, true); rt.BlendOpAlpha = BlendOp(s.opA); }
        else { rt.SrcBlendAlpha = Blend(s.src, true); rt.DestBlendAlpha = Blend(s.dst, true); rt.BlendOpAlpha = BlendOp(s.op); }
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = UINT8((s.colorWrite ? 7 : 0) | (s.alphaWrite ? 8 : 0));
        d.BlendState.AlphaToCoverageEnable = s.alphaToCoverage ? TRUE : FALSE;
        d.SampleMask = ~0u;
        auto& r = d.RasterizerState;
        r.FillMode = s.fill == SHADER_POLYMODE_LINE || s.fill == SHADER_POLYMODE_POINT ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
        // D3D9 culled counter-clockwise triangles (front faces are clockwise); CW mode flips it
        r.CullMode = s.cull ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
        r.FrontCounterClockwise = cullCW ? TRUE : FALSE;
        r.DepthClipEnable = TRUE;
        PolygonOffset(s, dsf, r.DepthBias, r.SlopeScaledDepthBias);
        auto& ds = d.DepthStencilState;
        // D3DRS_ZENABLE off also stops depth writes (D3D9), as DepthEnable off does here
        ds.DepthEnable = s.zTest ? TRUE : FALSE;
        ds.DepthWriteMask = s.zTest && s.zWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc = s.zTest ? Cmp(s.zFunc, IsReversedDepth(dsf)) : D3D12_COMPARISON_FUNC_ALWAYS;
        ds.StencilEnable = s.stencil ? TRUE : FALSE;
        ds.StencilReadMask = UINT8(s.stencilMask); ds.StencilWriteMask = UINT8(s.stencilWriteMask);
        ds.FrontFace = { StencilOp(s.stencilFail), StencilOp(s.stencilZFail), StencilOp(s.stencilPass), StencilCmp(s.stencilFunc) };
        ds.BackFace = ds.FrontFace;
        d.InputLayout = { il, UINT(nil) };
        d.PrimitiveTopologyType = tt;
        d.NumRenderTargets = UINT(nrt);
        for (int k = 0; k < nrt; k++) d.RTVFormats[k] = rtf[k];
        d.DSVFormat = dsf;
        if (dsf == DXGI_FORMAT_UNKNOWN) { ds.DepthEnable = FALSE; ds.StencilEnable = FALSE; }
        d.SampleDesc.Count = samples;
    }
    // The skybox's first draw was seen: the frame is held from here on (sky_coverage.h).
    void BeginSkyCoverage() { sky.Begin(*frame, root.Get(), ScreenTriangle()); }
    SkyCoverage::Triangle ScreenTriangle()
    {
        const bool triangle = blitRoot || MakeBlit();
        return { triangle ? blitRoot.Get() : nullptr, &blitVs, BlitConstants };
    }
    // The blit's shaders and its pipelines for the usual targets, ahead of the first copy.
    void PrepareBlits()
    {
        if (!blitRoot && !MakeBlit()) return;
        for (DXGI_FORMAT f : { DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT }) BlitPipeline(f);
    }

private:
    ComPtr<ID3D12PipelineState> MakePipeline(const Snapshot& s, const Compiled* vs, const Compiled* ps,
        const D3D12_INPUT_ELEMENT_DESC* il, int nil, D3D12_PRIMITIVE_TOPOLOGY_TYPE tt, bool cullCW, const DXGI_FORMAT* rtf, int nrt, DXGI_FORMAT dsf, UINT samples)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        Describe(d, root.Get(), s, vs, ps, il, nil, tt, cullCW, rtf, nrt, dsf, samples);
        ComPtr<ID3D12PipelineState> p;
        const uint64_t t0 = ProfNow();
        HRESULT hr = dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p));
        prof.psoTicks += ProfNow() - t0;
        if (FAILED(hr))
        {
            char b[96];
            snprintf(b, sizeof b, "pipeline not made (0x%08x)", unsigned(hr));
            lastError = b;
        }
        else psoMade++;
        return p;
    }
};
}  // namespace sa12
