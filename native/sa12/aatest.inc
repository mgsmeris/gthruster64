// Tests of the anti-aliasing methods (quality.h, msaa.h, taa.h, sharpen.h, aa_module.h): a white square turned by
// 30 degrees is drawn as the scene onto black, and the edge pixels are compared with the square's exact
// coverage of each pixel (16 x 16 points per pixel). A second square drawn after it as the interface must stay
// hard-edged. Included by sa12test.cpp after scenefxtest.inc.

extern "C" int Sa12AaMethodCount();
extern "C" const char* Sa12AaMethodName(int method);
extern "C" int Sa12AaMethodCost(int method);
extern "C" bool Sa12AaMethodAvailable(int method);
extern "C" void Sa12SetAaMethod(int method);
extern "C" int Sa12GetAaMethod();
extern "C" void Sa12AaStats(uint64_t* multisampleResolves, uint64_t* temporalPasses, uint64_t* temporalResets, uint64_t* sharpenPasses, uint32_t* sampleCounts);
extern "C" uint64_t Sa12AaModulePasses(int method);

namespace aatest
{
// the method numbers of the C API (sa12::AaMethod)
enum Method { None, Msaa2x, Msaa4x, Msaa8x, Smaa, Taa, Sharpen, Dlaa, Fsr, Count };

struct Stats { uint64_t resolves = 0, temporal = 0, resets = 0, sharpened = 0; uint32_t counts = 0; };
inline Stats ReadStats() { Stats s; Sa12AaStats(&s.resolves, &s.temporal, &s.resets, &s.sharpened, &s.counts); return s; }

// Whether a method's module (build-dlaa.cmd, build-fsr.cmd) is beside the test, where the shader API, linked into it, looks for it.
inline bool ModuleBesideTest(const wchar_t* file)
{
    wchar_t path[MAX_PATH];
    std::wstring folder(path, GetModuleFileNameW(nullptr, path, MAX_PATH));
    folder.resize(folder.find_last_of(L'\\'));
    return GetFileAttributesW((folder + L"\\" + file).c_str()) != INVALID_FILE_ATTRIBUTES;
}

// A square of side 2 * 100 units centred on (cx, cy), turned by `degrees`, in world units that are pixels with y up
// (the test's orthographic projection, sa12test.cpp: setup).
struct TurnedSquare
{
    float cx = 0, cy = 0, degrees = 30;
    // the model matrix of the test mesh (0..100 on x and y), Direct3D layout
    void Matrix(float m[16]) const
    {
        const float a = degrees * 3.14159265f / 180.0f, c = cosf(a), s = sinf(a);
        const float r[16] = { 2 * c, 2 * s, 0, 0,  -2 * s, 2 * c, 0, 0,  0, 0, 1, 0,  cx - 100 * c + 100 * s, cy - 100 * s - 100 * c, 0, 1 };
        memcpy(m, r, sizeof r);
    }
    // whether the world point is inside
    bool Inside(double x, double y) const
    {
        const double a = degrees * 3.14159265358979 / 180.0, c = cos(a), s = sin(a);
        const double dx = x - cx, dy = y - cy;
        const double u = (dx * c + dy * s) / 2.0 + 50.0, v = (-dx * s + dy * c) / 2.0 + 50.0;
        return u >= 0 && u <= 100 && v >= 0 && v <= 100;
    }
};

// The exact share of each pixel the square covers; the camera is moved `cameraX` units to the right. The shader
// API draws with Direct3D 9's pixel centres (the half-pixel offset), so pixel (x, y) spans x - 0.5 .. x + 0.5.
inline std::vector<float> Coverage(const TurnedSquare& q, int w, int h, float cameraX)
{
    constexpr int Points = 16;
    constexpr double Centre = 0.5;
    std::vector<float> cover(size_t(w) * h, 0.0f);
    const int x0 = (std::max)(0, int(q.cx - cameraX - 150)), x1 = (std::min)(w, int(q.cx - cameraX + 150));
    const int y0 = (std::max)(0, int(h - q.cy - 150)), y1 = (std::min)(h, int(h - q.cy + 150));
    for (int py = y0; py < y1; py++)
        for (int px = x0; px < x1; px++)
        {
            int in = 0;
            for (int j = 0; j < Points; j++)
                for (int i = 0; i < Points; i++)
                    in += q.Inside(px - Centre + (i + 0.5) / Points + cameraX, h - (py - Centre + (j + 0.5) / Points));
            cover[size_t(py) * w + px] = float(in) / float(Points * Points);
        }
    return cover;
}

struct EdgeError { double mean = 0; int edgePixels = 0, wrongInside = 0, wrongOutside = 0, inBetween = 0; };
// How far the red channel is from the coverage: on edge pixels on average, and away from them more than `tolerance`.
inline EdgeError Compare(const std::vector<uint8_t>& rgba, const std::vector<float>& cover, int w, int xFrom, int xTo, int tolerance = 0)
{
    EdgeError e;
    double sum = 0;
    for (size_t i = 0; i < cover.size(); i++)
    {
        const int x = int(i % size_t(w));
        if (x < xFrom || x >= xTo) continue;
        const float c = cover[i];
        const int v = rgba[i * 4];
        if (c >= 0.999f) { e.wrongInside += v < 255 - tolerance; continue; }
        if (c <= 0.001f) { e.wrongOutside += v > tolerance; continue; }
        e.inBetween += v > 8 && v < 247;
        if (c < 0.02f || c > 0.98f) continue;
        sum += fabs(v / 255.0 - c);
        e.edgePixels++;
    }
    e.mean = e.edgePixels ? sum / e.edgePixels : 1.0;
    return e;
}
// The most a pixel is off black or white where no pixel around it touches an edge.
inline int WorstFlat(const std::vector<uint8_t>& rgba, const std::vector<float>& cover, int w, int h, int xTo)
{
    int worst = 0;
    for (int y = 1; y < h - 1; y++)
        for (int x = 1; x < xTo; x++)
        {
            float lo = 1, hi = 0;
            for (int j = -1; j <= 1; j++)
                for (int i = -1; i <= 1; i++)
                {
                    const float c = cover[size_t(y + j) * w + x + i];
                    lo = (std::min)(lo, c); hi = (std::max)(hi, c);
                }
            const int v = rgba[(size_t(y) * w + x) * 4];
            if (lo >= 0.999f) worst = (std::max)(worst, 255 - v);
            else if (hi <= 0.001f) worst = (std::max)(worst, v);
        }
    return worst;
}
// Pixels of the interface square that are neither black nor white.
inline int SoftPixels(const std::vector<uint8_t>& rgba, int w, int h, int xFrom)
{
    int soft = 0;
    for (int y = 0; y < h; y++)
        for (int x = xFrom; x < w; x++)
        {
            const int v = rgba[(size_t(y) * w + x) * 4];
            soft += v != 0 && v != 255;
        }
    return soft;
}
}  // namespace aatest

// draw(): the test mesh, a 100 x 100 square at the origin with the bound material (white).
template<class Draw>
static void AntiAliasingTests(IShaderAPI* api, IShaderDevice* dev, Draw draw)
{
    using namespace aatest;
    printf("anti-aliasing methods\n");
    char d[300], first[300];
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    std::vector<uint8_t> pixels(size_t(w) * h * 4), early(pixels.size()), copied(pixels.size());
    const float sceneRight = float(w) * 0.5f;          // the scene square left of it, the interface square right of it

    // the C API
    {
        bool named = Sa12AaMethodCount() == Count, costs = true;
        for (int m = 0; m < Sa12AaMethodCount(); m++) { named &= Sa12AaMethodName(m)[0] != 0; costs &= Sa12AaMethodCost(m) >= 0 && Sa12AaMethodCost(m) <= 3; }
        snprintf(d, sizeof d, "%d methods: %s, %s, %s, %s, %s, %s, %s, %s, %s", Sa12AaMethodCount(), Sa12AaMethodName(0), Sa12AaMethodName(1), Sa12AaMethodName(2),
                 Sa12AaMethodName(3), Sa12AaMethodName(4), Sa12AaMethodName(5), Sa12AaMethodName(6), Sa12AaMethodName(7), Sa12AaMethodName(8));
        Check(named && costs && Sa12AaMethodName(Count)[0] == 0, "the methods have names and costs from 0 to 3", d);
        const Stats s = ReadStats();
        snprintf(d, sizeof d, "sample counts 0x%x, DLAA %d, FSR %d", s.counts, int(Sa12AaMethodAvailable(Dlaa)), int(Sa12AaMethodAvailable(Fsr)));
        Check(Sa12AaMethodAvailable(None) && Sa12AaMethodAvailable(Smaa) && Sa12AaMethodAvailable(Taa) && Sa12AaMethodAvailable(Sharpen) && Sa12AaMethodAvailable(Msaa4x),
              "None, SMAA, TAA, sharpening and MSAA 4x are available", d);
        Check(!Sa12AaMethodAvailable(-1) && !Sa12AaMethodAvailable(Count), "no method outside the list is offered", d);
        Check((!Sa12AaMethodAvailable(Dlaa) || ModuleBesideTest(L"g64dlaa.dll")) && (!Sa12AaMethodAvailable(Fsr) || ModuleBesideTest(L"g64fsr.dll")),
              "DLAA and FSR are not offered without their modules", d);
    }

    // gfx_aa keeps today's meaning: off is no method, on is SMAA
    {
        SetQuality(true, false, false); dev->Present();
        const int on = Sa12GetAaMethod();
        SetQuality(false, false, false); dev->Present();
        const int off = Sa12GetAaMethod();
        snprintf(d, sizeof d, "gfx_aa on: %d, off: %d", on, off);
        Check(on == Smaa && off == None, "gfx_aa on is SMAA and off is none, as before", d);
    }

    float sceneProjection[16], interfaceProjection[16];
    api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->Ortho(0, 0, w, h, -1, 1);
    api->GetMatrix(MATERIAL_PROJECTION, interfaceProjection);
    memcpy(sceneProjection, interfaceProjection, sizeof sceneProjection);
    sceneProjection[11] = 1e-7f;           // m[2][3]: a projection of the scene (Sa12ClassifyProjection), w stays 1 at z 0
    const TurnedSquare scene{ float(w) * 0.25f, float(h) * 0.5f, 30 }, hud{ float(w) * 0.72f, float(h) * 0.5f, 30 };
    auto drawSquare = [&](const TurnedSquare& q, const float* projection, float cameraX)
    {
        float model[16]; q.Matrix(model);
        const float view[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  -cameraX, 0, 0, 1 };
        api->MatrixMode(MATERIAL_PROJECTION); api->LoadMatrix(const_cast<float*>(projection));
        api->MatrixMode(MATERIAL_VIEW); api->LoadMatrix(const_cast<float*>(view));
        api->MatrixMode(MATERIAL_MODEL); api->LoadMatrix(model);
        draw();
    };
    auto beginScene = [&]
    {
        api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
        api->ClearColor4ub(0, 0, 0, 255);
        api->ClearBuffers(true, true, true, w, h);
    };
    // one frame: the scene square, then the interface square, read before it is presented
    auto frame = [&](const TurnedSquare& q, float cameraX, std::vector<uint8_t>* out)
    {
        beginScene();
        drawSquare(q, sceneProjection, cameraX);
        drawSquare(hud, interfaceProjection, 0);
        if (out) api->ReadPixels(0, 0, w, h, out->data(), IMAGE_FORMAT_RGBA8888);
        dev->Present();
    };
    const std::vector<float> cover = Coverage(scene, w, h, 0);

    // A method chosen, and frames of the scene until `passes` (the method's pass count) says its pass ran; the first frame
    // is drawn with the old method, whose Present takes the new one. What it needs (passes, targets, a readable depth
    // buffer, the scene's pipelines for a sample count) is made on worker threads while the frames go on without it, a
    // Sleep between them letting the workers get on: none of the frames may hold the game.
    // They are timed at the highest priority: other programs on the PC do not add to them, while a wait for a worker or
    // the card still counts. Making the targets takes 3 to 5 ms; what must not come back takes tens (a DLAA instance 56).
    constexpr double SwitchFrameMs = 10.0;
    auto switchTo = [&](Method m, auto passes)
    {
        LARGE_INTEGER fq, t0, t1; QueryPerformanceFrequency(&fq);
        double longest = 0;
        int frames = 0, longestFrame = 0;
        auto timedFrame = [&]
        {
            QueryPerformanceCounter(&t0);
            frame(scene, 0, nullptr);
            QueryPerformanceCounter(&t1);
            const double ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart);
            frames++;
            if (ms > longest) { longest = ms; longestFrame = frames; }
            Sleep(1);
        };
        const int priority = GetThreadPriority(GetCurrentThread());
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        Sa12SetAaMethod(m);
        timedFrame();
        const uint64_t start = passes();
        while (passes() == start && frames < 2000) timedFrame();
        SetThreadPriority(GetCurrentThread(), priority);
        snprintf(d, sizeof d, "%s: its pass ran after %d frames, the longest %.2f ms (frame %d)", Sa12AaMethodName(m), frames, longest, longestFrame);
        Check(passes() != start && longest < SwitchFrameMs, "the switch to the method holds no frame", d);
    };

    // no method: the reference for the error
    Sa12SetAaMethod(None); dev->Present();
    frame(scene, 0, &pixels);
    const EdgeError none = Compare(pixels, cover, w, 0, int(sceneRight));
    snprintf(d, sizeof d, "mean error %.3f over %d edge pixels, %d wrong inside, %d wrong outside", none.mean, none.edgePixels, none.wrongInside, none.wrongOutside);
    Check(none.edgePixels > 500 && none.wrongInside == 0 && none.wrongOutside == 0 && none.inBetween == 0, "no method: the square is drawn with hard edges", d);

    // MSAA: the resolve is the coverage of the samples; a read and a copy within the scene see the scene drawn so far
    ShaderAPITextureHandle_t frameCopy = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "_rt_FullFrameFB test", "test");
    for (Method m : { Msaa2x, Msaa4x, Msaa8x })
    {
        const char* name = Sa12AaMethodName(m);
        if (!Sa12AaMethodAvailable(m)) { printf("    %s: not available on this card\n", name); continue; }
        switchTo(m, [] { return ReadStats().resolves; });
        snprintf(d, sizeof d, "%s: method %d, IsAAEnabled %d", name, Sa12GetAaMethod(), int(dev->IsAAEnabled()));
        Check(Sa12GetAaMethod() == m && dev->IsAAEnabled(), "the multisampled method is taken", d);
        const Stats before = ReadStats();
        beginScene();
        drawSquare(scene, sceneProjection, 0);
        api->ReadPixels(0, 0, w, h, early.data(), IMAGE_FORMAT_RGBA8888);
        api->CopyRenderTargetToTextureEx(frameCopy, 0, nullptr, nullptr);
        drawSquare(hud, interfaceProjection, 0);
        api->ReadPixels(0, 0, w, h, pixels.data(), IMAGE_FORMAT_RGBA8888);
        dev->Present();
        api->SetRenderTarget(frameCopy, SHADER_RENDERTARGET_DEPTHBUFFER);
        api->ReadPixels(0, 0, w, h, copied.data(), IMAGE_FORMAT_RGBA8888);
        api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
        const Stats after = ReadStats();
        const EdgeError e = Compare(pixels, cover, w, 0, int(sceneRight));
        const EdgeError mid = Compare(early, cover, w, 0, int(sceneRight)), copy = Compare(copied, cover, w, 0, int(sceneRight));
        const int soft = SoftPixels(pixels, w, h, int(sceneRight));
        snprintf(d, sizeof d, "%s: mean error %.3f (none %.3f), %d wrong inside, %d wrong outside, %d in-between; %llu resolves", name, e.mean, none.mean,
                 e.wrongInside, e.wrongOutside, e.inBetween, (unsigned long long)(after.resolves - before.resolves));
        Check(e.mean < none.mean * (m == Msaa2x ? 0.75 : 0.5) && e.wrongInside == 0 && e.wrongOutside == 0 && e.inBetween > none.edgePixels / (m == Msaa2x ? 4 : 2),
              "the scene's edges get the coverage of the samples; the rest is exact", d);
        snprintf(d, sizeof d, "%s: read within the scene %.3f, copy %.3f, %d soft interface pixels", name, mid.mean, copy.mean, soft);
        Check(fabs(mid.mean - e.mean) < 0.01 && fabs(copy.mean - e.mean) < 0.01, "ReadPixels and the frame copy within the scene see it resolved", d);
        Check(soft == 0, "the interface drawn after the scene keeps hard edges", d);
    }
    api->DeleteTexture(frameCopy);

    // the game's own setting (mat_antialias through the mode) chooses MSAA, and its return to 0 the chosen method
    {
        auto mode = [&](int samples)
        {
            ShaderDeviceInfo_t info;
            info.m_DisplayMode.m_nWidth = w; info.m_DisplayMode.m_nHeight = h; info.m_bWindowed = true; info.m_nBackBufferCount = 1; info.m_nAASamples = samples;
            api->ChangeVideoMode(info);
            dev->Present();
            return Sa12GetAaMethod();
        };
        Sa12SetAaMethod(Smaa); dev->Present();
        const int four = mode(4), zero = mode(0), again = mode(0);
        snprintf(d, sizeof d, "mat_antialias 4: %d, 0: %d, 0 again: %d", four, zero, again);
        Check(four == Msaa4x && zero == Smaa && again == Smaa, "the stock multisampling setting maps to MSAA and back to the method chosen", d);
        Sa12SetAaMethod(None); dev->Present();
    }

    // The temporal methods (TAA, and DLAA and FSR where their modules run): the frames converge to the coverage of the jittered pixel
    // centres, the interface is not jittered, a moved object leaves no ghost and a moving camera keeps the edges smooth.
    struct TemporalLimits
    {
        double stillError;      // the most a still scene may be off the coverage, as a share of the error without a method
        int stillTolerance;     // how far a pixel beside an edge may be from black or white once a still scene has converged
        int flatTolerance;      // how far one may be that has no edge pixel around it
        int ghostFrames;        // the frames after which the place an object left is black (its motion is not known)
    };
    auto temporalTests = [&](Method m, TemporalLimits limits)
    {
        const char* name = Sa12AaMethodName(m);
        const Stats chosen = ReadStats();
        // a module's own passes: until its instance is made its frames are TAA's
        switchTo(m, [m] { return m == Taa ? ReadStats().temporal : Sa12AaModulePasses(m); });
        const Stats before = ReadStats();
        // The error is the mean over a whole cycle of the jitter (32 frames hold one of either method): a single frame's
        // depends on the offset it was drawn with (TAA: 0.060 to 0.084).
        constexpr int Settle = 64, Cycle = 32, Frames = Settle + Cycle;
        for (int i = 0; i < Settle; i++) frame(scene, 0, nullptr);
        EdgeError e;
        double cycleSum = 0;
        for (int i = 0; i < Cycle; i++)
        {
            frame(scene, 0, &pixels);
            e = Compare(pixels, cover, w, 0, int(sceneRight), limits.stillTolerance);
            cycleSum += e.mean;
        }
        e.mean = cycleSum / Cycle;
        const int flat = WorstFlat(pixels, cover, w, h, int(sceneRight));
        const Stats after = ReadStats();
        const int soft = SoftPixels(pixels, w, h, int(sceneRight));
        snprintf(d, sizeof d, "%s: mean error %.3f (none %.3f), %d wrong inside, %d wrong outside, flat areas off by %d; %llu passes, %llu started over", name, e.mean, none.mean,
                 e.wrongInside, e.wrongOutside, flat, (unsigned long long)(after.temporal - before.temporal), (unsigned long long)(after.resets - chosen.resets));
        Check(after.temporal - before.temporal == Frames && after.resets - chosen.resets == 1, "the temporal method runs once a frame and starts over only at its first", d);
        Check(e.mean < none.mean * limits.stillError && e.wrongInside <= e.edgePixels / 50 && e.wrongOutside <= e.edgePixels / 50 && flat <= limits.flatTolerance, "a still scene converges to the coverage", d);
        snprintf(d, sizeof d, "%s: %d soft interface pixels", name, soft);
        Check(soft == 0, "the interface is neither jittered nor accumulated", d);

        // the square jumps 60 units: where it was turns black (TAA clips the history to the new neighbourhood at once; the
        // camera's motion alone tells DLAA nothing of the object's, and it takes a few frames to let go of it)
        TurnedSquare moved = scene; moved.cx += 60;
        for (int i = 0; i < limits.ghostFrames; i++) frame(moved, 0, i == limits.ghostFrames - 1 ? &pixels : nullptr);
        const std::vector<float> now = Coverage(moved, w, h, 0);
        int ghost = 0, checked = 0;
        for (int y = 1; y < h - 1; y++)
            for (int x = 1; x < w - 1; x++)
            {
                if (cover[size_t(y) * w + x] < 0.99f) continue;
                bool clear = true;
                for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) clear &= now[size_t(y + j) * w + x + i] <= 0.001f;
                if (!clear) continue;
                checked++;
                ghost = (std::max)(ghost, int(pixels[(size_t(y) * w + x) * 4]));
            }
        snprintf(d, sizeof d, "%s: brightest of %d uncovered pixels after %d frames: %d", name, checked, limits.ghostFrames, ghost);
        Check(checked > 1000 && ghost <= 2, "a moved object leaves no ghost", d);

        // the camera moves 2.5 units a frame: the history is reprojected and the edges stay smooth. Resampling the moving
        // history softens pixels next to an edge by a few levels, so only those off by more than an eighth count as wrong;
        // history that was not moved with the camera leaves whole pixels wrong along every edge (TAA measured: 0.39 mean
        // error, about 400 pixels off, against 0.11 and under 100 when it is reprojected).
        for (int i = 0; i < 24; i++) frame(scene, 2.5f * float(i), nullptr);
        const float cameraX = 2.5f * 24;
        frame(scene, cameraX, &pixels);
        const EdgeError panning = Compare(pixels, Coverage(scene, w, h, cameraX), w, 0, int(sceneRight), 32);
        snprintf(d, sizeof d, "%s: mean error %.3f while the camera moves (still %.3f, none %.3f), %d off inside, %d off outside", name, panning.mean, e.mean, none.mean,
                 panning.wrongInside, panning.wrongOutside);
        Check(panning.mean < none.mean * 0.75 && panning.wrongInside <= panning.edgePixels / 10 && panning.wrongOutside <= panning.edgePixels / 10,
              "with a moving camera the reprojected history keeps the edges smooth", d);
        Sa12SetAaMethod(None); dev->Present();
    };
    // edge smoothing: its passes too are made on a worker
    switchTo(Smaa, [] { uint64_t passes = 0; bool made = false; Sa12SmoothingStats(&passes, &made); return passes; });
    Sa12SetAaMethod(None); dev->Present();

    // The jitter's own points bound the error: the mean of TAA's 8 is 0.065 off the coverage (measured with TAA: 0.070), of
    // DLAA's 32 it is 0.026. DLAA settles at 0.052 (0.064 with 8 points): its network does not weigh a pixel as a box.
    // Another jitter sign, the HDR flag and presets L and M are worse; preset F gets 0.036 but doubles the error in motion.
    temporalTests(Taa, { 0.4, 0, 0, 1 });
    // DLAA (measured on an RTX card, its own frames only): pixels beside an edge are off by up to 25 levels, about 30 of
    // them by more than 16, all within 1.3 pixels of the edge line (its filter reaches a little past the pixel);
    // the square's old place fades over 23, 8, 4 and 2 or 3 levels in the four frames after it jumps, and 1 or 2 after six
    if (Sa12AaMethodAvailable(Dlaa)) temporalTests(Dlaa, { 0.27, 32, 4, 6 });
    else printf("    DLAA: not available here (no g64dlaa.dll beside the test, or a card NGX refuses)\n");
    if (Sa12AaMethodAvailable(Fsr)) temporalTests(Fsr, { 0.27, 32, 4, 6 });
    else printf("    FSR: not available here (no g64fsr.dll beside the test)\n");

    // sharpening: a soft ramp gets steeper, flat areas and hard edges stay
    {
        std::vector<uint8_t> image(size_t(w) * h * 4, 0);
        auto grey = [](int x) { return x < 100 ? 64 : x >= 104 ? 192 : 64 + (x - 99) * 128 / 5; };
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) { uint8_t* p = &image[(size_t(y) * w + x) * 4]; p[0] = p[1] = p[2] = uint8_t(x < 200 ? grey(x) : 0); p[3] = 255; }
        ShaderAPITextureHandle_t ramp = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, 0, "sharpening ramp", "test");
        api->ModifyTexture(ramp); api->TexImage2D(0, 0, IMAGE_FORMAT_BGRA8888, 0, w, h, IMAGE_FORMAT_BGRA8888, false, image.data());
        switchTo(Sharpen, [] { return ReadStats().sharpened; });
        const Stats before = ReadStats();
        beginScene();
        api->CopyTextureToRenderTargetEx(0, ramp, nullptr, nullptr);
        drawSquare(scene, sceneProjection, 0);
        drawSquare(hud, interfaceProjection, 0);
        api->ReadPixels(0, 0, w, h, pixels.data(), IMAGE_FORMAT_RGBA8888);
        dev->Present();
        const Stats after = ReadStats();
        const int row = 4;       // above the squares
        auto at = [&](int x) { return int(pixels[(size_t(row) * w + x) * 4]); };
        // the ramp runs from x 99 (64) to 104 (192): its foot gets darker and its top brighter; inside it the slope is even and stays
        snprintf(d, sizeof d, "flat %d %d, ramp foot %d (was %d), ramp top %d (was %d), black %d; %llu passes", at(20), at(150), at(99), grey(99), at(104), grey(104), at(300),
                 (unsigned long long)(after.sharpened - before.sharpened));
        Check(after.sharpened - before.sharpened == 1 && at(20) == 64 && at(150) == 192 && at(300) == 0, "flat areas are left as they are", d);
        Check(at(99) < grey(99) && at(104) > grey(104), "the soft ramp gets steeper", d);
        Sa12SetAaMethod(None); dev->Present();
        api->DeleteTexture(ramp);
    }

    // every available method in turn, a frame of each, twice: no frame waits long and nothing is left wrong
    {
        double worst = 0; int worstMethod = None;
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        for (int round = 0; round < 2; round++)
            for (int m = 0; m < Count; m++)
            {
                if (!Sa12AaMethodAvailable(m)) continue;
                Sa12SetAaMethod(m);
                LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
                frame(scene, 0, nullptr);
                QueryPerformanceCounter(&t1);
                const double ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart);
                if (round == 1 && ms > worst) { worst = ms; worstMethod = m; }
            }
        Sa12SetAaMethod(Dlaa);
        dev->Present();
        const int afterDlaa = Sa12GetAaMethod();
        Sa12SetAaMethod(None); dev->Present();
        snprintf(d, sizeof d, "slowest switch %.2f ms (to %s); asking for DLAA leaves method %d", worst, Sa12AaMethodName(worstMethod), afterDlaa);
        Check(worst < 100.0, "switching methods while frames are drawn takes no long wait once each has run", d);
        Check((afterDlaa == Dlaa) == Sa12AaMethodAvailable(Dlaa), "a method is taken only when it is available", d);
        int errs = Sa12DebugErrors(first, sizeof first);
        snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
        Check(errs == 0, "D3D12 validation layer: no errors with the anti-aliasing methods", d);
    }
}

// SA12_BENCH: what each method costs on this card at 1920 x 1080. A frame is a picture of slanted stripes copied
// onto the back buffer (about as many edges as a picture has), the scene square and the interface square; 240
// frames per method, wall time, the card being the limit.
template<class Draw>
static void AntiAliasingBench(IShaderAPI* api, IShaderDevice* dev, Draw draw)
{
    using namespace aatest;
    printf("anti-aliasing methods: cost on this card (SA12_BENCH)\n");
    int keepW = 0, keepH = 0; dev->GetBackBufferDimensions(keepW, keepH);
    ResizeBackBuffer(api, dev, 1920, 1080);
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    std::vector<uint8_t> image(size_t(w) * h * 4, 255);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) { uint8_t v = (int(x + 0.3f * y) / 24) & 1 ? 0 : 255; uint8_t* p = &image[(size_t(y) * w + x) * 4]; p[0] = p[1] = p[2] = v; }
    ShaderAPITextureHandle_t tex = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, 0, "anti-aliasing bench", "test");
    api->ModifyTexture(tex); api->TexImage2D(0, 0, IMAGE_FORMAT_BGRA8888, 0, w, h, IMAGE_FORMAT_BGRA8888, false, image.data());
    float sceneProjection[16], interfaceProjection[16];
    api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->Ortho(0, 0, w, h, -1, 1);
    api->GetMatrix(MATERIAL_PROJECTION, interfaceProjection);
    memcpy(sceneProjection, interfaceProjection, sizeof sceneProjection);
    sceneProjection[11] = 1e-7f;
    const TurnedSquare scene{ float(w) * 0.25f, float(h) * 0.5f, 30 }, hud{ float(w) * 0.72f, float(h) * 0.5f, 30 };
    auto drawSquare = [&](const TurnedSquare& q, const float* projection)
    {
        float model[16]; q.Matrix(model);
        api->MatrixMode(MATERIAL_PROJECTION); api->LoadMatrix(const_cast<float*>(projection));
        api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity();
        api->MatrixMode(MATERIAL_MODEL); api->LoadMatrix(model);
        draw();
    };
    auto run = [&](int method)
    {
        static uint8_t px[4];
        Sa12SetAaMethod(method);
        auto frame = [&]
        {
            api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
            api->ClearBuffers(true, true, true, w, h);
            api->CopyTextureToRenderTargetEx(0, tex, nullptr, nullptr);
            drawSquare(scene, sceneProjection);
            drawSquare(hud, interfaceProjection);
            dev->Present();
        };
        for (int i = 0; i < 30; i++) frame();
        api->ReadPixels(0, 0, 1, 1, px, IMAGE_FORMAT_RGBA8888);
        LARGE_INTEGER t0, t1, fq; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
        for (int i = 0; i < 240; i++) frame();
        api->ReadPixels(0, 0, 1, 1, px, IMAGE_FORMAT_RGBA8888);
        QueryPerformanceCounter(&t1);
        return double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart) / 240.0;
    };
    for (int pass = 0; pass < 2; pass++)
    {
        const double base = run(None);
        printf("    %d x %d: no method %.3f ms per frame\n", w, h, base);
        for (int m = 1; m < Count; m++)
        {
            if (!Sa12AaMethodAvailable(m)) { printf("      %-14s not available\n", Sa12AaMethodName(m)); continue; }
            const double t = run(m);
            printf("      %-14s %.3f ms: %+.3f ms\n", Sa12AaMethodName(m), t, t - base);
        }
    }
    Sa12SetAaMethod(None); dev->Present();
    api->DeleteTexture(tex);
    ResizeBackBuffer(api, dev, keepW, keepH);
}
