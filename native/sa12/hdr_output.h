// HDR output (gfx_hdr_output): the picture sent to an HDR monitor as HDR10 when Windows has HDR on for the monitor the
// game's window is on. Included by frame.h.
//
// The game keeps drawing into an 8-bit canvas in the back buffer's format, so every pipeline, copy and scene pass works
// as it does with SDR output; only the swap chain changes. It takes R10G10B10A2 buffers in the HDR10 colour space
// (ST 2084 / BT.2020), and at the end of each frame one full-screen pass turns the canvas into that signal:
//   - the scene: Source tone maps its HDR to 8 bits inside every shader (tonemap.h), so what it cut off cannot be
//     recovered; the pass expands the top of the SDR range instead. Up to Knee (linear light) the picture stays at the
//     paper-white scale; above it the brightest channel rises smoothly (the slope is continuous at the knee) until SDR
//     white reaches the display's peak. All three channels take the brightest one's gain, which keeps the hue and never
//     passes the peak;
//   - the interface: the canvas is copied when the scene is finished (the first interface draw, where the scene passes
//     run), so the pass knows which pixels the interface changed after that. Those are shown at paper white without
//     expansion. A pixel's share of interface grows with how far it moved from the scene, so antialiased edges and
//     translucent panels blend between the two without a seam;
//   - a frame without a scene (menus, loading screens) is all interface.
// Then the BT.709 primaries are converted to BT.2020 and encoded with the PQ curve of ST 2084.
//
// HDR10 rather than scRGB (FP16, linear): only this pass writes the swap chain, so the encoding costs the same either
// way, while 10 bits per channel take half the memory and scan-out bandwidth of FP16 and are the signal the display link
// carries, so the compositor can show the buffers without converting them.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include "fullscreen.h"
#include "hdr_signal.h"

namespace sa12
{
class HdrOutput
{
public:
    static constexpr DXGI_FORMAT SwapFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
    // Typeless, so that the draw path can view it as sRGB as it does the swap chain's buffers (BackBufferSrgbRtv).
    static constexpr DXGI_FORMAT CanvasFormat = DXGI_FORMAT_B8G8R8A8_TYPELESS, CanvasViewFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    // The canvas's state between frames, where the output pass leaves it.
    static constexpr D3D12_RESOURCE_STATES CanvasIdleState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    static constexpr DXGI_COLOR_SPACE_TYPE Hdr10 = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, Sdr = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

    // The switch and the interface brightness are set from any thread (the settings screen); `supported` and `active`
    // are read from any thread. Everything else is the render thread's.
    std::atomic<bool> wanted{ false }, supported{ false }, active{ false };
    std::atomic<float> paperWhite{ hdr::DefaultPaperWhite };
    std::atomic<bool> paperWhiteSet{ false };

    uint64_t scenesCaptured = 0;
    DXGI_COLOR_SPACE_TYPE colourSpace = Sdr;
    std::string report;                 // what changed since the shader API last logged it

    // An explicit interface brightness; until one is set the output follows Windows' SDR white level for the monitor, as
    // the desktop does, so the game's white is the desktop's white.
    void SetPaperWhite(float nits)
    {
        if (!std::isfinite(nits)) return;
        paperWhite.store(std::clamp(nits, hdr::MinPaperWhite, hdr::MaxPaperWhite));
        paperWhiteSet.store(true);
    }
    float PaperWhite() const
    {
        if (!paperWhiteSet.load(std::memory_order_relaxed) && display.sdrWhiteNits > 0.0f)
            return std::clamp(display.sdrWhiteNits, hdr::MinPaperWhite, hdr::MaxPaperWhite);
        return paperWhite.load(std::memory_order_relaxed);
    }

    bool Active() const { return on; }
    ID3D12Resource* Canvas() const { return canvas.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE CanvasRtv() const { return rtvHeap->GetCPUDescriptorHandleForHeapStart(); }

    // A new device: the display is read again at the next Update.
    void Attach(ID3D12Device* d, IDXGIFactory6* f, HWND w)
    {
        dev = d; factory = f; wnd = w;
        windowRect = {}; nextCheck = 0;
    }

    // Once a frame: the monitor is read again when the window moved or the displays changed (checked every
    // CheckInterval frames), and an HDR swap chain gets the new monitor's metadata. Returns whether the output should be
    // HDR now.
    bool Update(uint64_t frame, IDXGISwapChain3* swap)
    {
        if (frame >= nextCheck)
        {
            nextCheck = frame + CheckInterval;
            if (ReadDisplay() && on) SetMetadata(swap);
        }
        const bool want = wanted.load(std::memory_order_relaxed);
        if (want != lastWanted) { lastWanted = want; refused = false; }
        return want && display.hdr && !refused;
    }

    // Whether the output pass is made, which happens on a worker (PassMaker): the output stays SDR until it is, so the
    // switch holds no frame for it. False and refused when it cannot be made.
    bool PassReady()
    {
        if (maker.Ready(dev.Get(), fx, MakePass)) return true;
        if (!fx.error.empty()) Refuse(fx.error.c_str());
        return false;
    }
    // The pass now, waiting for the worker (a device made with HDR on, whose first frame is HDR).
    bool PassReadyNow()
    {
        if (maker.ReadyNow(dev.Get(), fx, MakePass)) return true;
        return Refuse(fx.error.c_str());
    }

    // Before the swap chain's buffers are made in SwapFormat, once PassReady: the heaps and a canvas of w x h. The GPU
    // must be idle (the old canvas is released at once).
    bool Prepare(UINT w, UINT h)
    {
        if (!fx.Made()) return Refuse("the output pass is not made");
        if (!srvHeap && !MakeHeaps()) return Refuse(fx.error.c_str());
        canvas.Reset(); scene.Reset();
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, CanvasFormat, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, CanvasIdleState, nullptr, IID_PPV_ARGS(&canvas))))
            return Refuse("canvas not made");
        rd.Format = CanvasViewFormat; rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&scene))))
            return Refuse("scene copy not made");
        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = CanvasViewFormat; rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev->CreateRenderTargetView(canvas.Get(), &rv, CanvasRtv());
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = CanvasViewFormat; sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sv.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(canvas.Get(), &sv, SrvCpu(CanvasView));
        dev->CreateShaderResourceView(scene.Get(), &sv, SrvCpu(SceneView));
        width = w; height = h;
        captured = false;
        return true;
    }

    // After the swap chain's buffers were made in SwapFormat: the HDR10 colour space and the display's metadata. False
    // (and HDR stays refused until the display or the switch changes) when the swap chain cannot present it.
    bool Enable(IDXGISwapChain3* swap)
    {
        UINT support = 0;
        if (FAILED(swap->CheckColorSpaceSupport(Hdr10, &support)) || !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
            return Refuse("the swap chain cannot present HDR10 on this display");
        if (FAILED(swap->SetColorSpace1(Hdr10))) return Refuse("the HDR10 colour space was not taken");
        colourSpace = Hdr10;
        SetMetadata(swap);
        on = true; active.store(true);
        char line[200];
        snprintf(line, sizeof line, "HDR output on: HDR10, peak %.0f nits, interface at %.0f nits", display.peakNits, PaperWhite());
        Note(line);
        return true;
    }

    // Back to SDR output, before or after the buffers are made again in the SDR format. The GPU must be idle.
    void Disable(IDXGISwapChain3* swap)
    {
        if (on)
        {
            if (SUCCEEDED(swap->SetColorSpace1(Sdr))) colourSpace = Sdr;
            Note("HDR output off");
        }
        on = false; active.store(false);
        canvas.Reset(); scene.Reset();
        width = height = 0;
    }

    // The canvas holds the finished scene (it is in the copy source state): copied for the output pass.
    void CaptureScene(ID3D12GraphicsCommandList* l)
    {
        Transition(l, { { scene.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST } });
        l->CopyResource(scene.Get(), canvas.Get());
        Transition(l, { { scene.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } });
        captured = true;
        scenesCaptured++;
    }

    // The output pass from the canvas (in CanvasIdleState) into `target`, a picture of SwapFormat in the state `idle`,
    // where it is left: a buffer of the swap chain, or the picture without the interface (Frame::TakeInterfaceFreePicture).
    // Binds its own heap, root signature and target.
    void Compose(ID3D12GraphicsCommandList* l, ID3D12Resource* target, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const hdr::ComposeConstants& c,
                 D3D12_RESOURCE_STATES idle = D3D12_RESOURCE_STATE_PRESENT)
    {
        Transition(l, { { target, idle, D3D12_RESOURCE_STATE_RENDER_TARGET } });
        fx.Begin(l, srvHeap.Get(), width, height);
        fx.Draw(l, 0, rtv, SrvGpu(CanvasView), SrvGpu(SceneView), &c);
        Transition(l, { { target, D3D12_RESOURCE_STATE_RENDER_TARGET, idle } });
    }
    // The next frame has no scene until one is captured.
    void NewFrame() { captured = false; }
    // What the pass takes now; the settings screen can move the paper white at any time.
    hdr::ComposeConstants Constants() const { return { PaperWhite(), display.peakNits, captured ? 1.0f : 0.0f }; }

    // HDR cannot be used: it stays off until the display or the switch changes.
    bool Refuse(const char* why)
    {
        refused = true;
        Note((std::string("HDR output stays off: ") + why).c_str());
        return false;
    }
    void Note(const char* line)
    {
        if (!report.empty()) report += "; ";
        report += line;
    }

    // Tests: a monitor to take in place of the one the window is on; null: the real one again.
    void SetTestDisplay(const hdr::Display* d)
    {
        testing = d != nullptr;
        if (d) testDisplay = *d;
        windowRect = {}; nextCheck = 0;
    }

    // Before the device's objects are released (its swap chain goes with them); the settings and the display stay.
    void Release()
    {
        maker.Release(); fx.Release();
        canvas.Reset(); scene.Reset(); srvHeap.Reset(); rtvHeap.Reset(); factory.Reset(); dev.Reset();
        on = false; active.store(false);
        colourSpace = Sdr;
        width = height = 0;
    }

private:
    static constexpr uint64_t CheckInterval = 30;
    enum View : UINT { CanvasView, SceneView, Views };

    ComPtr<ID3D12Device> dev;
    ComPtr<IDXGIFactory6> factory;
    HWND wnd = nullptr;
    RECT windowRect{};
    uint64_t nextCheck = 0;
    wchar_t deviceName[32] = {};        // the GDI name of the monitor that shows the window
    uint32_t whiteChecks = 0;
    static constexpr uint32_t WhiteCheckEvery = 4;   // display checks between reads of the SDR white level (about 2 s)
    hdr::Display display, testDisplay;
    bool testing = false, on = false, refused = false, lastWanted = false, captured = false;

    FullscreenPasses fx;
    PassMaker maker;
    ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap;
    ComPtr<ID3D12Resource> canvas, scene;
    UINT width = 0, height = 0, srvSize = 0;

    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(View v) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(v) * srvSize;
        return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(View v) const
    {
        D3D12_GPU_DESCRIPTOR_HANDLE h = srvHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += UINT64(v) * srvSize;
        return h;
    }

    // True when the display changed.
    bool ReadDisplay()
    {
        hdr::Display now = display;
        if (testing) now = testDisplay;
        else if (FindDisplay(now)) now.sdrWhiteNits = SdrWhiteNits(deviceName);
        else if (deviceName[0] && ++whiteChecks % WhiteCheckEvery == 0) now.sdrWhiteNits = SdrWhiteNits(deviceName);   // the slider moves no window
        else return false;
        if (now == display) return false;
        const bool onlyWhite = now.hdr == display.hdr && now.peakNits == display.peakNits && now.minNits == display.minNits;
        display = now;
        supported.store(display.hdr);
        if (!onlyWhite) refused = false;
        char line[240];
        snprintf(line, sizeof line, "display: Windows HDR %s, %.0f to %.0f nits (%.0f full frame), SDR white %.0f nits", display.hdr ? "on" : "off",
                 display.minNits, display.peakNits, display.fullFrameNits, display.sdrWhiteNits);
        Note(line);
        return true;
    }

    // The monitor that shows most of the window. Read only when the window moved or the factory is out of date (the
    // displays or their HDR mode changed); false when nothing needed reading or no monitor shows the window.
    bool FindDisplay(hdr::Display& out)
    {
        RECT r{};
        if (!wnd || IsIconic(wnd) || !GetWindowRect(wnd, &r)) return false;
        const bool current = factory && factory->IsCurrent();
        if (current && EqualRect(&r, &windowRect)) return false;
        windowRect = r;
        if (!current && !MakeFactory()) return false;
        long best = 0;
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; a++)
        {
            ComPtr<IDXGIOutput> output;
            for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; o++)
            {
                ComPtr<IDXGIOutput6> output6;
                DXGI_OUTPUT_DESC1 desc{};
                if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&desc))) continue;
                RECT overlap{};
                if (!IntersectRect(&overlap, &r, &desc.DesktopCoordinates)) continue;
                const long area = (overlap.right - overlap.left) * (overlap.bottom - overlap.top);
                if (area > best)
                {
                    best = area;
                    out = hdr::DescribeDisplay(desc);
                    wcsncpy_s(deviceName, desc.DeviceName, _TRUNCATE);
                }
            }
        }
        return best > 0;
    }

    // Windows' SDR white level of the monitor with this GDI name (\\.\DISPLAYn), in nits: the level is in thousandths of
    // 80 nits (DISPLAYCONFIG_SDR_WHITE_LEVEL). 0 when the monitor is not found or Windows does not say.
    static float SdrWhiteNits(const wchar_t* gdiName)
    {
        UINT32 pathCount = 0, modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS || !pathCount) return 0.0f;
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS) return 0.0f;
        for (UINT32 i = 0; i < pathCount; i++)
        {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
            source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            source.header.size = sizeof source;
            source.header.adapterId = paths[i].sourceInfo.adapterId;
            source.header.id = paths[i].sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || wcscmp(source.viewGdiDeviceName, gdiName) != 0) continue;
            DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
            white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            white.header.size = sizeof white;
            white.header.adapterId = paths[i].targetInfo.adapterId;
            white.header.id = paths[i].targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS || white.SDRWhiteLevel == 0) return 0.0f;
            return float(white.SDRWhiteLevel) * 80.0f / 1000.0f;
        }
        return 0.0f;
    }

    bool MakeFactory()
    {
        using CreateFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);
        HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
        auto create = dxgi ? reinterpret_cast<CreateFactory2>(GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr;
        factory.Reset();
        return create && SUCCEEDED(create(0, IID_PPV_ARGS(&factory)));
    }

    // HDR10 static metadata: the display's own volume, which the output never leaves, so the display has no reason to
    // tone map it again. Chromaticities in units of 0.00002, the minimum luminance in units of 0.0001 nits.
    void SetMetadata(IDXGISwapChain3* swap)
    {
        ComPtr<IDXGISwapChain4> swap4;
        if (FAILED(swap->QueryInterface(IID_PPV_ARGS(&swap4)))) return;
        // a display that reports no primaries: BT.709's and D65
        static constexpr float Bt709[4][2] = { { 0.640f, 0.330f }, { 0.300f, 0.600f }, { 0.150f, 0.060f }, { 0.3127f, 0.3290f } };
        const bool reported = display.primaries[0][0] > 0.0f && display.primaries[3][0] > 0.0f;
        auto chromaticity = [&](int i, int axis) { return UINT16(std::lround((reported ? display.primaries[i][axis] : Bt709[i][axis]) * 50000.0f)); };
        DXGI_HDR_METADATA_HDR10 m{};
        m.RedPrimary[0] = chromaticity(0, 0); m.RedPrimary[1] = chromaticity(0, 1);
        m.GreenPrimary[0] = chromaticity(1, 0); m.GreenPrimary[1] = chromaticity(1, 1);
        m.BluePrimary[0] = chromaticity(2, 0); m.BluePrimary[1] = chromaticity(2, 1);
        m.WhitePoint[0] = chromaticity(3, 0); m.WhitePoint[1] = chromaticity(3, 1);
        m.MaxMasteringLuminance = UINT(std::lround(display.peakNits));
        m.MinMasteringLuminance = UINT(std::lround(display.minNits * 10000.0f));
        m.MaxContentLightLevel = UINT16(std::lround(display.peakNits));
        m.MaxFrameAverageLightLevel = UINT16(std::lround(display.fullFrameNits));
        swap4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof m, &m);
    }

    static bool MakePass(ID3D12Device* device, FullscreenPasses& fx)
    {
        std::string source = FullscreenVertexShader();
        source += ShaderSource();
        return fx.Init(device, source.c_str(), sizeof(hdr::ComposeConstants) / 4, "HDR output") && fx.AddPass(device, 0, "psCompose", SwapFormat, PassBlend::Replace);
    }
    bool MakeHeaps()
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, Views, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)))) return fx.Fail("descriptor heap not made");
        hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) return fx.Fail("descriptor heap not made");
        srvSize = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        return true;
    }

    // The pass in HLSL, with the constants of hdr:: written in so that the shader and ComposePixel cannot drift apart.
    static std::string ShaderSource()
    {
        const auto& m = hdr::Bt709ToBt2020;
        char constants[800];
        snprintf(constants, sizeof constants,
                 "static const float Gamma = %.9g;\nstatic const float Knee = %.9g;\nstatic const float InterfaceGain = %.9g;\n"
                 "static const float PqMaxNits = %.9g;\nstatic const float PqM1 = %.17g, PqM2 = %.17g, PqC1 = %.17g, PqC2 = %.17g, PqC3 = %.17g;\n"
                 "static const float3x3 ToBt2020 = { %.9g, %.9g, %.9g, %.9g, %.9g, %.9g, %.9g, %.9g, %.9g };\n",
                 hdr::SdrGamma, hdr::Knee, hdr::InterfaceGain, hdr::PqMaxNits, hdr::PqM1, hdr::PqM2, hdr::PqC1, hdr::PqC2, hdr::PqC3,
                 m[0][0], m[0][1], m[0][2], m[1][0], m[1][1], m[1][2], m[2][0], m[2][1], m[2][2]);
        return std::string(constants) + R"hlsl(
Texture2D<float4> canvas : register(t0);
Texture2D<float4> scene : register(t1);
cbuffer Output : register(b0) { float paperWhite; float peak; float sceneCaptured; };

float3 Pq(float3 nits)
{
    float3 y = pow(nits / PqMaxNits, PqM1);
    return pow((PqC1 + PqC2 * y) / (1 + PqC3 * y), PqM2);
}

float4 psCompose(float4 pos : SV_Position) : SV_Target
{
    int3 at = int3(pos.xy, 0);
    float3 shown = canvas.Load(at).rgb;
    float3 nits = pow(shown, Gamma) * paperWhite;
    if (sceneCaptured != 0)
    {
        float3 drawn = scene.Load(at).rgb;
        float3 d = abs(shown - drawn);
        float share = saturate(max(d.r, max(d.g, d.b)) * InterfaceGain);
        float3 linearScene = pow(drawn, Gamma);
        float level = max(linearScene.r, max(linearScene.g, linearScene.b));
        float t = saturate((level - Knee) / (1 - Knee));
        float expanded = level + (max(peak / paperWhite, 1) - 1) * t * t;
        float3 sceneNits = linearScene * (level > 0 ? expanded / level : 1) * paperWhite;
        nits = lerp(sceneNits, nits, share);
    }
    return float4(Pq(min(mul(ToBt2020, nits), peak)), 1);
}
)hlsl";
    }
};
}  // namespace sa12
