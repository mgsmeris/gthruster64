// The frame helpers for a test program, as the game gets them: the real gthruster64_core.dll beside the program, with the calling thread
// as the game thread.
#pragma once
#include <windows.h>
#include <string>

#include "../core/g64core.h"

namespace testhelpers
{
// null when the DLL is missing.
inline const G64Core* Start()
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring beside = path;
    beside.resize(beside.find_last_of(L'\\') + 1);
    const HMODULE dll = LoadLibraryW((beside + L"gthruster64_core.dll").c_str());
    const auto get = dll ? reinterpret_cast<G64CoreGetFn>(GetProcAddress(dll, "G64CoreGet")) : nullptr;
    const G64Core* const core = get ? get() : nullptr;
    if (!G64HasTeam(core)) return nullptr;
    core->SetGameThread(GetCurrentThreadId());
    G64TeamStats stats{};
    for (const int wanted = core->TeamThreads() - 1; stats.helpers < wanted; core->TeamRead(&stats)) Sleep(1);
    return core;
}

// A frame whose loops find the helpers awake, as in a game that used them in the frame before.
class Frame
{
public:
    explicit Frame(const G64Core* core) : core_(core)
    {
        core_->TeamFrameBegin();
        G64ShareLoop(core_, 8, 1, 4, -1, [](uint32_t, uint32_t, int) { for (int i = 0; i < 2000; i++) YieldProcessor(); });
    }
    ~Frame() { core_->TeamFrameEnd(); }
    Frame(const Frame&) = delete;
    Frame& operator=(const Frame&) = delete;

private:
    const G64Core* core_;
};
}
