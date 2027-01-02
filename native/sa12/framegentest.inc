// Tests of generated frames (frame_generation.h, gfx_frame_generation). The test program is itself the module with AMD's runtime (its
// export G64FrameGenerationModule): a stand-in that keeps the rules of frame_generation_api.h and notes every one the renderer breaks.
// Its swap chain behaves as AMD's does where the renderer can see it: buffers that are plain textures in the present state, a Present
// that says nothing of errors, and the generation called back from inside it. It shows nothing on the screen and can keep the pictures
// of a frame for the test. Included by sa12test.cpp after reversedztest.inc.
#include "frame_generation_api.h"
#include "sa12_parallel.h"
#include <functional>

extern "C" void Sa12UseFrameGenerationFile(const wchar_t* path);
extern "C" void Sa12FrameGenerationTestDisplay(uint32_t refreshHz, bool inFront, uint64_t frameNs);
extern "C" uint64_t Sa12SceneMotions();
extern "C" uint64_t Sa12IdleNanoseconds();

namespace framegentest
{
using Microsoft::WRL::ComPtr;
using Pixels32 = std::vector<uint32_t>;
constexpr D3D12_RESOURCE_STATES ShaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

// ---- the stand-in module
struct Chain;
struct Stand
{
    // what it is to do
    bool refuseStart = false, refuseChain = false, refuseContext = false, refuseConfigure = false, refusePrepare = false, keep = false;
    DWORD presentMs = 0;
    uint64_t sleptNs = 0;               // in Present, as it was: Sleep takes longer than asked
    // what was asked of it
    int starts = 0, stops = 0, chainsMade = 0, chainsDropped = 0, contextsMade = 0, contextsDropped = 0, waits = 0, offs = 0, holds = 0, generates = 0, prepared = 0;
    uint64_t presents = 0;
    std::string broken;                 // the rules that were
    // the frame
    std::atomic<bool> generator{ false };
    G64FgFormat format{};
    G64FgMode mode = G64FgMode::Off;
    int configures = 0;                 // since the last Present, without the Hold that follows a refused prepare
    bool refusedPrepare = false, ready = false, waited = true;
    uint64_t lastId = 0, idsFrom = ~0ull;
    ID3D12Resource* withoutInterface = nullptr;
    G64FgFrame frame{};
    G64FgView view{};
    G64FgHost host{};
    // the pictures of the last frame that was kept
    Pixels32 shown, hudless;
    std::vector<float> motion;          // x and y of each pixel of the scene
    UINT motionWidth = 0, motionHeight = 0;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    Chain* chain = nullptr;
    std::atomic<int> callers{ 0 };
} stand;

void Broken(const char* rule)
{
    if (stand.broken.find(rule) == std::string::npos) stand.broken += std::string(stand.broken.empty() ? "" : "; ") + rule;
}
struct OneAtATime
{
    OneAtATime() { if (stand.callers++) Broken("two calls at once"); }
    ~OneAtATime() { stand.callers--; }
};

struct Change { ID3D12Resource* resource; D3D12_RESOURCE_STATES before, after; };
void Transition(ID3D12GraphicsCommandList* l, std::initializer_list<Change> changes)
{
    for (const Change& c : changes)
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = { c.resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, c.before, c.after };
        l->ResourceBarrier(1, &b);
    }
}

// A texture copied out on `l`, which finds it in the state `state` and leaves it there.
struct ReadOut
{
    ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT print{};
    UINT height = 0;
    void Record(ID3D12GraphicsCommandList* l, ID3D12Resource* from, D3D12_RESOURCE_STATES state)
    {
        const D3D12_RESOURCE_DESC td = from->GetDesc();
        UINT64 bytes = 0;
        stand.device->GetCopyableFootprints(&td, 0, 1, 0, &print, nullptr, nullptr, &bytes);
        height = td.Height;
        const D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
        const D3D12_RESOURCE_DESC bd{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
        stand.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer));
        Transition(l, { { from, state, D3D12_RESOURCE_STATE_COPY_SOURCE } });
        D3D12_TEXTURE_COPY_LOCATION to{ buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, source{ from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        to.PlacedFootprint = print;
        l->CopyTextureRegion(&to, 0, 0, 0, &source, nullptr);
        Transition(l, { { from, D3D12_RESOURCE_STATE_COPY_SOURCE, state } });
    }
    // Four bytes a pixel, once the GPU has run the list.
    Pixels32 Take() const
    {
        const UINT width = print.Footprint.Width;
        Pixels32 out(size_t(width) * height);
        uint8_t* mapped = nullptr;
        if (buffer && SUCCEEDED(buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped))))
        {
            for (UINT y = 0; y < height; y++) memcpy(&out[size_t(y) * width], mapped + size_t(y) * print.Footprint.RowPitch, size_t(width) * 4);
            buffer->Unmap(0, nullptr);
        }
        return out;
    }
} motionOut;

// AMD's swap chain as the renderer sees it.
struct Chain final : IDXGISwapChain4
{
    ULONG refs = 1;
    DXGI_SWAP_CHAIN_DESC1 desc{};
    HWND window = nullptr;
    ComPtr<ID3D12Resource> buffer[2], generated;
    UINT current = 0;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0;

    bool Make()
    {
        const D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
        const D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, desc.Width, desc.Height, 1, 1, desc.Format, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
        for (ComPtr<ID3D12Resource>* r : { std::addressof(buffer[0]), std::addressof(buffer[1]), std::addressof(generated) })
            if (FAILED(stand.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PRESENT, nullptr, IID_PPV_ARGS(r->ReleaseAndGetAddressOf())))) return false;
        current = 0;
        if (list) return true;
        return SUCCEEDED(stand.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
               SUCCEEDED(stand.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) && SUCCEEDED(list->Close()) &&
               SUCCEEDED(stand.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }
    bool OthersHoldBuffers() const
    {
        for (const auto& b : buffer) { b->AddRef(); if (b->Release() != 1) return true; }
        return false;
    }
    HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override
    {
        OneAtATime call;
        const bool used = stand.generator && stand.mode != G64FgMode::Off;
        if (used && stand.configures != 1) Broken(stand.configures ? "configured twice for a Present" : "a Present without a configure");
        if (!used && stand.configures > 1) Broken("Off configured twice");
        if (stand.mode == G64FgMode::Generate && !stand.ready) Broken("Generate without prepare");
        const uint64_t id = stand.presents++;
        if (used)
        {
            if (stand.idsFrom == ~0ull) stand.idsFrom = stand.lastId - id;
            if (stand.lastId != stand.idsFrom + id) Broken("the id does not rise by 1 with every Present");
        }
        if (stand.presentMs)
        {
            const auto began = std::chrono::steady_clock::now();
            Sleep(stand.presentMs);
            stand.sleptNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count());
        }
        if (FAILED(stand.device->GetDeviceRemovedReason())) return S_OK;
        allocator->Reset(); list->Reset(allocator.Get(), nullptr);
        ReadOut shownOut, hudlessOut;
        if (stand.keep) shownOut.Record(list.Get(), buffer[current].Get(), D3D12_RESOURCE_STATE_PRESENT);
        if (used && stand.mode == G64FgMode::Generate)
        {
            stand.host.generating(stand.host.owner, list.Get(), true);
            Transition(list.Get(), { { stand.withoutInterface, ShaderRead, D3D12_RESOURCE_STATE_COPY_SOURCE }, { generated.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST } });
            list->CopyResource(generated.Get(), stand.withoutInterface);
            Transition(list.Get(), { { stand.withoutInterface, D3D12_RESOURCE_STATE_COPY_SOURCE, ShaderRead }, { generated.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT } });
            stand.host.generating(stand.host.owner, list.Get(), false);
            if (stand.keep) hudlessOut.Record(list.Get(), stand.withoutInterface, ShaderRead);
        }
        list->Close();
        ID3D12CommandList* lists[] = { list.Get() };
        stand.queue->ExecuteCommandLists(1, lists);
        stand.queue->Signal(fence.Get(), ++fenceValue);
        fence->SetEventOnCompletion(fenceValue, nullptr);       // returns once the GPU is there
        if (stand.keep)
        {
            stand.shown = shownOut.Take(); stand.hudless = hudlessOut.Take();
            const Pixels32 m = motionOut.Take();
            stand.motion.resize(m.size() * 2);
            for (size_t i = 0; i < m.size(); i++)
            {
                // R16G16_FLOAT
                for (int k = 0; k < 2; k++)
                {
                    const uint32_t half = m[i] >> (16 * k) & 0xFFFF, exponent = half >> 10 & 31, mantissa = half & 1023;
                    const float value = exponent ? ldexpf(float(mantissa | 1024), int(exponent) - 25) : ldexpf(float(mantissa), -24);
                    stand.motion[i * 2 + k] = half & 0x8000 ? -value : value;
                }
            }
            motionOut = {};
        }
        current ^= 1;
        stand.configures = 0; stand.ready = stand.refusedPrepare = false; stand.waited = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT w, UINT h, DXGI_FORMAT format, UINT flags) override
    {
        if (OthersHoldBuffers()) Broken("the buffers were resized while the renderer held them");
        if (stand.generator) Broken("the buffers were resized with a generator there");
        if (!stand.waited) Broken("the buffers were resized before the presents were waited for");
        if (count != desc.BufferCount || flags != desc.Flags) Broken("ResizeBuffers with another number of buffers or other flags");
        desc.Width = w; desc.Height = h; desc.Format = format;
        return Make() ? S_OK : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT i, REFIID id, void** out) override { return i < 2 ? buffer[i]->QueryInterface(id, out) : E_INVALIDARG; }
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return current; }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* out) override { *out = desc; return S_OK; }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE, UINT* out) override { *out = DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE, UINT, void*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* out) override { *out = window; return S_OK; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (id != __uuidof(IUnknown) && id != __uuidof(IDXGISwapChain) && id != __uuidof(IDXGISwapChain1) && id != __uuidof(IDXGISwapChain2) &&
            id != __uuidof(IDXGISwapChain3) && id != __uuidof(IDXGISwapChain4)) { *out = nullptr; return E_NOINTERFACE; }
        *out = this; refs++;
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG left = --refs; if (!left) { stand.chain = nullptr; delete this; } return left; }

    // what the renderer has no use for
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL*, IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Present1(UINT, UINT, const DXGI_PRESENT_PARAMETERS*) override { return E_NOTIMPL; }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT*, UINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT) override { Broken("a frame latency set on AMD's chain"); return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT*) override { return E_NOTIMPL; }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { Broken("AMD's chain asked for its latency object"); return nullptr; }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*) override { return E_NOTIMPL; }
};

bool Start(ID3D12Device* device, const G64FgHost* host)
{
    OneAtATime call;
    stand.starts++;
    stand.host = *host;
    stand.idsFrom = ~0ull; stand.presents = 0; stand.configures = 0; stand.waited = true;
    if (stand.refuseStart) return false;
    stand.device = device;
    return true;
}
HRESULT MakeChain(IDXGIFactory*, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc, ID3D12CommandQueue* queue, IDXGISwapChain4** out)
{
    OneAtATime call;
    if (stand.refuseChain) return E_FAIL;
    if (desc->BufferCount != 2 || (desc->Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) Broken("AMD's chain asked for with other buffers or a latency object");
    auto* chain = new Chain;
    chain->desc = *desc; chain->window = window;
    stand.queue = queue;
    if (!chain->Make()) { delete chain; return E_FAIL; }
    stand.chain = chain;
    stand.chainsMade++;
    *out = chain;
    return S_OK;
}
void DropChain()
{
    OneAtATime call;
    if (stand.generator) Broken("the chain dropped before the generator");
    if (stand.chain && stand.chain->OthersHoldBuffers()) Broken("the chain dropped while the renderer held its buffers");
    stand.chainsDropped++;
}
bool MakeContext(const G64FgFormat* format)     // may run beside Present
{
    if (stand.mode != G64FgMode::Off) Broken("a generator made while the last configure was not Off");
    if (stand.generator) Broken("a second generator");
    Sleep(5);
    if (stand.refuseContext) return false;
    stand.format = *format;
    if (stand.chain->desc.Format != format->swapFormat || stand.chain->desc.Width != format->width || stand.chain->desc.Height != format->height) Broken("a generator of another format than the chain's");
    stand.contextsMade++;
    stand.generator = true;
    return true;
}
void DropContext()
{
    OneAtATime call;
    if (stand.mode != G64FgMode::Off || !stand.waited) Broken("the generator dropped while it was in use");
    stand.contextsDropped++;
    stand.generator = false;
}
bool Configure(const G64FgFrame* f)
{
    OneAtATime call;
    if (!stand.generator) { if (f->mode != G64FgMode::Off) Broken("a frame configured without a generator"); return true; }
    if (stand.refusedPrepare && f->mode == G64FgMode::Hold && f->id == stand.lastId) stand.configures--;
    stand.configures++;
    stand.mode = f->mode; stand.lastId = f->id; stand.frame = *f;
    (f->mode == G64FgMode::Off ? stand.offs : f->mode == G64FgMode::Hold ? stand.holds : stand.generates)++;
    stand.withoutInterface = f->hudless;
    if (f->mode == G64FgMode::Generate)
    {
        const D3D12_RESOURCE_DESC d = f->hudless ? f->hudless->GetDesc() : D3D12_RESOURCE_DESC{};
        if (d.Format != stand.format.swapFormat || d.Width != stand.format.width || d.Height != stand.format.height) Broken("the picture without interface is not like the chain's");
    }
    if (stand.refuseConfigure && f->mode != G64FgMode::Off) { stand.mode = G64FgMode::Hold; return false; }
    return true;
}
bool Prepare(const G64FgView* v, uint64_t id)
{
    OneAtATime call;
    if (stand.mode != G64FgMode::Generate || id != stand.lastId) Broken("prepare without Generate, or with another id");
    if (stand.refusePrepare) { stand.refusedPrepare = true; return false; }
    stand.view = *v;
    stand.prepared++;
    stand.ready = true;
    // the depth buffer's state is as promised: the validation layer says so
    Transition(v->list, { { v->depth, ShaderRead, D3D12_RESOURCE_STATE_COPY_SOURCE } });
    Transition(v->list, { { v->depth, D3D12_RESOURCE_STATE_COPY_SOURCE, ShaderRead } });
    const D3D12_RESOURCE_DESC d = v->depth->GetDesc(), m = v->motion->GetDesc();
    if (d.Width != v->renderWidth || d.Height != v->renderHeight || m.Width != v->renderWidth || m.Height != v->renderHeight) Broken("depth or motion is not of the scene's size");
    stand.motionWidth = v->renderWidth; stand.motionHeight = v->renderHeight;
    if (stand.keep) motionOut.Record(v->list, v->motion, ShaderRead);
    return true;
}
void WaitForPresents() { OneAtATime call; stand.waits++; stand.waited = true; }
uint64_t Memory(const G64FgFormat*) { return 0; }
const char* Versions() { return "stand-in"; }
void Stop()
{
    OneAtATime call;
    if (stand.chain) Broken("stopped while the renderer held the chain");
    stand.stops++;
    stand.queue.Reset(); stand.device.Reset();
}
constexpr G64FgModuleApi Module{ G64FgModuleVersion, Start, MakeChain, DropChain, MakeContext, DropContext, Configure, Prepare, WaitForPresents, Memory, Versions, Stop };

const wchar_t* OwnPath()
{
    static wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return path;
}
G64FrameGenerationState State() { G64FrameGenerationState s; Sa12FrameGenerationState(&s); return s; }

// The card is lost under AMD's chain, whose Present does not say so. A process of its own (sa12test lostframegen), which the renderer
// ends with code 1 and a line in the log.
int LostSession()
{
    SetEnvironmentVariableA("SA12_LOSE", "1");      // no message box
    sa12::Sa12SetLog([](const char* l) { printf("    log: %s\n", l); fflush(stdout); }, nullptr);
    Sa12UseFrameGenerationFile(OwnPath());
    Sa12SetFrameGeneration(true);
    auto* mgr = static_cast<IShaderDeviceMgr*>(sa12::Sa12CreateInterface(SHADER_DEVICE_MGR_INTERFACE_VERSION, nullptr));
    if (!mgr || mgr->Init() != INIT_OK) return 3;
    const HWND window = CreateWindowExW(0, L"STATIC", L"sa12test", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, nullptr, nullptr);
    ShaderDeviceInfo_t mode;
    mode.m_DisplayMode.m_nWidth = 640; mode.m_DisplayMode.m_nHeight = 480; mode.m_bWindowed = true; mode.m_nBackBufferCount = 1;
    if (!mgr->SetMode(window, 0, mode) || !State().chain) return 4;
    auto* dev = static_cast<IShaderDevice*>(sa12::Sa12CreateInterface(SHADER_DEVICE_INTERFACE_VERSION, nullptr));
    for (int i = 0; i < 5; i++) dev->Present();
    Sa12LoseDevice();
    for (int i = 0; i < 4; i++) dev->Present();
    return 5;
}
void LostDeviceTest()
{
    char exe[MAX_PATH], command[MAX_PATH + 32], d[80];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    snprintf(command, sizeof command, "\"%s\" lostframegen", exe);
    STARTUPINFOA start{}; start.cb = sizeof start;
    PROCESS_INFORMATION process{};
    DWORD code = ~0u;
    fflush(stdout);
    if (CreateProcessA(nullptr, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &start, &process))
    {
        if (WaitForSingleObject(process.hProcess, 30000) != WAIT_OBJECT_0) { TerminateProcess(process.hProcess, 99); WaitForSingleObject(process.hProcess, INFINITE); }
        GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hThread); CloseHandle(process.hProcess);
    }
    DeleteFileW((std::wstring(OwnPath(), wcsrchr(OwnPath(), L'\\') + 1) + L"gpu-lost.txt").c_str());     // the next device would record a report
    snprintf(d, sizeof d, "exit code %lu", code);
    Check(code == 1, "a card lost under AMD's chain is noticed, although its Present reports nothing", d);
}
}  // namespace framegentest

#pragma comment(linker, "/EXPORT:G64FrameGenerationModule=TestFrameGenerationModule")
extern "C" const G64FgModuleApi* TestFrameGenerationModule() { return &framegentest::Module; }

static void FrameGenerationTests(IShaderAPI* api, IShaderDevice* dev, IShaderShadow* shadow, IMaterial* mat, HWND window, const ShaderDeviceInfo_t& mode)
{
    using namespace framegentest;
    printf("generated frames\n");
    char d[400], first[300];
    constexpr uint64_t FrameNs = 10'000'000;            // the policy's clock: 100 frames a second
    constexpr int UntilStarted = 340;                   // frames: three seconds and the scenes before the start, with room
    constexpr float Distance = 400.0f, Near = 7.0f, Far = 28378.0f, FovX = 90.0f;

    const StateSnapshot_t keepSnap = g_testSnap;
    shadow->SetDefaultState();
    shadow->DrawFlags(SHADER_DRAW_POSITION | SHADER_DRAW_COLOR);
    shadow->EnableConstantColor(true);
    const StateSnapshot_t opaque = api->TakeSnapshot();
    shadow->EnableBlending(true);
    shadow->BlendFunc(SHADER_BLEND_SRC_ALPHA, SHADER_BLEND_ONE_MINUS_SRC_ALPHA);
    shadow->EnableDepthTest(false); shadow->EnableDepthWrites(false);
    const StateSnapshot_t blended = api->TakeSnapshot();
    g_testSnap = opaque;

    // ---- a frame
    struct Options
    {
        bool scene = true, interfaceOver = true, interfaceFirst = false;
        enum { Nothing, Effect, WholePicture, EffectAfterInterface, ClearAfterScene, CopyAfterScene } over = Nothing;
        bool halo = false, secondView = false, dark = false;
        float cameraX = 0;
        void (*beforePresent)() = nullptr;
        std::vector<uint8_t>* read = nullptr;
    };
    int w = 0, h = 0;
    float interfaceProjection[16];
    auto draw = [&]             // a 100 x 100 square at the origin, in the colour of Color4ub; `api` may be a recorder's
    {
        IMesh* m = api->GetDynamicMeshEx(mat, g_testFormat, 0, true, nullptr, nullptr);
        m->SetPrimitiveType(MATERIAL_TRIANGLES);
        MeshDesc_t md; m->LockMesh(4, 6, md);
        for (int i = 0; i < 4; i++)
        {
            const float p[3] = { float(i & 1) * 100, float(i >> 1) * 100, 0 };
            memcpy(reinterpret_cast<uint8_t*>(md.m_pPosition) + i * md.m_VertexSize_Position, p, sizeof p);
            memset(md.m_pColor + i * md.m_VertexSize_Color, 255, 4);
        }
        constexpr unsigned short Corners[6] = { 0, 2, 1, 1, 2, 3 };      // clockwise with y up
        for (int i = 0; i < 6; i++) md.m_pIndices[i] = (unsigned short)(md.m_nFirstVertex + Corners[i]);
        m->UnlockMesh(4, 6, md);
        m->Draw();
    };
    auto size = [&]
    {
        dev->GetBackBufferDimensions(w, h);
        ShaderViewport_t whole; whole.Init(0, 0, w, h); api->SetViewports(1, &whole);
        api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->Ortho(0, 0, w, h, -1, 1);
        api->GetMatrix(MATERIAL_PROJECTION, interfaceProjection);
    };
    auto square = [&](float x, float y, float wide, float tall, float z, int r, int g, int b, int a = 255)
    {
        const float model[16] = { wide / 100, 0, 0, 0,  0, tall / 100, 0, 0,  0, 0, 1, 0,  x, y, z, 1 };
        api->MatrixMode(MATERIAL_MODEL); api->LoadMatrix(const_cast<float*>(model));
        api->Color4ub(uint8_t(r), uint8_t(g), uint8_t(b), uint8_t(a));
        draw();
    };
    auto sceneCamera = [&](float x)
    {
        api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->PerspectiveX(FovX, double(w) / h, Near, Far);
        api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity(); api->Translate(-x, 0, 0);
    };
    auto interfaceCamera = [&]
    {
        api->MatrixMode(MATERIAL_PROJECTION); api->LoadMatrix(interfaceProjection);
        api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity();
    };
    auto interfaceRight = [&] { interfaceCamera(); square(float(w) * 0.7f, 40, 60, 90, 0.9f, 250, 240, 230); square(float(w) * 0.7f + 80, 40, 3, 90, 0.9f, 250, 0, 0); };
    auto effect = [&]           // as a screen effect draws: the identity, a rectangle over the whole clip space
    {
        api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity();
        api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity();
        square(-1, -1, 2, 2, 0.5f, 10, 60, 90);
        square(-1, -1, 0.5f, 0.5f, 0.4f, 90, 60, 10);
    };
    auto wholePicture = [&] { square(0, 0, float(w), float(h), -0.9f, 30, 20, 70); };    // as a script draws one in its HUD hook; between the scene and the effect
    ShaderAPITextureHandle_t copy = 0;
    auto frame = [&](const Options& o)
    {
        g_testSnap = opaque;
        api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
        api->ClearColor4ub(0, 0, 0, 255);
        api->ClearBuffers(true, true, true, w, h);
        if (o.interfaceFirst) { interfaceCamera(); square(0, 0, 20, 20, 0.9f, 9, 9, 9); }
        if (o.scene)
        {
            sceneCamera(o.cameraX);
            if (o.dark) { square(-900, -900, 1800, 1800, -Distance, 2, 1, 3); square(-60, -60, 100, 90, -Distance / 2, 1, 2, 0); }
            else { square(-900, -900, 1800, 1800, -Distance, 40, 60, 80); square(-60, -60, 100, 90, -Distance / 2, 200, 120, 40); }
            if (o.halo)
            {
                // as the halo library: a shape marked in the stencil, the picture put aside, something drawn over it, and put back but for the shape's outside
                api->CopyRenderTargetToTextureEx(copy, 0, nullptr, nullptr);
                api->SetStencilEnable(true);
                api->SetStencilCompareFunction(STENCILCOMPARISONFUNCTION_ALWAYS); api->SetStencilPassOperation(STENCILOPERATION_REPLACE);
                api->SetStencilReferenceValue(1); api->SetStencilTestMask(0xFF); api->SetStencilWriteMask(0xFF);
                square(60, 0, 50, 50, -Distance / 2, 0, 250, 0);
                api->SetStencilEnable(false);
                api->CopyTextureToRenderTargetEx(0, copy, nullptr, nullptr);
                api->SetStencilEnable(true);
                api->SetStencilCompareFunction(STENCILCOMPARISONFUNCTION_EQUAL); api->SetStencilPassOperation(STENCILOPERATION_KEEP);
                square(-900, -900, 1800, 1800, -Distance / 2.5f, 250, 0, 250);
                api->SetStencilEnable(false);
            }
        }
        if (o.over == Options::Effect) { interfaceCamera(); effect(); }
        if (o.over == Options::WholePicture) { interfaceCamera(); wholePicture(); effect(); }      // the first ends the scene, and both go over it
        if (o.over == Options::ClearAfterScene)
        {
            interfaceCamera(); wholePicture();
            api->ClearColor4ub(70, 10, 20, 255); api->ClearBuffers(true, false, false, w, h);
        }
        if (o.interfaceOver) interfaceRight();
        if (o.secondView) { sceneCamera(5000); square(4900, -50, 100, 100, -300, 90, 90, 200); }
        if (o.over == Options::EffectAfterInterface) effect();
        if (o.over == Options::CopyAfterScene) { api->CopyRenderTargetToTextureEx(copy, 0, nullptr, nullptr); api->CopyTextureToRenderTargetEx(0, copy, nullptr, nullptr); }
        if (o.halo && o.interfaceOver)      // the stencil is still there after the scene's end
        {
            interfaceCamera();
            api->SetStencilEnable(true);
            api->SetStencilCompareFunction(STENCILCOMPARISONFUNCTION_EQUAL); api->SetStencilReferenceValue(1);
            g_testSnap = blended; square(0, 0, float(w), float(h), 0.9f, 255, 255, 255); g_testSnap = opaque;
            api->SetStencilEnable(false);
        }
        if (o.beforePresent) o.beforePresent();
        if (o.read) { o.read->resize(size_t(w) * h * 4); api->ReadPixels(0, 0, w, h, o.read->data(), IMAGE_FORMAT_BGRA8888); }
        dev->Present();
    };
    auto frames = [&](int n, const Options& o = {}) { for (int i = 0; i < n; i++) frame(o); };
    // Frames until a picture is generated from them; the number, or -1.
    auto untilGenerating = [&](const Options& o = {})
    {
        for (int i = 0; i < 2000; i++)
        {
            const int before = stand.prepared;
            frame(o);
            if (stand.prepared != before && !stand.frame.reset) return i + 1;
            if (!stand.generator) Sleep(1);                     // it is being made, and the policy's clock has no hurry
        }
        return -1;
    };
    auto kept = [&](const Options& o) { stand.keep = true; frame(o); stand.keep = false; };
    // Of the last kept frame: pixels left of `x` and right of it where the two pictures differ.
    struct Differ { int left = 0, right = 0; bool kept = false; };
    auto differ = [&](int x)
    {
        Differ r;
        r.kept = stand.shown.size() == size_t(w) * h && stand.hudless.size() == stand.shown.size();
        for (size_t i = 0; r.kept && i < stand.shown.size(); i++) if (stand.shown[i] != stand.hudless[i]) (int(i % size_t(w)) < x ? r.left : r.right)++;
        return r;
    };
    auto colours = [&] { Pixels32 all = stand.hudless; std::sort(all.begin(), all.end()); return int(std::unique(all.begin(), all.end()) - all.begin()); };
    const auto checkPictures = [&](const Options& o, const char* what, int leastColours = 2)
    {
        kept(o);
        const Differ r = differ(int(float(w) * 0.69f));
        const int seen = colours();
        snprintf(d, sizeof d, "%d pixels differ left of the interface, %d where it is, %d colours without it", r.left, r.right, seen);
        Check(r.kept && r.left == 0 && (o.interfaceOver ? r.right > 1000 : r.right == 0) && seen >= leastColours, what, d);
    };
    auto makeDevice = [&](bool on)
    {
        Sa12SetFrameGeneration(on);
        const bool made = api->SetMode(window, 0, mode);
        size();
        return made;
    };
    auto rulesKept = [&](const char* what) { Check(stand.broken.empty(), what, stand.broken); stand.broken.clear(); };

    Sa12SetAaMethod(aatest::None);
    Sa12UseFrameGenerationFile(OwnPath());
    Sa12FrameGenerationTestDisplay(240, true, FrameNs);

    // ---- the option off, and a runtime that refuses
    bool made = makeDevice(false);
    frames(3);
    G64FrameGenerationState s = State();
    Check(made && !stand.starts && !s.chain && !s.chosen && s.available && !strcmp(s.reason, "switched off"), "the option off: the module is not touched", s.reason);
    std::vector<uint8_t> reference, referenceHalo;
    size();
    copy = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "_rt_FullFrameFB generated frames", "test");
    Options o;
    o.read = &reference; frame(o);
    o.halo = true; o.read = &referenceHalo; frame(o);
    Sa12SetFrameGeneration(true);
    frames(2);
    s = State();
    Check(!stand.starts && !s.chain && s.chosen && strstr(s.reason, "restart"), "switched on during play without AMD's chain: nothing is called, and it says what it takes", s.reason);
    api->DeleteTexture(copy);

    stand.refuseStart = true;
    made = makeDevice(true); frames(3); s = State();
    Check(made && stand.starts == 1 && !s.chain && !s.available, "a runtime that refuses the card: the game has the system's chain", s.reason);
    stand.refuseStart = false; stand.refuseChain = true;
    made = makeDevice(true); frames(3); s = State();
    Check(made && stand.starts == 2 && stand.stops == 1 && !s.chain && !s.available, "AMD's chain not made: the same, and the module is stopped", s.reason);
    stand.refuseChain = false;

    // ---- on, from the start
    made = makeDevice(true); s = State();
    copy = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "_rt_FullFrameFB generated frames", "test");
    Check(made && s.chain && s.available && stand.chainsMade == 1, "the option on when the device is made: the window has AMD's chain");
    const int started = untilGenerating();
    s = State();
    const uint64_t cap = Sa12FrameGenerationCapNanoseconds();
    snprintf(d, sizeof d, "after %d frames, %d configured before the first; limit %.2f ms at %u Hz", started, stand.holds + stand.generates - stand.prepared, double(cap) / 1e6, s.refreshHz);
    Check(started > 290 && started < UntilStarted && s.running && s.refreshHz == 240 && llabs(int64_t(cap) - 8541666) < 10, "generation starts after three steady seconds", d);
    snprintf(d, sizeof d, "%.2f ms, planes %.2f and %.0f, fov %.4f, eye (%.1f %.1f %.1f), forward (%.2f %.2f %.2f), up (%.2f %.2f %.2f), right (%.2f %.2f %.2f)", stand.view.frameMs,
             stand.view.nearPlane, stand.view.farPlane, stand.view.verticalFov, stand.view.eye[0], stand.view.eye[1], stand.view.eye[2], stand.view.forward[0], stand.view.forward[1],
             stand.view.forward[2], stand.view.up[0], stand.view.up[1], stand.view.up[2], stand.view.right[0], stand.view.right[1], stand.view.right[2]);
    const float fovY = 2.0f * atanf(tanf(FovX * 3.14159265f / 360.0f) * float(h) / float(w));
    Check(fabsf(stand.view.frameMs - 10.0f) < 0.01f && fabsf(stand.view.nearPlane - Near) < 0.01f && fabsf(stand.view.farPlane / Far - 1) < 0.01f && fabsf(stand.view.verticalFov - fovY) < 1e-4f &&
              stand.view.forward[2] == -1 && stand.view.up[1] == 1 && stand.view.right[0] == 1 && stand.view.reset == 0, "the runtime gets the camera, its planes and the frame's time", d);

    // ---- the pictures
    checkPictures({}, "the picture without the interface equals the presented one where nothing was drawn over the scene");
    {
        Options dark; dark.dark = true;
        checkPictures(dark, "  in a dark picture too");
        Options plain; plain.interfaceOver = false;
        checkPictures(plain, "  and everywhere in a frame without interface");
        std::vector<uint8_t> read;
        Options r; r.read = &read;
        kept(r);
        Check(read == reference && !memcmp(stand.shown.data(), read.data(), read.size()), "the presented picture and ReadPixels are what the system's chain shows, bit for bit");
        Options halo; halo.halo = true; halo.read = &read;
        kept(halo);
        const bool same = read == referenceHalo;
        int off = 0;
        for (size_t i = 0; i < read.size() && referenceHalo.size() == read.size(); i += 4) off += memcmp(&read[i], &referenceHalo[i], 4) != 0;
        snprintf(d, sizeof d, "%d pixels differ", off);
        Check(same && !memcmp(stand.shown.data(), read.data(), read.size()) && stand.frame.mode == G64FgMode::Generate, "a picture copied away and back and a stencil used across the scene's end: as on the system's chain", d);
    }

    // ---- the motion
    {
        Options camera; camera.cameraX = 0;
        frame(camera);
        kept(camera);
        float most = 0;
        for (const float v : stand.motion) most = (std::max)(most, fabsf(v));
        snprintf(d, sizeof d, "at most %g of the picture", most);
        Check(stand.motion.size() == size_t(w) * h * 2 && most < 1e-4f, "a camera that stands still moves nothing", d);
        // 4 units to the right: a surface at distance z was 4 / (2 z tan(half the field of view)) of the width further to the left... of where it is now
        camera.cameraX = 4;
        kept(camera);
        const auto at = [&](int x, int y) { return stand.motion[(size_t(y) * w + x) * 2]; };
        const float wall = at(w / 2, h / 2), ground = at(w / 8, h / 8);
        const float wantWall = 4.0f / (2.0f * Distance / 2), wantGround = 4.0f / (2.0f * Distance);
        snprintf(d, sizeof d, "near surface %.5f (%.5f), far one %.5f (%.5f)", wall, wantWall, ground, wantGround);
        Check(fabsf(wall - wantWall) < 2e-4f && fabsf(ground - wantGround) < 2e-4f && stand.view.eye[0] == 4 && !stand.view.reset, "a step to the side moves near surfaces more than far ones", d);
        frame({});
        const uint64_t motions = Sa12SceneMotions();
        Options second; second.secondView = true;
        frame(second);
        Check(Sa12SceneMotions() == motions + 1 && stand.view.eye[0] == 0 && !stand.view.reset, "a view drawn after the scene does not become the camera");
        frames(3);
        // a cut: the frame is a reset, and the one after it is not
        Options cut; cut.cameraX = 600;
        frame(cut);
        const bool resetAtCut = stand.frame.reset && stand.view.reset;
        frame(cut);
        Check(resetAtCut && !stand.frame.reset && !stand.view.reset, "a cut starts over and the frame after it goes on");
        frame({}); frame({});
    }

    // ---- pictures over the finished scene
    {
        Options e; e.over = Options::Effect;
        checkPictures(e, "an effect over the whole finished scene is part of the picture without the interface");
        e.over = Options::WholePicture;
        checkPictures(e, "  so is a picture over the whole screen that an interface draws first, with what follows it");
        e.over = Options::ClearAfterScene;
        checkPictures(e, "  so is a clear", 1);
        e.over = Options::CopyAfterScene;
        frame(e);
        const int holds = stand.holds;
        frame({});
        const bool held = stand.holds == holds + 1 && strstr(State().reason, "covers");
        frames(3);
        Check(held && stand.frame.mode == G64FgMode::Generate, "a picture over the scene and its interface: the next frame is held, then it goes on");
        e.over = Options::EffectAfterInterface;
        const int offs = stand.offs;
        frames(12, e);
        s = State();
        snprintf(d, sizeof d, "%d times Off, \"%s\"", stand.offs - offs, s.reason);
        Check(stand.offs == offs + 1 && !s.running && strstr(s.reason, "covers"), "  and where it goes on, generation ends", d);
        Check(untilGenerating() > 0, "  until the scene is seen again");
    }
    // ---- the same frame drawn by the threads of a parallel run (sa12_parallel.h)
    {
        IShaderAPI* const own = api;
        Sa12Recorder* const recorders[2] = { Sa12CreateRecorder(nullptr), Sa12CreateRecorder(nullptr) };
        // Each slice on a thread of its own, while this one waits; then here, for its state. What cut the run, or "".
        auto run = [&](std::function<void()> first, std::function<void()> second)
        {
            RunCut cut;
            if (!Sa12RunBegin(recorders, 2, &cut)) return std::string("no run");
            const std::function<void()> slices[2] = { first, second };
            std::string hazard;
            Sa12RunReplay(true);
            for (int i = 0; i < 2; i++)
            {
                Sa12RecorderLoad(recorders[i]);
                api = Sa12RecorderApi(recorders[i]); g_testApi = api;
                std::thread([&]
                {
                    Sa12RecorderEnter(recorders[i]);
                    slices[i]();
                    if (const char* why = Sa12RecorderLeave(recorders[i]); why && hazard.empty()) hazard = why;
                }).join();
                api = own; g_testApi = own;
                slices[i]();
            }
            Sa12RunReplay(false);
            const int keep = Sa12RunKeepable(recorders, (std::min)(2, cut.First()));
            if (keep < 2) Sa12RunRewind();
            Sa12RunEnd(recorders, 2, keep);
            return hazard;
        };
        auto begin = [&] { g_testSnap = opaque; api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER); api->ClearColor4ub(0, 0, 0, 255); api->ClearBuffers(true, true, true, w, h); };
        auto wall = [&] { sceneCamera(0); square(-900, -900, 1800, 1800, -Distance, 40, 60, 80); };
        auto box = [&] { square(-60, -60, 100, 90, -Distance / 2, 200, 120, 40); };
        frame({}); frame({});
        stand.keep = true;
        begin();
        std::string hazard = run(wall, box);
        interfaceCamera(); square(float(w) * 0.7f, 40, 60, 90, 0.9f, 250, 240, 230);
        hazard += run([&] { square(float(w) * 0.7f + 80, 40, 3, 90, 0.9f, 250, 0, 0); }, [&] { square(float(w) * 0.7f + 90, 40, 3, 90, 0.9f, 250, 0, 0); });
        dev->Present();
        stand.keep = false;
        const Differ r = differ(int(float(w) * 0.69f));
        snprintf(d, sizeof d, "%d pixels differ left of the interface, %d where it is, %d colours without it, eye %.1f%s%s", r.left, r.right, colours(), stand.view.eye[0], hazard.empty() ? "" : "; cut: ", hazard.c_str());
        Check(r.kept && !r.left && r.right > 1000 && colours() == 2 && hazard.empty() && stand.frame.mode == G64FgMode::Generate && !stand.frame.reset, "a frame drawn by the threads of parallel runs gives the same", d);

        begin(); wall(); box();
        interfaceCamera(); wholePicture();          // the scene's end, and no interface yet
        hazard = run([&] { square(0, 0, 10, 10, 0.9f, 1, 1, 1); }, effect);
        dev->Present();
        Check(hazard == "a picture over the finished scene", "  and a picture over the finished scene ends the run", hazard.c_str());
        for (Sa12Recorder* recorder : recorders) Sa12DestroyRecorder(recorder);
        api->Bind(mat);
        rulesKept("  by the rules");
    }
    // ---- frames without a scene
    {
        Options menu; menu.scene = false;
        const int holds = stand.holds, offs = stand.offs, generates = stand.generates;
        frames(3, menu);
        const bool held = stand.holds == holds + 3 && stand.offs == offs && stand.generates == generates;
        frames(12, menu);
        const bool ended = stand.offs == offs + 1 && !State().running && !Sa12FrameGenerationCapNanoseconds();
        Check(held && ended, "frames without a scene are held, and after some of them generation ends", State().reason);
        Options model; model.interfaceFirst = true;
        frames(20, model);
        Check(!State().running, "a model in a menu is no scene", State().reason);
        Check(untilGenerating() > 0, "  and it goes on in the game");
    }
    rulesKept("one configure for each Present, rising ids, and everything in its order");

    // ---- the option during play
    {
        const int offs = stand.offs, contexts = stand.contextsMade;
        Sa12SetFrameGeneration(false);
        frames(3);
        const int configured = stand.holds + stand.generates + stand.offs;
        const uint64_t presents = stand.presents;
        frames(20);
        s = State();
        Check(stand.offs == offs + 1 && !stand.generator && stand.contextsDropped == stand.contextsMade && configured == stand.holds + stand.generates + stand.offs && stand.presents == presents + 20 &&
                  s.chain && !s.chosen && !s.running, "switched off during play: the generator goes, and AMD's chain shows the game's frames alone", s.reason);
        std::vector<uint8_t> read;
        Options r; r.read = &read;
        kept(r);
        Check(read == reference && !memcmp(stand.shown.data(), read.data(), read.size()), "  which are the same pictures");
        Sa12SetFrameGeneration(true);
        Check(untilGenerating() > 0 && stand.contextsMade == contexts + 1, "switched on again it generates, without a restart");
    }
    // ---- another size, and HDR
    {
        const uint64_t before = stand.contextsMade;
        ResizeBackBuffer(api, dev, 1000, 620);
        size();
        Check(stand.contextsDropped == int(before) && untilGenerating() > 0 && stand.contextsMade == int(before) + 1 && stand.format.width == 1000, "another video mode makes the generator again");
        checkPictures({}, "  with the same pictures");

        Sa12HdrTestDisplay(1, 1000.0f);
        Sa12SetHdr(true);
        for (int i = 0; i < 2000 && !Sa12HdrEnabled(); i++) { frame({}); Sleep(1); }
        const int until = untilGenerating();
        Check(Sa12HdrEnabled() && until > 0 && stand.format.hdr && stand.format.swapFormat == DXGI_FORMAT_R10G10B10A2_UNORM, "HDR output switched on makes it again in HDR10");
        checkPictures({}, "  the picture without the interface equals the presented one there");
        Options dark; dark.dark = true;
        checkPictures(dark, "  in a dark picture too");
        Options brighter; brighter.beforePresent = [] { Sa12SetHdrPaperWhite(311.0f); };
        checkPictures(brighter, "  with the paper white moved between the two");
        Options e; e.over = Options::WholePicture;
        checkPictures(e, "  and with a picture over the finished scene");
        Sa12SetHdr(false);
        frames(3);
        Sa12HdrTestDisplay(-1, 0.0f);
        Sa12SetHdrPaperWhite(200.0f);
        Check(!Sa12HdrEnabled() && untilGenerating() > 0 && !stand.format.hdr, "HDR output switched off: back to SDR");
        checkPictures({}, "  with equal pictures");
        ResizeBackBuffer(api, dev, mode.m_DisplayMode.m_nWidth, mode.m_DisplayMode.m_nHeight);
        size();
        Check(untilGenerating() > 0, "  and back in the first mode");
    }
    rulesKept("the buffers change only once the generator, the presents and the renderer have let go of them");

    // ---- the anti-aliasing methods and the render scale
    for (const int method : { aatest::Smaa, aatest::Taa, aatest::Msaa4x, aatest::Sharpen, aatest::None })
    {
        if (!Sa12AaMethodAvailable(method)) continue;
        Sa12SetAaMethod(method);
        frame({});              // the method is taken behind its Present
        float jitter = 0;
        for (int i = 0; i < 60; i++) { frame({}); jitter = (std::max)(jitter, fabsf(stand.view.jitterX)); Sleep(1); }
        snprintf(d, sizeof d, "with %s the two pictures are equal (jitter up to %.2f pixels)", Sa12AaMethodName(method), jitter);
        const std::string what = d;
        Check(State().running && (jitter > 0) == (method == aatest::Taa), what.c_str());
        checkPictures({}, "  outside the interface");
    }
    for (const int percent : { 67, 50 })
    {
        Sa12SetRenderScale(percent);
        for (int i = 0; i < 60; i++) { frame({}); Sleep(1); }
        snprintf(d, sizeof d, "%ux%u for %dx%d", stand.view.renderWidth, stand.view.renderHeight, w, h);
        Check(State().running && int(stand.view.renderWidth) < w && abs(int(stand.view.renderWidth) - w * percent / 100) <= 1, "a scene drawn small gives its own depth and motion", d);
        checkPictures({}, "  and the picture at full size");
        Options halo; halo.halo = true;
        frames(2, halo);
    }
    Sa12SetRenderScale(100);
    frames(5);
    rulesKept("no rule broken by any of the methods");

    // ---- what the recorder and the limits get
    {
        const uint64_t idle = Sa12IdleNanoseconds(), generated = State().generated;
        constexpr double OwnWorkMs = 0.5;       // of each Present, which is no wait (Frame::CountChainWait)
        stand.presentMs = 5; stand.sleptNs = 0;
        frames(10);
        stand.presentMs = 0;
        const double waited = double(Sa12IdleNanoseconds() - idle) / 1e6, slept = double(stand.sleptNs) / 1e6;
        snprintf(d, sizeof d, "%.1f ms counted of %.1f in ten frames; %llu generated", waited, slept, (unsigned long long)(State().generated - generated));
        Check(waited > slept - 10 * OwnWorkMs - 1 && waited < slept + 20 && State().generated == generated + 10, "the wait inside AMD's Present counts as waiting, and each generated picture once", d);
    }
    // ---- a runtime that fails
    for (int k = 0; k < 2; k++)
    {
        (k ? stand.refuseConfigure : stand.refusePrepare) = true;
        const uint64_t generated = State().generated;
        frame({});
        const bool alone = stand.mode == G64FgMode::Hold && State().generated == generated;
        stand.refusePrepare = stand.refuseConfigure = false;
        frames(UntilStarted + 100);
        const bool stays = stand.mode == G64FgMode::Off && !State().running;
        const std::string why = State().reason;
        Sa12SetFrameGeneration(false); frames(2); Sa12SetFrameGeneration(true);
        Check(alone && stays && untilGenerating() > 0, k ? "a frame refused by the runtime: shown alone, and nothing more until the option is set again" :
              "depth or motion refused: the same", why);
    }
    Sa12SetFrameGeneration(false); frames(2);
    stand.refuseContext = true;
    Sa12SetFrameGeneration(true);
    frames(UntilStarted); for (int i = 0; i < 50; i++) { frame({}); Sleep(1); }
    Check(!State().running && strstr(State().reason, "refused"), "a generator that is refused: the game's frames alone", State().reason);
    stand.refuseContext = false;
    rulesKept("no rule broken where the runtime fails");

    // ---- other limits of the display
    Sa12SetFrameGeneration(false); frames(2); Sa12SetFrameGeneration(true);
    Check(untilGenerating() > 0, "generation goes on");
    Sa12FrameGenerationTestDisplay(240, false, FrameNs); frames(2);
    Check(!State().running, "another window in front ends it", State().reason);
    Sa12FrameGenerationTestDisplay(60, true, FrameNs); frames(UntilStarted + 100);
    Check(!State().running, "a monitor of 60 Hz gets none", State().reason);
    Sa12FrameGenerationTestDisplay(240, true, FrameNs);

    // ---- the device made again, and the end
    Check(untilGenerating() > 0, "  and it starts again");
    api->DeleteTexture(copy);
    // within a frame: its scene is over and a picture is to be made from it, which the next Present has nothing for
    g_testSnap = opaque;
    api->ClearBuffers(true, true, true, w, h);
    sceneCamera(0); square(-900, -900, 1800, 1800, -Distance, 40, 60, 80);
    interfaceCamera(); wholePicture();
    made = makeDevice(true);
    dev->Present();
    snprintf(d, sizeof d, "%d chains made, %d dropped; %d generators made, %d dropped; %d starts, %d stops", stand.chainsMade, stand.chainsDropped, stand.contextsMade, stand.contextsDropped, stand.starts, stand.stops);
    Check(made && stand.chainsMade == 2 && stand.chainsDropped == 1 && stand.contextsMade == stand.contextsDropped && stand.stops == 2, "the device made again while frames are generated: all goes and comes back", d);
    Check(untilGenerating() > 0, "  and generates again");
    int errs = Sa12DebugErrors(first, sizeof first);
    snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
    Check(errs == 0, "D3D12 validation layer: no errors with generated frames", d);
    makeDevice(false);
    frames(2);
    snprintf(d, sizeof d, "%d chains made, %d dropped; %d starts, %d stops", stand.chainsMade, stand.chainsDropped, stand.starts, stand.stops);
    Check(stand.chainsMade == stand.chainsDropped && stand.contextsMade == stand.contextsDropped && !stand.chain && !State().chain, "the device made again with the option off has the system's chain", d);
    rulesKept("no rule broken at the end");
    LostDeviceTest();

    // ---- AMD's own runtime, where the module is beside the test: what it accepts of all this. The window is not shown, so how the
    // pictures look and when they come is not seen here.
    if (!aatest::ModuleBesideTest(L"g64framegen.dll")) printf("  (without g64framegen.dll beside the test: AMD's own runtime not tested)\n");
    else
    {
        static wchar_t path[MAX_PATH];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        wcscpy_s(wcsrchr(path, L'\\') + 1, 32, L"g64framegen.dll");
        Sa12UseFrameGenerationFile(path);
        Sa12DebugErrors(first, sizeof first);
        made = makeDevice(true);
        s = State();
        Check(made && (s.chain || !s.available), "AMD's runtime: its chain, or a plain no", s.reason);
        // Frames until pictures are generated, then some more: how many of these gave one.
        auto generatedOf = [&](int n)
        {
            for (int i = 0; i < 2000 && !State().running; i++) { frame({}); if (i % 8 == 0) Sleep(1); }
            frames(2);
            const uint64_t before = State().generated;
            for (int i = 0; i < n; i++) { Options moving; moving.cameraX = float(i); frame(moving); }
            return int(State().generated - before);
        };
        if (s.chain)
        {
            constexpr int Some = 30;
            const uint64_t idle = Sa12IdleNanoseconds();
            const auto began = std::chrono::steady_clock::now();
            int got = generatedOf(Some);
            snprintf(d, sizeof d, "%d of %d frames; %.2f ms waited a frame, %s", got, Some, double(Sa12IdleNanoseconds() - idle) / 1e6 / 340, State().reason);
            Check(got == Some, "  a picture is generated from every frame", d);
            std::vector<uint8_t> read;
            Options r; r.read = &read;
            frame({}); frame(r);
            Check(read == reference, "  the game's own picture stays as it is");
            ResizeBackBuffer(api, dev, 1000, 620); size();
            got = generatedOf(Some);
            Check(got == Some, "  after another video mode", State().reason);
            Sa12HdrTestDisplay(1, 1000.0f); Sa12SetHdr(true);
            for (int i = 0; i < 2000 && !Sa12HdrEnabled(); i++) { frame({}); Sleep(1); }
            got = generatedOf(Some);
            Check(Sa12HdrEnabled() && got == Some, "  with HDR output", State().reason);
            Sa12SetHdr(false); frames(3); Sa12HdrTestDisplay(-1, 0.0f);
            ResizeBackBuffer(api, dev, mode.m_DisplayMode.m_nWidth, mode.m_DisplayMode.m_nHeight); size();
            Sa12SetFrameGeneration(false); frames(3); Sa12SetFrameGeneration(true);
            Sa12SetRenderScale(67);
            got = generatedOf(Some);
            Check(got == Some, "  with a scene drawn small, switched off and on", State().reason);
            Sa12SetRenderScale(100);
            made = makeDevice(true);
            got = generatedOf(Some);
            Check(made && got == Some, "  on a device made again", State().reason);
            for (const int method : { aatest::Dlaa, aatest::Fsr })       // FSR's upscaler shares AMD's loader with it
            {
                int meanwhile = 0; double startMs = 0;
                aastarttest::PresentUntilStarted(dev, meanwhile, startMs);
                if (!Sa12AaMethodAvailable(method)) { printf("  (%s is not there)\n", Sa12AaMethodName(method)); continue; }
                Sa12SetAaMethod(method);
                for (int i = 0; i < 100; i++) { frame({}); Sleep(1); }
                got = generatedOf(Some);
                snprintf(d, sizeof d, "%s: %d of %d frames", Sa12AaMethodName(Sa12GetAaMethod()), got, Some);
                Check(got == Some && Sa12GetAaMethod() == method, "  with an anti-aliasing module at work", d);
            }
            Sa12SetAaMethod(aatest::None); frames(2);
            printf("    %.1f s in all\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
        }
        makeDevice(false);
        frames(2);
        errs = Sa12DebugErrors(first, sizeof first);
        snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
        Check(errs == 0, "  D3D12 validation layer: no errors", d);
    }

    Sa12FrameGenerationTestDisplay(0, true, 0);
    Sa12UseFrameGenerationFile(nullptr);
    g_testSnap = keepSnap;
}
