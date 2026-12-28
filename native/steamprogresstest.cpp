// Offline test of steamprogress.h against the installed client.dll, engine.dll, steam_api64.dll and steamclient64.dll.
//
// The DLLs are mapped without running their start code. The game's own function (client.dll E4880) runs on a fake download manager,
// menu and Steam: before the patch, with it and after removal. The fake Steam takes a set time to answer, so that the frames can be
// timed. Nothing here talks to a real Steam client.
#include "steamprogress.h"
#include <cstdio>
#include <string>

namespace
{
int g_failures;
void Check(bool ok, const char* what)
{
    if (ok) return;
    std::printf("  FAIL: %s\n", what);
    g_failures++;
}

unsigned char* MapDll(const wchar_t* path)
{
    return reinterpret_cast<unsigned char*>(LoadLibraryExW(path, nullptr, DONT_RESOLVE_DLL_REFERENCES));
}

// ---- Steam ------------------------------------------------------------------------------------------------------------

constexpr int32_t OurPipe = 7, OurUser = 3;
std::atomic<DWORD> g_answerMs;
std::atomic<uint64_t> g_downloaded, g_total;
std::atomic<int> g_openPipes, g_openUsers, g_workerCalls, g_gameCalls, g_callbacksWaiting, g_callbacksHeld;
std::atomic<bool> g_shutDown, g_pipeOpenAtShutdown;
bool g_refuseUgc;
int g_steamClient, g_ourUgc;

steamprogress::SteamApi FakeSteam()
{
    steamprogress::SteamApi api{};
    api.shutdown = [] { g_shutDown = true; g_pipeOpenAtShutdown = g_openPipes != 0; };
    api.gamePipe = []() -> int32_t { return 1; };
    api.createInterface = [](const char* version) -> void* { return strcmp(version, "SteamClient023") ? nullptr : &g_steamClient; };
    api.createPipe = [](void*) -> int32_t { g_openPipes++; return OurPipe; };
    api.releasePipe = [](void*, int32_t pipe) { Check(!g_openUsers && pipe == OurPipe, "the user is released before the pipe"); g_openPipes--; return true; };
    api.connectUser = [](void*, int32_t) -> int32_t { g_openUsers++; return OurUser; };
    api.releaseUser = [](void*, int32_t pipe, int32_t user) { Check(pipe == OurPipe && user == OurUser, "our own user is released"); g_openUsers--; };
    api.ugcInterface = [](void*, int32_t, int32_t, const char*) -> void* { return g_refuseUgc ? nullptr : &g_ourUgc; };
    api.downloadInfo = [](void* ugc, uint64_t item, uint64_t* downloaded, uint64_t* total)
    {
        Check(ugc == &g_ourUgc, "the worker asks over its own pipe");
        g_workerCalls++;
        // The answer belongs to the item asked for: its total is the item's number on top of the common one.
        const uint64_t answerDownloaded = g_downloaded, answerTotal = g_total ? g_total + item : 0;
        Sleep(g_answerMs);
        *downloaded = answerDownloaded;
        *total = answerTotal;
        return answerTotal != 0;
    };
    api.nextCallback = [](int32_t pipe, steamprogress::CallbackMessage*)
    {
        Check(pipe == OurPipe && !g_callbacksHeld, "a callback is freed before the next one is taken");
        if (g_callbacksWaiting <= 0) return false;
        g_callbacksWaiting--;
        g_callbacksHeld++;
        return true;
    };
    api.freeCallback = [](int32_t) { g_callbacksHeld--; };
    return api;
}

// ---- the game ---------------------------------------------------------------------------------------------------------

constexpr size_t RvaClientInterface = 0x9547F0, RvaEngineInterface = 0xA8DDD0;
constexpr size_t ManagerFile = 0x2660, ManagerItem = 0x26B0;

struct FakeObject
{
    void* vtable[0x400 / sizeof(void*)]{};
    void** self = vtable;
    void Set(size_t offset, const void* function) { vtable[offset / sizeof(void*)] = const_cast<void*>(function); }
};

struct Shown
{
    int calls = 0;
    uint64_t item = 0;
    uint32_t downloaded = 0, total = 0;
} g_shown;

FakeObject g_steamContext, g_gameUgc, g_engineInterface, g_menuSystem, g_menuProgress;

template <FakeObject& Object>
void* ReturnObject(void*) { return &Object.self; }

bool GameDownloadInfo(void* ugc, uint64_t item, uint64_t* downloaded, uint64_t* total)
{
    Check(ugc == &g_gameUgc.self, "the game asks its own interface");
    g_gameCalls++;
    Sleep(g_answerMs);
    *downloaded = g_downloaded;
    *total = g_total ? g_total + item : 0;
    return *total != 0;
}

void ShowProgress(void*, uint64_t item, uint32_t image, const char*, uint32_t downloaded, uint32_t total)
{
    Check(image == 0, "the image number is the game's");
    g_shown.calls++;
    g_shown.item = item;
    g_shown.downloaded = downloaded;
    g_shown.total = total;
}

class DownloadManager
{
public:
    explicit DownloadManager(unsigned char* client) : client_(client)
    {
        g_steamContext.Set(0x78, reinterpret_cast<const void*>(&ReturnObject<g_gameUgc>));
        g_gameUgc.Set(0x270, reinterpret_cast<const void*>(&GameDownloadInfo));
        g_engineInterface.Set(0x390, reinterpret_cast<const void*>(&ReturnObject<g_menuSystem>));
        g_menuSystem.Set(0x58, reinterpret_cast<const void*>(&ReturnObject<g_menuProgress>));
        g_menuProgress.Set(0x20, reinterpret_cast<const void*>(&ShowProgress));
        const void* steam = &g_steamContext.self;
        const void* engine = &g_engineInterface.self;
        enginepatch::WriteCode(client + RvaClientInterface, &steam, sizeof steam);
        enginepatch::WriteCode(client + RvaEngineInterface, &engine, sizeof engine);
    }

    // One frame of the download; returns its time in milliseconds.
    ULONGLONG Frame(uint64_t item)
    {
        memcpy(bytes_ + ManagerItem, &item, sizeof item);   // ManagerFile stays null: no file is being unpacked
        const ULONGLONG start = GetTickCount64();
        reinterpret_cast<void (*)(void*)>(client_ + steamprogress::DownloadFrameSite.rva)(bytes_);
        return GetTickCount64() - start;
    }

    // Frames until the item's progress is shown.
    bool FrameUntilShown(uint64_t item, DWORD withinMs)
    {
        g_shown = {};
        for (const ULONGLONG start = GetTickCount64(); !g_shown.calls && GetTickCount64() - start < withinMs; Sleep(5)) Frame(item);
        return g_shown.calls != 0;
    }

private:
    unsigned char* client_;
    alignas(8) unsigned char bytes_[0x2700]{};
};

void TestProgress(unsigned char* client, unsigned char* engine)
{
    using namespace steamprogress;
    constexpr uint64_t FirstItem = 104603291, SecondItem = 104691717;
    constexpr DWORD SlowMs = 300;
    constexpr ULONGLONG QuickFrameMs = 60;   // far below SlowMs, far above the tick of GetTickCount64
    const SteamApi api = FakeSteam();

    Check(CheckSite(client, engine, api.shutdown) != nullptr, "an engine whose import leads elsewhere is not patched");
    enginepatch::WriteCode(engine + RvaShutdownImport, &api.shutdown, sizeof api.shutdown);
    if (const char* why = CheckSite(client, engine, api.shutdown)) { Check(false, why); return; }

    DownloadManager manager(client);
    g_downloaded = 500;
    g_total = 1000;
    g_answerMs = SlowMs;
    Check(manager.Frame(FirstItem) >= SlowMs - 20 && g_gameCalls == 1, "stock: the frame waits for Steam");
    Check(g_shown.calls == 1 && g_shown.item == FirstItem && g_shown.downloaded == 500 && g_shown.total == 1000 + FirstItem, "stock: the figures are shown");

    unsigned char* stub = enginepatch::AllocateNear(client, StubSize);
    g_refuseUgc = true;
    Check(Hook(client, engine, stub, api) != nullptr && !g_openPipes && !g_openUsers, "without a Workshop interface the pipe is closed again");
    Check(!CheckSite(client, engine, api.shutdown), "and nothing was patched");
    g_refuseUgc = false;
    Check(!Hook(client, engine, stub, api), "the download manager could not be patched");
    Check(CheckSite(client, engine, api.shutdown) != nullptr, "a patched client.dll must not be patched again");

    g_shown = {};
    g_gameCalls = 0;
    Check(manager.Frame(FirstItem) < QuickFrameMs && !g_shown.calls, "nothing is shown and nothing waited for before the first answer");
    Check(manager.FrameUntilShown(FirstItem, 3000), "the first answer is shown");
    Check(g_shown.item == FirstItem && g_shown.downloaded == 500 && g_shown.total == 1000 + FirstItem, "with Steam's figures");
    g_downloaded = 700;
    ULONGLONG worst = 0;
    const int before = g_workerCalls;
    g_shown = {};
    for (int frame = 0; frame < 100; frame++)
    {
        const ULONGLONG took = manager.Frame(FirstItem);
        if (took > worst) worst = took;
        Sleep(10);
    }
    Check(worst < QuickFrameMs, "no frame waits for Steam");
    Check(g_shown.calls == 100 && g_shown.downloaded == 700, "every frame shows the progress, and the newest");
    Check(g_workerCalls - before <= 5, "Steam is asked at most once per interval and answer");
    std::printf("progress: Steam takes %lu ms, the slowest of 100 frames took %llu ms\n", SlowMs, worst);

    // The answer to the last question about the first item arrives while the second one is shown.
    g_shown = {};
    manager.Frame(SecondItem);
    Check(!g_shown.calls, "another item does not show the last one's progress");
    Check(manager.FrameUntilShown(SecondItem, 3000) && g_shown.total == 1000 + SecondItem, "a late answer is not taken for the next item");

    g_total = 0;
    Sleep(PollMs);
    for (const ULONGLONG start = GetTickCount64(); GetTickCount64() - start < 1500; Sleep(10)) manager.Frame(SecondItem);
    g_shown = {};
    manager.Frame(SecondItem);
    Check(!g_shown.calls, "nothing is shown when Steam has no figures");

    // The download ends: Steam is no longer asked, but its callbacks are still taken. The same item later starts anew.
    g_total = 1000;
    Check(manager.FrameUntilShown(SecondItem, 3000), "the figures come back");
    Sleep(static_cast<DWORD>(AskedAgoMs) + SlowMs + 2 * PollMs);
    const int atEnd = g_workerCalls;
    g_callbacksWaiting = 5;
    Sleep(IdleMs + 500);
    Check(g_workerCalls == atEnd, "Steam is not asked without a download");
    Check(!g_callbacksWaiting && !g_callbacksHeld, "waiting callbacks are taken and freed");
    g_shown = {};
    manager.Frame(SecondItem);
    Check(!g_shown.calls, "an old answer is not shown for a download that starts again");
    Check(!g_gameCalls, "the game's own interface was not asked");

    // The engine shuts Steam down: our pipe closes first, and the call is the game's own again.
    reinterpret_cast<ShutdownFn*>(engine + RvaShutdownImport)[0]();
    Check(g_shutDown && !g_pipeOpenAtShutdown && !g_openPipes && !g_openUsers, "our pipe is closed before Steam is shut down");
    g_answerMs = 0;
    g_shown = {};
    manager.Frame(SecondItem);
    Check(g_gameCalls == 1 && g_shown.calls == 1, "after that the game's own call is made");

    Check(!Unhook(client, engine, stub) && !CheckSite(client, engine, api.shutdown), "removal restores both modules");

    Check(!Hook(client, engine, stub, api) && manager.FrameUntilShown(FirstItem, 3000), "it can be installed again");
    Check(!Unhook(client, engine, stub) && !g_openPipes && !g_openUsers, "removal closes the pipe");
    Check(!CheckSite(client, engine, api.shutdown), "the functions are the known build's again");
}
}

int main()
{
    const std::wstring steam = L"C:\\Program Files (x86)\\Steam\\", game = steam + L"steamapps\\common\\GarrysMod\\";
    unsigned char* client = MapDll((game + L"garrysmod\\bin\\win64\\client.dll").c_str());
    unsigned char* engine = MapDll((game + L"bin\\win64\\engine.dll").c_str());
    Check(client && engine, "the game's DLLs could not be mapped");
    if (client && engine) TestProgress(client, engine);

    Check(MapDll((game + L"bin\\win64\\steam_api64.dll").c_str()) && MapDll((steam + L"steamclient64.dll").c_str()), "Steam's DLLs could not be mapped");
    steamprogress::SteamApi api{};
    const char* why = steamprogress::BindSteamApi(api);
    Check(!why, why ? why : "");
    // mov rax, [rcx]; jmp [rax+C8h]: the Workshop interface's slot in SteamClient023. Another slot would need another version.
    constexpr unsigned char UgcSlotJump[] = { 0x48, 0x8B, 0x01, 0x48, 0xFF, 0xA0, 0xC8, 0x00, 0x00, 0x00 };
    Check(!why && !memcmp(reinterpret_cast<const void*>(api.ugcInterface), UgcSlotJump, sizeof UgcSlotJump), "Steam's functions use the slots of SteamClient023");

    std::printf(g_failures ? "steam progress: FAILED (%d)\n" : "steam progress: PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
