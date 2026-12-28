// The progress of a Workshop download, asked for on a thread of its own (workshop_progress).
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
#pragma once
#include "engine/patch.h"
#include <atomic>
#include <type_traits>

namespace steamprogress
{
using namespace enginepatch;

constexpr FunctionSite DownloadFrameSite = { 0xE4880, 0x4AF, 0x50F8E41CB502FBC6 };
constexpr size_t RvaProgressCall = 0xE48B4;
constexpr unsigned char ProgressCall[7] = { 0x41, 0xFF, 0x92, 0x70, 0x02, 0x00, 0x00 };   // call [r10+270h], ISteamUGC::GetItemDownloadInfo
constexpr size_t StubSize = AbsoluteJumpSize;

constexpr DWORD PollMs = 100;          // while a download is shown
constexpr DWORD IdleMs = 1000;         // otherwise: Steam's callbacks for the pipe are taken and dropped
constexpr ULONGLONG AskedAgoMs = 1000; // not asked for this long: the download is over, its last answer no longer counts
constexpr DWORD StopWaitMs = 2000;

struct Progress
{
    uint64_t downloaded = 0, total = 0;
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
};
inline Report g_report;

class Worker
{
public:
    const char* Start(const SteamApi& api)   // game thread; nullptr when running
    {
        if (const char* why = pipe_.Open(api)) return why;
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

private:
    [[noreturn]] void Run()
    {
        AcquireSRWLockExclusive(&lock_);
        while (!stopping_)
        {
            const bool shown = item_ && GetTickCount64() - askedAt_ <= AskedAgoMs;
            const uint64_t item = item_, download = download_;
            ReleaseSRWLockExclusive(&lock_);
            const Progress progress = shown ? Poll(item) : Progress{};
            pipe_.DropCallbacks();
            AcquireSRWLockExclusive(&lock_);
            if (shown && download == download_) newest_ = progress;
            if (!stopping_ && download == download_) SleepConditionVariableSRW(&wake_, &lock_, shown ? PollMs : IdleMs, 0);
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
    HANDLE thread_ = nullptr;
    HMODULE self_ = nullptr, steamApi_ = nullptr, steamClient_ = nullptr;

    SRWLOCK lock_ = SRWLOCK_INIT;   // guards what follows; never held during a Steam call
    CONDITION_VARIABLE wake_ = CONDITION_VARIABLE_INIT;
    uint64_t item_ = 0;
    uint64_t download_ = 0;         // counts the downloads shown, so that a late answer is not taken for the next one
    ULONGLONG askedAt_ = 0;
    Progress newest_;
    bool stopping_ = false;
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

// Game thread, after CheckSite.
inline const char* Hook(unsigned char* client, unsigned char* engine, unsigned char* stub, const SteamApi& api)   // nullptr when patched
{
    if (!g_worker) g_worker = new Worker;
    if (const char* why = g_worker->Start(api)) return why;
    g_steamShutdown = api.shutdown;
    WriteAbsoluteJump(stub, reinterpret_cast<const void*>(&AnswerProgress));
    const CallToStub patched = PatchedCall(client, stub);
    if (SwapShutdownImport(engine, api.shutdown, &ShutdownWithOurPipe) == Restore::Done)
    {
        if (WriteCode(client + RvaProgressCall, patched.bytes, sizeof patched.bytes)) return nullptr;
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
    const char* shutdown = RestoreWhy(SwapShutdownImport(engine, &ShutdownWithOurPipe, g_steamShutdown),
                                      "the engine's Steam shutdown was redirected by another module since");
    const char* pipe = g_worker->Stop() ? nullptr : "Steam did not answer, its pipe stays open";
    return call ? call : shutdown ? shutdown : pipe;
}
}
