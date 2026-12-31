// The Workshop downloads of a server's addons: what the game thread would wait for is done on a thread of its own (workshop_progress).
//
// While a server's addon downloads, the client's download manager (client.dll E4880, once a frame) asks Steam how far it is.
// GetItemDownloadInfo is a message to the Steam client and waits for its answer: usually microseconds, 200 to 680 ms while Steam
// is busy with the download. The answer only goes to the menu's progress panel (menusystem.dll 45290, the menu state's hook
// WorkshopDownloadProgress); the client state's Lua never sees it.
//
// Steam answers every pipe separately: steamclient64.dll keeps one lock, one event and one callback list per pipe, and a caller
// holds its pipe's lock until the answer is there. So a second thread on the game's pipe would still stop the game thread, and the
// worker here has a pipe of its own. The table of pipes is not locked: the pipe is made and closed on the game thread, as the
// game does with its own.
//
// The one call in E4880 comes here and gets the newest answer at once. Until there is one for the item, the total is 0, which the
// game takes as "nothing to show yet". The download, its query and its callbacks are not touched.
//
// The second wait is for the addon's file. steamworks.DownloadUGC puts an item into the manager's queue; the manager takes one at a
// time, asks Steam for its details (a trip to Steam's servers) and, when the item is installed, opens the file and calls the script
// back, which mounts it. The first open of such a file takes milliseconds. So the worker reads the start of the files of all queued
// items as soon as they are queued (addonahead.h), and the game's own open and reads, in their old place, find that done. Only files
// of items Steam calls installed, with no update waiting or running, are touched: Steam has no reason to replace those.
#pragma once
#include "addonahead.h"
#include "engine/detour.h"
#include <atomic>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <vector>

namespace steamprogress
{
using namespace enginepatch;

constexpr FunctionSite DownloadFrameSite = { 0xE4880, 0x4AF, 0x50F8E41CB502FBC6 };
constexpr size_t RvaProgressCall = 0xE48B4;
constexpr unsigned char ProgressCall[7] = { 0x41, 0xFF, 0x92, 0x70, 0x02, 0x00, 0x00 };   // call [r10+270h], ISteamUGC::GetItemDownloadInfo
constexpr size_t StubSize = AbsoluteJumpSize;
constexpr FunctionSite TakeNextSite = { 0xE4040, 0x172, 0x851bb3af6ec02051ull };   // takes the next item from the queue, if none is at work
constexpr size_t TakeNextMoved = 6;             // mov [rsp+10h], rbx; push rdi
constexpr size_t RvaLuaState = 0x8F96B8;        // how often the client's Lua was started

constexpr DWORD PollMs = 100;          // while a download is shown
constexpr DWORD IdleMs = 1000;         // otherwise: Steam's callbacks for the pipe are taken and dropped
constexpr ULONGLONG AskedAgoMs = 1000; // not asked for this long: the download is over, its last answer no longer counts
constexpr DWORD StopWaitMs = 2000;

struct Progress
{
    uint64_t downloaded = 0, total = 0;
};

// The start of the client's download manager.
struct QueuedItem
{
    int32_t callback;   // the script's function, a Lua reference
    uint64_t item;
};
struct DownloadQueue
{
    const QueuedItem* items;
    int32_t capacity, growBy;
    int32_t count;
    char rest[0x14];
    int32_t luaState;   // the Lua the items were asked for by
};
static_assert(sizeof(QueuedItem) == 16 && offsetof(DownloadQueue, count) == 0x10 && offsetof(DownloadQueue, luaState) == 0x28);

// EItemState of isteamugc.h.
enum ItemState : uint32_t
{
    LegacyItem = 2,
    Installed = 4,
    NeedsUpdate = 8,
    Downloading = 16,
    DownloadPending = 32,
};

// CallbackMsg_t of steam_api_common.h on x64.
struct CallbackMessage
{
    int32_t user, callback;
    void* parameter;
    int32_t parameterSize;
};

struct SteamApi
{
    void (*shutdown)();
    int32_t (*gamePipe)();
    void* (*createInterface)(const char* version);
    int32_t (*createPipe)(void* client);
    bool (*releasePipe)(void* client, int32_t pipe);
    int32_t (*connectUser)(void* client, int32_t pipe);
    void (*releaseUser)(void* client, int32_t pipe, int32_t user);
    void* (*ugcInterface)(void* client, int32_t user, int32_t pipe, const char* version);
    bool (*downloadInfo)(void* ugc, uint64_t item, uint64_t* downloaded, uint64_t* total);
    uint32_t (*itemState)(void* ugc, uint64_t item);
    bool (*installInfo)(void* ugc, uint64_t item, uint64_t* size, char* folder, uint32_t folderSize, uint32_t* updated);
    bool (*nextCallback)(int32_t pipe, CallbackMessage* message);
    void (*freeCallback)(int32_t pipe);
};

inline const char* BindSteamApi(SteamApi& api)   // nullptr: everything found
{
    const HMODULE steamApi = GetModuleHandleW(L"steam_api64.dll"), steamClient = GetModuleHandleW(L"steamclient64.dll");
    if (!steamApi || !steamClient) return "Steam is not loaded";
    bool found = true;
    const auto bind = [&found](HMODULE module, const char* name, auto& function)
    {
        function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(module, name));
        found = found && function;
    };
    bind(steamApi, "SteamAPI_Shutdown", api.shutdown);
    bind(steamApi, "SteamAPI_GetHSteamPipe", api.gamePipe);
    bind(steamApi, "SteamInternal_CreateInterface", api.createInterface);
    bind(steamApi, "SteamAPI_ISteamClient_CreateSteamPipe", api.createPipe);
    bind(steamApi, "SteamAPI_ISteamClient_BReleaseSteamPipe", api.releasePipe);
    bind(steamApi, "SteamAPI_ISteamClient_ConnectToGlobalUser", api.connectUser);
    bind(steamApi, "SteamAPI_ISteamClient_ReleaseUser", api.releaseUser);
    bind(steamApi, "SteamAPI_ISteamClient_GetISteamUGC", api.ugcInterface);
    bind(steamApi, "SteamAPI_ISteamUGC_GetItemDownloadInfo", api.downloadInfo);
    bind(steamApi, "SteamAPI_ISteamUGC_GetItemState", api.itemState);
    bind(steamApi, "SteamAPI_ISteamUGC_GetItemInstallInfo", api.installInfo);
    bind(steamClient, "Steam_BGetCallback", api.nextCallback);
    bind(steamClient, "Steam_FreeLastCallback", api.freeCallback);
    return found ? nullptr : "a Steam export is missing";
}

// The version whose slots steam_api64.dll's SteamAPI_ISteamClient functions use. Its export SteamClient returns version 017, where
// the Workshop interface is in another slot.
constexpr const char* ClientVersion = "SteamClient023";

// A connection of our own to the Steam client. Open and Close: game thread.
class Pipe
{
public:
    const char* Open(const SteamApi& api)   // nullptr when connected
    {
        api_ = api;
        client_ = api_.createInterface(ClientVersion);
        if (!client_) return "Steam has no client interface of the known version";
        pipe_ = api_.createPipe(client_);
        if (!pipe_) return "Steam gave no pipe";
        user_ = api_.connectUser(client_, pipe_);
        ugc_ = user_ ? api_.ugcInterface(client_, user_, pipe_, "STEAMUGC_INTERFACE_VERSION021") : nullptr;
        if (ugc_) return nullptr;
        const char* why = user_ ? "Steam gave no Workshop interface" : "Steam gave no user";
        Close();
        return why;
    }

    void Close()
    {
        if (user_) api_.releaseUser(client_, pipe_, user_);
        if (pipe_) api_.releasePipe(client_, pipe_);
        user_ = pipe_ = 0;
        ugc_ = nullptr;
    }

    // Waits for the Steam client. The game ignores the call's result and looks at the total only, and so does this.
    Progress DownloadProgress(uint64_t item) const
    {
        Progress progress;
        api_.downloadInfo(ugc_, item, &progress.downloaded, &progress.total);
        return progress;
    }

    // Reads what a mount of the item will read first, when the item is installed and stays as it is.
    addonahead::Totals ReadAhead(uint64_t item, const std::wstring& modFolder, const std::atomic<bool>& stop) const
    {
        const uint32_t state = api_.itemState(ugc_, item);
        if ((state & (Installed | NeedsUpdate | Downloading | DownloadPending)) != Installed) return {};
        // An item of the old kind is one packed file; the game keeps it unpacked in its own folder.
        if (state & LegacyItem) return addonahead::ReadModels(modFolder + L"\\cache\\workshop\\" + std::to_wstring(item) + L".gma", stop);
        uint64_t size = 0;
        uint32_t updated = 0;
        char folder[1024] = {};
        wchar_t wideFolder[1024] = {};
        if (!api_.installInfo(ugc_, item, &size, folder, sizeof folder, &updated)) return {};
        if (!MultiByteToWideChar(CP_UTF8, 0, folder, -1, wideFolder, static_cast<int>(std::size(wideFolder)))) return {};
        return addonahead::ReadFolder(wideFolder, stop);
    }

    // Steam queues the user's callbacks for every pipe. The game takes its own copies from its own pipe.
    void DropCallbacks() const
    {
        CallbackMessage message;
        while (api_.nextCallback(pipe_, &message)) api_.freeCallback(pipe_);
    }

private:
    SteamApi api_{};
    void* client_ = nullptr;
    void* ugc_ = nullptr;
    int32_t pipe_ = 0, user_ = 0;
};

struct Report
{
    std::atomic<uint64_t> asked, polls, longestPollMs;
    std::atomic<uint64_t> itemsQueued, filesRead, bytesRead;
};
inline Report g_report;

class Worker
{
public:
    const char* Start(const SteamApi& api, const std::wstring& modFolder)   // game thread; nullptr when running
    {
        if (const char* why = pipe_.Open(api)) return why;
        modFolder_ = modFolder;
        stopping_ = false;
        // The thread keeps this module and Steam's loaded until it ends, also when Stop gave up waiting for it.
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<const wchar_t*>(&g_report), &self_))
        {
            GetModuleHandleExW(0, L"steam_api64.dll", &steamApi_);
            GetModuleHandleExW(0, L"steamclient64.dll", &steamClient_);
            thread_ = CreateThread(nullptr, 0, [](void* worker) -> DWORD { static_cast<Worker*>(worker)->Run(); }, this, 0, nullptr);
            if (thread_) return nullptr;
            ReleaseSteamModules();
            FreeLibrary(self_);
        }
        pipe_.Close();
        return "no thread";
    }

    // Game thread. False when Steam did not answer the thread's last question in time: the pipe then stays open.
    bool Stop()
    {
        if (!thread_) return true;
        AcquireSRWLockExclusive(&lock_);
        stopping_ = true;
        ReleaseSRWLockExclusive(&lock_);
        WakeConditionVariable(&wake_);
        const bool ended = WaitForSingleObject(thread_, StopWaitMs) == WAIT_OBJECT_0;
        CloseHandle(thread_);
        thread_ = nullptr;
        if (!ended) return false;
        pipe_.Close();
        ReleaseSteamModules();
        return true;
    }

    bool Running() const { return thread_ != nullptr; }

    // Game thread, once a frame while a download is shown. Never waits for Steam.
    Progress Newest(uint64_t item)
    {
        const ULONGLONG now = GetTickCount64();
        AcquireSRWLockExclusive(&lock_);
        const bool newDownload = item != item_ || now - askedAt_ > AskedAgoMs;
        if (newDownload)
        {
            item_ = item;
            download_++;
            newest_ = {};
        }
        askedAt_ = now;
        const Progress newest = newest_;
        ReleaseSRWLockExclusive(&lock_);
        if (newDownload) WakeConditionVariable(&wake_);
        return newest;
    }

    // Game thread. The files of items not seen before are read ahead.
    void ReadAhead(const DownloadQueue& queue)
    {
        AcquireSRWLockExclusive(&lock_);
        const size_t before = toRead_.size();
        for (int32_t i = 0; i < queue.count; i++)
            if (seen_.insert(queue.items[i].item).second) toRead_.push_back(queue.items[i].item);
        const size_t added = toRead_.size() - before;
        ReleaseSRWLockExclusive(&lock_);
        if (!added) return;
        g_report.itemsQueued += added;
        WakeConditionVariable(&wake_);
    }

private:
    [[noreturn]] void Run()
    {
        AcquireSRWLockExclusive(&lock_);
        while (!stopping_)
        {
            if (nextToRead_ < toRead_.size())
            {
                const uint64_t next = toRead_[nextToRead_++];
                ReleaseSRWLockExclusive(&lock_);
                const addonahead::Totals read = pipe_.ReadAhead(next, modFolder_, stopping_);
                g_report.filesRead += read.files;
                g_report.bytesRead += read.bytes;
                AcquireSRWLockExclusive(&lock_);
            }
            else
            {
                toRead_.clear();
                nextToRead_ = 0;
            }
            const bool shown = item_ && GetTickCount64() - askedAt_ <= AskedAgoMs;
            const uint64_t item = item_, download = download_;
            ReleaseSRWLockExclusive(&lock_);
            const Progress progress = shown ? Poll(item) : Progress{};
            pipe_.DropCallbacks();
            AcquireSRWLockExclusive(&lock_);
            if (shown && download == download_) newest_ = progress;
            if (!stopping_ && download == download_ && nextToRead_ == toRead_.size()) SleepConditionVariableSRW(&wake_, &lock_, shown ? PollMs : IdleMs, 0);
        }
        ReleaseSRWLockExclusive(&lock_);
        FreeLibraryAndExitThread(self_, 0);
    }

    Progress Poll(uint64_t item) const
    {
        const ULONGLONG start = GetTickCount64();
        const Progress progress = pipe_.DownloadProgress(item);
        const uint64_t tookMs = GetTickCount64() - start;
        g_report.polls++;
        if (tookMs > g_report.longestPollMs) g_report.longestPollMs = tookMs;
        return progress;
    }

    void ReleaseSteamModules()
    {
        if (steamClient_) FreeLibrary(steamClient_);
        if (steamApi_) FreeLibrary(steamApi_);
        steamClient_ = steamApi_ = nullptr;
    }

    Pipe pipe_;
    std::wstring modFolder_;        // written before the thread starts
    HANDLE thread_ = nullptr;
    HMODULE self_ = nullptr, steamApi_ = nullptr, steamClient_ = nullptr;

    SRWLOCK lock_ = SRWLOCK_INIT;   // guards what follows; never held during a Steam call
    CONDITION_VARIABLE wake_ = CONDITION_VARIABLE_INIT;
    uint64_t item_ = 0;
    uint64_t download_ = 0;         // counts the downloads shown, so that a late answer is not taken for the next one
    ULONGLONG askedAt_ = 0;
    Progress newest_;
    std::vector<uint64_t> toRead_;         // items whose files are read ahead, from nextToRead_ on
    size_t nextToRead_ = 0;
    std::unordered_set<uint64_t> seen_;    // items queued since the game started: Windows knows their files
    std::atomic<bool> stopping_ = false;   // also read without the lock, between two parts of a file
};

inline Worker* g_worker;   // lives until the process ends: the thread may outlast Stop

// In place of the call of ISteamUGC::GetItemDownloadInfo.
inline bool AnswerProgress(void* ugc, uint64_t item, uint64_t* downloaded, uint64_t* total)
{
    if (!g_worker->Running())   // Steam has been shut down, or is about to be
    {
        constexpr size_t GetItemDownloadInfoSlot = 0x270 / sizeof(void*);
        return reinterpret_cast<decltype(&AnswerProgress)>((*static_cast<void***>(ugc))[GetItemDownloadInfoSlot])(ugc, item, downloaded, total);
    }
    g_report.asked++;
    const Progress newest = g_worker->Newest(item);
    *downloaded = newest.downloaded;
    *total = newest.total;
    return newest.total != 0;
}

inline Detour g_takeNextPatch;
inline void (*g_shippedTakeNext)(DownloadQueue* queue);
inline const unsigned char* g_client;

// Before the client takes the next item from its queue: after a script queued one, and when one is done.
inline void TakeNext(DownloadQueue* queue)
{
    if (queue->luaState == At<int32_t>(g_client, RvaLuaState) && g_worker->Running()) g_worker->ReadAhead(*queue);
    g_shippedTakeNext(queue);
}

// The engine's import of SteamAPI_Shutdown. Our pipe closes first: with a pipe still open, Steam skips its own shutdown.
constexpr size_t RvaShutdownImport = 0x3987E8;
using ShutdownFn = decltype(SteamApi::shutdown);
inline ShutdownFn g_steamShutdown;

inline void ShutdownWithOurPipe()
{
    g_worker->Stop();
    g_steamShutdown();
}

inline Restore SwapShutdownImport(unsigned char* engine, ShutdownFn from, ShutdownFn to)
{
    return RestoreCode(engine + RvaShutdownImport, &from, &to, sizeof from);
}

inline size_t ImageSize(const unsigned char* module)
{
    return reinterpret_cast<const IMAGE_NT_HEADERS*>(module + reinterpret_cast<const IMAGE_DOS_HEADER*>(module)->e_lfanew)->OptionalHeader.SizeOfImage;
}

// nullptr: the known builds, not patched yet.
inline const char* CheckSite(const unsigned char* client, const unsigned char* engine, ShutdownFn steamShutdown)
{
    if (ImageSize(client) < DownloadFrameSite.rva + DownloadFrameSite.size || !MatchesBuild(client, DownloadFrameSite))
        return "the download manager differs from the known build (or is already patched)";
    if (!MatchesBuild(client, TakeNextSite)) return "the download queue differs from the known build (or is already patched)";
    if (ImageSize(engine) < RvaShutdownImport + sizeof steamShutdown || memcmp(engine + RvaShutdownImport, &steamShutdown, sizeof steamShutdown))
        return "the engine's Steam shutdown was not found";
    return nullptr;
}

struct CallToStub
{
    unsigned char bytes[sizeof ProgressCall];
};
inline CallToStub PatchedCall(const unsigned char* client, const unsigned char* stub)
{
    CallToStub patched = { { 0, 0, 0, 0, 0, 0x66, 0x90 } };   // the call, then a two-byte nop
    const Rel32Instruction call = Rel32(0xE8, client + RvaProgressCall, stub);
    memcpy(patched.bytes, call.bytes, sizeof call.bytes);
    return patched;
}

// The folder of the game's files: client.dll is in its bin\win64.
inline std::wstring ModFolderOf(const unsigned char* client)
{
    std::wstring path(1024, L'\0');
    path.resize(GetModuleFileNameW(reinterpret_cast<HMODULE>(const_cast<unsigned char*>(client)), path.data(), static_cast<DWORD>(path.size())));
    for (int parts = 0; parts < 3; parts++) path.resize(path.find_last_of(L"\\/") == std::wstring::npos ? 0 : path.find_last_of(L"\\/"));
    return path;
}

// Game thread, after CheckSite.
inline const char* Hook(unsigned char* client, unsigned char* engine, unsigned char* stub, const SteamApi& api)   // nullptr when patched
{
    if (!g_worker) g_worker = new Worker;
    if (const char* why = g_worker->Start(api, ModFolderOf(client))) return why;
    g_steamShutdown = api.shutdown;
    WriteAbsoluteJump(stub, reinterpret_cast<const void*>(&AnswerProgress));
    const CallToStub patched = PatchedCall(client, stub);
    if (SwapShutdownImport(engine, api.shutdown, &ShutdownWithOurPipe) == Restore::Done)
    {
        if (WriteCode(client + RvaProgressCall, patched.bytes, sizeof patched.bytes))
        {
            g_client = client;
            const char* const why = g_takeNextPatch.Install(client, TakeNextSite, TakeNextMoved, &TakeNext, g_shippedTakeNext);
            if (!why) return nullptr;
            RestoreCode(client + RvaProgressCall, patched.bytes, ProgressCall, sizeof ProgressCall);
        }
        SwapShutdownImport(engine, &ShutdownWithOurPipe, api.shutdown);
    }
    g_worker->Stop();
    return "a page could not be unprotected";
}

// Game thread, outside the download manager's call. Every step is tried; the first failure is returned.
inline const char* Unhook(unsigned char* client, unsigned char* engine, const unsigned char* stub)   // nullptr when restored
{
    const CallToStub patched = PatchedCall(client, stub);
    const char* call = RestoreWhy(RestoreCode(client + RvaProgressCall, patched.bytes, ProgressCall, sizeof ProgressCall),
                                  "the download manager was rewritten by another module since");
    const char* queue = g_takeNextPatch.Remove();
    const char* shutdown = RestoreWhy(SwapShutdownImport(engine, &ShutdownWithOurPipe, g_steamShutdown),
                                      "the engine's Steam shutdown was redirected by another module since");
    const char* pipe = g_worker->Stop() ? nullptr : "Steam did not answer, its pipe stays open";
    for (const char* why : { call, queue, shutdown, pipe })
        if (why) return why;
    return nullptr;
}
}
