// Tests of the scene effects (ssao.h, tonemap.h, sm3hlsl.h): gfx_ssao, gfx_hdr_tonemap, gfx_soft_shadows.
// With every switch off none of them runs and the depth buffer is the reference's. Included by
// sa12test.cpp after qualitytest.inc.

#include <wrl/client.h>

// A picture of one grey value on the back buffer.
static void FillBackBuffer(IShaderAPI* api, IShaderDevice* dev, uint8_t value)
{
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    std::vector<uint8_t> image(size_t(w) * h * 4, value);
    for (size_t i = 3; i < image.size(); i += 4) image[i] = 255;
    ShaderAPITextureHandle_t tex = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, 0, "scene effect image", "test");
    api->ModifyTexture(tex); api->TexImage2D(0, 0, IMAGE_FORMAT_BGRA8888, 0, w, h, IMAGE_FORMAT_BGRA8888, false, image.data());
    api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
    api->CopyTextureToRenderTargetEx(0, tex, nullptr, nullptr);
    api->DeleteTexture(tex);
}

static void ResizeBackBuffer(IShaderAPI* api, IShaderDevice* dev, int w, int h)
{
    ShaderDeviceInfo_t mode;
    mode.m_DisplayMode.m_nWidth = w; mode.m_DisplayMode.m_nHeight = h; mode.m_bWindowed = true; mode.m_nBackBufferCount = 1;
    api->ChangeVideoMode(mode);
    dev->Present();
}

// The camera of the synthetic scenes: Direct3D's perspective projection with a 90 degree horizontal field
// of view, near plane 7, far plane 30000 (Source's), looking along +z; y is up.
struct TestCamera
{
    float xScale = 1.0f, yScale, zNear = 7.0f, zFar = 30000.0f;
    TestCamera(int w, int h) : yScale(xScale * float(w) / float(h)) {}
    float zScale() const { return zFar / (zFar - zNear); }
    float zBias() const { return -zNear * zFar / (zFar - zNear); }
    // the value the depth buffer holds for a surface at this distance in front of the camera
    float DepthAt(float distance) const { return distance >= zFar ? 1.0f : zScale() + zBias() / distance; }
    // a pixel's direction (x, y; z is 1)
    void Ray(int px, int py, int w, int h, float& x, float& y) const
    {
        x = ((px + 0.5f) / w * 2.0f - 1.0f) / xScale;
        y = (1.0f - (py + 0.5f) / h * 2.0f) / yScale;
    }
};

struct DarkeningStats { int pixels = 0, darkest = 255; double mean = 0; };
// How much of a white picture the pass left in the region, over the red channel.
template<class In>
static DarkeningStats Measure(const std::vector<uint8_t>& after, int w, int h, In inside)
{
    DarkeningStats s;
    long sum = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            if (!inside(x, y)) continue;
            const int v = after[(size_t(y) * w + x) * 4];
            s.pixels++; sum += v; s.darkest = (std::min)(s.darkest, v);
        }
    s.mean = s.pixels ? double(sum) / s.pixels : 0.0;
    return s;
}

// Ambient occlusion on synthetic depth: nothing on flat surfaces, the sky and the view model; a dark
// crease where a floor meets a wall; nothing far from it.
static void OcclusionTests(IShaderAPI* api, IShaderDevice* dev)
{
    printf("scene effects: ambient occlusion\n");
    char d[300], first[300];
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    uint64_t occlusionPasses = 0, tonemapPasses = 0; bool readable = true, hdr = false;
    Sa12SceneEffectStats(&occlusionPasses, &tonemapPasses, &readable, &hdr);
    Check(occlusionPasses == 0 && !readable, "gfx_ssao off: no pass has run and the depth buffer is the reference's (not typeless)", "");

    const TestCamera cam(w, h);
    const float projection[5] = { cam.xScale, cam.yScale, cam.zScale(), cam.zBias(), 1.0f };
    const float wallDistance = 300.0f, floorDepth = -100.0f;      // the floor is 100 units below the camera
    std::vector<float> depth(size_t(w) * h);
    std::vector<uint8_t> after(size_t(w) * h * 4);
    auto run = [&](const char* name)
    {
        FillBackBuffer(api, dev, 255);
        const bool ok = Sa12RunOcclusion(depth.data(), w, h, projection);
        api->ReadPixels(0, 0, w, h, after.data(), IMAGE_FORMAT_RGBA8888);
        snprintf(d, sizeof d, "%s", name);
        Check(ok, "the pass runs on a synthetic depth", d);
        return ok;
    };
    // the distance to the first surface along a pixel's ray: the wall, and the floor where the ray points down
    auto sceneDistance = [&](int x, int y)
    {
        float rx, ry; cam.Ray(x, y, w, h, rx, ry);
        float distance = wallDistance;
        if (ry < 0.0f) distance = (std::min)(distance, floorDepth / ry);
        return distance;
    };
    const int border = 8;
    auto interior = [&](int x, int y) { return x >= border && x < w - border && y >= border && y < h - border; };

    // 1. a flat wall: no occlusion anywhere
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) depth[size_t(y) * w + x] = cam.DepthAt(wallDistance);
    if (run("flat wall"))
    {
        DarkeningStats s = Measure(after, w, h, interior);
        snprintf(d, sizeof d, "darkest pixel %d of 255, mean %.2f", s.darkest, s.mean);
        Check(s.darkest >= 252, "a flat wall is not darkened", d);
    }

    // 2. a floor under the horizon, sky above: the floor is flat, the sky is left alone
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            float rx, ry; cam.Ray(x, y, w, h, rx, ry);
            depth[size_t(y) * w + x] = ry < 0.0f ? cam.DepthAt(floorDepth / ry) : 1.0f;
        }
    if (run("flat floor"))
    {
        DarkeningStats floorStats = Measure(after, w, h, [&](int x, int y) { float rx, ry; cam.Ray(x, y, w, h, rx, ry); return interior(x, y) && ry < -0.25f; });
        DarkeningStats skyStats = Measure(after, w, h, [&](int x, int y) { float rx, ry; cam.Ray(x, y, w, h, rx, ry); return ry > 0.0f; });
        snprintf(d, sizeof d, "floor: darkest %d, mean %.2f; sky: darkest %d", floorStats.darkest, floorStats.mean, skyStats.darkest);
        Check(floorStats.darkest >= 245 && skyStats.darkest == 255, "a flat floor is barely darkened and the sky not at all", d);
    }

    // 3. a floor that meets a wall at 300 units, with sky on the left and the view model on the right
    const int skyColumns = 100, viewModelFrom = w - 100;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            float distance = sceneDistance(x, y);
            float value = cam.DepthAt(distance);
            if (x < skyColumns) value = 1.0f;
            else if (x >= viewModelFrom) value = 0.05f;
            depth[size_t(y) * w + x] = value;
        }
    if (run("floor and wall"))
    {
        // pixels within 3 pixels of the crease (the floor's ray reaches the wall at ry = -floor / wall) across the middle columns
        const float creaseY = floorDepth / wallDistance;
        auto distanceToCrease = [&](int x, int y) -> float   // in units along the floor / the wall, from the crease
        {
            float rx, ry; cam.Ray(x, y, w, h, rx, ry);
            float t = sceneDistance(x, y);
            return ry < creaseY ? wallDistance - t : -(ry * t - floorDepth);
        };
        auto middle = [&](int x) { return x >= skyColumns + 40 && x < viewModelFrom - 40; };
        DarkeningStats crease = Measure(after, w, h, [&](int x, int y) { return middle(x) && fabsf(distanceToCrease(x, y)) < 8.0f; });
        DarkeningStats nearCrease = Measure(after, w, h, [&](int x, int y) { return middle(x) && fabsf(distanceToCrease(x, y)) < 30.0f; });
        DarkeningStats farAway = Measure(after, w, h, [&](int x, int y) { return middle(x) && interior(x, y) && fabsf(distanceToCrease(x, y)) > 140.0f; });
        DarkeningStats sky = Measure(after, w, h, [&](int x, int) { return x < skyColumns; });
        DarkeningStats viewModel = Measure(after, w, h, [&](int x, int) { return x >= viewModelFrom; });
        snprintf(d, sizeof d, "crease: mean %.1f (%d pixels), within 30 units: mean %.1f, far away: darkest %d, mean %.2f", crease.mean, crease.pixels, nearCrease.mean, farAway.darkest, farAway.mean);
        Check(crease.pixels > 200 && crease.mean < 225.0, "the crease between floor and wall is darkened", d);
        Check(crease.mean < nearCrease.mean && nearCrease.mean < farAway.mean, "occlusion falls off with the distance from the crease", d);
        Check(farAway.pixels > 1000 && farAway.darkest >= 250, "surfaces far from the crease are not darkened", d);
        snprintf(d, sizeof d, "sky darkest %d, view model darkest %d", sky.darkest, viewModel.darkest);
        Check(sky.darkest == 255 && viewModel.darkest == 255, "the sky and the view model's depth range keep every pixel", d);
    }
    int errs = Sa12DebugErrors(first, sizeof first);
    snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
    Check(errs == 0, "D3D12 validation layer: no errors with ambient occlusion", d);
}

// The curve on every grey of the back buffer: monotonic, in range, black and white kept, middle grey kept.
static void TonemapTests(IShaderAPI* api, IShaderDevice* dev)
{
    printf("scene effects: HDR curve\n");
    char d[300], first[300];
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    std::vector<uint8_t> image(size_t(w) * h * 4, 255), after(image.size());
    auto grey = [&](int x) { return uint8_t(lround(255.0 * x / (w - 1))); };
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            uint8_t* p = &image[(size_t(y) * w + x) * 4];
            p[0] = p[1] = p[2] = grey(x); p[3] = uint8_t(y & 255);       // BGRA; alpha varies by row
        }
    ShaderAPITextureHandle_t tex = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, 0, "tonemap image", "test");
    api->ModifyTexture(tex); api->TexImage2D(0, 0, IMAGE_FORMAT_BGRA8888, 0, w, h, IMAGE_FORMAT_BGRA8888, false, image.data());
    api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
    api->CopyTextureToRenderTargetEx(0, tex, nullptr, nullptr);
    const bool ok = Sa12RunTonemap();
    api->ReadPixels(0, 0, w, h, after.data(), IMAGE_FORMAT_RGBA8888);
    api->DeleteTexture(tex);
    Check(ok, "the pass runs on the local device", "");

    // the curve as documented: ACES(e x) / ACES(e) on linear light with e = 0.5135312, gamma 2.2
    auto aces = [](double v) { return v * (2.51 * v + 0.03) / (v * (2.43 * v + 0.59) + 0.14); };
    auto expected = [&](int value) { return 255.0 * pow((std::min)(1.0, aces(0.5135312 * pow(value / 255.0, 2.2)) / aces(0.5135312)), 1.0 / 2.2); };
    const int row = 10;
    int previous = -1, decreasing = 0, worst = 0, alphaKept = 0, columns = 0;
    for (int x = 0; x < w; x++)
    {
        const uint8_t* p = &after[(size_t(row) * w + x) * 4];
        decreasing += p[0] < previous;
        previous = p[0];
        worst = (std::max)(worst, int(lround(fabs(p[0] - expected(grey(x))))));
        alphaKept += p[3] == (row & 255); columns++;
    }
    snprintf(d, sizeof d, "black -> %d, white -> %d, %d decreasing steps, worst difference from the formula %d", after[size_t(row) * w * 4], after[(size_t(row) * w + w - 1) * 4], decreasing, worst);
    Check(after[size_t(row) * w * 4] == 0 && after[(size_t(row) * w + w - 1) * 4] == 255, "black stays black and white stays white", d);
    Check(decreasing == 0, "the curve never goes down", d);
    Check(worst <= 1, "the pixels follow the documented curve (within one level)", d);
    const int middleGrey = int(lround(255.0 * pow(0.18, 1.0 / 2.2)));
    int at = 0; for (int x = 0; x < w; x++) if (grey(x) == middleGrey) { at = x; break; }
    snprintf(d, sizeof d, "grey %d becomes %d", middleGrey, after[(size_t(row) * w + at) * 4]);
    Check(abs(int(after[(size_t(row) * w + at) * 4]) - middleGrey) <= 2, "middle grey (0.18 in linear light) stays where it is", d);
    Check(alphaKept == columns, "alpha is not touched", "");
    int errs = Sa12DebugErrors(first, sizeof first);
    snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
    Check(errs == 0, "D3D12 validation layer: no errors with the HDR curve", d);
}

// gfx_ssao and gfx_hdr_tonemap in the draw path: the passes run once a frame at the end of the scene, the
// depth buffer is readable once a mode change made it so, and the curve needs a map with HDR lighting.
template<class Setup, class Draw>
static void SceneEffectTriggerTests(IShaderAPI* api, IShaderDevice* dev, Setup setup, Draw draw)
{
    printf("scene effects: when the passes run\n");
    char d[200], first[300];
    int keepW = 0, keepH = 0; dev->GetBackBufferDimensions(keepW, keepH);
    uint64_t occlusion = 0, tonemap = 0; bool readable = false, hdr = false;
    auto stats = [&] { Sa12SceneEffectStats(&occlusion, &tonemap, &readable, &hdr); };
    auto sceneView = [&] { api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->PerspectiveX(75, 800.0 / 600, 7, 28378); api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity(); };

    // the depth buffer becomes readable at the next mode change after the switch is on, and typed again after it is off
    SetQuality(false, false, false, true, false, true);
    ResizeBackBuffer(api, dev, 1024, 768);
    stats();
    const uint64_t start = occlusion, startTone = tonemap;
    Check(readable, "gfx_ssao on: the depth buffer made at the next mode change is readable");

    setup(); draw(); draw(); dev->Present();
    stats();
    Check(occlusion == start, "a frame of interface draws only gets no occlusion");
    setup(); sceneView(); draw(); setup(); draw();
    stats();
    snprintf(d, sizeof d, "%llu passes", (unsigned long long)(occlusion - start));
    Check(occlusion == start + 1, "the first interface draw after the scene darkens it", d);
    draw(); setup(); draw();
    stats();
    Check(occlusion == start + 1, "and only once in the frame");
    dev->Present();
    setup(); sceneView(); draw(); dev->Present();
    stats();
    Check(occlusion == start + 2, "a frame with a scene and no interface is darkened when it is presented");
    snprintf(d, sizeof d, "HDR type of the scene: %s, curve passes %llu", hdr ? "on" : "none", (unsigned long long)(tonemap - startTone));
    Check(hdr || tonemap == startTone, "gfx_hdr_tonemap on a map without HDR lighting changes nothing", d);

    // everything off again and a mode change: the depth buffer is typed as the reference makes it, no pass runs
    SetQuality(false, false, false);
    ResizeBackBuffer(api, dev, keepW, keepH);
    stats();
    const uint64_t offStart = occlusion;
    Check(!readable, "all off again: the depth buffer is the reference's (D24S8) after the next mode change");
    setup(); sceneView(); draw(); setup(); draw(); dev->Present();
    stats();
    Check(occlusion == offStart && tonemap == startTone, "all off: a scene and an interface draw run no scene pass");
    int errs = Sa12DebugErrors(first, sizeof first);
    snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
    Check(errs == 0, "D3D12 validation layer: no errors with the scene passes in the draw path", d);
}

extern "C" void Sa12WorldBegins(bool mainWorld);
extern "C" bool Sa12SceneEndPending();

// A script's two-dimensional draw inside the main view (cam.Start2D in a hook after the opaque pass) is not the interface: the scene
// goes on to the end of the view model's pass, which narrows the depth range and restores it. A main view without that pass ends its
// scene when the frame is presented, and the view after it ends at its first two-dimensional draw. Called once a viewport has been set
// (the tests of the render scale set one): it is put back at the end.
template<class Setup, class Draw>
static void MainViewSceneEndTests(IShaderAPI* api, IShaderDevice* dev, Setup setup, Draw draw)
{
    printf("scene effects: two-dimensional draws inside the main view\n");
    char d[200], first[300];
    int keepW = 0, keepH = 0; dev->GetBackBufferDimensions(keepW, keepH);
    ShaderViewport_t keepViewport; api->GetViewports(&keepViewport, 1);
    uint64_t occlusion = 0, tonemap = 0; bool readable = false, hdr = false;
    auto passes = [&] { Sa12SceneEffectStats(&occlusion, &tonemap, &readable, &hdr); return occlusion; };
    auto sceneView = [&] { api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->PerspectiveX(75, 800.0 / 600, 7, 28378); api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity(); };
    auto depthRange = [&](float zFar) { ShaderViewport_t v; v.Init(0, 0, 1024, 768, 0.0f, zFar); api->SetViewports(1, &v); };
    SetQuality(false, false, false, true, false, true);
    ResizeBackBuffer(api, dev, 1024, 768);
    depthRange(1.0f);

    // A frame: the main view's world, the script's draw, more of the scene, the view model's pass or none, then the interface.
    // The passes run so far in the frame: after the script's draw, after the interface's, and once the frame is presented.
    // pending: whether the scene's end was reported as due with the next interface draw, after the script's draw and after the view.
    struct Ends { uint64_t atScript, atInterface, atPresent; bool pendingInside, pendingAfterView; };
    auto frame = [&](bool viewModelPass)
    {
        const uint64_t start = passes();
        Ends e;
        setup(); sceneView(); Sa12WorldBegins(true); draw();
        setup(); draw();
        e.atScript = passes() - start;
        e.pendingInside = Sa12SceneEndPending();
        sceneView(); draw();
        if (viewModelPass) { depthRange(0.1f); depthRange(1.0f); }
        e.pendingAfterView = Sa12SceneEndPending();
        setup(); draw();
        e.atInterface = passes() - start;
        dev->Present();
        e.atPresent = passes() - start;
        return e;
    };
    auto text = [&](const Ends& e) { snprintf(d, sizeof d, "%llu, %llu, %llu passes", (unsigned long long)e.atScript, (unsigned long long)e.atInterface, (unsigned long long)e.atPresent); return d; };
    Ends e = frame(true);
    Check(e.atScript == 0 && e.atInterface == 1 && e.atPresent == 1, "a two-dimensional draw inside the main view does not end the scene; the interface after the view model's pass does", text(e));
    Check(!e.pendingInside && e.pendingAfterView && !Sa12SceneEndPending(), "the scene's end is due once the main view is over, not inside it and not after it has come");
    e = frame(false);
    Check(e.atScript == 0 && e.atInterface == 0 && e.atPresent == 1, "a main view without the view model's pass ends its scene when the frame is presented", text(e));
    e = frame(true);
    Check(e.atScript == 1 && e.atInterface == 1 && e.atPresent == 1, "  and the view after it ends at its first two-dimensional draw", text(e));
    e = frame(true);
    Check(e.atScript == 0 && e.atInterface == 1 && e.atPresent == 1, "  until a view had the pass again", text(e));

    SetQuality(false, false, false);
    ResizeBackBuffer(api, dev, keepW, keepH);
    api->SetViewports(1, &keepViewport);
    int errs = Sa12DebugErrors(first, sizeof first);
    snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
    Check(errs == 0, "D3D12 validation layer: no errors with two-dimensional draws inside the main view", d);
}

// gfx_soft_shadows in the translator: a pixel shader with a depth-compare sampler gets the filter only when
// the option is on, and its cache key differs only then.
static void SoftShadowTranslationTests()
{
    printf("scene effects: soft shadow translation\n");
    char d[300];
    // ps_3_0: dcl_texcoord0 v0; dcl_2d s0; texld r0, v0, s0; mov oC0, r0
    const uint32_t code[] = { 0xFFFF0300, 0x0200001F, 0x80000005, 0x900F0000, 0x0200001F, 0x90000000, 0xA00F0800,
                              0x03000042, 0x800F0000, 0x90E40000, 0xA0E40800, 0x02000001, 0x800F0800, 0x80E40000, 0x0000FFFF };
    auto translate = [&](uint32_t shadowMask, uint32_t soft, std::string& hlsl, uint32_t reversed = 0, const uint32_t* tokens = nullptr, size_t count = 0)
    {
        if (!tokens) { tokens = code; count = sizeof code / 4; }
        sm3::Options o; o.shadowMask = shadowMask; o.softShadows = soft; o.reversedZ = reversed;
        sm3::Info info; std::string err;
        const bool ok = sm3::Translate(tokens, count, o, hlsl, info, err);
        if (!ok) printf("    translate: %s\n", err.c_str());
        return ok;
    };
    std::string plain, compare, soft, softNoMap;
    const bool ok = translate(0, 0, plain) && translate(1, 0, compare) && translate(1, 1, soft) && translate(0, 1, softNoMap);
    Check(ok, "the test shader translates", "");
    Check(compare.find("SampleCmpLevelZero(cmp0") != std::string::npos && compare.find("d9shadow") == std::string::npos,
          "gfx_soft_shadows off: the compare is the hardware's, as before", "");
    Check(soft.find("d9shadow(tex0, cmp0") != std::string::npos && soft.find("float d9shadow(") != std::string::npos && soft.find("return sum * (1.0 / 16.0)") != std::string::npos,
          "on: the compare is the filtered function", "");
    Check(softNoMap == plain, "on, without a depth texture on the sampler: the shader is the same text");

    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = compiler ? reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    bool softCompiles = false;
    if (compile)
    {
        ID3DBlob *blob = nullptr, *messages = nullptr;
        softCompiles = SUCCEEDED(compile(soft.data(), soft.size(), "soft shadow test", nullptr, nullptr, "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &messages));
        snprintf(d, sizeof d, "%s", softCompiles ? "" : (messages ? static_cast<const char*>(messages->GetBufferPointer()) : "?"));
        if (blob) blob->Release();
        if (messages) messages->Release();
    }
    Check(softCompiles, "the filtered shader compiles", d);

    sm3::Options off, on; on.shadowMask = off.shadowMask = 1; on.softShadows = 1;
    const uint64_t keyOff = sa12::ShaderManager::OptionsKey(off), keyOn = sa12::ShaderManager::OptionsKey(on);
    Check((keyOff >> 61) == 0 && keyOn == (keyOff | (1ull << 61) | (uint64_t(sm3::SoftShadowRevision) << 45)),
          "the cache key has the option's bit and the filter's revision, and a shader made without the option keeps its key", "");

    // gfx_reversed_z: the reference of the compare is 1 minus the depth the shader computed, and a written depth is written reversed
    std::string reversedCompare, reversedSoft, reversedNoMap;
    const bool reversedOk = translate(1, 0, reversedCompare, 1) && translate(1, 1, reversedSoft, 1) && translate(0, 0, reversedNoMap, 1);
    Check(reversedOk, "the test shader translates for a reversed depth buffer", "");
    Check(compare.find("(1.0 - ") == std::string::npos && soft.find("(1.0 - ") == std::string::npos, "reversed depth off: the compare reference is the shader's depth", "");
    Check(reversedCompare.find("SampleCmpLevelZero(cmp0") != std::string::npos && reversedCompare.find("(1.0 - ") != std::string::npos,
          "reversed depth on: the hardware compare's reference is 1 - z / w", "");
    Check(reversedSoft.find("d9shadow(tex0, cmp0") != std::string::npos && reversedSoft.find("(1.0 - ") != std::string::npos, "reversed depth on: the filtered compare takes the same reference", "");
    Check(reversedNoMap == plain, "reversed depth on, without a depth texture on the sampler: the shader is the same text");
    // ps_3_0: dcl_texcoord0 v0; mov oDepth, v0.x; mov oC0, v0
    const uint32_t depthCode[] = { 0xFFFF0300, 0x0200001F, 0x80000005, 0x900F0000, 0x02000001, 0x90010800, 0x90000000, 0x02000001, 0x800F0800, 0x90E40000, 0x0000FFFF };
    std::string depthStock, depthReversed;
    const bool depthOk = translate(0, 0, depthStock, 0, depthCode, sizeof depthCode / 4) && translate(0, 0, depthReversed, 1, depthCode, sizeof depthCode / 4);
    Check(depthOk, "a pixel shader that writes depth translates", "");
    Check(depthStock.find("o.oDepth = oDepth;") != std::string::npos && depthReversed.find("o.oDepth = 1.0 - oDepth;") != std::string::npos,
          "a written depth is stock when reversed depth is off and 1 minus it when on", "");
    sm3::Options reversedOn = on; reversedOn.reversedZ = 1;
    Check(sa12::ShaderManager::OptionsKey(reversedOn) == (keyOn | (1ull << 62)) && (sa12::ShaderManager::OptionsKey(reversedOn) & ~(1ull << 62)) == keyOn,
          "the cache key of a reversed shader differs by bit 62 only", "");
}

// gfx_soft_shadows on the card: the compare of the translated function against a hard-edged occluder, run in
// a compute shader of its own. The map is 1024 x 1024 with the occluder (depth 0.3) on its left half and
// nothing (1.0) on its right; the receiver is at depth 0.5. Sixty-four points, half a texel apart, cross the edge;
// each is the mean of sixteen rows (the filter's rotation changes per pixel). reversed: the same scene in the
// reversed convention (gfx_reversed_z): the map holds 1 minus those depths and the compare is GREATER_EQUAL.
static void SoftShadowFilterTests(bool reversed)
{
    using Microsoft::WRL::ComPtr;
    printf("scene effects: soft shadow filter on the card%s\n", reversed ? ", reversed depth" : "");
    char d[300];
    HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto createDevice = d3d12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    auto serialize = d3d12 ? reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    auto compile = compiler ? reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    ComPtr<ID3D12Device> dev;
    if (!createDevice || !serialize || !compile || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) { Check(false, "a D3D12 device for the filter test", ""); return; }

    const std::string source = std::string("Texture2D map : register(t0);\nSamplerComparisonState cmp : register(s0);\nRWStructuredBuffer<float2> result : register(u0);\n"
        "static float4 vPos;\n") + sm3::SoftShadowHlsl() + R"hlsl(
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    float u = (512.0 + (int(id.x) - 32) * 0.5) / 1024.0, z = 0.5;
    float soft = 0.0, hard = 0.0;
    for (int row = 0; row < 16; row++)
    {
        vPos = float4(id.x, 100 + row, 0, 0);
        float2 uv = float2(u, (100 + row + 0.5) / 1024.0);
        soft += d9shadow(map, cmp, uv, z);
        hard += map.SampleCmpLevelZero(cmp, uv, z);
    }
    result[id.x] = float2(soft, hard) / 16.0;
}
)hlsl";
    ComPtr<ID3DBlob> shader, messages;
    if (FAILED(compile(source.data(), source.size(), "soft shadow filter test", nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, &messages)))
    {
        Check(false, "the filter test shader compiles", messages ? static_cast<const char*>(messages->GetBufferPointer()) : "?");
        return;
    }

    D3D12_DESCRIPTOR_RANGE ranges[2]{ { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 }, { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 } };
    D3D12_ROOT_PARAMETER params[2]{};
    for (int i = 0; i < 2; i++) { params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; params[i].DescriptorTable = { 1, &ranges[i] }; }
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT; sampler.ComparisonFunc = sa12::ShadowCompare(reversed);
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP; sampler.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{ 2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ComPtr<ID3DBlob> rootBlob, rootErrors;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    bool built = SUCCEEDED(serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &rootErrors)) &&
                 SUCCEEDED(dev->CreateRootSignature(0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(), IID_PPV_ARGS(&root)));
    if (built)
    {
        pd.pRootSignature = root.Get(); pd.CS = { shader->GetBufferPointer(), shader->GetBufferSize() };
        built = SUCCEEDED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)));
    }
    if (!built) { Check(false, "the filter test pipeline is made", ""); return; }

    // the shadow map
    const UINT size = 1024;
    D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT }, uploadHeap{ D3D12_HEAP_TYPE_UPLOAD }, readbackHeap{ D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC td{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, DXGI_FORMAT_R32_TYPELESS, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL };   // a depth texture, as the game's shadow maps are
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0; UINT64 rowBytes = 0, total = 0;
    dev->GetCopyableFootprints(&td, 0, 1, 0, &footprint, &rows, &rowBytes, &total);
    auto bufferDesc = [](UINT64 bytes, D3D12_RESOURCE_FLAGS flags) { return D3D12_RESOURCE_DESC{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags }; };
    const UINT64 resultBytes = 64 * sizeof(float) * 2;
    ComPtr<ID3D12Resource> map, upload, resultBuffer, readback;
    D3D12_RESOURCE_DESC uploadDesc = bufferDesc(total, D3D12_RESOURCE_FLAG_NONE), resultDesc = bufferDesc(resultBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), readbackDesc = bufferDesc(resultBytes, D3D12_RESOURCE_FLAG_NONE);
    bool made = SUCCEEDED(dev->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&map))) &&
                SUCCEEDED(dev->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &uploadDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload))) &&
                SUCCEEDED(dev->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &resultDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&resultBuffer))) &&
                SUCCEEDED(dev->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &readbackDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));
    if (!made) { Check(false, "the filter test resources are made", ""); return; }
    uint8_t* mapped = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
    for (UINT y = 0; y < size; y++)
    {
        float* row = reinterpret_cast<float*>(mapped + size_t(y) * footprint.Footprint.RowPitch);
        for (UINT x = 0; x < size; x++) row[x] = sa12::ToBufferDepth(x < size / 2 ? 0.3f : 1.0f, reversed);
    }
    upload->Unmap(0, nullptr);

    D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    ComPtr<ID3D12DescriptorHeap> heap;
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32_FLOAT; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(map.Get(), &sd, cpu);
    cpu.ptr += step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = 64; ud.Buffer.StructureByteStride = sizeof(float) * 2;
    dev->CreateUnorderedAccessView(resultBuffer.Get(), nullptr, &ud, cpu);

    ComPtr<ID3D12CommandQueue> queue; ComPtr<ID3D12CommandAllocator> allocator; ComPtr<ID3D12GraphicsCommandList> list; ComPtr<ID3D12Fence> fence;
    D3D12_COMMAND_QUEUE_DESC qd{ D3D12_COMMAND_LIST_TYPE_DIRECT };
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    auto barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
        list->ResourceBarrier(1, &b);
    };
    D3D12_TEXTURE_COPY_LOCATION dst{ map.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }, src{ upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
    dst.SubresourceIndex = 0; src.PlacedFootprint = footprint;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    barrier(map.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ID3D12DescriptorHeap* heaps[] = { heap.Get() };
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root.Get());
    list->SetPipelineState(pso.Get());
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
    list->SetComputeRootDescriptorTable(0, gpu);
    gpu.ptr += step;
    list->SetComputeRootDescriptorTable(1, gpu);
    list->Dispatch(1, 1, 1);
    barrier(resultBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyResource(readback.Get(), resultBuffer.Get());
    list->Close();
    ID3D12CommandList* lists[] = { list.Get() };
    queue->ExecuteCommandLists(1, lists);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    queue->Signal(fence.Get(), 1);
    fence->SetEventOnCompletion(1, done);
    WaitForSingleObject(done, 10000);
    CloseHandle(done);

    float values[64][2];
    float* read = nullptr;
    readback->Map(0, nullptr, reinterpret_cast<void**>(&read));
    memcpy(values, read, sizeof values);
    readback->Unmap(0, nullptr);

    int softWide = 0, hardWide = 0, softDecreasing = 0;
    for (int i = 0; i < 64; i++)
    {
        softWide += values[i][0] > 0.05f && values[i][0] < 0.95f;
        hardWide += values[i][1] > 0.05f && values[i][1] < 0.95f;
        softDecreasing += i && values[i][0] < values[i - 1][0] - 0.08f;
    }
    snprintf(d, sizeof d, "far ends: soft %.3f / %.3f, hard %.3f / %.3f; at the edge: soft %.3f, hard %.3f", values[0][0], values[63][0], values[0][1], values[63][1], values[32][0], values[32][1]);
    Check(values[0][0] == 0.0f && values[63][0] == 1.0f && values[0][1] == 0.0f && values[63][1] == 1.0f, "far from the occluder's edge: fully shadowed on one side, fully lit on the other, as without the filter", d);
    snprintf(d, sizeof d, "soft: %d of 64 points (half a texel apart) between 5%% and 95%%, hard: %d, soft steps down by more than 0.08: %d", softWide, hardWide, softDecreasing);
    Check(hardWide <= 4 && softWide >= 8 && softWide >= hardWide * 3, "the penumbra of a hard occluder is several texels wide with the filter and about one without", d);
    Check(softDecreasing == 0, "the penumbra is monotonic from shadow to light (within the rotation's noise)", d);
    Check(fabsf(values[32][0] - 0.5f) < 0.1f, "the middle of the penumbra is half lit, where the edge is", d);

    if (!getenv("SA12_BENCH") || reversed) return;
    // SA12_BENCH: the compare over a 1920 x 1080 screen of pixels that all read the shadow map, as one hardware
    // compare against sixteen filtered ones (the cost of the worst case: every pixel of the screen inside the flashlight)
    for (int soft = 0; soft < 2; soft++)
    {
        const std::string bench = std::string("Texture2D map : register(t0);\nSamplerComparisonState cmp : register(s0);\nRWStructuredBuffer<float2> result : register(u0);\n"
            "static float4 vPos;\n") + sm3::SoftShadowHlsl() + (soft ? "#define SOFT 1\n" : "#define SOFT 0\n") + R"hlsl(
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    vPos = float4(id.xy, 0, 0);
    float2 uv = (id.xy + 0.5) / float2(1920, 1080);
    float lit = SOFT ? d9shadow(map, cmp, uv, 0.5) : map.SampleCmpLevelZero(cmp, uv, 0.5);
    result[(id.x ^ id.y) & 63] = float2(lit, lit);
}
)hlsl";
        ComPtr<ID3DBlob> benchShader;
        ComPtr<ID3D12PipelineState> benchPso;
        D3D12_COMPUTE_PIPELINE_STATE_DESC bd2{};
        if (FAILED(compile(bench.data(), bench.size(), "soft shadow bench", nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &benchShader, &messages))) { printf("    bench shader not compiled\n"); return; }
        bd2.pRootSignature = root.Get(); bd2.CS = { benchShader->GetBufferPointer(), benchShader->GetBufferSize() };
        if (FAILED(dev->CreateComputePipelineState(&bd2, IID_PPV_ARGS(&benchPso)))) { printf("    bench pipeline not made\n"); return; }
        double best = 1e9;
        for (int round = 0; round < 5; round++)
        {
            allocator->Reset(); list->Reset(allocator.Get(), nullptr);
            list->SetDescriptorHeaps(1, heaps);
            list->SetComputeRootSignature(root.Get());
            list->SetPipelineState(benchPso.Get());
            D3D12_GPU_DESCRIPTOR_HANDLE table = heap->GetGPUDescriptorHandleForHeapStart();
            list->SetComputeRootDescriptorTable(0, table);
            table.ptr += step;
            list->SetComputeRootDescriptorTable(1, table);
            for (int i = 0; i < 50; i++) list->Dispatch(1920 / 8, 1080 / 8, 1);
            list->Close();
            ID3D12CommandList* run[] = { list.Get() };
            LARGE_INTEGER t0, t1, fq; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
            queue->ExecuteCommandLists(1, run);
            const UINT64 value = 2 + UINT64(soft) * 10 + round;
            queue->Signal(fence.Get(), value);
            HANDLE wait = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(value, wait);
            WaitForSingleObject(wait, 20000);
            CloseHandle(wait);
            QueryPerformanceCounter(&t1);
            best = (std::min)(best, double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart) / 50.0);
        }
        printf("    1920 x 1080 compares, %s: %.3f ms\n", soft ? "filtered (16 taps)" : "hardware (1 tap)", best);
    }
}

static void SceneEffectTests(IShaderAPI* api, IShaderDevice* dev)
{
    OcclusionTests(api, dev);
    TonemapTests(api, dev);
    SoftShadowTranslationTests();
    SoftShadowFilterTests(false);
    SoftShadowFilterTests(true);
}

// SA12_BENCH: what each scene effect costs on this card, at 1920 x 1080. The effect runs on a back buffer of
// grey with a depth of pillars, a wall and a floor (about as much structure as a game scene), for 240 frames
// against 240 frames of the copy alone. Wall time per frame, the card being the limit.
static void SceneEffectBench(IShaderAPI* api, IShaderDevice* dev)
{
    printf("scene effects: cost on this card (SA12_BENCH)\n");
    int keepW = 0, keepH = 0; dev->GetBackBufferDimensions(keepW, keepH);
    ResizeBackBuffer(api, dev, 1920, 1080);
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    const TestCamera cam(w, h);
    const float projection[5] = { cam.xScale, cam.yScale, cam.zScale(), cam.zBias(), 1.0f };
    std::vector<float> depth(size_t(w) * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            float rx, ry; cam.Ray(x, y, w, h, rx, ry);
            // pillars every 200 pixels in front of a wall, a floor under them
            float distance = (x / 200) % 2 ? 250.0f : 400.0f;
            if (ry < 0.0f) distance = (std::min)(distance, -100.0f / ry);
            depth[size_t(y) * w + x] = cam.DepthAt(distance);
        }
    std::vector<uint8_t> image(size_t(w) * h * 4, 200);
    Sa12RunOcclusion(depth.data(), w, h, projection);     // uploads the depth; the frames below reuse it
    ShaderAPITextureHandle_t tex = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, 0, "scene effect bench", "test");
    api->ModifyTexture(tex); api->TexImage2D(0, 0, IMAGE_FORMAT_BGRA8888, 0, w, h, IMAGE_FORMAT_BGRA8888, false, image.data());
    auto run = [&](int effect)      // 0 the copy alone, 1 occlusion, 2 the curve
    {
        static uint8_t px[4];
        auto frame = [&]
        {
            api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
            api->CopyTextureToRenderTargetEx(0, tex, nullptr, nullptr);
            if (effect == 1) Sa12RunOcclusion(nullptr, w, h, projection);
            if (effect == 2) Sa12RunTonemap();
            dev->Present();
        };
        for (int i = 0; i < 20; i++) frame();
        api->ReadPixels(0, 0, 1, 1, px, IMAGE_FORMAT_RGBA8888);
        LARGE_INTEGER t0, t1, fq; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
        for (int i = 0; i < 240; i++) frame();
        api->ReadPixels(0, 0, 1, 1, px, IMAGE_FORMAT_RGBA8888);
        QueryPerformanceCounter(&t1);
        return double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart) / 240.0;
    };
    for (int pass = 0; pass < 3; pass++)
    {
        const double copy = run(0), occlusion = run(1), curve = run(2);
        printf("    %d x %d: copy only %.3f ms per frame; ambient occlusion %.3f ms (%+.3f); HDR curve %.3f ms (%+.3f)\n", w, h, copy, occlusion, occlusion - copy, curve, curve - copy);
    }
    api->DeleteTexture(tex);
    ResizeBackBuffer(api, dev, keepW, keepH);
}
