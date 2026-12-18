// Tests of the image-quality options (quality.h, aa.h): gfx_aniso, gfx_aa, gfx_mip_bias,
// gfx_shadow_res. With every option off nothing of them runs; with one on, its settings apply.
// Included by sa12test.cpp after heaptest.inc.

#include <d3d12.h>

extern "C" void Sa12SetImageQuality(bool aniso, bool antiAlias, bool mipBias, bool shadowRes, bool ssao, bool softShadows, bool hdrTonemap, bool reversedZ);
extern "C" void Sa12SceneEffectStats(uint64_t* occlusionPasses, uint64_t* tonemapPasses, bool* depthReadable, bool* sceneHdr);
extern "C" bool Sa12RunOcclusion(const float* depth, int w, int h, const float projection[5]);
extern "C" bool Sa12RunTonemap();

static void SetQuality(bool aniso, bool antiAlias, bool mipBias, bool shadowRes, bool ssao = false, bool softShadows = false, bool hdrTonemap = false,
                       bool reversedZ = false)
{
    Sa12SetImageQuality(aniso, antiAlias, mipBias, shadowRes, ssao, softShadows, hdrTonemap, reversedZ);
}
extern "C" bool Sa12SamplerOf(ShaderAPITextureHandle_t h, D3D12_SAMPLER_DESC* out);
extern "C" void Sa12SmoothingStats(uint64_t* passes, bool* made);
extern "C" bool Sa12SmoothBackBuffer();
extern "C" int Sa12ClassifyProjection(const float m[16]);
extern "C" bool Sa12RaiseConVar(void* conVar, int size);

static bool SamePixels(const D3D12_SAMPLER_DESC& a, const D3D12_SAMPLER_DESC& b) { return !memcmp(&a, &b, sizeof a); }

// The samplers textures of every kind get with the options off, one at a time and together.
static void SamplerQualityTests(IShaderAPI* api)
{
    printf("image quality: samplers\n");
    char d[200];
    TestTexture world = MakeSolid(api, 64, 64, 7, IMAGE_FORMAT_RGBA8888, 0);
    TestTexture ui = MakeSolid(api, 64, 64, 1, IMAGE_FORMAT_RGBA8888, 0);
    TestTexture point = MakeSolid(api, 64, 64, 7, IMAGE_FORMAT_RGBA8888, 0);
    api->ModifyTexture(point.h); api->TexMinFilter(SHADER_TEXFILTERMODE_NEAREST_MIPMAP_NEAREST); api->TexMagFilter(SHADER_TEXFILTERMODE_NEAREST);
    ShaderAPITextureHandle_t target = api->CreateTexture(64, 64, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "quality rt", "test");
    ShaderAPITextureHandle_t cube = api->CreateTexture(32, 32, 1, IMAGE_FORMAT_RGBA8888, 6, 1, TEXTURE_CREATE_CUBEMAP, "quality cube", "test");
    ShaderAPITextureHandle_t all[] = { world.h, ui.h, point.h, target, cube };
    const char* names[] = { "world", "interface", "point filtered", "render target", "cube map" };

    // 1. all off: the filters of the reference (trilinear for mips, bilinear without), no bias
    SetQuality(false, false, false, false);
    D3D12_SAMPLER_DESC off[5];
    for (int i = 0; i < 5; i++) Sa12SamplerOf(all[i], &off[i]);
    snprintf(d, sizeof d, "filter %d, anisotropy %u, bias %.2f", int(off[0].Filter), off[0].MaxAnisotropy, off[0].MipLODBias);
    Check(off[0].Filter == D3D12_FILTER_MIN_MAG_MIP_LINEAR && off[0].MaxAnisotropy == 1 && off[0].MipLODBias == 0.0f, "all off: a mipped texture gets the reference's trilinear sampler", d);
    Check(off[1].Filter == D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT && off[1].MipLODBias == 0.0f && off[1].MaxLOD == 0.0f, "all off: a texture without mips is bilinear");

    // 2. every combination of the two sampler options, then all off again: no residue
    struct { bool aniso, bias; } combos[] = { { true, false }, { false, true }, { true, true } };
    for (auto& c : combos)
    {
        SetQuality(c.aniso, false, c.bias, false);
        D3D12_SAMPLER_DESC on[5];
        for (int i = 0; i < 5; i++) Sa12SamplerOf(all[i], &on[i]);
        bool filter = c.aniso ? on[0].Filter == D3D12_FILTER_ANISOTROPIC && on[0].MaxAnisotropy == 16 : on[0].Filter == off[0].Filter && on[0].MaxAnisotropy == 1;
        const float want = !c.bias ? 0.0f : c.aniso ? -0.5f : -0.25f;
        snprintf(d, sizeof d, "filter %d, anisotropy %u, bias %.2f", int(on[0].Filter), on[0].MaxAnisotropy, on[0].MipLODBias);
        Check(filter && on[0].MipLODBias == want, c.aniso ? (c.bias ? "gfx_aniso + gfx_mip_bias: 16x anisotropic, -0.5 bias" : "gfx_aniso: 16x anisotropic, no bias")
                                                          : "gfx_mip_bias alone: trilinear with a -0.25 bias", d);
        bool others = true;
        for (int i = 1; i < 5; i++) others &= SamePixels(on[i], off[i]);
        Check(others, "interface, point-filtered, render target and cube textures keep their samplers", others ? "" : names[1]);
    }
    SetQuality(false, false, false, false);
    bool same = true;
    for (int i = 0; i < 5; i++) { D3D12_SAMPLER_DESC now; Sa12SamplerOf(all[i], &now); same &= SamePixels(now, off[i]); }
    Check(same, "all off again: every sampler is as it was (byte for byte)");

    // the options that are not about samplers change none
    SetQuality(false, true, false, true);
    same = true;
    for (int i = 0; i < 5; i++) { D3D12_SAMPLER_DESC now; Sa12SamplerOf(all[i], &now); same &= SamePixels(now, off[i]); }
    Check(same, "gfx_aa and gfx_shadow_res leave every sampler alone");
    SetQuality(false, false, false, false);

    for (ShaderAPITextureHandle_t h : all) api->DeleteTexture(h);
    char first[300];
    int errs = Sa12DebugErrors(first, sizeof first);
    snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
    Check(errs == 0, "D3D12 validation layer: no errors with the sampler options", d);
}

// gfx_shadow_res: the ConVar's value is raised, the string and a larger value left.
static void ShadowSizeTests()
{
    printf("image quality: shadow maps\n");
    // a ConVar as GMod lays it out: parent at 0x38, float at 0x54, int at 0x58
    alignas(16) char var[0x80] = {};
    static const char text[] = "1024";
    *reinterpret_cast<const char**>(var + 0x48) = text;
    *reinterpret_cast<void**>(var + 0x38) = var;
    *reinterpret_cast<float*>(var + 0x54) = 1024.0f; *reinterpret_cast<int*>(var + 0x58) = 1024;
    bool raised = Sa12RaiseConVar(var, 2048);
    char d[100]; snprintf(d, sizeof d, "int %d, float %.0f", *reinterpret_cast<int*>(var + 0x58), *reinterpret_cast<float*>(var + 0x54));
    Check(raised && *reinterpret_cast<int*>(var + 0x58) == 2048 && *reinterpret_cast<float*>(var + 0x54) == 2048.0f && *reinterpret_cast<const char**>(var + 0x48) == text,
          "gfx_shadow_res: 1024 becomes 2048, the string value is left", d);
    *reinterpret_cast<int*>(var + 0x58) = 4096;
    Check(!Sa12RaiseConVar(var, 2048) && *reinterpret_cast<int*>(var + 0x58) == 4096, "a larger value is left as it is");
    // a ConVar with a parent: the parent holds the value
    alignas(16) char child[0x80] = {}, parent[0x80] = {};
    *reinterpret_cast<void**>(child + 0x38) = parent; *reinterpret_cast<void**>(parent + 0x38) = parent;
    *reinterpret_cast<int*>(parent + 0x58) = 512; *reinterpret_cast<int*>(child + 0x58) = 512;
    Check(Sa12RaiseConVar(child, 2048) && *reinterpret_cast<int*>(parent + 0x58) == 2048 && *reinterpret_cast<int*>(child + 0x58) == 512, "the parent's value is the one raised");
}

// What a projection says about a draw: scene, other (post-processing), interface.
static void ProjectionKindTests()
{
    printf("image quality: where the scene ends\n");
    auto kind = [](std::initializer_list<float> m) { float f[16]; int i = 0; for (float v : m) f[i++] = v; return Sa12ClassifyProjection(f); };
    // Direct3D layout, as the transform stack holds it
    const int perspective = kind({ 0.75f, 0, 0, 0,  0, 1, 0, 0,  0, 0, -1.0002f, -1,  0, 0, -0.14f, 0 });
    const int ortho = kind({ 2.0f / 1920, 0, 0, 0,  0, -2.0f / 1080, 0, 0,  0, 0, -0.5f, 0,  -1, 1, 0.5f, 1 });
    const int identity = kind({ 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 });
    char d[80]; snprintf(d, sizeof d, "perspective %d, orthographic %d, identity %d", perspective, ortho, identity);
    Check(perspective == 0 && ortho == 2 && identity == 1, "a perspective draw is the scene, a pixel-mapped orthographic one the interface, the identity a screen pass", d);
}

// The back buffer smoothed by the pass: flat areas keep every pixel, the edge of a diagonal gets in-between values.
static void SmoothingTests(IShaderAPI* api, IShaderDevice* dev)
{
    printf("image quality: edge smoothing\n");
    char d[300], first[300];
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    // grey everywhere; a 200 x 200 square cut by a shallow diagonal into black above and white below
    const int x0 = 40, y0 = 40, side = 200, pad = 6;
    auto line = [&](int x) { return y0 + 60 + 0.3 * (x - x0); };
    std::vector<uint8_t> image(size_t(w) * h * 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            bool inside = x >= x0 && x < x0 + side && y >= y0 && y < y0 + side;
            uint8_t v = !inside ? 128 : y + 0.5 < line(x) ? 0 : 255;
            uint8_t* p = &image[(size_t(y) * w + x) * 4]; p[0] = p[1] = p[2] = v; p[3] = 255;
        }
    ShaderAPITextureHandle_t tex = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, 0, "smoothing image", "test");
    api->ModifyTexture(tex); api->TexImage2D(0, 0, IMAGE_FORMAT_BGRA8888, 0, w, h, IMAGE_FORMAT_BGRA8888, false, image.data());
    api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
    api->CopyTextureToRenderTargetEx(0, tex, nullptr, nullptr);
    std::vector<uint8_t> before(image.size()), after(image.size());
    api->ReadPixels(0, 0, w, h, before.data(), IMAGE_FORMAT_RGBA8888);
    int copied = 0;
    for (size_t i = 0; i < image.size(); i += 4) copied += before[i] == image[i + 2] && before[i + 3] == 255;
    Check(copied == w * h, "the test image is on the back buffer", "");

    uint64_t passes0 = 0, passes1 = 0; bool made = false;
    Sa12SmoothingStats(&passes0, &made);
    Check(passes0 == 0 && !made, "gfx_aa off: no pass has run and none of its pipelines exist", "");
    SetQuality(false, true, false, false);
    bool done = Sa12SmoothBackBuffer();
    api->ReadPixels(0, 0, w, h, after.data(), IMAGE_FORMAT_RGBA8888);
    Sa12SmoothingStats(&passes1, &made);
    Check(done && made && passes1 == 1, "the pass runs on the local device", "");

    long flatChanged = 0, flat = 0, inBetween = 0, beforeInBetween = 0, edgeChanged = 0, sumBefore = 0, sumAfter = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            size_t i = (size_t(y) * w + x) * 4;
            bool nearSquare = x >= x0 - pad && x < x0 + side + pad && y >= y0 - pad && y < y0 + side + pad;
            bool changed = before[i] != after[i] || before[i + 1] != after[i + 1] || before[i + 2] != after[i + 2];
            if (!nearSquare) { flat++; flatChanged += changed; continue; }
            edgeChanged += changed;
            bool interior = x >= x0 + pad && x < x0 + side - pad && y >= y0 + pad && y < y0 + side - pad;
            if (!interior) continue;
            beforeInBetween += before[i] > 8 && before[i] < 247;
            inBetween += after[i] > 8 && after[i] < 247;
            sumBefore += before[i]; sumAfter += after[i];
        }
    snprintf(d, sizeof d, "%ld of %ld pixels away from the edges changed", flatChanged, flat);
    Check(flat > 0 && flatChanged == 0, "flat areas are copied unchanged", d);
    snprintf(d, sizeof d, "%ld in-between pixels on the diagonal (%ld before), %ld pixels changed near the square", inBetween, beforeInBetween, edgeChanged);
    Check(beforeInBetween == 0 && inBetween >= side * 6 / 10 && edgeChanged > 0, "the diagonal's stairs get in-between values", d);
    double drift = 100.0 * double(sumAfter - sumBefore) / double(sumBefore);
    snprintf(d, sizeof d, "the square's brightness changed by %.2f%%", drift);
    Check(fabs(drift) < 1.0, "smoothing keeps the brightness of the picture", d);
    int errs = Sa12DebugErrors(first, sizeof first);
    snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
    Check(errs == 0, "D3D12 validation layer: no errors with edge smoothing", d);

    // a second frame, and a new size: the pictures are made again and the pass goes on
    done = Sa12SmoothBackBuffer();
    Sa12SmoothingStats(&passes1, &made);
    Check(done && passes1 == 2, "the pass runs again on the next call", "");

    SetQuality(false, false, false, false);
    api->DeleteTexture(tex);
}

// gfx_aa in the draw path: the first interface draw after scene draws smooths the picture, once a
// frame; post-processing passes and frames without a scene draw do not; a frame with no interface is
// smoothed when it is presented. setup() makes the back buffer the target with a pixel-mapped
// orthographic projection, draw() draws a square.
template<class Setup, class Draw>
static void SmoothingTriggerTests(IShaderAPI* api, IShaderDevice* dev, Setup setup, Draw draw)
{
    printf("image quality: when the pass runs\n");
    uint64_t passes[1]; bool made;
    auto count = [&] { Sa12SmoothingStats(&passes[0], &made); return passes[0]; };
    auto sceneView = [&] { api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->PerspectiveX(75, 800.0 / 600, 7, 28378); api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity(); };
    auto screenPass = [&] { api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity(); };
    dev->Present();
    uint64_t start = count();

    SetQuality(false, false, false, false);
    setup(); sceneView(); draw(); setup(); draw(); dev->Present();
    Check(count() == start, "gfx_aa off: a scene and an interface draw smooth nothing", "");

    SetQuality(false, true, false, false);
    setup(); draw(); draw(); dev->Present();
    Check(count() == start, "a frame of interface draws only is not smoothed", "");
    setup(); sceneView(); draw(); screenPass(); draw();
    Check(count() == start, "a screen-wide post-processing pass is not the interface");
    setup(); draw();
    Check(count() == start + 1, "the first interface draw after the scene smooths the picture");
    draw(); setup(); draw();
    Check(count() == start + 1, "and only once in the frame");
    dev->Present();
    setup(); sceneView(); draw(); dev->Present();
    Check(count() == start + 2, "a frame with a scene and no interface is smoothed when it is presented");
    SetQuality(false, false, false, false);
}

static void ImageQualityTests(IShaderAPI* api, IShaderDevice* dev)
{
    SamplerQualityTests(api);
    ShadowSizeTests();
    ProjectionKindTests();
    SmoothingTests(api, dev);
}

// SA12_BENCH: what edge smoothing costs on this card, at 1920 x 1080. A picture of slanted black and
// white stripes (about as many edges as a picture has) is copied to the back buffer for 240 frames,
// with the pass and without it. Wall time per frame, the card being the limit.
static void SmoothingBench(IShaderAPI* api, IShaderDevice* dev)
{
    printf("image quality: edge smoothing cost on this card (SA12_BENCH)\n");
    int keepW = 0, keepH = 0; dev->GetBackBufferDimensions(keepW, keepH);
    auto resize = [&](int w, int h)
    {
        ShaderDeviceInfo_t mode;
        mode.m_DisplayMode.m_nWidth = w; mode.m_DisplayMode.m_nHeight = h; mode.m_bWindowed = true; mode.m_nBackBufferCount = 1;
        api->ChangeVideoMode(mode);
        dev->Present();
    };
    resize(1920, 1080);
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    std::vector<uint8_t> image(size_t(w) * h * 4, 255);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            uint8_t v = (int(x + 0.3f * y) / 24) & 1 ? 0 : 255;
            uint8_t* p = &image[(size_t(y) * w + x) * 4]; p[0] = p[1] = p[2] = v;
        }
    ShaderAPITextureHandle_t tex = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, 0, "smoothing bench", "test");
    api->ModifyTexture(tex); api->TexImage2D(0, 0, IMAGE_FORMAT_BGRA8888, 0, w, h, IMAGE_FORMAT_BGRA8888, false, image.data());
    auto run = [&](bool smooth)
    {
        static uint8_t px[4];
        auto frame = [&] { api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER); api->CopyTextureToRenderTargetEx(0, tex, nullptr, nullptr); if (smooth) Sa12SmoothBackBuffer(); dev->Present(); };
        for (int i = 0; i < 20; i++) frame();
        api->ReadPixels(0, 0, 1, 1, px, IMAGE_FORMAT_RGBA8888);
        LARGE_INTEGER t0, t1, fq; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
        for (int i = 0; i < 240; i++) frame();
        api->ReadPixels(0, 0, 1, 1, px, IMAGE_FORMAT_RGBA8888);
        QueryPerformanceCounter(&t1);
        return double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart) / 240.0;
    };
    SetQuality(false, true, false, false);
    for (int pass = 0; pass < 3; pass++)
    {
        double off = run(false), on = run(true);
        printf("    %d x %d: copy only %.3f ms per frame, with the pass %.3f ms: %+.3f ms\n", w, h, off, on, on - off);
    }
    SetQuality(false, false, false, false);
    api->DeleteTexture(tex);
    resize(keepW, keepH);
}
