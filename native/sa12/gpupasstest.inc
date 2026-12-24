// Tests of the GPU time per pass (gpu_passes.h, docs/gpu-passes.md): which pass a draw belongs to, that the passes' times are the
// frame's, that telling them apart costs nothing measurable, and the draw and pixel counts. Included by sa12test.cpp.
#include "gpu_passes.h"

extern "C" uint64_t Sa12GpuPassTotals(sa12::GpuPassTotals* out);
extern "C" void Sa12SampleGpuPasses(uint32_t passesEvery, uint32_t shadingEvery);
extern "C" void Sa12GpuTime(uint64_t* ticks, uint64_t* frames);

namespace gpupasstest
{
using sa12::DrawTraits;
using sa12::GpuPass;
using sa12::GpuPassTotals;
using sa12::ShaderUse;

inline void ClassificationTests()
{
    printf("GPU passes: which pass a draw belongs to\n");
    const auto is = [](GpuPass want, auto change) { DrawTraits d; change(d); return sa12::PassOf(d) == want; };
    Check(is(GpuPass::World, [](DrawTraits& d) { d.shader = ShaderUse::World; }) && is(GpuPass::StaticProps, [](DrawTraits& d) { d.staticProp = true; }) &&
          is(GpuPass::Models, [](DrawTraits& d) { d.skinnedVertices = true; }) &&
          is(GpuPass::Models, [](DrawTraits& d) { d.shader = ShaderUse::VertexLitOrUnlit; d.normals = true; }), "opaque scene draws: world, static props, models");
    Check(is(GpuPass::Other, [](DrawTraits& d) { d.shader = ShaderUse::VertexLitOrUnlit; }) && is(GpuPass::Other, [](DrawTraits&) {}), "an opaque draw nothing tells apart is not guessed");
    Check(is(GpuPass::Decals, [](DrawTraits& d) { d.blended = d.decalOffset = true; }) && is(GpuPass::Water, [](DrawTraits& d) { d.blended = true; d.shader = ShaderUse::Water; }) &&
          is(GpuPass::Translucents, [](DrawTraits& d) { d.blended = true; d.shader = ShaderUse::World; }), "blended scene draws: decals, water, translucents");
    Check(is(GpuPass::ViewModel, [](DrawTraits& d) { d.compressedDepth = d.skinnedVertices = true; }) && is(GpuPass::Sky, [](DrawTraits& d) { d.skyboxView = d.staticProp = true; }) &&
          is(GpuPass::Sky, [](DrawTraits& d) { d.shader = ShaderUse::Sky; }), "the view model and the sky, whatever is drawn in them");
    Check(is(GpuPass::RenderTargets, [](DrawTraits& d) { d.backBuffer = false; d.shader = ShaderUse::World; }) && is(GpuPass::Shadows, [](DrawTraits& d) { d.backBuffer = false; d.shadowMap = true; }) &&
          is(GpuPass::PostEffects, [](DrawTraits& d) { d.backBuffer = false; d.projection = DrawTraits::Identity; }) &&
          is(GpuPass::Interface, [](DrawTraits& d) { d.projection = DrawTraits::Orthographic; }) && is(GpuPass::Interface, [](DrawTraits& d) { d.sceneFinished = d.skinnedVertices = true; }),
          "render targets, shadow maps, full-screen passes and the interface with its model panels");
    Check(sa12::UseOfShader("LightmappedGeneric_vs20") == ShaderUse::World && sa12::UseOfShader("water_vs20") == ShaderUse::Water && sa12::UseOfShader("eyes_vs30") == ShaderUse::Model &&
          sa12::UseOfShader("") == ShaderUse::Unknown && sa12::UseOfShader("spritecard_vs20") == ShaderUse::Unknown, "shader names");
    const auto skybox = [](float n, float f) { return sa12::IsSkyboxProjection(f / (n - f), n * f / (n - f), -1.0f); };
    constexpr float SkyFar = 1.732050807569f * 32768.0f;
    Check(skybox(2.0f, SkyFar) && !skybox(7.0f, 28378.0f) && !skybox(3.0f, SkyFar) && !skybox(2.0f, 28378.0f) && !sa12::IsSkyboxProjection(-1.0f, -2.0f, -1.0f),
          "the 3D skybox's projection, and no other");
}

// quad: the unit square of 100 x 100 with the current matrices.
template <class Quad>
static void PassTimeTests(IShaderAPI* api, IShaderDevice* dev, StateSnapshot_t opaque, StateSnapshot_t blended, Quad quad)
{
    printf("GPU passes: times and counts\n");
    char d[400], first[300];
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    constexpr int Opaque = 40, Blended = 240, Interface = 80, Frames = 60;
    const auto frame = [&]
    {
        api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
        api->ClearBuffers(true, true, true, w, h);
        api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity();
        api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->PerspectiveX(75, double(w) / h, 7, 28378);
        api->MatrixMode(MATERIAL_MODEL); api->LoadIdentity(); api->Translate(-500, -500, -100); api->Scale(10, 10, 1);
        g_testSnap = opaque;
        for (int i = 0; i < Opaque; i++) quad();
        g_testSnap = blended;
        for (int i = 0; i < Blended; i++) quad();
        api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->Ortho(0, 0, w, h, -1, 1);
        api->MatrixMode(MATERIAL_MODEL); api->LoadIdentity(); api->Scale(w / 100.0f, h / 100.0f, 1);
        for (int i = 0; i < Interface; i++) quad();
        dev->Present();
    };
    const auto settle = [&] { for (int i = 0; i < int(sa12::GpuTimer::Slots); i++) frame(); };
    struct Window { double wholeMs = 0, passMs[sa12::GpuPassCount] = {}, draws[sa12::GpuPassCount] = {}, sumMs = 0; GpuPassTotals now, before; };
    // the frames' GPU time as the log line and the telemetry have it, and what the passes have of it
    const auto measure = [&](uint32_t passesEvery, uint32_t shadingEvery)
    {
        Sa12SampleGpuPasses(passesEvery, shadingEvery);
        settle();
        Window m;
        const uint64_t frequency = Sa12GpuPassTotals(&m.before);
        uint64_t ticks0 = 0, frames0 = 0, ticks1 = 0, frames1 = 0;
        Sa12GpuTime(&ticks0, &frames0);
        for (int i = 0; i < Frames; i++) frame();
        Sa12GpuTime(&ticks1, &frames1);
        Sa12GpuPassTotals(&m.now);
        const auto ms = [&](uint64_t ticks, uint64_t frames) { return frames && frequency ? double(ticks) * 1000.0 / double(frequency) / double(frames) : 0.0; };
        m.wholeMs = ms(ticks1 - ticks0, frames1 - frames0);
        const uint64_t frames = m.now.frames - m.before.frames;
        for (size_t p = 0; p < sa12::GpuPassCount; p++)
        {
            m.passMs[p] = ms(m.now.ticks[p] - m.before.ticks[p], frames);
            m.draws[p] = frames ? double(m.now.draws[p] - m.before.draws[p]) / double(frames) : 0.0;
            m.sumMs += m.passMs[p];
        }
        return m;
    };
    const auto at = [](const double (&v)[sa12::GpuPassCount], GpuPass p) { return v[size_t(p)]; };

    measure(0, 0);      // the pipelines are made and the card is at its working clock
    const Window plain = measure(0, 0), sampled = measure(1, 0), plainAgain = measure(0, 0);
    Check(plain.now.frames == plain.before.frames && plain.wholeMs > 0, "without sampling the frame is timed and the passes are not");
    snprintf(d, sizeof d, "passes %.4f ms, frame %.4f ms", sampled.sumMs, sampled.wholeMs);
    Check(sampled.now.frames - sampled.before.frames == Frames && fabs(sampled.sumMs - sampled.wholeMs) < 0.001 * sampled.wholeMs, "the passes add up to the frame", d);
    // the lowest of the two runs around it bounds the card's own variation
    const double reference = (std::min)(plain.wholeMs, plainAgain.wholeMs), highest = (std::max)(plain.wholeMs, plainAgain.wholeMs);
    snprintf(d, sizeof d, "%.4f ms with every frame sampled; %.4f and %.4f ms with none", sampled.wholeMs, plain.wholeMs, plainAgain.wholeMs);
    Check(sampled.wholeMs < highest * 1.10 && sampled.wholeMs > reference * 0.85, "a sampled frame takes as long as one that is not", d);
    snprintf(d, sizeof d, "other %.0f, translucents %.0f, interface %.0f", at(sampled.draws, GpuPass::Other), at(sampled.draws, GpuPass::Translucents), at(sampled.draws, GpuPass::Interface));
    Check(at(sampled.draws, GpuPass::Other) == Opaque && at(sampled.draws, GpuPass::Translucents) == Blended && at(sampled.draws, GpuPass::Interface) == Interface, "every draw is counted to its pass", d);
    const double perBlended = at(sampled.passMs, GpuPass::Translucents) / Blended, perInterface = at(sampled.passMs, GpuPass::Interface) / Interface;
    snprintf(d, sizeof d, "%.2f and %.2f us a draw", perBlended * 1000.0, perInterface * 1000.0);
    Check(perBlended > 0 && perInterface > 0 && perBlended < 1.5 * perInterface && perInterface < 1.5 * perBlended, "the same blended squares cost the same in two passes", d);

    const Window shading = measure(0, 1);
    const uint64_t shadedFrames = shading.now.shadedFrames - shading.before.shadedFrames;
    const auto cover = [&](GpuPass p) { return shadedFrames ? double(shading.now.shaded[size_t(p)] - shading.before.shaded[size_t(p)]) / double(shadedFrames) / (double(w) * h) : 0.0; };
    snprintf(d, sizeof d, "translucents %.2f, interface %.2f times the screen", cover(GpuPass::Translucents), cover(GpuPass::Interface));
    Check(fabs(cover(GpuPass::Translucents) - Blended) < 0.02 * Blended && fabs(cover(GpuPass::Interface) - Interface) < 0.02 * Interface, "the pixels shaded are the squares'", d);
    GpuPassTotals before, after;
    const uint64_t frequency = Sa12GpuPassTotals(&before);
    printf("    %s\n", sa12::DescribePasses(sampled.now, sampled.before, frequency, uint64_t(w) * h).c_str());

    // more changes of pass in one list than there are timestamps
    Sa12SampleGpuPasses(1, 0);
    settle();
    Sa12GpuPassTotals(&before);
    for (int i = 0; i < 2 * int(sa12::GpuTimer::Slots); i++)
    {
        api->ClearBuffers(true, true, true, w, h);
        for (int k = 0; k < int(sa12::GpuTimer::StampsPerFrame); k++) { api->ClearBuffers(false, true, false, w, h); g_testSnap = blended; quad(); }
        dev->Present();
    }
    Sa12GpuPassTotals(&after);
    snprintf(d, sizeof d, "%llu lists cut short, %llu frames read", (unsigned long long)(after.truncated - before.truncated), (unsigned long long)(after.frames - before.frames));
    Check(after.truncated > before.truncated && after.frames - before.frames == 2 * sa12::GpuTimer::Slots, "a frame that runs out of timestamps is still timed whole", d);
    Sa12SampleGpuPasses(8, 64);
    g_testSnap = opaque;
    const int errs = Sa12DebugErrors(first, sizeof first);
    snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
    Check(errs == 0, "D3D12 validation layer: no errors with the passes timed", d);
}

// SA12_PASS_BENCH: GPU time of single operations at 2560 x 1440 on this card: a change of pass (the same draws with and without the passes told
// apart), a clear of the whole picture, and edge smoothing over a picture of slanted stripes 24 or 400 pixels wide.
template <class Quad>
static void PassCostBench(IShaderAPI* api, IShaderDevice* dev, StateSnapshot_t opaque, StateSnapshot_t blended, Quad quad)
{
    printf("GPU passes: cost of single operations (SA12_PASS_BENCH)\n");
    int keepW = 0, keepH = 0; dev->GetBackBufferDimensions(keepW, keepH);
    constexpr int W = 2560, H = 1440, Frames = 300, Changes = 300, Clears = 50, Rounds = 3;
    ResizeBackBuffer(api, dev, W, H);
    GpuPassTotals totals;
    const uint64_t frequency = Sa12GpuPassTotals(&totals);
    const auto frameMs = [&](auto frame)
    {
        for (int i = 0; i < 20; i++) { frame(); dev->Present(); }
        uint64_t ticks0 = 0, frames0 = 0, ticks1 = 0, frames1 = 0;
        Sa12GpuTime(&ticks0, &frames0);
        for (int i = 0; i < Frames; i++) { frame(); dev->Present(); }
        Sa12GpuTime(&ticks1, &frames1);
        return double(ticks1 - ticks0) * 1000.0 / double(frequency) / double(frames1 - frames0);
    };
    const auto changing = [&]
    {
        api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
        api->ClearBuffers(true, true, true, W, H);
        api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity();
        api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->PerspectiveX(75, double(W) / H, 7, 28378);
        api->MatrixMode(MATERIAL_MODEL); api->LoadIdentity(); api->Translate(-20, -20, -100); api->Scale(0.4f, 0.4f, 1);
        for (int i = 0; i < Changes; i++) { g_testSnap = i & 1 ? blended : opaque; quad(); }
    };
    const auto clearing = [&](bool colour, bool depth, bool stencil)
    {
        return [&, colour, depth, stencil]
        {
            api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
            for (int i = 0; i < Clears; i++) api->ClearBuffers(colour, depth, stencil, W, H);
        };
    };
    ShaderAPITextureHandle_t pictures[2];
    std::vector<uint8_t> image(size_t(W) * H * 4, 255);
    for (int k = 0; k < 2; k++)
    {
        const int stripe = k ? 400 : 24;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) memset(&image[(size_t(y) * W + x) * 4], (int(x + 0.3f * y) / stripe) & 1 ? 0 : 255, 3);
        pictures[k] = api->CreateTexture(W, H, 1, IMAGE_FORMAT_BGRA8888, 1, 1, 0, "pass bench", "test");
        api->ModifyTexture(pictures[k]);
        api->TexImage2D(0, 0, IMAGE_FORMAT_BGRA8888, 0, W, H, IMAGE_FORMAT_BGRA8888, false, image.data());
    }
    const auto smoothing = [&](int k, bool on)
    {
        return [&, k, on]
        {
            api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
            api->CopyTextureToRenderTargetEx(0, pictures[k], nullptr, nullptr);
            if (on) Sa12SmoothBackBuffer();
        };
    };
    for (int round = 0; round < Rounds; round++)
    {
        Sa12SampleGpuPasses(1, 0);
        const double apart = frameMs(changing);
        Sa12SampleGpuPasses(0, 0);
        const double whole = frameMs(changing);
        const double colour = frameMs(clearing(true, false, false)), depth = frameMs(clearing(false, true, false)), both = frameMs(clearing(false, true, true));
        const double fine = frameMs(smoothing(0, true)) - frameMs(smoothing(0, false)), coarse = frameMs(smoothing(1, true)) - frameMs(smoothing(1, false));
        printf("    %d changes of pass %.3f ms, not told apart %.3f ms; a clear of colour %.1f us, depth %.1f us, depth and stencil %.1f us; edge smoothing %.3f and %.3f ms\n", Changes, apart, whole, colour * 1000.0 / Clears, depth * 1000.0 / Clears, both * 1000.0 / Clears, fine, coarse);
    }
    for (ShaderAPITextureHandle_t t : pictures) api->DeleteTexture(t);
    Sa12SampleGpuPasses(8, 64);
    g_testSnap = opaque;
    ResizeBackBuffer(api, dev, keepW, keepH);
}
}   // namespace gpupasstest
