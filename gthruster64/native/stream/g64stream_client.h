// Loads g64stream.dll for a module of ours: by full path, next to the calling module or in the folder above it
// (the replacement DLLs sit in the game's bin folder beside it; the tests build everything under obj\).
#pragma once
#include "g64stream.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>

// `anchor` is any address inside the calling module. Returns null when the DLL is not there.
inline const G64Stream* G64StreamLoad(const void* anchor)
{
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(anchor), &self) ||
        !GetModuleFileNameW(self, path, MAX_PATH))
        return nullptr;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash) return nullptr;
    const std::wstring directory(path, slash + 1);
    // Already in the process (the host loaded it, or a sibling module did): every module shares the one image.
    if (HMODULE loaded = GetModuleHandleW(L"g64stream.dll"))
        if (const auto get = reinterpret_cast<G64StreamGetFn>(GetProcAddress(loaded, "G64StreamGet"))) return get();
    for (const wchar_t* relative : {L"g64stream.dll", L"..\\g64stream.dll"})
    {
        if (HMODULE module = LoadLibraryW((directory + relative).c_str()))
        {
            const auto get = reinterpret_cast<G64StreamGetFn>(GetProcAddress(module, "G64StreamGet"));
            if (get) return get();
        }
    }
    return nullptr;
}
