// Frame core of the D3D12 shader API: device, queue, flip-model swap chain, back buffer and
// depth views, per-frame command allocators and fence pacing. Included by shaderapi12.cpp.
#pragma once
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include "proftime.h"
#include <chrono>
#include <cstdint>
#include <future>
#include "depth.h"
#include "frame_generation.h"
#include "gpu_passes.h"
#include "hdr_output.h"
#include "held_lists.h"
#include "parallel.h"
#include "present_canvas.h"

namespace sa12
{
using Microsoft::WRL::ComPtr;

// Smaller targets that stand in for the back buffer and its depth buffer while the scene is drawn (render_scale.h). The colour
// target's state is `state`; the depth buffer is in the depth write state between passes and can be read by a shader.
struct SceneTargets
{
    ComPtr<ID3D12Resource> color, depth;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{}, srgbRtv{}, dsv{};
    UINT width = 0, height = 0;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET;
};

class Frame
{
public:
    static constexpr UINT Frames = 3;    // frames recorded ahead of the GPU at most
    UINT swapCount = Frames;             // the swap chain's buffers: AMD's has its own number (frame_generation.h)
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> swap;
    ComPtr<ID3D12CommandAllocator> alloc[Frames];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    uint64_t fenceValue = 0, frameFence[Frames] = {};
    UINT slot = 0;                       // frame slot (allocators)
    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
    UINT rtvSize = 0;
    ComPtr<ID3D12Resource> back[Frames], depth;
    UINT width = 0, height = 0;
    bool vsync = false, windowed = true, tearing = false, open = false;
    // gfx_ssao: the depth buffer is made typeless so that a shader can read it (R24_UNORM_X8_TYPELESS);
    // depthReadable says whether the one in use is. Off: D24S8, as the reference makes it.
    bool wantReadableDepth = false, depthReadable = false;
    // gfx_reversed_z (depth.h): the depth buffer is a float with 1 at the near plane. Set before Create; the
    // buffer keeps it for the life of the device, as every pipeline and projection made after it does.
    bool reversedDepth = false;
    UINT flags = 0;                      // the swap chain's creation flags (ResizeBuffers keeps them)
    HANDLE latency = nullptr;            // frame latency waitable object: one frame queued at most; AMD's chain has none and paces itself
    D3D12_RESOURCE_STATES backState = D3D12_RESOURCE_STATE_PRESENT;
    uint64_t presents = 0;
    uint64_t generation = 0;            // bumps whenever the list is (re)opened: state must be set again
    uint64_t backTransitions = 0;       // bumps on every back buffer state change
    // Lists submitted before the end of their frame, by cause, and the time spent waiting for the GPU
    // in them (a submit for a query does not wait). Logged every 10 s.
    enum Cause { ForQuery, ForReadPixels, ForTextureLock, ForUploads, ForMode, Causes };
    uint64_t submits[Causes] = {}, submitWaitTicks = 0;
    // gfx_hdr_output (hdr_output.h): while it is active the game draws into its canvas, which Back and Rtv then give,
    // and the swap chain's buffers only take the output pass.
    HdrOutput hdr;
    static constexpr DXGI_FORMAT SdrFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    // gfx_frame_generation (frame_generation.h): started before Create when the window is to get AMD's swap chain. While it has that
    // one, the game draws into a canvas with SDR output too. The option, as the frames take it, is Renderer::quality's.
    FrameGeneration frameGen;
    PresentCanvas canvas;
    InterfaceFreePicture interfaceFree;         // the finished scene without the interface; made with the first generator
    hdr::ComposeConstants interfaceFreeConstants{};     // with HDR output: the presented picture takes the same, to equal it to the bit
    // While set, Back, Rtv and Dsv give these; width, height and depth stay the back buffer's. Null before a present.
    SceneTargets* scaled = nullptr;
    void StandIn(SceneTargets* targets) { scaled = targets; backTransitions++; }
    uint64_t buffersMade = 0;           // bumps whenever the buffers Back gives are made again
    // GPU time of a frame (gpu_passes.h): the time of every list the frame submits, added up once the GPU is past the
    // frame, and what each kind of work has of it. The time the GPU sat idle between two submits of a frame (the render
    // thread still recording) is not in it, so a CPU-bound frame does not look GPU-bound. Render thread writes, any thread
    // reads gpuTicks and gpuFrames.
    GpuTimer timer;
    PassRecorder marks;                 // the frame's open list's
    static_assert(GpuTimer::Slots == Frames, "a slot of timestamps per frame slot");
    // ProfNow ticks the thread spent waiting for the GPU (frame fences) and the swap chain (frame latency)
    std::atomic<uint64_t> idleTicks{0};
    uint64_t swapWaitTicks = 0, swapCallTicks = 0;     // of idleTicks, the wait for the swap chain; the time inside its Present (not idle)
    std::atomic<uint64_t> gpuTicks{ 0 }, gpuFrames{ 0 };
    uint64_t gpuFrequency = 0;          // timestamp ticks per second; 0: no GPU timing

    const char* Create(ID3D12Device* d, IDXGIFactory6* factory, HWND wnd, UINT w, UINT h, bool waitVsync, bool isWindowed)
    {
        dev = d; vsync = waitVsync; windowed = isWindowed;
        D3D12_COMMAND_QUEUE_DESC qd{ D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0 };
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return "command queue not made";
        BOOL allow = FALSE;
        factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof allow);
        tearing = allow != FALSE;
        if (const char* why = MakeChain(factory, wnd, w, h)) return why;
        for (auto& a : alloc) if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return "command allocator not made";
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[0].Get(), nullptr, IID_PPV_ARGS(&list)))) return "command list not made";
        list->Close();
        // from where the values stand: they go on over devices, and what an earlier one signalled is past
        if (FAILED(dev->CreateFence(fenceValue, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return "fence not made";
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, Frames, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap));
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; hd.NumDescriptors = 1;
        dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsvHeap));
        rtvSize = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        hdr.Attach(dev.Get(), factory, wnd);
        gpuFrequency = timer.Make(dev.Get(), queue.Get()) ? timer.Frequency() : 0;
        if (const char* why = BackBufferViews(w, h)) return why;
        if (const char* why = DepthBuffer(w, h)) return why;
        return UpdateOutput(true);      // HDR from the first frame when it is on
    }

    void Destroy()
    {
        Drain();
        QuiesceGeneration();
        if (remaking.valid()) remaking.wait();
        remaking = {};
        hdr.Release(); canvas.Release();
        marks.Drop(); timer.Release(); gpuFrequency = 0;
        for (auto& b : back) b.Reset();
        frameGen.DropChain();
        depth.Reset(); swap.Reset(); frameGen.Stop(); list.Reset(); for (auto& a : alloc) a.Reset();
        fence.Reset(); queue.Reset(); rtvHeap.Reset(); dsvHeap.Reset(); dev.Reset();
        if (event) { CloseHandle(event); event = nullptr; }
        if (latency) { CloseHandle(latency); latency = nullptr; }
        open = false; scaled = nullptr;
        heldLists.Release();
    }

    D3D12_CPU_DESCRIPTOR_HANDLE Rtv() const { return scaled ? scaled->rtv : hdr.Active() ? hdr.CanvasRtv() : canvas.Made() ? canvas.Rtv() : SwapRtv(); }
    D3D12_CPU_DESCRIPTOR_HANDLE Dsv() const { return scaled ? scaled->dsv : FullDsv(); }
    D3D12_CPU_DESCRIPTOR_HANDLE FullDsv() const { return dsvHeap->GetCPUDescriptorHandleForHeapStart(); }
    DXGI_FORMAT DepthFormat() const { return reversedDepth ? ReversedDepthFormat(DXGI_FORMAT_D24_UNORM_S8_UINT) : DXGI_FORMAT_D24_UNORM_S8_UINT; }
    // the depth plane as a shader reads it, when the buffer is readable
    DXGI_FORMAT DepthReadFormat() const { return sa12::DepthReadFormat(DepthFormat()); }
    ID3D12Resource* Back() const
    {
        return scaled ? scaled->color.Get() : hdr.Active() ? hdr.Canvas() : canvas.Made() ? canvas.Get() : back[swap->GetCurrentBackBufferIndex()].Get();
    }

    // Draws the renderer holds back to draw grouped (instanced props, draw.h): whatever goes on the list next comes after them, so
    // they are recorded first. keepHeld: the draw being prepared may join them, and its own preparation leaves them held.
    void (*releaseHeld)(void* owner) = nullptr;
    void* heldOwner = nullptr;
    bool keepHeld = false;
    void ReleaseHeld()
    {
        if (!releaseHeld || keepHeld) return;
        void (*release)(void*) = releaseHeld;
        releaseHeld = nullptr;          // what they record goes on the list through List() again
        release(heldOwner);
    }

    // From here on what the frame submits waits (held_lists.h) until EndHold, which has `owner` record a list to run right after
    // everything recorded so far. False: the lists are submitted as they come. Outside runs, with no query open.
    bool BeginHold(HoldOwner& owner)
    {
        if (heldLists.Active()) return false;
        List();
        EndMarks();
        list->Close(); open = false;
        if (heldLists.Begin(dev.Get(), alloc[slot].Get(), list, owner)) { heldFrom = ++fenceValue; return true; }
        ID3D12CommandList* l = list.Get();
        queue->ExecuteCommandLists(1, &l);
        queue->Signal(fence.Get(), ++fenceValue);
        return false;
    }
    bool Holding() const { return heldLists.Active(); }
    // Whether the work that signals `value` (Pending() when it was recorded) has gone to the GPU.
    bool Submitted(uint64_t value) const { return value <= fenceValue && !(Holding() && value >= heldFrom); }
    // The held lists go to the GPU; the open one, if any, goes on. Whatever needs work submitted, or reads what the held lists
    // drew, comes through here first. `why`: for the owner's report.
    void EndHold(const char* why)
    {
        if (!heldLists.Active() || InRun()) return;     // a run's thread reports the hazard at List() and leaves the hold to the render thread
        heldLists.Submit(queue.Get(), why);
        queue->Signal(fence.Get(), fenceValue);     // the values taken while the lists waited; the open list's comes with its own submit
    }

    // The list for this frame, opened on first use, with the back buffer as the render target.
    ID3D12GraphicsCommandList* List()
    {
        // a parallel run records into its threads' own lists; the frame's stays as the run found it
        if (InRun()) { RunHazard("the frame's command list"); return t_run->DiscardList(); }
        ReleaseHeld();
        if (open) return list.Get();
        list->Reset(alloc[slot].Get(), nullptr);
        open = true;
        generation++;
        ToState(D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = Rtv(), dsv = Dsv();
        list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        D3D12_VIEWPORT vp{ 0, 0, float(width), float(height), 0, 1 };
        D3D12_RECT sc{ 0, 0, LONG(width), LONG(height) };
        list->RSSetViewports(1, &vp); list->RSSetScissorRects(1, &sc);
        marks.Open(timer, list.Get());
        return list.Get();
    }
    // What is recorded into the frame's list from here on is timed as `p`, until a draw or a pass of another kind.
    void Mark(GpuPass p)
    {
        if (!InRun()) marks.Enter(List(), p);
    }

    // z is the stock depth to clear to (1: everything far)
    void Clear(bool color, bool depthBuf, bool stencil, const float rgba[4], float z, UINT8 s)
    {
        auto* l = List();
        if (color) l->ClearRenderTargetView(Rtv(), rgba, 0, nullptr);
        D3D12_CLEAR_FLAGS f = D3D12_CLEAR_FLAGS(0);
        if (depthBuf) f |= D3D12_CLEAR_FLAG_DEPTH;
        if (stencil) f |= D3D12_CLEAR_FLAG_STENCIL;
        if (f) l->ClearDepthStencilView(Dsv(), f, ToBufferDepth(z, reversedDepth), s, 0, nullptr);
    }

    // Ends the frame: present, then wait until the slot about to be reused is free and the
    // swap chain takes another frame (maximum frame latency 1). A windowed game presents
    // immediately, as the reference does (D3DPRESENT_INTERVAL_IMMEDIATE); fullscreen honours vsync.
    bool PresentsWithVsync() const { return vsync && !windowed; }
    HRESULT Present()
    {
        EndHold("the frame ended");
        List();
        if (hdr.Active())
        {
            Mark(GpuPass::HdrOutput);
            ToState(HdrOutput::CanvasIdleState);
            hdr.Compose(list.Get(), back[swap->GetCurrentBackBufferIndex()].Get(), SwapRtv(), frameGen.IsGenerating() ? interfaceFreeConstants : hdr.Constants());
            hdr.NewFrame();
        }
        else if (canvas.Made())
        {
            Mark(GpuPass::FrameGeneration);
            ToState(PresentCanvas::IdleState);
            canvas.CopyTo(list.Get(), back[swap->GetCurrentBackBufferIndex()].Get());
        }
        else ToState(D3D12_RESOURCE_STATE_PRESENT);
        EndMarks();
        timer.Resolve(list.Get());
        list->Close(); open = false;
        ID3D12CommandList* l = list.Get();
        queue->ExecuteCommandLists(1, &l);
        const UINT interval = PresentsWithVsync() ? 1 : 0;
        const uint64_t presentStart = ProfNow();
        HRESULT hr = swap->Present(interval, !interval && tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        uint64_t callTicks = ProfNow() - presentStart;
        if (frameGen.Chain())
        {
            // AMD's Present waits for its picture before to be shown, and says nothing of errors
            callTicks -= CountChainWait(callTicks);
            hr = dev->GetDeviceRemovedReason();
        }
        swapCallTicks += callTicks;
        queue->Signal(fence.Get(), ++fenceValue);
        frameFence[slot] = fenceValue;
        slot = (slot + 1) % Frames;
        Wait(frameFence[slot]);
        ReadGpuTime();                  // the GPU is past the frame this slot held
        alloc[slot]->Reset();
        if (latency)
        {
            const uint64_t t0 = ProfNow();
            WaitForSingleObjectEx(latency, 1000, TRUE);
            const uint64_t waited = ProfNow() - t0;
            idleTicks.fetch_add(waited, std::memory_order_relaxed);
            swapWaitTicks += waited;
        }
        if (frameGen.Chain()) frameGen.EndFrame();
        presents++;
        if (const char* why = UpdateOutput(false)) hdr.Note(why);
        return hr;
    }

    // The finished scene, before the interface is drawn over it, for HDR output and for a generated frame. Nothing without them.
    void CaptureScene()
    {
        if (hdr.Active())
        {
            Mark(GpuPass::HdrOutput);
            ToState(D3D12_RESOURCE_STATE_COPY_SOURCE);
            hdr.CaptureScene(list.Get());
            ToState(D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        if (frameGen.IsGenerating()) TakeInterfaceFreePicture();
    }
    // The picture as it is now, in the swap chain's format, as the one without the interface: Present's output where nothing more is
    // drawn. Binds its own state on the list with HDR output.
    void TakeInterfaceFreePicture()
    {
        Mark(GpuPass::FrameGeneration);
        if (hdr.Active())
        {
            ToState(HdrOutput::CanvasIdleState);
            interfaceFreeConstants = hdr.Constants();
            hdr.Compose(list.Get(), interfaceFree.Get(), interfaceFree.Rtv(), interfaceFreeConstants, InterfaceFreePicture::IdleState);
        }
        else
        {
            ToState(PresentCanvas::IdleState);
            interfaceFree.CopyFrom(list.Get(), canvas);
        }
        ToState(D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    // Between frames, while generated frames are switched on and the window has AMD's chain: what they need is made.
    void WantGeneration()
    {
        const DXGI_FORMAT format = hdr.Active() ? HdrOutput::SwapFormat : SdrFormat;
        if (!interfaceFree.Made() && !interfaceFree.Make(dev.Get(), width, height, format)) return;
        frameGen.Want({ width, height, format, reversedDepth ? 1u : 0u, hdr.Active() ? 1u : 0u });
    }
    // Before the swap chain's buffers or the chain go, and when generated frames are switched off.
    void QuiesceGeneration()
    {
        if (!frameGen.Chain()) return;
        Idle();
        frameGen.Quiesce([this] { Idle(); });
        interfaceFree.Release();
    }

    // ForceHardwareSync: waits until the GPU has finished the frame before the one just
    // presented (the reference's two frame sync queries, one frame of latency allowed).
    void SyncPrevious()
    {
        if (!fence) return;
        Wait(frameFence[(slot + Frames - 2) % Frames]);
    }

    // Submits what is recorded so far without waiting; the list reopens on use. The frame goes on in
    // the same allocator and upload memory, which start over only once the GPU is past the frame.
    void Submit(Cause why)
    {
        if (InRun()) { RunHazard("a submit"); return; }
        ReleaseHeld();
        EndHold("a submit within the frame");
        if (!open) return;
        EndMarks();
        list->Close(); open = false;
        ID3D12CommandList* l = list.Get();
        queue->ExecuteCommandLists(1, &l);
        queue->Signal(fence.Get(), ++fenceValue);
        submits[why]++;
    }
    // A parallel run kept: what this list recorded before the run, then the workers' lists in slice order, in one submission.
    // listMarks: the timing marks of each of them. While submissions are held each of `lists` becomes another object.
    void SubmitWith(ComPtr<ID3D12GraphicsCommandList>* const* lists, PassRecorder* const* listMarks, UINT count)
    {
        ReleaseHeld();
        if (heldLists.Active() && HoldRun(lists, listMarks, count)) return;
        ID3D12CommandList* all[1 + MaxRunLists];
        UINT n = 0;
        if (open)
        {
            EndMarks();
            list->Close(); open = false;
            all[n++] = list.Get();
        }
        for (UINT i = 0; i < count && n < 1 + MaxRunLists; i++) { all[n++] = lists[i]->Get(); listMarks[i]->AddTo(timer); }
        queue->ExecuteCommandLists(n, all);
        queue->Signal(fence.Get(), ++fenceValue);
        runSubmits++;
    }
    static constexpr UINT MaxRunLists = 8;
    uint64_t runSubmits = 0;
    // Submits what is recorded and waits for it (pixels read back, large uploads within a frame).
    void Flush(Cause why)
    {
        if (InRun()) { RunHazard("a flush"); return; }
        EndHold("a wait for the GPU");
        if (!open)      // nothing since a run or a hold was submitted: that is waited for, the caller reads or reuses what it used
        {
            Wait(fenceValue);
            return;
        }
        Submit(why);
        LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
        LookFor(fenceValue);
        Wait(fenceValue);
        QueryPerformanceCounter(&t1);
        submitWaitTicks += uint64_t(t1.QuadPart - t0.QuadPart);
        alloc[slot]->Reset();
    }
    // The fence value the frame being recorded will signal.
    uint64_t Pending() const { return fenceValue + 1; }
    uint64_t Completed() const { return fence ? fence->GetCompletedValue() : 0; }

    // New mode: recorded work is submitted, the GPU waited for, then the swap chain and depth
    // buffer take the new size (the present settings apply from the next Present).
    const char* Resize(UINT w, UINT h, bool waitVsync, bool isWindowed)
    {
        vsync = waitVsync; windowed = isWindowed;
        if (!w || !h || (w == width && h == height)) return nullptr;
        Idle();
        QuiesceGeneration();
        for (auto& b : back) b.Reset();
        depth.Reset();
        if (const char* why = SwapBuffers(w, h, hdr.Active())) return why;
        return DepthBuffer(w, h);
    }

    // The switch, the monitor or its HDR mode changed (HdrOutput::Update): the GPU is waited for and the swap chain's
    // buffers are made again in the format of the output. One frame's wait and a ResizeBuffers; the device stays. The
    // output pass is made on a worker first, the frames staying SDR meanwhile; waitForPass: it is made here (the device
    // is being made, and its first frame is HDR).
    const char* UpdateOutput(bool waitForPass)
    {
        const bool hdrOn = hdr.Update(presents, swap.Get());
        if (hdrOn == hdr.Active()) return nullptr;
        if (hdrOn && !(waitForPass ? hdr.PassReadyNow() : hdr.PassReady())) return nullptr;
        Idle();
        QuiesceGeneration();
        for (auto& b : back) b.Reset();
        return SwapBuffers(width, height, hdrOn);
    }

    void BackTo(D3D12_RESOURCE_STATES s) { ToState(s); }

    // The depth buffer made again as wantReadableDepth now asks (an anti-aliasing method that reads it was chosen),
    // without waiting for the GPU: the new buffer is made on a worker while the frames go on with the old one, and
    // TakeDepth puts it in at the start of a frame. Its contents are not kept; a frame clears its depth before the scene.
    void RemakeDepth()
    {
        if (remaking.valid()) return;       // the buffer being made is checked against wantReadableDepth when it is taken
        const DepthRequest r = Request(wantReadableDepth);
        remaking = std::async(std::launch::async, [device = dev, r]
        {
            RemadeDepth made{ nullptr, r };
            if (FAILED(CreateDepth(device.Get(), r, made.resource))) made.resource.Reset();
            return made;
        });
    }
    // At the start of a frame, before anything of it is recorded: the buffer RemakeDepth made, once it is there. `old`
    // takes the buffer it replaces, which the frames in flight may still draw to (the caller retires it); the depth view
    // is a CPU descriptor, read when a list sets it, so it is rewritten at once. A buffer made for another size or
    // setting than the one asked for now is dropped. Returns why the buffer could not be made.
    const char* TakeDepth(ComPtr<ID3D12Resource>& old)
    {
        if (!remaking.valid() || remaking.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return nullptr;
        RemadeDepth made = remaking.get();
        if (!made.resource) return "depth buffer not made";
        const DepthRequest now = Request(wantReadableDepth);
        if (depthReadable == wantReadableDepth || made.request.width != now.width || made.request.height != now.height ||
            made.request.readable != now.readable || made.request.reversed != now.reversed)
            return nullptr;
        old = std::move(depth);
        depth = std::move(made.resource);
        WriteDepthView(made.request.readable);
        return nullptr;
    }

    // Waits until the GPU has finished everything recorded. What is recorded is submitted first: its
    // fence value (Pending) must not pass while the list still has to run.
    void Idle()
    {
        if (!fence) return;
        EndHold("a wait for the GPU");
        Flush(ForMode);
        queue->Signal(fence.Get(), ++fenceValue);
        Wait(fenceValue);
    }
    // Before the device's objects are released: the open list is dropped and the GPU waited for.
    void Drain()
    {
        if (!fence) return;
        heldLists.Release();
        if (open) { list->Close(); open = false; marks.Drop(); timer.DropFrame(); }   // dropped: its stamps never run
        Idle();
    }

private:
    // The window's swap chain: AMD's when its module has started (frameGen), the system's otherwise and where AMD's is not made.
    const char* MakeChain(IDXGIFactory6* factory, HWND wnd, UINT w, UINT h)
    {
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = w; sd.Height = h; sd.Format = SdrFormat; sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        const UINT tearingFlag = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
        if (frameGen.Started())
        {
            sd.BufferCount = swapCount = FrameGeneration::ChainBuffers; sd.Flags = flags = tearingFlag;
            if (frameGen.MakeChain(factory, wnd, sd, queue.Get(), swap))
            {
                factory->MakeWindowAssociation(wnd, DXGI_MWA_NO_ALT_ENTER);
                return nullptr;
            }
        }
        sd.BufferCount = swapCount = Frames; sd.Flags = flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | tearingFlag;
        ComPtr<IDXGISwapChain1> s1;
        if (FAILED(factory->CreateSwapChainForHwnd(queue.Get(), wnd, &sd, nullptr, nullptr, &s1))) return "swap chain not made";
        factory->MakeWindowAssociation(wnd, DXGI_MWA_NO_ALT_ENTER);
        if (FAILED(s1.As(&swap))) return "no IDXGISwapChain3";
        swap->SetMaximumFrameLatency(1);
        latency = swap->GetFrameLatencyWaitableObject();
        return nullptr;
    }
    // The part of a call of AMD's Present that was a wait, added to the waits; its own work is far below the limit.
    uint64_t CountChainWait(uint64_t callTicks)
    {
        const uint64_t ownWork = uint64_t(0.0005 * double(ProfFrequency()));
        if (callTicks <= ownWork) return 0;
        const uint64_t waited = callTicks - ownWork;
        idleTicks.fetch_add(waited, std::memory_order_relaxed);
        swapWaitTicks += waited;
        return waited;
    }

    HeldLists heldLists;
    uint64_t heldFrom = 0;      // the first fence value that waits with them
    // SubmitWith while submissions are held. False: the hold has ended instead, what was open before is submitted, and the
    // workers' lists go as they would without it.
    bool HoldRun(ComPtr<ID3D12GraphicsCommandList>* const* lists, PassRecorder* const* listMarks, UINT count)
    {
        if (open)
        {
            EndMarks();
            list->Close(); open = false;
            if (!heldLists.Take(dev.Get(), alloc[slot].Get(), list))
            {
                EndHold("no command list to hold with");
                ID3D12CommandList* l = list.Get();
                queue->ExecuteCommandLists(1, &l);
                return false;
            }
        }
        for (UINT i = 0; i < count; i++)
        {
            if (!heldLists.Active() || !heldLists.Take(dev.Get(), alloc[slot].Get(), *lists[i]))
            {
                EndHold("no command list to hold with");
                ID3D12CommandList* l = lists[i]->Get();
                queue->ExecuteCommandLists(1, &l);
            }
            listMarks[i]->AddTo(timer);
        }
        fenceValue++;
        if (!heldLists.Active()) queue->Signal(fence.Get(), fenceValue);
        runSubmits++;
        return true;
    }
    // The open list ends here (submit or present).
    void EndMarks()
    {
        marks.Close(list.Get());
        marks.AddTo(timer);
    }
    // The slot's last frame has finished on the GPU (its fence was waited for): its time is added, and the next frame's starts. A fence
    // wait returns at once on a removed device, with nothing resolved.
    void ReadGpuTime()
    {
        const GpuTimer::FrameTime t = timer.Begin(slot, presents, dev->GetDeviceRemovedReason() == S_OK);
        if (!t.valid) return;
        gpuTicks.fetch_add(t.ticks, std::memory_order_relaxed);
        gpuFrames.fetch_add(1, std::memory_order_release);
    }

    // Looks at the fence for a short while, for a wait whose work the card has soon done (pixels read back): waking up after
    // Wait takes longer than that work, and far longer while the PC is busy (sa12test, SA12_BENCH).
    void LookFor(uint64_t v)
    {
        constexpr int64_t LongestUs = 300;
        LARGE_INTEGER begin, now, perSecond;
        QueryPerformanceFrequency(&perSecond);
        QueryPerformanceCounter(&begin);
        const uint64_t t0 = ProfNow();
        do
        {
            YieldProcessor();
            QueryPerformanceCounter(&now);
        } while (fence->GetCompletedValue() < v && (now.QuadPart - begin.QuadPart) * 1000000 < LongestUs * perSecond.QuadPart);
        idleTicks.fetch_add(ProfNow() - t0, std::memory_order_relaxed);
    }
    void Wait(uint64_t v)
    {
        if (fence->GetCompletedValue() >= v) return;
        fence->SetEventOnCompletion(v, event);
        const uint64_t t0 = ProfNow();
        WaitForSingleObject(event, INFINITE);
        idleTicks.fetch_add(ProfNow() - t0, std::memory_order_relaxed);
    }
    void ToState(D3D12_RESOURCE_STATES s)
    {
        D3D12_RESOURCE_STATES& state = scaled ? scaled->state : backState;
        if (state == s) return;
        if (s != D3D12_RESOURCE_STATE_RENDER_TARGET) EndHold("the picture was read");
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = Back();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = state; b.Transition.StateAfter = s;
        list->ResourceBarrier(1, &b);
        state = s;
        backTransitions++;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE SwapRtv() const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(swap->GetCurrentBackBufferIndex()) * rtvSize;
        return h;
    }
    // The swap chain's buffers at w x h, in HDR10 when `hdrOn` and everything it needs was made, in the SDR format
    // otherwise. The GPU is idle and the old buffers are released.
    const char* SwapBuffers(UINT w, UINT h, bool hdrOn)
    {
        if (hdrOn && hdr.Prepare(w, h))
        {
            if (FAILED(swap->ResizeBuffers(swapCount, w, h, HdrOutput::SwapFormat, flags))) hdr.Refuse("ResizeBuffers to the HDR10 format failed");
            else if (hdr.Enable(swap.Get())) return BackBufferViews(w, h);
        }
        hdr.Disable(swap.Get());
        if (FAILED(swap->ResizeBuffers(swapCount, w, h, SdrFormat, flags))) return "ResizeBuffers failed";
        return BackBufferViews(w, h);
    }
    const char* BackBufferViews(UINT w, UINT h)
    {
        width = w; height = h;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < swapCount; i++)
        {
            if (FAILED(swap->GetBuffer(i, IID_PPV_ARGS(&back[i])))) return "no back buffer";
            dev->CreateRenderTargetView(back[i].Get(), nullptr, rtv);
            rtv.ptr += rtvSize;
        }
        canvas.Release();
        if (frameGen.Chain() && !hdr.Active() && !canvas.Make(dev.Get(), w, h)) return "canvas not made";
        backState = hdr.Active() ? HdrOutput::CanvasIdleState : canvas.Made() ? PresentCanvas::IdleState : D3D12_RESOURCE_STATE_PRESENT; backTransitions++;
        buffersMade++;
        return nullptr;
    }
    // What a depth buffer is made from, copied for the worker of RemakeDepth.
    struct DepthRequest { UINT width, height; DXGI_FORMAT dsvFormat; bool readable, reversed; };
    struct RemadeDepth { ComPtr<ID3D12Resource> resource; DepthRequest request; };
    std::future<RemadeDepth> remaking;

    DepthRequest Request(bool readable) const { return { width, height, DepthFormat(), readable, reversedDepth }; }
    // Readable: typeless, so that a shader can view its depth plane.
    static HRESULT CreateDepth(ID3D12Device* d, const DepthRequest& r, ComPtr<ID3D12Resource>& out)
    {
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = r.width; rd.Height = r.height; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = r.dsvFormat; rd.SampleDesc.Count = 1; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE cv{}; cv.Format = r.dsvFormat; cv.DepthStencil.Depth = ToBufferDepth(StockFarDepth, r.reversed);
        if (r.readable) rd.Format = r.reversed ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;
        return d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, IID_PPV_ARGS(&out));
    }
    void WriteDepthView(bool readable)
    {
        depthReadable = readable;
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{};
        dsvd.Format = DepthFormat(); dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dev->CreateDepthStencilView(depth.Get(), readable ? &dsvd : nullptr, FullDsv());
    }
    const char* DepthBuffer(UINT, UINT) { return MakeDepth(); }   // at the buffers' size (width, height)
    const char* MakeDepth()
    {
        if (FAILED(CreateDepth(dev.Get(), Request(wantReadableDepth), depth))) return "depth buffer not made";
        WriteDepthView(wantReadableDepth);
        return nullptr;
    }
};
}  // namespace sa12
