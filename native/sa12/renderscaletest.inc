// Tests of the render scale (render_scale.h, gfx_render_scale). A frame of a scene with an interface over it is drawn at full
// size and at each scale: the interface keeps every pixel, the scene fills the back buffer and differs only next to its edges,
// and what is drawn later finds the scene's depth and stencil. Included by sa12test.cpp after aatest.inc.

extern "C" void Sa12SetRenderScale(int percent);
extern "C" int Sa12GetRenderScale();
extern "C" void Sa12RenderScaleStats(uint64_t* scenes, uint64_t* depthPasses, uint32_t* width, uint32_t* height);

namespace renderscaletest
{
using Pixels = std::vector<uint8_t>;        // RGBA

struct Stats { uint64_t scenes = 0, depthPasses = 0; uint32_t width = 0, height = 0; };
inline Stats ReadStats() { Stats s; Sa12RenderScaleStats(&s.scenes, &s.depthPasses, &s.width, &s.height); return s; }

struct Difference { int pixels = 0, nearEdges = 0, first = -1; };
// Pixels of columns xFrom to xTo that differ by more than `tolerance` in a colour channel: those within `edge` pixels of a change
// in `want`, and the others.
inline Difference Compare(const Pixels& got, const Pixels& want, int w, int h, int xFrom, int xTo, int edge = 0, int tolerance = 0)
{
    const auto differs = [tolerance](const uint8_t* a, const uint8_t* b)
    {
        return abs(a[0] - b[0]) > tolerance || abs(a[1] - b[1]) > tolerance || abs(a[2] - b[2]) > tolerance;
    };
    Difference d;
    for (int y = 0; y < h; y++)
        for (int x = xFrom; x < xTo; x++)
        {
            const size_t at = (size_t(y) * w + x) * 4;
            if (!differs(&got[at], &want[at])) continue;
            bool nearEdge = false;
            for (int j = (std::max)(y - edge, 0); j <= (std::min)(y + edge, h - 1) && !nearEdge; j++)
                for (int i = (std::max)(x - edge, 0); i <= (std::min)(x + edge, w - 1) && !nearEdge; i++)
                    nearEdge = memcmp(&want[(size_t(j) * w + i) * 4], &want[at], 3) != 0;
            if (nearEdge) { d.nearEdges++; continue; }
            if (d.first < 0) d.first = y * w + x;
            d.pixels++;
        }
    return d;
}
inline std::string Say(const Difference& d, int w)
{
    char text[120];
    snprintf(text, sizeof text, "%d pixels differ, the first at (%d, %d); %d next to edges", d.pixels, d.first < 0 ? -1 : d.first % w, d.first < 0 ? -1 : d.first / w, d.nearEdges);
    return text;
}
}  // namespace renderscaletest

static void Check(bool ok, const char* what, const std::string& detail) { Check(ok, what, detail.c_str()); }

// draw(): the test mesh, a 100 x 100 square at the origin with the bound material, in the colour of Color4ub.
template<class Draw>
static void RenderScaleTests(IShaderAPI* api, IShaderDevice* dev, Draw draw)
{
    using namespace renderscaletest;
    printf("render scale\n");
    char d[300], first[300];
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    const int middle = w / 2;                   // the scene's shapes are left of it, the interface's right of it
    constexpr int EdgePixels = 4;               // how far the upscaling of an edge may reach at half size
    constexpr float NearZ = 0.5f, FarZ = -0.5f; // world z of the test's camera, which looks down it

    float sceneProjection[16], interfaceProjection[16];
    api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->Ortho(0, 0, w, h, -1, 1);
    api->GetMatrix(MATERIAL_PROJECTION, interfaceProjection);
    memcpy(sceneProjection, interfaceProjection, sizeof sceneProjection);
    sceneProjection[11] = 1e-7f;                // a projection of the scene (Sa12ClassifyProjection)
    struct Colour { uint8_t r, g, b; };
    // a rectangle in pixels with y up; its z runs from `z` at the left to `z + slope` at the right
    auto rectangle = [&](const float* projection, float x, float y, float wide, float tall, float z, Colour c, float slope = 0.0f)
    {
        const float model[16] = { wide / 100, 0, slope / 100, 0,  0, tall / 100, 0, 0,  0, 0, 1, 0,  x, y, z, 1 };
        api->MatrixMode(MATERIAL_PROJECTION); api->LoadMatrix(const_cast<float*>(projection));
        api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity();
        api->MatrixMode(MATERIAL_MODEL); api->LoadMatrix(const_cast<float*>(model));
        api->Color4ub(c.r, c.g, c.b, 255);
        draw();
    };
    const float width = float(w), height = float(h);
    auto beginFrame = [&]
    {
        api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
        api->ClearColor4ub(0, 0, 0, 255);
        api->ClearBuffers(true, true, true, w, h);
    };
    auto read = [&](Pixels& out) { out.resize(size_t(w) * h * 4); api->ReadPixels(0, 0, w, h, out.data(), IMAGE_FORMAT_RGBA8888); };
    const Colour ground{ 40, 60, 80 }, wall{ 200, 120, 40 }, white{ 255, 255, 255 }, green{ 0, 200, 0 }, red{ 220, 0, 0 };
    // over the whole back buffer and beyond, so that a gap at its border shows
    auto drawScene = [&]
    {
        rectangle(sceneProjection, -10, -10, width + 20, height + 20, FarZ, ground);
        rectangle(sceneProjection, 60, 80, 120, 200, NearZ, wall);
    };
    // thin lines and small rectangles, as text is
    auto drawInterface = [&]
    {
        for (int i = 0; i < 12; i++) rectangle(interfaceProjection, float(middle + 20 + i * 7), float(40 + i * 3), float(1 + i % 3), 90, 0.9f, white);
    };
    // One frame, read before it is presented: `mid` between the scene and the interface.
    auto frame = [&](Pixels* mid, Pixels* out)
    {
        beginFrame();
        drawScene();
        if (mid) read(*mid);
        drawInterface();
        if (out) read(*out);
        dev->Present();
    };
    // The scale taken, and frames until a scene is drawn at it (its passes are made on a worker thread).
    auto switchTo = [&](int percent)
    {
        Sa12SetRenderScale(percent);
        const uint64_t before = ReadStats().scenes;
        int frames = 0;
        do { frame(nullptr, nullptr); Sleep(1); frames++; } while (ReadStats().scenes == before && frames < 2000);
        return ReadStats().scenes != before;
    };

    Check(Sa12GetRenderScale() == 100, "off unless it is set");
    Pixels full, fullMid, got, mid;
    const uint64_t atStart = ReadStats().scenes;
    frame(&fullMid, &full);
    Check(ReadStats().scenes == atStart, "off: no scene is drawn small");

    ShaderAPITextureHandle_t copy = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "_rt_FullFrameFB render scale", "test");
    ShaderAPITextureHandle_t target = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "render scale target", "test");
    // The parts of a frame that reach into the scene's targets, drawn at full size for reference and then small.
    auto copyFrame = [&](Pixels& out)
    {
        beginFrame(); drawScene();
        api->CopyRenderTargetToTextureEx(copy, 0, nullptr, nullptr);
        rectangle(sceneProjection, 60, 80, 120, 200, NearZ, green);
        drawInterface();
        dev->Present();
        api->SetRenderTarget(copy, SHADER_RENDERTARGET_NONE);
        read(out);
        api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
    };
    // the copy put back into the scene, over something drawn after it
    auto copyBackFrame = [&](Pixels& out)
    {
        beginFrame(); drawScene();
        api->CopyRenderTargetToTextureEx(copy, 0, nullptr, nullptr);
        rectangle(sceneProjection, 60, 80, 120, 200, NearZ, green);
        api->CopyTextureToRenderTargetEx(0, copy, nullptr, nullptr);
        drawInterface();
        read(out);
        dev->Present();
    };
    // after the scene, with its depth: a rectangle between the wall and the ground, and one in the plane of a slanted floor
    auto depthFrame = [&](Pixels& out)
    {
        beginFrame(); drawScene();
        rectangle(sceneProjection, 200, 20, 100, 50, -0.4f, wall, 0.6f);
        rectangle(interfaceProjection, 100, 150, 160, 60, 0.0f, green);
        rectangle(interfaceProjection, 200, 20, 100, 50, -0.4f, red, 0.6f);
        read(out);
        dev->Present();
    };
    // a render target of the back buffer's size drawn with the shared depth in the middle of the scene
    auto targetFrame = [&](Pixels& out, Pixels& inTarget)
    {
        beginFrame(); drawScene();
        api->SetRenderTarget(target, SHADER_RENDERTARGET_DEPTHBUFFER);
        api->ClearColor4ub(0, 0, 0, 255); api->ClearBuffers(true, false, false, w, h);
        rectangle(sceneProjection, 20, 150, 220, 60, 0.0f, green);              // behind the wall
        read(inTarget);
        api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
        rectangle(sceneProjection, 20, 100, 220, 150, -0.2f, red);              // behind both
        drawInterface();
        read(out);
        dev->Present();
    };
    // the wall's shape marked in the stencil buffer by the scene and drawn through after it, as an outline is
    auto stencilFrame = [&](Pixels& out)
    {
        constexpr int Mark = 0x55;
        beginFrame(); drawScene();
        api->SetStencilEnable(true); api->SetStencilTestMask(0xFF); api->SetStencilWriteMask(0xFF); api->SetStencilReferenceValue(Mark);
        api->SetStencilFailOperation(STENCILOPERATION_KEEP); api->SetStencilZFailOperation(STENCILOPERATION_KEEP);
        api->SetStencilPassOperation(STENCILOPERATION_REPLACE); api->SetStencilCompareFunction(STENCILCOMPARISONFUNCTION_ALWAYS);
        rectangle(sceneProjection, 60, 80, 120, 200, NearZ, wall);
        api->SetStencilPassOperation(STENCILOPERATION_KEEP); api->SetStencilCompareFunction(STENCILCOMPARISONFUNCTION_EQUAL);
        rectangle(interfaceProjection, 0, 0, float(middle), height, 0.9f, red);
        api->SetStencilEnable(false);
        read(out);
        dev->Present();
    };
    // a scissor and a viewport set by the scene, in pixels of the full size
    auto viewportFrame = [&](Pixels& out)
    {
        beginFrame();
        drawScene();
        ShaderViewport_t inset; inset.Init(40, 60, 200, 160);
        api->SetViewports(1, &inset);
        rectangle(sceneProjection, 0, 0, width, height, 0.6f, green);
        ShaderViewport_t all; all.Init(0, 0, w, h);
        api->SetViewports(1, &all);
        api->SetScissorRect(30, 300, 130, 380, true);
        rectangle(sceneProjection, 0, 0, width, height, 0.7f, red);
        api->SetScissorRect(0, 0, w, h, false);
        drawInterface();
        read(out);
        dev->Present();
    };
    // a menu with a model in it: the interface comes first
    auto menuFrame = [&](Pixels& out)
    {
        beginFrame();
        drawInterface();
        drawScene();
        drawInterface();
        read(out);
        dev->Present();
    };
    Pixels fullCopy, fullCopyBack, fullDepth, fullTarget, fullInTarget, fullStencil, fullViewport, fullMenu, inTarget;
    copyFrame(fullCopy); copyBackFrame(fullCopyBack); depthFrame(fullDepth); targetFrame(fullTarget, fullInTarget); stencilFrame(fullStencil);
    viewportFrame(fullViewport); menuFrame(fullMenu);
    auto colourAt = [&](const Pixels& p, int x, int yUp) { const uint8_t* c = &p[(size_t(h - 1 - yUp) * w + x) * 4]; return Colour{ c[0], c[1], c[2] }; };
    auto is = [](Colour a, Colour b) { return abs(a.r - b.r) <= 1 && abs(a.g - b.g) <= 1 && abs(a.b - b.b) <= 1; };
    Check(is(colourAt(full, 5, 5), ground) && is(colourAt(full, 120, 180), wall) && is(colourAt(fullDepth, 120, 180), wall) && is(colourAt(fullDepth, 220, 180), green)
              && is(colourAt(fullDepth, 250, 45), red) && is(colourAt(fullStencil, 120, 180), red) && is(colourAt(fullStencil, 20, 20), ground)
              && is(colourAt(fullInTarget, 30, 180), green) && !is(colourAt(fullInTarget, 120, 180), green), "the reference frames show what they are made to show");

    for (int percent : { 77, 67, 59, 50 })
    {
        const bool taken = switchTo(percent);
        beginFrame(); drawScene();
        const Stats during = ReadStats();
        drawInterface();
        const Stats after = ReadStats();
        dev->Present();
        snprintf(d, sizeof d, "%d %%: %ux%u of %dx%d", percent, during.width, during.height, w, h);
        Check(taken && abs(int(during.width) - w * percent / 100) <= 1 && abs(int(during.height) - h * percent / 100) <= 1 && after.width == 0,
              "the scene is drawn small and the interface at full size", d);

        frame(&mid, &got);
        const Difference sceneSide = Compare(got, full, w, h, 0, middle, EdgePixels), interfaceSide = Compare(got, full, w, h, middle, w);
        Check(sceneSide.pixels == 0 && sceneSide.nearEdges < 6 * (120 + 200) * 2, "the scene fills the back buffer and differs only at its edges", std::to_string(percent) + " %: " + Say(sceneSide, w));
        Check(interfaceSide.pixels == 0 && interfaceSide.nearEdges == 0, "every pixel of the interface is kept", std::to_string(percent) + " %: " + Say(interfaceSide, w));
        const Difference reading = Compare(mid, fullMid, w, h, 0, w, EdgePixels);
        Check(reading.pixels == 0, "a read within the scene sees it at full size", std::to_string(percent) + " %: " + Say(reading, w));

        const auto same = [&](const Pixels& want, const char* what, int xTo)
        {
            const Difference e = Compare(got, want, w, h, 0, xTo, EdgePixels);
            Check(e.pixels == 0, what, std::to_string(percent) + " %: " + Say(e, w));
        };
        copyFrame(got); same(fullCopy, "a copy of the frame holds the scene at full size", w);
        copyBackFrame(got); same(fullCopyBack, "a copy drawn back into the scene restores it", w);
        // sampled where the small picture is, the copy is exact: twice through it is once upscaled
        Pixels once; frame(nullptr, &once);
        const Difference exact = Compare(got, once, w, h, 0, middle, 0, 1);
        Check(exact.pixels == 0, "a copy read by the scene is pixel for pixel", std::to_string(percent) + " %: " + Say(exact, w));
        const uint64_t passes = ReadStats().depthPasses;
        depthFrame(got); same(fullDepth, "draws after the scene are hidden by its depth, and pass on its own surfaces", w);
        Check(ReadStats().depthPasses > passes, "the depth is carried between the two buffers");
        targetFrame(got, inTarget); same(fullTarget, "the scene goes on after a render target with the shared depth", w);
        got = inTarget; same(fullInTarget, "a render target with the shared depth is hidden by the scene", w);
        stencilFrame(got); same(fullStencil, "draws after the scene find its stencil", w);
        viewportFrame(got); same(fullViewport, "viewports and scissors of the scene land in their place", w);
        const uint64_t scenes = ReadStats().scenes;
        menuFrame(got);
        Check(got == fullMenu && ReadStats().scenes == scenes, "a frame that starts with the interface is drawn at full size");
    }

    // with the other passes over the scene, and MSAA, which keeps the scene at full size
    for (int method : { int(aatest::Smaa), int(aatest::Taa), int(aatest::Sharpen), int(aatest::Dlaa), int(aatest::Fsr), int(aatest::Msaa4x) })
    {
        if (!Sa12AaMethodAvailable(method)) continue;
        const bool multisampled = method == aatest::Msaa4x;
        Sa12SetRenderScale(100);
        Sa12SetAaMethod(method);
        for (int i = 0; i < 60; i++) { frame(nullptr, nullptr); Sleep(2); }
        Pixels want; frame(nullptr, &want);
        Sa12SetRenderScale(67);
        for (int i = 0; i < 60; i++) { frame(nullptr, nullptr); Sleep(2); }
        const uint64_t before = ReadStats().scenes;
        frame(nullptr, &got);
        const bool scaledDown = ReadStats().scenes != before;
        // the temporal methods leave a few levels of the edge's neighbourhood, DLAA and FSR more (aatest.inc)
        const bool module = method == aatest::Dlaa || method == aatest::Fsr;
        const int tolerance = module ? 31 : method == aatest::Taa ? 4 : 1;
        const Difference sceneSide = Compare(got, want, w, h, 0, middle, EdgePixels + 2, tolerance), interfaceSide = Compare(got, want, w, h, middle, w, 0, module ? 2 : 0);
        const std::string detail = std::string(Sa12AaMethodName(method)) + ": scene " + Say(sceneSide, w) + "; interface " + Say(interfaceSide, w);
        if (multisampled) Check(!scaledDown && got == want, "with MSAA the scene stays at full size", detail);
        else Check(scaledDown && sceneSide.pixels == 0 && interfaceSide.pixels == 0, "an anti-aliasing method runs on the small scene", detail);
    }
    Sa12SetAaMethod(aatest::None);

    // ambient occlusion and the tone curve at the small size; then another back buffer, and the option turned off
    SetQuality(false, false, false, true, false, true);
    Check(Sa12GetRenderScale() == 67, "the other options leave the scale as it is");
    for (int i = 0; i < 60; i++) { frame(nullptr, nullptr); Sleep(1); }
    SetQuality(false, false, false);
    ResizeBackBuffer(api, dev, w + 100, h + 60);
    beginFrame(); drawScene();
    const Stats resized = ReadStats();
    drawInterface(); dev->Present();
    snprintf(d, sizeof d, "%ux%u", resized.width, resized.height);
    Check(abs(int(resized.width) - (w + 100) * 67 / 100) <= 1 && abs(int(resized.height) - (h + 60) * 67 / 100) <= 1, "the scale follows the back buffer's size", d);
    ResizeBackBuffer(api, dev, w, h);
    Sa12SetRenderScale(100);
    const uint64_t last = ReadStats().scenes;
    frame(&mid, &got);
    Check(got == full && mid == fullMid && ReadStats().scenes == last, "off again: every pixel as before");
    api->DeleteTexture(copy); api->DeleteTexture(target);
    api->Color4ub(255, 255, 255, 255);
    dev->Present();
    const int errors = Sa12DebugErrors(first, sizeof first);
    Check(errors == 0, "D3D12 validation layer: no errors with the render scale", errors > 0 ? first : "");
}
