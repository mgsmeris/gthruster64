#include "render_link.h"

#include <windows.h>
#include <delayimp.h>

#include <cstdio>
#include <mutex>
#include <string>

namespace g64render {

namespace {

constexpr wchar_t kRenderDll[] = L"g64render.dll";

// The folder of the module this file is compiled into.
std::wstring ownDirectory() {
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&ownDirectory), &self) ||
        !GetModuleFileNameW(self, path, MAX_PATH))
        return {};
    std::wstring directory(path);
    directory.resize(directory.find_last_of(L'\\') + 1);
    return directory;
}

bool findAndLoad() {
    if (GetModuleHandleW(kRenderDll)) return true;
    const std::wstring directory = ownDirectory();
    if (directory.empty()) return false;
    // The game: gthruster64\bin\win64 holds it, and the in-game module sits in gthruster64. The offline builds: the front is in a
    // folder of obj and the DLL in obj.
    for (const wchar_t* relative : {L"", L"bin\\win64\\", L"..\\"}) {
        if (LoadLibraryExW((directory + relative + kRenderDll).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) return true;
    }
    return false;
}

}   // namespace

bool LoadRenderDll() {
    static std::once_flag once;
    static bool loaded = false;
    std::call_once(once, [] {
        loaded = findAndLoad();
        if (!loaded) OutputDebugStringA("gThruster64: g64render.dll was not found next to this module\n");
    });
    return loaded;
}

}   // namespace g64render

namespace {

FARPROC WINAPI renderDelayHook(unsigned notification, PDelayLoadInfo info) {
    if (notification != dliNotePreLoadLibrary || _stricmp(info->szDll, "g64render.dll") != 0) return nullptr;
    return g64render::LoadRenderDll() ? reinterpret_cast<FARPROC>(GetModuleHandleW(L"g64render.dll")) : nullptr;
}

}   // namespace

extern "C" const PfnDliHook __pfnDliNotifyHook2 = renderDelayHook;
