// The memory line of the log, every 60 s and when the client's Lua state changes (a map begins or ends): the process, the client's
// Lua heap, video memory against its budget, and our own large pools. Included by gthruster64_dll.cpp.
//
// The module's own thread asks and writes. The Lua heap's size is a plain read of the collector's counter, and the game thread
// does it, in the client's next Lua call: no other thread touches a Lua state. When no call comes within 2 s (a map is loading), the line
// goes out without it.
#pragma once
#include <windows.h>
#include <dxgi1_6.h>
#include <psapi.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include "sa12/memory_pools.h"

namespace memstat
{
constexpr ULONGLONG IntervalMs = 60000;
constexpr ULONGLONG AnswerMs = 2000;

inline std::atomic<bool> g_asked{ false };
inline std::atomic<uint64_t> g_luaBytes{ 0 };

inline bool LuaHeapAsked() { return g_asked.load(std::memory_order_relaxed); }
inline void AnswerLuaHeap(uint64_t bytes)   // game thread
{
    g_luaBytes.store(bytes, std::memory_order_relaxed);
    g_asked.store(false, std::memory_order_release);
}

struct VideoMemory { uint64_t used = 0, budget = 0, sharedUsed = 0; bool known = false; };

// Video memory of this process on the renderer's adapter, or on the first one while the renderer has none.
class VideoMemoryReader
{
public:
    VideoMemoryReader() = default;
    VideoMemoryReader(const VideoMemoryReader&) = delete;
    VideoMemoryReader& operator=(const VideoMemoryReader&) = delete;
    ~VideoMemoryReader() { Release(); }

    VideoMemory Read(uint64_t adapterLuid)
    {
        VideoMemory memory;
        if ((!m_adapter || m_luid != adapterLuid) && !Open(adapterLuid)) return memory;
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
        if (FAILED(m_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))) { Release(); return memory; }
        if (SUCCEEDED(m_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared))) memory.sharedUsed = shared.CurrentUsage;
        memory.used = local.CurrentUsage;
        memory.budget = local.Budget;
        memory.known = true;
        return memory;
    }

private:
    bool Open(uint64_t adapterLuid)
    {
        Release();
        const HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");   // there once any Direct3D device is
        const auto create = dxgi ? reinterpret_cast<decltype(&CreateDXGIFactory1)>(reinterpret_cast<void*>(GetProcAddress(dxgi, "CreateDXGIFactory1"))) : nullptr;
        IDXGIFactory4* factory = nullptr;
        if (!create || FAILED(create(IID_PPV_ARGS(&factory)))) return false;
        IDXGIAdapter1* adapter = nullptr;
        LUID luid;
        static_assert(sizeof luid == sizeof adapterLuid);
        memcpy(&luid, &adapterLuid, sizeof luid);
        if (adapterLuid) factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
        else factory->EnumAdapters1(0, &adapter);
        if (adapter)
        {
            adapter->QueryInterface(IID_PPV_ARGS(&m_adapter));
            adapter->Release();
        }
        factory->Release();
        m_luid = adapterLuid;
        return m_adapter != nullptr;
    }
    void Release()
    {
        if (m_adapter) m_adapter->Release();
        m_adapter = nullptr;
    }

    IDXGIAdapter3* m_adapter = nullptr;
    uint64_t m_luid = 0;
};

struct OwnPools { sa12::MemoryPools renderer; uint64_t largeBlocksLive = 0, largeBlocksKept = 0; };

// The line's text. luaKnown: the game thread answered.
inline void Describe(char* out, size_t size, const char* why, bool luaKnown, uint64_t luaBytes, const VideoMemory& video, const OwnPools& own)
{
    constexpr double Mb = 1.0 / 1048576.0;
    PROCESS_MEMORY_COUNTERS_EX process{ sizeof process };
    K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&process), sizeof process);
    char lua[32] = "not read", vram[96] = "not known";
    if (luaKnown) snprintf(lua, sizeof lua, "%.1f MB", luaBytes * Mb);
    if (video.known) snprintf(vram, sizeof vram, "%.0f of %.0f MB, shared %.0f MB", video.used * Mb, video.budget * Mb, video.sharedUsed * Mb);
    snprintf(out, size, "memory (%s): process %.0f MB private, %.0f MB working set (peak %.0f); client Lua heap %s; video memory %s; "
        "ours: textures %.0f MB (shared heaps %.0f), meshes %.0f, uploads %.0f, large blocks %.0f in use and %.0f kept",
        why, process.PrivateUsage * Mb, process.WorkingSetSize * Mb, process.PeakWorkingSetSize * Mb, lua, vram,
        own.renderer.textureBytes * Mb, own.renderer.textureHeapBytes * Mb, own.renderer.meshBytes * Mb, own.renderer.uploadBytes * Mb,
        own.largeBlocksLive * Mb, own.largeBlocksKept * Mb);
}

// When the line is due. The module's thread calls Due in its loop and writes the line when it gives a reason.
class Schedule
{
public:
    explicit Schedule(ULONGLONG now) : m_next(now + IntervalMs) {}

    void MapChanged(ULONGLONG now) { Ask(now, "map change"); }
    // The reason for a line now, or null. luaKnown: the Lua heap's size is there.
    const char* Due(ULONGLONG now, bool& luaKnown)
    {
        if (!m_why && now >= m_next) Ask(now, "every 60 s");
        if (!m_why) return nullptr;
        luaKnown = !g_asked.load(std::memory_order_acquire);
        if (!luaKnown && now < m_deadline) return nullptr;
        g_asked.store(false, std::memory_order_relaxed);
        const char* why = m_why;
        m_why = nullptr;
        m_next = now + IntervalMs;
        return why;
    }

private:
    void Ask(ULONGLONG now, const char* why)
    {
        m_why = why;
        m_deadline = now + AnswerMs;
        g_asked.store(true, std::memory_order_relaxed);
    }

    ULONGLONG m_next, m_deadline = 0;
    const char* m_why = nullptr;
};
}
