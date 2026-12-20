// Tests of the HDR output (hdr_output.h, gfx_hdr_output): the PQ curve and the BT.709 to BT.2020 matrix against their
// standards, the expansion of the scene, SDR output wherever the monitor has no HDR, the swap chain switched and resized
// at run time, and the output pass on the card against the formula. The monitor is a test one (Sa12HdrTestDisplay), so
// the tests run the same on any screen. Included by sa12test.cpp after scenefxtest.inc.

#include <dxgi1_6.h>
#include "hdr_signal.h"

extern "C" bool Sa12HdrSupported();
extern "C" bool Sa12HdrEnabled();
extern "C" void Sa12SetHdr(bool on);
extern "C" void Sa12SetHdrPaperWhite(float nits);
extern "C" void Sa12HdrTestDisplay(int kind, float peakNits);
extern "C" void Sa12HdrState(DXGI_FORMAT* swapFormat, DXGI_COLOR_SPACE_TYPE* colourSpace, uint64_t* scenesCaptured);
extern "C" bool Sa12HdrCaptureScene();
extern "C" bool Sa12HdrCompose(uint32_t* pixels);

namespace hdrtest
{
// Frames until HDR output is on or off as asked: the output pass is made on a worker before the switch, and the frames
// meanwhile stay SDR (the Sleep between them lets the worker get on). The longest frame in ms, or -1 when it never
// switched.
static double PresentUntilHdr(IShaderDevice* dev, bool on)
{
    LARGE_INTEGER fq, t0, t1; QueryPerformanceFrequency(&fq);
    double longest = 0;
    for (int frames = 0; frames < 2000; frames++)
    {
        QueryPerformanceCounter(&t0); dev->Present(); QueryPerformanceCounter(&t1);
        longest = (std::max)(longest, double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart));
        if (Sa12HdrEnabled() == on) return longest;
        Sleep(1);
    }
    return -1.0;
}

// SMPTE ST 2084, the inverse EOTF, from the constants as the standard gives them.
static double St2084(double nits)
{
    const double m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const double y = pow(nits / 10000.0, m1);
    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}

// The inverse of a 3 x 3 matrix by its cofactors.
static void Invert3(const double a[3][3], double out[3][3])
{
    const double det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) + a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
        {
            const int r1 = (c + 1) % 3, r2 = (c + 2) % 3, c1 = (r + 1) % 3, c2 = (r + 2) % 3;
            out[r][c] = (a[r1][c1] * a[r2][c2] - a[r1][c2] * a[r2][c1]) / det;
        }
}

// RGB to XYZ of a colour space from the xy of its primaries and white point (SMPTE RP 177).
static void RgbToXyz(const double xy[4][2], double m[3][3])
{
    double p[3][3], inverse[3][3];
    for (int c = 0; c < 3; c++)
    {
        p[0][c] = xy[c][0] / xy[c][1]; p[1][c] = 1.0; p[2][c] = (1.0 - xy[c][0] - xy[c][1]) / xy[c][1];
    }
    const double white[3] = { xy[3][0] / xy[3][1], 1.0, (1.0 - xy[3][0] - xy[3][1]) / xy[3][1] };
    Invert3(p, inverse);
    for (int c = 0; c < 3; c++)
    {
        const double s = inverse[c][0] * white[0] + inverse[c][1] * white[1] + inverse[c][2] * white[2];
        for (int r = 0; r < 3; r++) m[r][c] = p[r][c] * s;
    }
}

static void FormulaTests()
{
    printf("HDR output: formulas\n");
    char d[300];

    // the PQ curve against ST 2084, and the code values every HDR10 tool shows for 100, 1000 and 10000 nits
    double worst = 0.0;
    for (double nits : { 0.0, 0.005, 0.1, 1.0, 10.0, 80.0, 100.0, 200.0, 203.0, 400.0, 600.0, 1000.0, 1500.0, 4000.0, 10000.0 })
        worst = (std::max)(worst, fabs(double(sa12::hdr::PqEncode(float(nits))) - St2084(nits)));
    snprintf(d, sizeof d, "largest difference %.2e; 100 nits %.4f, 1000 nits %.4f, 10000 nits %.4f", worst,
             sa12::hdr::PqEncode(100.0f), sa12::hdr::PqEncode(1000.0f), sa12::hdr::PqEncode(10000.0f));
    Check(worst < 1e-6, "PQ encoding follows ST 2084", d);
    Check(fabs(sa12::hdr::PqEncode(100.0f) - 0.5081) < 5e-4 && fabs(sa12::hdr::PqEncode(1000.0f) - 0.7518) < 5e-4 &&
          fabs(sa12::hdr::PqEncode(10000.0f) - 1.0) < 1e-6, "PQ gives 0.508 at 100 nits, 0.752 at 1000 and 1 at 10000", d);

    // the matrix against the one derived from the primaries of BT.709 and BT.2020 (both D65)
    const double bt709[4][2] = { { 0.64, 0.33 }, { 0.30, 0.60 }, { 0.15, 0.06 }, { 0.3127, 0.3290 } };
    const double bt2020[4][2] = { { 0.708, 0.292 }, { 0.170, 0.797 }, { 0.131, 0.046 }, { 0.3127, 0.3290 } };
    double from709[3][3], from2020[3][3], to2020[3][3];
    RgbToXyz(bt709, from709); RgbToXyz(bt2020, from2020); Invert3(from2020, to2020);
    double matrixWorst = 0.0, rowWorst = 0.0;
    for (int r = 0; r < 3; r++)
    {
        double rowSum = 0.0;
        for (int c = 0; c < 3; c++)
        {
            const double derived = to2020[r][0] * from709[0][c] + to2020[r][1] * from709[1][c] + to2020[r][2] * from709[2][c];
            matrixWorst = (std::max)(matrixWorst, fabs(derived - sa12::hdr::Bt709ToBt2020[r][c]));
            rowSum += sa12::hdr::Bt709ToBt2020[r][c];
        }
        rowWorst = (std::max)(rowWorst, fabs(rowSum - 1.0));
    }
    snprintf(d, sizeof d, "largest difference from the derived matrix %.2e, rows sum to 1 within %.2e", matrixWorst, rowWorst);
    Check(matrixWorst < 2e-5, "BT.709 to BT.2020 matches the matrix derived from both sets of primaries", d);
    Check(rowWorst < 1e-5, "white stays white in BT.2020 (to the precision of the published coefficients)", d);

    // the expansion: unchanged up to the knee, rising with a continuous slope, SDR white at the display's peak
    const float ratio = 5.0f, step = 1.0f / 1024.0f;
    bool rising = true, belowKnee = true;
    float previous = -1.0f, slopeJump = 0.0f;
    for (float level = 0.0f; level <= 1.0f; level += step)
    {
        const float e = sa12::hdr::ExpandLevel(level, ratio);
        rising &= e > previous;
        if (level <= sa12::hdr::Knee) belowKnee &= e == level;
        previous = e;
    }
    const float k = sa12::hdr::Knee;
    slopeJump = fabsf((sa12::hdr::ExpandLevel(k + step, ratio) - sa12::hdr::ExpandLevel(k, ratio)) / step - 1.0f);
    snprintf(d, sizeof d, "white -> %.3f of paper white with a peak ratio of %.1f, slope just past the knee off by %.4f", sa12::hdr::ExpandLevel(1.0f, ratio), ratio, slopeJump);
    Check(rising && belowKnee && fabsf(sa12::hdr::ExpandLevel(1.0f, ratio) - ratio) < 1e-5f && slopeJump < 0.02f,
          "the scene expansion keeps the picture below the knee, rises smoothly and puts SDR white at the peak", d);
    Check(sa12::hdr::ExpandLevel(1.0f, 1.0f) == 1.0f, "a peak at paper white expands nothing");

    // the monitor as DXGI describes it
    DXGI_OUTPUT_DESC1 desc{};
    desc.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709; desc.MaxLuminance = 270.0f; desc.MaxFullFrameLuminance = 270.0f;
    const sa12::hdr::Display sdr = sa12::hdr::DescribeDisplay(desc);
    desc.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020; desc.MaxLuminance = 1015.0f; desc.MaxFullFrameLuminance = 640.0f; desc.MinLuminance = 0.01f;
    const sa12::hdr::Display hdr = sa12::hdr::DescribeDisplay(desc);
    desc.MaxLuminance = 0.0f; desc.MaxFullFrameLuminance = 2000.0f;
    const sa12::hdr::Display unreported = sa12::hdr::DescribeDisplay(desc);
    snprintf(d, sizeof d, "SDR: hdr %d; HDR: hdr %d, %.2f to %.0f nits (%.0f full frame); no peak reported: %.0f nits (%.0f full frame)",
             sdr.hdr, hdr.hdr, hdr.minNits, hdr.peakNits, hdr.fullFrameNits, unreported.peakNits, unreported.fullFrameNits);
    Check(!sdr.hdr && hdr.hdr && hdr.peakNits == 1015.0f && hdr.fullFrameNits == 640.0f && hdr.minNits == 0.01f,
          "a monitor is HDR when Windows gives it the HDR10 colour space, with its luminance", d);
    Check(unreported.peakNits == sa12::hdr::FallbackPeak && unreported.fullFrameNits == sa12::hdr::FallbackPeak,
          "a monitor that reports no peak is taken as DisplayHDR 400", d);
}

// A picture on the back buffer (BGRA, back buffer sized).
static void Show(IShaderAPI* api, int w, int h, const std::vector<uint8_t>& image)
{
    ShaderAPITextureHandle_t tex = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, 0, "hdr output image", "test");
    api->ModifyTexture(tex); api->TexImage2D(0, 0, IMAGE_FORMAT_BGRA8888, 0, w, h, IMAGE_FORMAT_BGRA8888, false, const_cast<uint8_t*>(image.data()));
    api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
    api->CopyTextureToRenderTargetEx(0, tex, nullptr, nullptr);
    api->DeleteTexture(tex);
}

// The 10-bit code of channel c (0 red, 1 green, 2 blue) of an R10G10B10A2 pixel.
static int Code(uint32_t pixel, int c) { return int((pixel >> (10 * c)) & 1023u); }
static int PqCode(double nits) { return int(lround(St2084(nits) * 1023.0)); }

struct SwapState { DXGI_FORMAT format; DXGI_COLOR_SPACE_TYPE space; uint64_t captured; };
static SwapState State() { SwapState s{}; Sa12HdrState(&s.format, &s.space, &s.captured); return s; }
static bool IsHdr10(const SwapState& s) { return s.format == DXGI_FORMAT_R10G10B10A2_UNORM && s.space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020; }
static bool IsSdr(const SwapState& s) { return s.format == DXGI_FORMAT_B8G8R8A8_UNORM && s.space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709; }

// The output pass on the card: a scene of greys and colours, its lower half then covered by "interface" pixels.
static void ComposeTests(IShaderAPI* api, IShaderDevice* dev, float peak)
{
    char d[300];
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    auto grey = [&](int x) { return uint8_t(lround(255.0 * x / (w - 1))); };
    std::vector<uint8_t> scene(size_t(w) * h * 4), shown(scene.size()), read(scene.size());
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            uint8_t* p = &scene[(size_t(y) * w + x) * 4];
            const uint8_t v = grey(x);
            if (y % 2 == 0) { p[0] = p[1] = p[2] = v; }                       // greys
            else { p[2] = v; p[1] = uint8_t(v / 2); p[0] = uint8_t(v / 4); }  // a warm colour (BGRA)
            p[3] = 255;
            uint8_t* q = &shown[(size_t(y) * w + x) * 4];
            memcpy(q, p, 4);
            if (y >= h / 2) q[0] = q[1] = q[2] = uint8_t(255 - v);            // the interface over the lower half
        }

    Show(api, w, h, scene);
    api->ReadPixels(0, 0, w, h, read.data(), IMAGE_FORMAT_BGRA8888);
    Check(read == scene, "the game's back buffer reads back unchanged while the output is HDR");
    Check(Sa12HdrCaptureScene(), "the finished scene is copied");
    Show(api, w, h, shown);
    std::vector<uint32_t> out(size_t(w) * h);
    if (!Sa12HdrCompose(out.data())) { Check(false, "the output pass runs"); return; }

    const sa12::hdr::ComposeConstants c{ sa12::hdr::DefaultPaperWhite, peak, 1.0f };
    int worst = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            const uint8_t* s = &scene[(size_t(y) * w + x) * 4];
            const uint8_t* q = &shown[(size_t(y) * w + x) * 4];
            const float drawn[3] = { s[2] / 255.0f, s[1] / 255.0f, s[0] / 255.0f }, now[3] = { q[2] / 255.0f, q[1] / 255.0f, q[0] / 255.0f };
            float expected[3];
            sa12::hdr::ComposePixel(now, drawn, c, expected);
            for (int k = 0; k < 3; k++) worst = (std::max)(worst, abs(Code(out[size_t(y) * w + x], k) - int(lround(expected[k] * 1023.0f))));
        }
    snprintf(d, sizeof d, "largest difference %d of 1023", worst);
    Check(worst <= 2, "every pixel of the pass follows the formula (within two 10-bit codes)", d);

    const int interfaceRow = h / 2 + (h / 2) % 2;      // a grey row of the lower half; its left end is interface white
    const uint32_t sceneWhite = out[size_t(0) * w + (w - 1)], interfaceWhite = out[size_t(interfaceRow) * w + 0];
    const int darkX = int(lround(0.5 * (w - 1)));       // grey 128: about 0.22 in linear light, below the knee
    const uint32_t sceneDark = out[size_t(0) * w + darkX];
    const double darkNits = pow(grey(darkX) / 255.0, 2.2) * sa12::hdr::DefaultPaperWhite;
    snprintf(d, sizeof d, "scene white %d (PQ of %.0f nits: %d), interface white %d (PQ of 200 nits: %d), scene grey %d (PQ of %.1f nits: %d)",
             Code(sceneWhite, 1), peak, PqCode(peak), Code(interfaceWhite, 1), PqCode(200.0), Code(sceneDark, 1), darkNits, PqCode(darkNits));
    Check(abs(Code(sceneWhite, 1) - PqCode(peak)) <= 2, "SDR white of the scene reaches the display's peak", d);
    Check(abs(Code(interfaceWhite, 1) - PqCode(200.0)) <= 2, "white of the interface is at paper white (200 nits)", d);
    Check(abs(Code(sceneDark, 1) - PqCode(darkNits)) <= 2, "the scene below the knee is at the paper-white scale", d);

    Sa12SetHdrPaperWhite(300.0f);
    Sa12HdrCompose(out.data());
    snprintf(d, sizeof d, "interface white %d (PQ of 300 nits: %d)", Code(out[size_t(interfaceRow) * w + 0], 1), PqCode(300.0));
    Check(abs(Code(out[size_t(interfaceRow) * w + 0], 1) - PqCode(300.0)) <= 2, "the interface follows a new paper white", d);
    Sa12SetHdrPaperWhite(sa12::hdr::DefaultPaperWhite);

    // the next frame has no scene until one is finished: all of it is interface
    dev->Present();
    Show(api, w, h, scene);
    Sa12HdrCompose(out.data());
    snprintf(d, sizeof d, "white %d (PQ of 200 nits: %d)", Code(out[size_t(0) * w + (w - 1)], 1), PqCode(200.0));
    Check(abs(Code(out[size_t(0) * w + (w - 1)], 1) - PqCode(200.0)) <= 2, "a frame without a scene is shown at paper white", d);
    dev->Present();
}

static void HdrOutputTests(IShaderAPI* api, IShaderDevice* dev)
{
    FormulaTests();
    printf("HDR output: swap chain\n");
    char d[300], first[300];
    SwapState s = State();
    Check(!Sa12HdrEnabled() && IsSdr(s), "switch off: the swap chain is the SDR one it always was");

    // a monitor without Windows HDR: the switch on changes nothing
    Sa12HdrTestDisplay(0, 0.0f);
    Sa12SetHdr(true);
    dev->Present(); dev->Present();
    s = State();
    Check(!Sa12HdrSupported() && !Sa12HdrEnabled() && IsSdr(s), "a monitor without Windows HDR keeps SDR output with the switch on");

    // a monitor with Windows HDR, 1000 nits
    const float peak = 1000.0f;
    Sa12HdrTestDisplay(1, peak);
    const double firstSwitch = PresentUntilHdr(dev, true);
    s = State();
    snprintf(d, sizeof d, "swap chain format %d, colour space %d; the longest frame of the switch %.1f ms (the pass made on a worker)", int(s.format), int(s.space), firstSwitch);
    Check(Sa12HdrSupported() && Sa12HdrEnabled() && IsHdr10(s), "a monitor with Windows HDR: the swap chain is R10G10B10A2 in HDR10", d);
    if (!Sa12HdrEnabled()) { Sa12SetHdr(false); Sa12HdrTestDisplay(-1, 0.0f); dev->Present(); return; }
    Check(firstSwitch < 20.0, "the first switch to HDR holds no frame for the output pass", d);
    LARGE_INTEGER t0, t1, fq; QueryPerformanceFrequency(&fq);

    ComposeTests(api, dev, peak);

    // a mode change keeps the HDR output
    int keepW = 0, keepH = 0; dev->GetBackBufferDimensions(keepW, keepH);
    ResizeBackBuffer(api, dev, 1024, 768);
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    s = State();
    snprintf(d, sizeof d, "%d x %d, format %d", w, h, int(s.format));
    Check(w == 1024 && h == 768 && Sa12HdrEnabled() && IsHdr10(s), "a mode change keeps the HDR10 swap chain", d);
    ResizeBackBuffer(api, dev, keepW, keepH);

    // off and on again at run time: one frame each, without losing the device
    Sa12SetHdr(false);
    QueryPerformanceCounter(&t0); dev->Present(); QueryPerformanceCounter(&t1);
    const double offMs = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart);
    s = State();
    Check(!Sa12HdrEnabled() && IsSdr(s), "the switch off at run time: back to the SDR swap chain");
    Sa12SetHdr(true);
    QueryPerformanceCounter(&t0); dev->Present(); QueryPerformanceCounter(&t1);
    const double onMs = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart);
    s = State();
    snprintf(d, sizeof d, "off in %.1f ms, on in %.1f ms", offMs, onMs);
    Check(Sa12HdrEnabled() && IsHdr10(s), "and on again", d);
    Check(offMs < 100.0 && onMs < 100.0, "a switch at run time takes one short frame", d);

    // Windows HDR turned off for the monitor (or the window moved to an SDR one): SDR at the next check
    Sa12HdrTestDisplay(0, 0.0f);
    dev->Present();
    s = State();
    Check(!Sa12HdrSupported() && !Sa12HdrEnabled() && IsSdr(s), "the monitor losing HDR falls back to SDR output");

    Sa12SetHdr(false);
    Sa12HdrTestDisplay(-1, 0.0f);
    dev->Present();
    int errs = Sa12DebugErrors(first, sizeof first);
    snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
    Check(errs == 0, "D3D12 validation layer: no errors with HDR output", d);
}

// In the draw path: the scene is copied at the first interface draw after it, or at the present of a frame without one.
template<class Setup, class Draw>
static void HdrSceneTriggerTests(IShaderAPI* api, IShaderDevice* dev, Setup setup, Draw draw)
{
    printf("HDR output: when the scene is copied\n");
    char first[300], d[300];
    auto sceneView = [&] { api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->PerspectiveX(75, 800.0 / 600, 7, 28378); api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity(); };
    Sa12HdrTestDisplay(1, 1000.0f);
    Sa12SetHdr(true);
    PresentUntilHdr(dev, true);
    if (!Sa12HdrEnabled()) { Check(false, "HDR output on for the draw path"); Sa12SetHdr(false); Sa12HdrTestDisplay(-1, 0.0f); dev->Present(); return; }
    const uint64_t start = State().captured;
    setup(); draw(); draw(); dev->Present();
    Check(State().captured == start, "a frame of interface draws only copies no scene");
    setup(); sceneView(); draw(); setup(); draw(); draw();
    Check(State().captured == start + 1, "the first interface draw after the scene copies it, once");
    dev->Present();
    setup(); sceneView(); draw(); dev->Present();
    Check(State().captured == start + 2, "a frame with a scene and no interface copies it when presented");
    Sa12SetHdr(false);
    Sa12HdrTestDisplay(-1, 0.0f);
    dev->Present();
    int errs = Sa12DebugErrors(first, sizeof first);
    snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
    Check(errs == 0, "D3D12 validation layer: no errors with HDR output in the draw path", d);
}
}  // namespace hdrtest
