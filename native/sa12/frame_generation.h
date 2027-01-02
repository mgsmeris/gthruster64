// Generated frames (gfx_frame_generation): the renderer's side of AMD's FSR frame generation (frame_generation_api.h). Included by
// frame.h.
//
// When the device is made with the option on, the module is loaded and the window gets AMD's swap chain in place of the system's. The
// chain stays for the life of the device; generation is switched on and off on it. With the option off nothing here runs: no module is
// loaded, and the window has the system's chain. Should the module or its chain refuse, the game has the system's chain and plays on.
//
// A frame, on the thread that presents:
//   1. the scene is complete: Decide asks the policy (render/frame_generation_policy.h);
//   2. to generate: the scene's motion is made (scene_motion.h), then Generate configures the frame and hands depth and motion over;
//   3. the picture without the interface is taken (Frame::CaptureScene);
//   4. Present: AMD's runtime makes the generated picture on the game's queue and shows both pictures from a thread of its own.
// A frame that misses any of it is configured as Hold and shown alone. A frame without a scene is decided right before Present. So
// there is one configure for each frame presented while generation is not Off, and one Off where it ends.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include "frame_generation_api.h"
// plain C++ for the tests of the policy alone; windows.h defines both names in this program
#pragma push_macro("min")
#pragma push_macro("max")
#undef min
#undef max
#include "../render/frame_generation_policy.h"
#pragma pop_macro("max")
#pragma pop_macro("min")

namespace sa12
{
using Microsoft::WRL::ComPtr;

// AMD's loader is the same for this module and g64fsr.dll (aa_module.h), and nothing says that it may make or release two objects at
// once: whoever does holds this. Threads that draw frames only ever wait for it while a video mode is set or a device goes.
inline std::mutex& AmdObjects() { static std::mutex m; return m; }

class FrameGeneration
{
public:
    static constexpr UINT ChainBuffers = 2;

    // Read by any thread.
    std::atomic<bool> available{ true }, chained{ false }, running{ false };
    std::atomic<uint32_t> refreshHz{ 0 };
    std::atomic<uint64_t> capNanoseconds{ 0 }, generated{ 0 }, generationTicks{ 0 };
    std::atomic<const char*> reason{ "" };

    // Offline tests: the module file, and what the policy is told in place of the real display and clock (refreshHz 0: the real ones).
    struct TestDisplay { uint32_t refreshHz = 0; bool inFront = true; uint64_t frameNs = 0; };
    void UseFile(const wchar_t* path) { testFile = path; }
    void SetTestDisplay(const TestDisplay& d) { test = d; nextDisplayCheck = 0; }

    // The refresh rate of a monitor; 0: unknown.
    static uint32_t RefreshHzOf(HMONITOR m)
    {
        MONITORINFOEXW info{};
        info.cbSize = sizeof info;
        DEVMODEW mode{};
        mode.dmSize = sizeof mode;
        if (!m || !GetMonitorInfoW(m, &info) || !EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)) return 0;
        return mode.dmDisplayFrequency > 1 ? mode.dmDisplayFrequency : 0;      // 0 and 1 stand for the hardware's default
    }

    // ---- with the device

    // The module from `folder`, started on the device the window's chain is made for next. False (logged): not available.
    bool Start(const std::wstring& folder, ID3D12Device* d, void (*logLine)(const char*))
    {
        log = logLine; device = d;
        if (const std::wstring path = testFile ? std::wstring(testFile) : folder + L"\\g64framegen.dll"; path != loadedFrom) Load(path);
        const G64FgHost host{ this, &Generating, log };
        started = module && module->start(device.Get(), &host);
        if (!started) { log("generated frames are not available; the window has the system's swap chain"); device.Reset(); }
        available = started;
        return started;
    }
    bool Started() const { return started; }
    bool MakeChain(IDXGIFactory* factory, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, ID3D12CommandQueue* queue, ComPtr<IDXGISwapChain3>& out)
    {
        ComPtr<IDXGISwapChain4> made;
        const HRESULT hr = module->makeChain(factory, window, &desc, queue, &made);
        if (FAILED(hr) || !made || !MakeTimer(queue))
        {
            if (made) { made.Reset(); module->dropChain(); }
            log("AMD's swap chain was not made; the window has the system's");
            available = false;
            Stop();
            return false;
        }
        wnd = window;
        out = made;
        chained = true;
        nextDisplayCheck = 0;
        return true;
    }
    bool Chain() const { return chained.load(std::memory_order_relaxed); }

    // After Quiesce, with the swap chain's buffers released: what AMD's runtime holds of the chain goes. The caller's reference goes
    // next, then Stop.
    void DropChain()
    {
        if (!Chain()) return;
        std::lock_guard<std::mutex> amd(AmdObjects());
        module->dropChain();
        chained = false;
    }
    void Stop()
    {
        if (started) module->stop();
        started = false;
        queryHeap.Reset(); readback.Reset(); device.Reset();
        for (bool& t : timed) t = false;
    }

    // ---- between frames

    // The generator for pictures of this format, made on a thread of its own: making one takes long. The frames go on without until it
    // is there. Nothing once it is, or when it was refused.
    void Want(const G64FgFormat& format)
    {
        if (building.joinable() && !TakeBuilt(false)) return;
        if (generator || refused) return;
        built = false; buildEnded = false;
        building = std::thread([this, format]
        {
            std::lock_guard<std::mutex> amd(AmdObjects());
            built = module->makeContext(&format);
            buildEnded.store(true, std::memory_order_release);
        });
    }
    // Ends generation and lets the generator go: before the buffers change or the chain goes, and when the option is switched off.
    // waitForGpu: waits until the GPU has done everything submitted to the game's queue.
    template <class WaitForGpu> void Quiesce(WaitForGpu waitForGpu)
    {
        if (!Chain()) return;
        if (building.joinable()) TakeBuilt(true);
        End();
        module->waitForPresents();
        waitForGpu();           // the last generation ran on the game's queue after the frame it belongs to
        if (std::exchange(generator, false))
        {
            std::lock_guard<std::mutex> amd(AmdObjects());
            module->dropContext();
        }
        refused = false;
        generating = false;     // a device made again within a frame: the picture without the interface goes too
        policy.restart();
    }

    // ---- within a frame

    // What the renderer knows of the frame; without a scene, as it stands here.
    struct Scene
    {
        bool finished = false, viewValid = false, motionReady = false, interfaceBefore = false, coveredBefore = false;
        float eye[3] = {}, forward[3] = {}, verticalFov = 0;
    };
    // Once per frame. True: the caller generates from this frame, and calls Generate or Hold. Otherwise everything is done.
    bool Decide(const Scene& s, bool optionOn, bool vsync)
    {
        ReadDisplay();
        const uint64_t now = Now();
        frameMs = lastNs ? float(double(now - lastNs) * 1e-6) : 0.0f;
        lastNs = now;
        decided = true;
        g64fg::PolicyInput in{};
        in.nowNs = now;
        in.optionOn = optionOn; in.chainReady = true; in.generatorReady = generator;
        in.sceneFinished = s.finished; in.viewValid = s.viewValid; in.motionReady = s.motionReady;
        in.interfaceBeforeScene = s.interfaceBefore; in.screenCoveredAfterScene = s.coveredBefore;
        in.windowInFront = test.refreshHz ? test.inFront : GetForegroundWindow() == GetAncestor(wnd, GA_ROOT) && !IsIconic(wnd);
        in.vsync = vsync; in.refreshHz = refreshHz.load(std::memory_order_relaxed);
        for (int i = 0; i < 3; i++) { in.eye[i] = s.eye[i]; in.forward[i] = s.forward[i]; }
        in.verticalFov = s.verticalFov;
        const g64fg::PolicyOutput out = policy.frame(in);
        // the policy can know of a generator that was refused only as one that is not there
        reason.store(refused && optionOn ? "AMD's runtime refused the generator" : out.reason, std::memory_order_relaxed);
        running.store(out.mode == G64FgMode::Generate, std::memory_order_relaxed);
        capNanoseconds.store(policy.capNanoseconds(), std::memory_order_relaxed);
        reset = out.reset;
        if (out.mode == G64FgMode::Generate) return true;
        if (out.mode == G64FgMode::Hold) Hold();
        else End();
        return false;
    }
    bool Decided() const { return decided; }
    float FrameMs() const { return frameMs; }

    // The frame's depth and motion are there: it is configured and both are handed over. `view.reset`: the motion does not continue from
    // the last frame. False: the frame is shown alone.
    bool Generate(G64FgView view, ID3D12Resource* withoutInterface)
    {
        reset = reset || view.reset || configuredToGenerate + 1 != id;
        configuredToGenerate = id;
        view.reset = reset;
        view.frameMs = frameMs;
        if (!Configure(G64FgMode::Generate, withoutInterface)) { Fail("AMD's runtime refused a frame"); return false; }
        if (!module->prepare(&view, id))
        {
            Configure(G64FgMode::Hold, nullptr);
            Fail("AMD's runtime refused the scene's depth or motion");
            return false;
        }
        generating = true;
        return true;
    }
    // The frame is shown alone; generation goes on with the next.
    void Hold()
    {
        running.store(false, std::memory_order_relaxed);
        if (!Configure(G64FgMode::Hold, nullptr)) Fail("AMD's runtime refused a frame");
    }
    // Whether a picture is made from the frame now being drawn.
    bool IsGenerating() const { return generating; }

    // Right after Present, and once the slot wait behind it is over: two frames back the GPU is done with everything.
    void EndFrame()
    {
        id++;
        decided = generating = false;
        ReadTimer();
    }

private:
    // Timestamps around each generation. The frame slot waited for after Present is that of the frame two before, and its fence comes
    // after its generation on the queue: whatever is older is done as well.
    static constexpr UINT TimedFrames = 4;
    static constexpr uint64_t DisplayCheckInterval = 30;    // frames, as HdrOutput's

    const G64FgModuleApi* module = nullptr;     // loaded once and kept: AMD's runtime stays in the process
    std::wstring loadedFrom;
    const wchar_t* testFile = nullptr;
    TestDisplay test;
    void (*log)(const char*) = nullptr;
    ComPtr<ID3D12Device> device;
    HWND wnd = nullptr;
    bool started = false;

    std::thread building;
    bool built = false;                     // the builder's until buildEnded
    std::atomic<bool> buildEnded{ false };
    bool generator = false, refused = false;

    g64fg::Policy policy;
    uint64_t id = 0, lastNs = 0, testNs = 0;
    float frameMs = 0;
    uint64_t configuredToGenerate = 0;      // the last frame a picture was to be made from
    bool configured = false;                // the last configure was not Off
    bool decided = false, generating = false, reset = false;

    HMONITOR monitor = nullptr;
    uint64_t nextDisplayCheck = 0;

    ComPtr<ID3D12QueryHeap> queryHeap;
    ComPtr<ID3D12Resource> readback;
    bool timed[TimedFrames] = {};

    void Load(const std::wstring& path)
    {
        module = nullptr;
        HMODULE dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        auto entry = dll ? reinterpret_cast<G64FgModuleEntry>(GetProcAddress(dll, "G64FrameGenerationModule")) : nullptr;
        const G64FgModuleApi* m = entry ? entry() : nullptr;
        if (m && m->version == G64FgModuleVersion) { module = m; loadedFrom = path; return; }
        log(dll ? "g64framegen.dll is of another version" : "g64framegen.dll is not there");
        if (dll) FreeLibrary(dll);
    }

    // The builder's result, once it is there or after a wait for it. False: it is still at work.
    bool TakeBuilt(bool wait)
    {
        if (!wait && !buildEnded.load(std::memory_order_acquire)) return false;
        building.join();
        generator = built;
        refused = !built;
        return true;
    }

    bool Configure(G64FgMode mode, ID3D12Resource* withoutInterface)
    {
        const G64FgFrame f{ id, mode, withoutInterface, mode == G64FgMode::Generate && reset ? 1u : 0u };
        configured = mode != G64FgMode::Off;
        return module->configure(&f);
    }
    void End()
    {
        running.store(false, std::memory_order_relaxed);
        capNanoseconds.store(0, std::memory_order_relaxed);
        if (configured) Configure(G64FgMode::Off, nullptr);
    }
    void Fail(const char* why)
    {
        policy.fail(why);
        running.store(false, std::memory_order_relaxed);
        reason.store(why, std::memory_order_relaxed);
        char line[160];
        snprintf(line, sizeof line, "%s; no frames are generated until the option is switched off and on", why);
        log(line);
    }

    uint64_t Now()
    {
        if (test.frameNs) return testNs += test.frameNs;
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    void ReadDisplay()
    {
        if (id < nextDisplayCheck) return;
        nextDisplayCheck = id + DisplayCheckInterval;
        if (test.refreshHz) { refreshHz = test.refreshHz; return; }
        // the rate is read along with every tenth look at the monitor: it changes only in Windows' settings
        constexpr uint64_t RateCheckInterval = 10 * DisplayCheckInterval;
        HMONITOR now = MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST);
        if (now == monitor && refreshHz && id % RateCheckInterval >= DisplayCheckInterval) return;
        monitor = now;
        refreshHz = RefreshHzOf(now);
    }

    // ---- the GPU's time in the generation

    static void Generating(void* owner, ID3D12GraphicsCommandList* list, bool begins)
    {
        static_cast<FrameGeneration*>(owner)->Stamp(list, begins);
    }
    void Stamp(ID3D12GraphicsCommandList* list, bool begins)
    {
        const UINT pair = UINT(id % TimedFrames), at = pair * 2 + (begins ? 0 : 1);
        list->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, at);
        if (begins) return;
        list->ResolveQueryData(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, pair * 2, 2, readback.Get(), pair * 2 * sizeof(uint64_t));
        timed[pair] = true;
        // without a frame before it AMD's runtime shows the game's own picture twice, which is none that was generated
        if (!reset) generated.fetch_add(1, std::memory_order_relaxed);
    }
    bool MakeTimer(ID3D12CommandQueue* queue)
    {
        ComPtr<ID3D12Device> d;
        const D3D12_QUERY_HEAP_DESC qd{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, TimedFrames * 2, 0 };
        const D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
        const D3D12_RESOURCE_DESC bd{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, TimedFrames * 2 * sizeof(uint64_t), 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                                      D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
        return SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&d))) && SUCCEEDED(d->CreateQueryHeap(&qd, IID_PPV_ARGS(&queryHeap))) &&
               SUCCEEDED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));
    }
    void ReadTimer()
    {
        const UINT pair = UINT(id % TimedFrames);       // the next frame's, last used by the one four before it
        if (!std::exchange(timed[pair], false)) return;
        const D3D12_RANGE read{ pair * 2 * sizeof(uint64_t), (pair * 2 + 2) * sizeof(uint64_t) }, none{ 0, 0 };
        uint64_t* stamps = nullptr;
        if (FAILED(readback->Map(0, &read, reinterpret_cast<void**>(&stamps)))) return;
        const uint64_t begin = stamps[pair * 2], end = stamps[pair * 2 + 1];
        readback->Unmap(0, &none);
        if (end > begin) generationTicks.fetch_add(end - begin, std::memory_order_relaxed);
    }
};
}  // namespace sa12
