// The renderer's use of the shared core (core/g64core.h): the one gthruster64_core.dll of the process, never a copy of its code.
// The material and texture code asks for it through G64CoreGet; the offline tests of those sources link core/g64core.cpp, which
// defines the same function, instead of this file.
#include <windows.h>

#include <string>

#include "../core/g64core.h"

namespace {

constexpr wchar_t kCoreDll[] = L"gthruster64_core.dll";

const G64Core* findCore() {
    HMODULE module = GetModuleHandleW(kCoreDll);
    if (!module) {
        HMODULE self = nullptr;
        wchar_t path[MAX_PATH] = {};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(&findCore), &self) ||
            !GetModuleFileNameW(self, path, MAX_PATH))
            return nullptr;
        std::wstring directory(path);
        directory.resize(directory.find_last_of(L'\\') + 1);
        // The game: this DLL is in gthruster64\bin\win64 and the core in gthruster64. The offline builds: both in obj.
        for (const wchar_t* relative : {L"", L"..\\", L"..\\..\\"}) {
            module = LoadLibraryExW((directory + relative + kCoreDll).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (module) break;
        }
    }
    const auto get = module ? reinterpret_cast<G64CoreGetFn>(GetProcAddress(module, "G64CoreGet")) : nullptr;
    const G64Core* core = get ? get() : nullptr;
    if (!core) OutputDebugStringA("g64render: gthruster64_core.dll was not found, the renderer cannot schedule its jobs\n");
    return core;
}

}   // namespace

extern "C" const G64Core* G64CoreGet() {
    static const G64Core* const core = findCore();
    return core;
}
