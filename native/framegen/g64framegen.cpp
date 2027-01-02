// g64framegen.dll: AMD FSR frame generation for the D3D12 renderer, behind the interface of sa12/frame_generation_api.h. Two
// objects of AMD's runtime (amd_fidelityfx_framegeneration_dx12.dll, reached through AMD's loader; both lie in this module's
// folder): the swap chain, which shows the pictures from threads of its own, and the generator, which makes them. AMD picks the
// version of each for the card itself: the analytic ones everywhere, later ones where the card has them.
//
// AMD's Present calls Generate on the thread that presents, and the picture is made on the game's own queue, never beside it on
// another one: the renderer may then draw over the scene's copy in the next frame.
//
// The renderer calls in from one thread at a time, with one exception AMD allows: while nothing is generated makeContext runs on
// the renderer's builder thread and the other one goes on presenting.
#include <windows.h>
#include <d3d12.h>
#include <algorithm>
#include <cstdio>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include "../sa12/frame_generation_api.h"
#include <dx12/ffx_api_dx12.h>
#include <dx12/ffx_api_framegeneration_dx12.h>
#include <ffx_api_loader.h>
#include <ffx_framegeneration.h>

#pragma comment(linker, "/EXPORT:G64FrameGenerationModule=G64FrameGenGetModule")

// The offline test has AMD's runtime check what it is given (FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING).
#ifndef G64_FRAMEGEN_EXTRA_FLAGS
#define G64_FRAMEGEN_EXTRA_FLAGS 0u
#endif

namespace
{
constexpr wchar_t LoaderFile[] = L"amd_fidelityfx_loader_dx12.dll", RuntimeFile[] = L"amd_fidelityfx_framegeneration_dx12.dll";
constexpr float MetersPerUnit = 0.01905f;       // a Source unit is 3/4 inch
// AMD asks for at least a millisecond; a frame after a pause does not continue the last one
constexpr float ShortestFrameMs = 1.0f, LongestFrameMs = 100.0f;
constexpr uint32_t ChainBuffers = 2;            // the renderer's own; AMD's documentation: more only cost memory
constexpr uint32_t MessagesPerGenerator = 20;   // AMD repeats some of its messages with every frame
constexpr uint64_t NoFrame = ~0ull;

// How AMD's two threads wait for the moment to show a picture. By default they spin all the time, which takes a core from a game
// that is short of them: here they sleep until about 2 ms before it. The first two values, a safety margin in milliseconds and the
// weight of the frame times' variance, decide how soon they catch up after a hitch. Until they have, Present spins on the game's
// thread: for 45 to 65 frames with AMD's defaults (0.1, 0.1), for 3 or 4 with these (framegenmoduletest measure, 70 fps).
constexpr FfxApiSwapchainFramePacingTuning Pacing{ 0.01f, 0.3f, true, 2, true };

// AMD wants everything a creation points to alive as long as the object, so each object keeps its descriptions.
struct Chain
{
    ffxContext context = nullptr;
    IDXGISwapChain4* swapChain = nullptr;       // the context holds a reference to it
    DXGI_SWAP_CHAIN_DESC1 desc{};
    ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create{};
    ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version{};
};
struct Generator
{
    ffxContext context = nullptr;
    ffxCreateContextDescFrameGeneration create{};
    ffxCreateBackendDX12Desc backend{};
    ffxCreateContextDescFrameGenerationVersion version{};
};

// The frame configured last, for AMD's call from inside Present.
struct FrameState
{
    G64FgMode mode = G64FgMode::Off;
    bool reset = false;
    uint64_t prepared = NoFrame;                // the last frame whose depth and motion were recorded
    uint64_t generated = NoFrame;               // the last frame a picture was generated from
    bool failed = false;                        // that generation was refused; told by the next configure
};

ffxFunctions g_ffx{};
ID3D12Device* g_device = nullptr;               // from start to stop
G64FgHost g_host{};
std::unique_ptr<Chain> g_chain;
std::unique_ptr<Generator> g_generator;
FrameState g_frame;
uint32_t g_messages = 0;
char g_chainVersion[32] = "", g_generatorVersion[32] = "", g_versions[96] = "";

void Log(const char* text)
{
    char line[640];
    snprintf(line, sizeof line, "FSR frame generation: %s", text);
    g_host.log(line);
}

void Report(const char* what, ffxReturnCode_t result)
{
    char text[160];
    snprintf(text, sizeof text, "%s (code %u)", what, result);
    Log(text);
}

void Message(uint32_t type, const wchar_t* message)
{
    if (g_messages >= MessagesPerGenerator) return;
    g_messages++;
    char text[512];
    snprintf(text, sizeof text, "%s: %ls", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", message);
    Log(text);
}

std::wstring ModuleFolder()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ModuleFolder), &self);
    wchar_t path[MAX_PATH];
    std::wstring folder(path, GetModuleFileNameW(self, path, MAX_PATH));
    return folder.substr(0, folder.find_last_of(L'\\') + 1);
}

bool LoadFunctions()
{
    if (g_ffx.CreateContext) return true;
    const std::wstring folder = ModuleFolder();
    for (const wchar_t* file : { LoaderFile, RuntimeFile })
    {
        if (GetFileAttributesW((folder + file).c_str()) != INVALID_FILE_ATTRIBUTES) continue;
        char text[96];
        snprintf(text, sizeof text, "%ls is not there", file);
        Log(text);
        return false;
    }
    HMODULE loader = LoadLibraryExW((folder + LoaderFile).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!loader)
    {
        Log("AMD's loader cannot be loaded");
        return false;
    }
    ffxFunctions functions{};
    ffxLoadFunctions(&functions, loader);
    if (!functions.CreateContext || !functions.DestroyContext || !functions.Query || !functions.Dispatch || !functions.Configure)
    {
        Log("AMD's loader lacks a function");
        FreeLibrary(loader);
        return false;
    }
    g_ffx = functions;
    return true;
}

// Whether AMD's runtime has a version of this object for the card.
bool Offered(ID3D12Device* device, uint64_t createType, const char* what)
{
    uint64_t versions = 0;
    ffxQueryDescGetVersions query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    query.createDescType = createType;
    query.device = device;
    query.outputCount = &versions;
    const ffxReturnCode_t result = g_ffx.Query(nullptr, &query.header);
    if (result == FFX_API_RETURN_OK && versions) return true;
    char text[96];
    snprintf(text, sizeof text, "no version of the %s runs on this card", what);
    Report(text, result);
    return false;
}

bool Start(ID3D12Device* device, const G64FgHost* host)
{
    g_host = *host;
    if (!LoadFunctions()) return false;
    // what AMD's documentation asks for beyond shader model 6.2, which its versions are chosen by
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ DXGI_FORMAT_R16G16B16A16_UNORM };
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
        !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))
    {
        Log("the card cannot read the textures it needs (typed UAV load)");
        return false;
    }
    if (!Offered(device, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, "generator") ||
        !Offered(device, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12, "swap chain")) return false;
    g_device = device;
    return true;
}

// The version AMD chose, copied: a later query may overwrite AMD's string.
template <size_t Size> void TakeVersion(ffxContext& context, char (&version)[Size])
{
    ffxQueryGetProviderVersion provider{};
    provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    const bool known = g_ffx.Query(&context, &provider.header) == FFX_API_RETURN_OK && provider.versionName;
    snprintf(version, Size, "%s", known ? provider.versionName : "unknown");
    snprintf(g_versions, sizeof g_versions, "swap chain %s, generator %s", g_chainVersion, *g_generatorVersion ? g_generatorVersion : "none yet");
}

HRESULT MakeChain(IDXGIFactory* factory, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc, ID3D12CommandQueue* queue, IDXGISwapChain4** out)
{
    *out = nullptr;
    auto chain = std::make_unique<Chain>();
    chain->desc = *desc;
    chain->version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
    chain->version.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
    chain->create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
    chain->create.header.pNext = &chain->version.header;
    chain->create.swapchain = &chain->swapChain;
    chain->create.hwnd = window;
    chain->create.desc = &chain->desc;
    chain->create.dxgiFactory = factory;
    chain->create.gameQueue = queue;
    const ffxReturnCode_t result = g_ffx.CreateContext(&chain->context, &chain->create.header, nullptr);
    if (result != FFX_API_RETURN_OK || !chain->swapChain)
    {
        Report("the swap chain was not made", result);
        return E_FAIL;
    }

    FfxApiSwapchainFramePacingTuning pacing = Pacing;
    ffxConfigureDescFrameGenerationSwapChainKeyValueDX12 tuning{};
    tuning.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12;
    tuning.key = FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING;
    tuning.ptr = &pacing;
    // without it the pictures come as they should, and AMD's threads only cost more
    if (const ffxReturnCode_t refused = g_ffx.Configure(&chain->context, &tuning.header)) Report("the pacing was not set", refused);

    TakeVersion(chain->context, g_chainVersion);
    *out = chain->swapChain;                    // with the reference the creation gave; the context has its own
    g_chain = std::move(chain);
    return S_OK;
}

void DropChain()
{
    if (!g_chain) return;
    if (const ffxReturnCode_t result = g_ffx.DestroyContext(&g_chain->context, nullptr)) Report("the swap chain was not released", result);
    g_chain.reset();
}

uint32_t CreateFlags(const G64FgFormat& format)
{
    return (format.reversedDepth ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0u) |
           (format.hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0u) | G64_FRAMEGEN_EXTRA_FLAGS;
}

bool MakeContext(const G64FgFormat* format)
{
    auto generator = std::make_unique<Generator>();
    generator->version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    generator->version.version = FFX_FRAMEGENERATION_VERSION;
    generator->backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    generator->backend.header.pNext = &generator->version.header;
    generator->backend.device = g_device;
    generator->create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    generator->create.header.pNext = &generator->backend.header;
    generator->create.flags = CreateFlags(*format);
    generator->create.displaySize = generator->create.maxRenderSize = { format->width, format->height };
    generator->create.backBufferFormat = ffxApiGetSurfaceFormatDX12(format->swapFormat);
    const ffxReturnCode_t result = g_ffx.CreateContext(&generator->context, &generator->create.header, nullptr);
    if (result != FFX_API_RETURN_OK)
    {
        Report("the generator was not made", result);
        return false;
    }

    g_messages = 0;
    ffxConfigureDescGlobalDebug messages{};
    messages.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
    messages.effectId = FFX_API_EFFECT_ID_FRAMEGENERATION;
    messages.fpMessage = Message;
    messages.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
    g_ffx.Configure(&generator->context, &messages.header);     // only AMD's words for the log hang on it

    TakeVersion(generator->context, g_generatorVersion);
    char text[160];
    snprintf(text, sizeof text, "%s, for %ux%u%s", g_versions, format->width, format->height, format->hdr ? " in HDR" : "");
    Log(text);
    g_frame = {};
    g_generator = std::move(generator);
    return true;
}

void DropContext()
{
    if (!g_generator) return;
    if (const ffxReturnCode_t result = g_ffx.DestroyContext(&g_generator->context, nullptr)) Report("the generator was not released", result);
    g_generator.reset();
    g_frame = {};
}

// Called by AMD's Present, on the thread that presents. Present shows the picture that numGeneratedFrames counts whether or not
// it was made, and ignores an error returned here as far as that goes, so a frame without one says 0 and no error.
ffxReturnCode_t Generate(ffxDispatchDescFrameGeneration* params, void*)
{
    if (g_frame.mode != G64FgMode::Generate || g_frame.prepared != params->frameID)
    {
        params->numGeneratedFrames = 0;
        return FFX_API_RETURN_OK;
    }
    params->reset = params->reset || g_frame.reset || params->frameID != g_frame.generated + 1;
    auto* const list = static_cast<ID3D12GraphicsCommandList*>(params->commandList);
    g_host.generating(g_host.owner, list, true);
    const ffxReturnCode_t result = g_ffx.Dispatch(&g_generator->context, &params->header);
    g_host.generating(g_host.owner, list, false);
    if (result == FFX_API_RETURN_OK) g_frame.generated = params->frameID;
    else
    {
        Report("a picture was not generated", result);
        params->numGeneratedFrames = 0;
        g_frame.failed = true;
    }
    return FFX_API_RETURN_OK;
}

bool Configure(const G64FgFrame* frame)
{
    if (!g_generator) return frame->mode == G64FgMode::Off;
    const bool off = frame->mode == G64FgMode::Off;
    if (off && g_frame.mode == G64FgMode::Off) return true;

    const bool failedBefore = std::exchange(g_frame.failed, false);
    const bool generate = frame->mode == G64FgMode::Generate && !failedBefore;
    ffxConfigureDescFrameGeneration configure{};
    configure.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    configure.swapChain = g_chain->swapChain;
    configure.frameGenerationCallback = off ? nullptr : Generate;
    configure.frameGenerationEnabled = !off;
    configure.HUDLessColor = ffxApiGetResourceDX12(generate ? frame->hudless : nullptr, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    configure.frameID = frame->id;
    const ffxReturnCode_t result = g_ffx.Configure(&g_generator->context, &configure.header);
    if (result != FFX_API_RETURN_OK) Report("a frame's settings were refused", result);

    const bool taken = result == FFX_API_RETURN_OK;
    g_frame.mode = G64FgMode::Hold;
    if (taken && off) g_frame.mode = G64FgMode::Off;
    if (taken && generate) g_frame.mode = G64FgMode::Generate;
    g_frame.reset = frame->reset != 0;
    return taken && !failedBefore;
}

bool Prepare(const G64FgView* view, uint64_t id)
{
    ffxDispatchDescFrameGenerationPrepareV2 prepare{};
    prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prepare.frameID = id;
    prepare.commandList = view->list;
    prepare.renderSize = { view->renderWidth, view->renderHeight };
    prepare.jitterOffset = { view->jitterX, view->jitterY };
    // the motion is in texture coordinates; AMD takes pixels
    prepare.motionVectorScale = { float(view->renderWidth), float(view->renderHeight) };
    prepare.frameTimeDelta = std::clamp(view->frameMs, ShortestFrameMs, LongestFrameMs);
    prepare.reset = view->reset != 0;
    prepare.cameraNear = view->nearPlane;
    prepare.cameraFar = view->farPlane;
    prepare.cameraFovAngleVertical = view->verticalFov;
    prepare.viewSpaceToMetersFactor = MetersPerUnit;
    prepare.depth = ffxApiGetResourceDX12(view->depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    prepare.motionVectors = ffxApiGetResourceDX12(view->motion, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    std::copy(std::begin(view->eye), std::end(view->eye), prepare.cameraPosition);
    std::copy(std::begin(view->up), std::end(view->up), prepare.cameraUp);
    std::copy(std::begin(view->right), std::end(view->right), prepare.cameraRight);
    std::copy(std::begin(view->forward), std::end(view->forward), prepare.cameraForward);
    const ffxReturnCode_t result = g_ffx.Dispatch(&g_generator->context, &prepare.header);
    if (result != FFX_API_RETURN_OK)
    {
        Report("a frame's depth and motion were refused", result);
        return false;
    }
    g_frame.prepared = id;
    return true;
}

void WaitForPresents()
{
    if (!g_chain) return;
    ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait{};
    wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
    if (const ffxReturnCode_t result = g_ffx.Dispatch(&g_chain->context, &wait.header)) Report("waiting for the pictures failed", result);
}

uint64_t Memory(const G64FgFormat* format)
{
    const FfxApiDimensions2D size{ format->width, format->height };
    const uint32_t surface = ffxApiGetSurfaceFormatDX12(format->swapFormat);
    FfxApiEffectMemoryUsage generator{}, chain{};
    ffxQueryDescFrameGenerationGetGPUMemoryUsageV2 ofGenerator{};
    ofGenerator.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2;
    ofGenerator.device = g_device;
    ofGenerator.maxRenderSize = ofGenerator.displaySize = size;
    ofGenerator.createFlags = CreateFlags(*format);
    ofGenerator.backBufferFormat = ofGenerator.hudlessBackBufferFormat = surface;
    ofGenerator.gpuMemoryUsageFrameGeneration = &generator;
    ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageDX12V2 ofChain{};
    ofChain.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12_V2;
    ofChain.device = g_device;
    ofChain.displaySize = size;
    ofChain.backBufferFormat = surface;
    ofChain.backBufferCount = ChainBuffers;
    ofChain.gpuMemoryUsageFrameGenerationSwapchain = &chain;
    if (g_ffx.Query(nullptr, &ofGenerator.header) != FFX_API_RETURN_OK || g_ffx.Query(nullptr, &ofChain.header) != FFX_API_RETURN_OK) return 0;
    return generator.totalUsageInBytes + chain.totalUsageInBytes;
}

const char* Versions() { return g_versions; }

void Stop() { g_device = nullptr; }

constexpr G64FgModuleApi Module{ G64FgModuleVersion, Start, MakeChain, DropChain, MakeContext, DropContext,
                                 Configure, Prepare, WaitForPresents, Memory, Versions, Stop };
}  // namespace

extern "C" const G64FgModuleApi* G64FrameGenGetModule()
{
    return &Module;
}
