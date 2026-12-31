// Offline test of steamprogress.h against the installed client.dll, engine.dll, steam_api64.dll and steamclient64.dll.
//
// The DLLs are mapped without running their start code. The game's own function (client.dll E4880) runs on a fake download manager,
// menu and Steam: before the patch, with it and after removal. The fake Steam takes a set time to answer, so that the frames can be
// timed. Nothing here talks to a real Steam client.
//
// The files read ahead of a mount are checked on an addon file made here and on the Workshop files installed on this computer.
#include "steamprogress.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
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
std::atomic<uint32_t> g_itemState;
std::atomic<int> g_stateAsked;
std::string g_itemFolder;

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
    api.itemState = [](void* ugc, uint64_t) -> uint32_t
    {
        Check(ugc == &g_ourUgc, "the worker asks over its own pipe");
        g_stateAsked++;
        return g_itemState;
    };
    api.installInfo = [](void*, uint64_t, uint64_t*, char* folder, uint32_t folderSize, uint32_t*)
    {
        return !strcpy_s(folder, folderSize, g_itemFolder.c_str());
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

// ---- the files read ahead ---------------------------------------------------------------------------------------------

namespace fs = std::filesystem;

struct AddonEntry
{
    std::string name, content;
};

template <class T> void Append(std::string& to, T value) { to.append(reinterpret_cast<const char*>(&value), sizeof value); }

std::string AddonFile(const std::vector<AddonEntry>& entries)
{
    std::string file = "GMAD\x03";
    Append(file, uint64_t{76561197960265728});
    Append(file, uint64_t{1700000000});
    file += '\0';
    file.append("title\0description\0author\0", 25);
    Append(file, int32_t{1});
    uint32_t number = 0;
    for (const AddonEntry& entry : entries)
    {
        Append(file, ++number);
        file.append(entry.name.c_str(), entry.name.size() + 1);
        Append(file, uint64_t{entry.content.size()});
        Append(file, uint32_t{0});
    }
    Append(file, uint32_t{0});
    for (const AddonEntry& entry : entries) file += entry.content;
    return file;
}

const std::vector<AddonEntry> Entries = {
    { "lua/autorun/a.lua", "print(1)" }, { "models/a.mdl", std::string(700000, 'm') }, { "models/a.vvd", std::string(5000, 'v') },
    { "models/A.PHY", std::string(300, 'p') }, { "models/empty.mdl", "" }, { "mdl", "x" }, { "materials/a.vmt", "" },
};
constexpr uint64_t ModelBytes = 700300;

void TestTable()
{
    using namespace addonahead;
    const std::string file = AddonFile(Entries);
    const auto models = ModelRanges(file.data(), file.size());
    bool right = models && models->size() == 3 && models->at(2).size == 0;
    for (size_t i = 0; right && i < 2; i++) right = file.substr(models->at(i).offset, models->at(i).size) == Entries[i ? 3 : 1].content;
    Check(right, "the model files of an addon are found where they are");
    const size_t tableSize = file.size() - 705309;   // without the contents
    bool cut = true;
    for (size_t size = 4; size < tableSize; size++) cut = cut && !ModelRanges(file.data(), size);
    Check(cut && ModelRanges(file.data(), tableSize), "a table that goes on is not taken for a whole one");
    Check(ModelRanges("PK\x03\x04 something else", 20)->empty(), "a file of another kind has none");

    size_t files = 0, modelFiles = 0, wrong = 0;
    std::error_code none;
    for (const auto& entry : fs::recursive_directory_iterator(L"C:\\Program Files (x86)\\Steam\\steamapps\\workshop\\content\\4000", none))
    {
        if (entry.path().extension() != L".gma") continue;
        std::ifstream addon(entry.path(), std::ios::binary);
        std::string start(static_cast<size_t>((std::min<uint64_t>)(entry.file_size(), LargestTable)), '\0');
        addon.read(start.data(), start.size());
        files++;
        const auto installed = ModelRanges(start.data(), start.size());
        wrong += !installed;
        for (const Range& range : installed.value_or(std::vector<Range>()))
        {
            wrong += range.offset + range.size > entry.file_size();
            char magic[4] = {};
            addon.seekg(range.offset);
            addon.read(magic, sizeof magic);
            modelFiles += !memcmp(magic, "IDST", 4);
        }
    }
    Check(!wrong, "the tables of the installed Workshop files are read to their end");
    std::printf("read ahead: %zu installed addon files hold %zu .mdl files where their tables say\n", files, modelFiles);
}

// Every item queued is looked at once, on the worker, and its models are read only when Steam says that the files stay.
void TestReadAhead(unsigned char* client, const fs::path& folder)
{
    using namespace steamprogress;
    std::ofstream(folder / "addon.gma", std::ios::binary) << AddonFile(Entries);
    g_itemFolder = folder.string();
    QueuedItem items[] = { { 11, 5001 }, { 12, 5002 }, { 13, 5001 } };
    DownloadQueue manager = { items, 3, 0, 0, {}, 77 };
    // An item is at work, so the shipped function leaves the queue alone.
    constexpr size_t AtWork = 0x20;
    enginepatch::At<const void*>(&manager, AtWork) = items;
    enginepatch::WriteCode(client + RvaLuaState, &manager.luaState, sizeof manager.luaState);
    const auto takeNext = reinterpret_cast<void (*)(DownloadQueue*)>(client + TakeNextSite.rva);
    const auto queue = [&](int32_t count, int expectedAsked)
    {
        manager.count = count;
        const auto start = GetTickCount64();
        takeNext(&manager);
        const bool quick = GetTickCount64() - start < 60;
        for (int wait = 0; wait < 200 && g_stateAsked < expectedAsked; wait++) Sleep(10);
        Sleep(100);
        return quick && g_stateAsked == expectedAsked;
    };
    g_report.itemsQueued = g_report.filesRead = g_report.bytesRead = 0;
    g_itemState = Installed;
    Check(queue(0, 0), "an empty queue asks nothing");
    Check(queue(3, 2) && g_report.itemsQueued == 2 && g_report.filesRead == 2, "every item is read once, at the first time it is queued");
    Check(g_report.bytesRead > 2 * ModelBytes && g_report.bytesRead < 2 * (ModelBytes + addonahead::FirstWindow + 1), "the table and the model files are read");
    Check(queue(3, 2), "and not again");
    int asked = 2;
    for (const uint32_t state : { 0u, uint32_t(Installed | NeedsUpdate), uint32_t(Installed | Downloading), uint32_t(Installed | DownloadPending), uint32_t(NeedsUpdate) })
    {
        g_itemState = state;
        items[0].item += 100;
        Check(queue(1, ++asked) && g_report.filesRead == 2, "the files of an item that Steam may replace are left alone");
    }

    // A file being read does not stand in the way of Steam replacing it.
    const fs::path file = folder / "replaced.gma", other = folder / "new.gma";
    std::ofstream(file) << "old";
    std::ofstream(other) << "new";
    const addonahead::SharedFile open(file.wstring());
    const HANDLE writer = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    Check(open.IsOpen() && writer != INVALID_HANDLE_VALUE, "others can write a file that is being read");
    CloseHandle(writer);
    Check(DeleteFileW(file.c_str()) && MoveFileW(other.c_str(), file.c_str()), "or delete it and put another in its place");
}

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

    const fs::path folder = fs::temp_directory_path() / ("steamprogresstest-" + std::to_string(GetCurrentProcessId()));
    fs::create_directory(folder);
    TestReadAhead(client, folder);
    std::error_code ignored;   // a file left in the temp folder is no fault of the code tested
    fs::remove_all(folder, ignored);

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
    TestTable();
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
