// Spawn icons loaded over several frames (spawn_menu).
//
// A model icon panel loads its picture when it is first painted (client.dll 76740 calls 77C90): resources.dll opens
// materials/spawnicons/<model>.png, decodes it and makes a texture and a material, about 4 ms each when the file was not read
// before. The first frame of the spawn menu did this for every icon in view: 1.2 of the 1.9 s that frame took. Until a picture
// is there the panel draws nothing and asks again at its next paint, which is how the game's own loading queue (the console
// variable spawnicon_queue, off by default, up to 100 ms per frame) puts pictures off.
//
// The one call the paint makes with that queue off comes here. A frame loads icons until FrameBudgetMs is spent and always at
// least one that is ready. The files of the icons put off are read on worker threads meanwhile and the bytes thrown away:
// Windows and the virus scanner have then seen the file, and the game's own open and read, which stay as they are, are short.
// An icon whose file is still being read waits for it. With spawnicon_queue on, the game's queue is used and nothing comes here.
#pragma once
#include "engine/patch.h"
#include <atomic>
#include <deque>
#include <string>
#include <string_view>
#include <unordered_map>

namespace spawnicons
{
using namespace enginepatch;

constexpr FunctionSite PaintSite = { 0x76740, 0x40D, 0x1B5C64BF04176A69 };
constexpr FunctionSite LoadSite = { 0x77C90, 0x83, 0x3E8C7029AA817F83 };
constexpr size_t RvaLoadCall = 0x76844, RvaGlobals = 0x8818F8;
constexpr size_t PanelIconName = 0x248;             // std::string, relative to materials
constexpr size_t GlobalsFrameCount = 4;
constexpr size_t StubSize = AbsoluteJumpSize;

constexpr double FrameBudgetMs = 4.0;
constexpr double StaleFrameMs = 50.0;               // the frame counter stands still outside a map: time starts a new budget then
constexpr DWORD ReaderThreads = 4;

using LoadFn = void (*)(void* panel);

inline uint64_t Ticks() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return static_cast<uint64_t>(t.QuadPart); }
inline double TicksPerMs()
{
    static const double perMs = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart) / 1000.0; }();
    return perMs;
}

// Reads the files of icons that wait for their turn, so that they are in the Windows file cache.
class FileWarmer
{
public:
    enum class State { Unknown, Reading, Ready };

    bool Start(std::wstring materialsDirectory)
    {
        directory_ = std::move(materialsDirectory);
        pool_ = CreateThreadpool(nullptr);
        if (!pool_) return false;
        SetThreadpoolThreadMaximum(pool_, ReaderThreads);
        InitializeThreadpoolEnvironment(&environment_);
        SetThreadpoolCallbackPool(&environment_, pool_);
        work_ = CreateThreadpoolWork([](PTP_CALLBACK_INSTANCE, void* self, PTP_WORK) { static_cast<FileWarmer*>(self)->ReadNext(); },
                                     this, &environment_);
        if (work_) return true;
        Stop();
        return false;
    }

    // Reads in progress are finished, waiting ones dropped. No thread is in this module's code afterwards.
    void Stop()
    {
        if (work_)
        {
            WaitForThreadpoolWorkCallbacks(work_, TRUE);
            CloseThreadpoolWork(work_);
            work_ = nullptr;
        }
        if (pool_) CloseThreadpool(pool_);
        pool_ = nullptr;
        waiting_.clear();
        states_.clear();
    }

    State StateOf(const std::string& name)
    {
        AcquireSRWLockShared(&lock_);
        const auto it = states_.find(name);
        const State state = it == states_.end() ? State::Unknown : it->second;
        ReleaseSRWLockShared(&lock_);
        return state;
    }

    void Request(const std::string& name)
    {
        AcquireSRWLockExclusive(&lock_);
        const bool added = states_.emplace(name, State::Reading).second;
        if (added) waiting_.push_back(name);
        ReleaseSRWLockExclusive(&lock_);
        if (added) SubmitThreadpoolWork(work_);
    }

    void Forget(const std::string& name)
    {
        AcquireSRWLockExclusive(&lock_);
        states_.erase(name);
        ReleaseSRWLockExclusive(&lock_);
    }

    std::atomic<uint64_t> filesRead{ 0 }, readTicks{ 0 };

private:
    void ReadNext()
    {
        AcquireSRWLockExclusive(&lock_);
        const std::string name = std::move(waiting_.front());   // one callback per queued name
        waiting_.pop_front();
        ReleaseSRWLockExclusive(&lock_);

        const uint64_t start = Ticks();
        if (ReadThrough(name)) filesRead++;
        readTicks += Ticks() - start;

        AcquireSRWLockExclusive(&lock_);
        states_[name] = State::Ready;   // also without a loose file: the icon is in a pack, or missing and up to the game
        ReleaseSRWLockExclusive(&lock_);
    }

    bool ReadThrough(const std::string& name) const
    {
        wchar_t wideName[MAX_PATH];
        if (!MultiByteToWideChar(CP_ACP, 0, name.c_str(), -1, wideName, MAX_PATH)) return false;
        const HANDLE file = CreateFileW((directory_ + wideName).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        unsigned char discarded[16 * 1024];
        DWORD got = 0;
        while (ReadFile(file, discarded, sizeof discarded, &got, nullptr) && got) {}
        CloseHandle(file);
        return true;
    }

    SRWLOCK lock_ = SRWLOCK_INIT;
    std::unordered_map<std::string, State> states_;   // icons put off and not loaded yet
    std::deque<std::string> waiting_;
    std::wstring directory_;
    PTP_POOL pool_ = nullptr;
    PTP_WORK work_ = nullptr;
    TP_CALLBACK_ENVIRON environment_{};
};

struct Report
{
    std::atomic<uint64_t> loaded, loadTicks, putOff, framesWithLoads, worstFrameTicks;
};

inline unsigned char* g_client;
inline FileWarmer* g_files;   // lives until the process ends: a static destructor would wait for threads under the loader lock
inline Report g_report;
inline int g_frame = -1;      // the frame the budget belongs to; this and the next two: game thread only
inline uint64_t g_frameStart, g_frameSpent;

inline std::string IconName(const void* panel)   // the MSVC std::string of client.dll
{
    const auto* at = static_cast<const unsigned char*>(panel) + PanelIconName;
    size_t length, capacity;
    memcpy(&length, at + 0x10, sizeof length);
    memcpy(&capacity, at + 0x18, sizeof capacity);
    const char* text = reinterpret_cast<const char*>(at);
    if (capacity >= 0x10) memcpy(&text, at, sizeof text);
    return std::string(text, length);
}

inline void BeginFrameIfNew()
{
    const unsigned char* globals = *reinterpret_cast<unsigned char**>(g_client + RvaGlobals);
    int frame;
    memcpy(&frame, globals + GlobalsFrameCount, sizeof frame);
    const uint64_t now = Ticks();
    if (frame == g_frame && static_cast<double>(now - g_frameStart) < StaleFrameMs * TicksPerMs()) return;
    g_frame = frame;
    g_frameStart = now;
    g_frameSpent = 0;
}

// In place of the paint's call to 77C90.
inline void LoadWithinBudget(void* panel)
{
    BeginFrameIfNew();
    const bool budgetLeft = static_cast<double>(g_frameSpent) < FrameBudgetMs * TicksPerMs();
    const std::string name = IconName(panel);
    const FileWarmer::State state = g_files->StateOf(name);
    if (!budgetLeft || state == FileWarmer::State::Reading)
    {
        if (state == FileWarmer::State::Unknown) g_files->Request(name);
        g_report.putOff++;
        return;
    }

    if (!g_frameSpent) g_report.framesWithLoads++;
    const uint64_t start = Ticks();
    reinterpret_cast<LoadFn>(g_client + LoadSite.rva)(panel);
    const uint64_t took = Ticks() - start;
    g_frameSpent += took;
    if (state == FileWarmer::State::Ready) g_files->Forget(name);
    g_report.loaded++;
    g_report.loadTicks += took;
    if (g_frameSpent > g_report.worstFrameTicks) g_report.worstFrameTicks = g_frameSpent;
}

inline const char* CheckSite(const unsigned char* client)   // nullptr: the known build, not patched yet
{
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(client + reinterpret_cast<const IMAGE_DOS_HEADER*>(client)->e_lfanew);
    if (nt->OptionalHeader.SizeOfImage < RvaGlobals + sizeof(void*)) return "client.dll differs from the known build";
    if (!MatchesBuild(client, PaintSite) || !MatchesBuild(client, LoadSite) || !CallsFunction(client, RvaLoadCall, LoadSite.rva))
        return "the icon panel's paint differs from the known build (or is already patched)";
    return nullptr;
}

inline bool Hook(unsigned char* client, unsigned char* stub, std::wstring materialsDirectory)
{
    if (!g_files) g_files = new FileWarmer;
    if (!g_files->Start(std::move(materialsDirectory))) return false;
    g_client = client;
    WriteAbsoluteJump(stub, reinterpret_cast<const void*>(&LoadWithinBudget));
    const Rel32Instruction call = Rel32(0xE8, client + RvaLoadCall, stub);
    if (WriteCode(client + RvaLoadCall, call.bytes, sizeof call.bytes)) return true;
    g_files->Stop();
    return false;
}

// Game thread, between frames. When another module rewrote the call since, it may still lead here: the readers stay then.
inline const char* Unhook(unsigned char* client, const unsigned char* stub)   // nullptr when restored
{
    const Rel32Instruction ours = Rel32(0xE8, client + RvaLoadCall, stub);
    const Rel32Instruction original = Rel32(0xE8, client + RvaLoadCall, client + LoadSite.rva);
    const char* why = RestoreWhy(RestoreCode(client + RvaLoadCall, ours.bytes, original.bytes, sizeof ours.bytes),
                                 "the icon panel's paint was rewritten by another module since");
    if (!why) g_files->Stop();
    return why;
}
}
