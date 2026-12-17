// Redirect loader: our own drop-in DLLs in place of the game's engine DLLs.
//
// <GarrysMod>\gthruster64\bin\win64\ holds replacements with the same file names as the game's
// filesystem_stdio, materialsystem, shaderapidx9, studiorender and datacache. When the game asks
// the loader for one of them (by bare name, or by a path ending in bin\win64\<name>), the request
// is changed to our file, if all of this holds:
//   - the module's switch is on in gthruster-options.txt (mod_filesystem, mod_materialsystem,
//     mod_shaderapi, mod_studiorender, mod_datacache; all 0 by default),
//   - our file exists,
//   - the build lock: our file's G64TestedBuilds() export lists the SHA-256 of the game's
//     engine.dll, client.dll and of the stock DLL it replaces ("<sha256> <path from the game
//     folder>" per line). Any file not listed refuses the redirect.
// The game's own files are never touched. The decision is made once per DLL and logged once.
//
// How the loader is hooked: the export tables of kernelbase.dll and kernel32.dll are pointed at
// small stubs for LoadLibraryA/W and LoadLibraryExA/W. The loader reads an export table when it
// binds a module's imports, so every module that loads afterwards (launcher.dll, engine.dll,
// materialsystem.dll, filesystem_stdio.dll, which are the ones that load engine DLLs) calls the
// hook, and so does GetProcAddress. Code in memory is not patched, so there is no trampoline to
// build and no prologue to relocate, and disarming writes the old RVAs back. Imports bound before
// the module armed (gmod_win64.exe's own) are not covered; the exe loads none of these DLLs.
// Both modules are patched because kernel32's exports are real stubs on current Windows, not
// forwarders to kernelbase.
//
// Original mode (the launcher starts the game without gThruster64) never loads this module. The
// unattended GT64_LAUNCH=off value is honoured as well, in case the module is loaded by hand.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string>
#include "launcher/launcher_core.h"

#pragma comment(lib, "bcrypt.lib")

namespace redirect
{
using SwitchFn = bool (*)(const char* key);
using LogFn = void (*)(const char* format, ...);

namespace detail
{
struct Dll
{
    const wchar_t* file;
    const char* key;      // the switch in gthruster-options.txt
};
inline constexpr Dll Replacements[] = {
    { L"filesystem_stdio.dll", "mod_filesystem" },
    { L"materialsystem.dll", "mod_materialsystem" },
    { L"shaderapidx9.dll", "mod_shaderapi" },
    { L"studiorender.dll", "mod_studiorender" },
    { L"datacache.dll", "mod_datacache" },
};
inline constexpr size_t Count = std::size(Replacements);
inline constexpr size_t NoMatch = Count;

inline constexpr wchar_t EngineRel[] = L"bin\\win64\\engine.dll";
inline constexpr wchar_t ClientRel[] = L"garrysmod\\bin\\win64\\client.dll";
inline constexpr wchar_t StockDir[] = L"bin\\win64\\";
inline constexpr char ExportName[] = "G64TestedBuilds";
inline constexpr size_t ListCapacity = 4096;

// Loads that do not run the DLL's code: nothing to replace there.
inline constexpr DWORD NotLoadedAsCode = DONT_RESOLVE_DLL_REFERENCES | LOAD_LIBRARY_AS_DATAFILE |
                                         LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE;

enum class Verdict : int { Undecided, Redirect, Refused };

struct Originals
{
    decltype(&LoadLibraryExA) loadExA;
    decltype(&LoadLibraryExW) loadExW;
};

struct ExportPatch { DWORD* slot; DWORD oldRva; };

inline std::atomic<bool> g_armed;
inline std::atomic<Verdict> g_verdict[Count];
inline std::wstring g_gameDir;
inline std::wstring g_hashCache;
inline std::wstring g_ours[Count];     // full path of each replacement
inline SwitchFn g_isOn;
inline LogFn g_log;
inline Originals g_orig;
inline ExportPatch g_patches[8];       // 4 functions in each of 2 modules
inline size_t g_patchCount;

// ---- which request is ours --------------------------------------------------------------

inline bool IsSeparator(wchar_t c) { return c == L'\\' || c == L'/'; }

// True when the folder part ends in "bin\win64\" (either slash) and that is a whole folder name.
inline bool EndsInBinWin64(const wchar_t* dir, size_t length)
{
    constexpr wchar_t tail[] = L"bin\\win64\\";
    constexpr size_t n = std::size(tail) - 1;
    if (length < n) return false;
    for (size_t i = 0; i < n; i++)
    {
        wchar_t c = dir[length - n + i];
        if (tail[i] == L'\\' ? !IsSeparator(c) : towlower(c) != tail[i]) return false;
    }
    return length == n || IsSeparator(dir[length - n - 1]);
}

inline size_t Match(const wchar_t* request)
{
    size_t folder = 0;
    for (const wchar_t* p = request; *p; p++)
        if (IsSeparator(*p)) folder = size_t(p - request) + 1;
    if (folder && !EndsInBinWin64(request, folder)) return NoMatch;
    for (size_t i = 0; i < Count; i++)
        if (!_wcsicmp(request + folder, Replacements[i].file)) return i;
    return NoMatch;
}

// ---- the build lock ---------------------------------------------------------------------

// Copies the text G64TestedBuilds() returns. The DLL is mapped without its imports, entry point
// or TLS callbacks (nothing of it runs but that one function) and unmapped again before the real
// load, so the loader never keeps it in a half-initialised state.
inline bool CopyBuildList(HMODULE m, char* out)
{
    auto fn = reinterpret_cast<const char* (*)()>(GetProcAddress(m, ExportName));
    if (!fn) return false;
    __try
    {
        const char* text = fn();
        if (!text || strnlen(text, ListCapacity) == ListCapacity) return false;
        strcpy_s(out, ListCapacity, text);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

inline bool ReadBuildList(const std::wstring& file, std::string& list)
{
    HMODULE m = g_orig.loadExW(file.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!m) return false;
    char text[ListCapacity];
    bool ok = CopyBuildList(m, text);
    FreeLibrary(m);
    if (ok) list = text;
    return ok;
}

inline bool Listed(const std::string& list, const std::wstring& rel, const std::string& sha)
{
    const std::string path = gtl::Narrow(rel);
    for (const std::string& line : gtl::Lines(list))
    {
        size_t space = line.find(' ');
        if (space == std::string::npos) continue;
        if (space == sha.size() && !_strnicmp(line.c_str(), sha.c_str(), space) && !_stricmp(line.c_str() + space + 1, path.c_str())) return true;
    }
    return false;
}

// Empty when the three game files are all listed, else what is not.
inline std::string BuildUnknown(size_t i, const std::string& list)
{
    gtl::BuildHashes hashes(g_hashCache);
    const std::wstring stock = std::wstring(StockDir) + Replacements[i].file;
    std::string why;
    for (const wchar_t* rel : { EngineRel, ClientRel, stock.c_str() })
    {
        std::string sha = hashes.Hash(g_gameDir, rel);
        if (Listed(list, rel, sha)) continue;
        why = "build unknown: " + gtl::Narrow(rel) + " (" + sha.substr(0, 12) + ") is not in the tested builds of " + gtl::Narrow(Replacements[i].file);
        break;
    }
    hashes.Save();
    return why;
}

// ---- the decision -----------------------------------------------------------------------

// Why this DLL is not redirected; empty when it is.
inline std::string Refusal(size_t i)
{
    if (!g_isOn(Replacements[i].key)) return std::string(Replacements[i].key) + " is 0";
    if (!gtl::Exists(g_ours[i])) return "file missing: " + gtl::Narrow(g_ours[i]);
    std::string list;
    if (!ReadBuildList(g_ours[i], list)) return "build unknown: " + gtl::Narrow(g_ours[i]) + " has no readable " + ExportName;
    return BuildUnknown(i, list);
}

// Decided once per DLL. Threads that race compute the same answer; the first to store it logs it.
// No lock is held while hashing or mapping: a caller inside DllMain holds the loader lock.
inline Verdict Decide(size_t i)
{
    const std::string why = Refusal(i);
    Verdict now = why.empty() ? Verdict::Redirect : Verdict::Refused;
    Verdict expected = Verdict::Undecided;
    if (!g_verdict[i].compare_exchange_strong(expected, now)) return expected;
    if (why.empty()) g_log("redirect: %ls -> %s", Replacements[i].file, gtl::Narrow(g_ours[i]).c_str());
    else g_log("redirect: %ls refused: %s", Replacements[i].file, why.c_str());
    return now;
}

// Our file for this request, or nullptr when the game's own is loaded.
inline const std::wstring* OurFileFor(const wchar_t* request, DWORD flags)
{
    if (!g_armed.load(std::memory_order_acquire) || (flags & NotLoadedAsCode)) return nullptr;
    size_t i = Match(request);
    if (i == NoMatch) return nullptr;
    Verdict v = g_verdict[i].load(std::memory_order_acquire);
    if (v == Verdict::Undecided) v = Decide(i);
    return v == Verdict::Redirect ? &g_ours[i] : nullptr;
}

// Our file did not load (a missing dependency, say): the game's own DLL is used from now on.
inline void LoadFailed(const wchar_t* request, DWORD error)
{
    size_t i = Match(request);
    Verdict expected = Verdict::Redirect;
    if (i != NoMatch && g_verdict[i].compare_exchange_strong(expected, Verdict::Refused))
        g_log("redirect: %ls refused: %s did not load (error %lu), the game's own file is used", Replacements[i].file, gtl::Narrow(g_ours[i]).c_str(), error);
}

// ---- the hooks --------------------------------------------------------------------------

inline HMODULE WINAPI HookLoadExW(LPCWSTR name, HANDLE file, DWORD flags)
{
    if (const std::wstring* ours = name ? OurFileFor(name, flags) : nullptr)
    {
        if (HMODULE m = g_orig.loadExW(ours->c_str(), file, flags)) return m;
        LoadFailed(name, GetLastError());
    }
    return g_orig.loadExW(name, file, flags);
}

inline HMODULE WINAPI HookLoadW(LPCWSTR name)
{
    return HookLoadExW(name, nullptr, 0);
}

// A name that does not fit a path, or does not convert, is not one of ours.
inline HMODULE LoadAnsi(LPCSTR name, HANDLE file, DWORD flags)
{
    wchar_t wide[MAX_PATH];
    if (name && MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, name, -1, wide, MAX_PATH))
        if (const std::wstring* ours = OurFileFor(wide, flags))
        {
            if (HMODULE m = g_orig.loadExW(ours->c_str(), file, flags)) return m;
            LoadFailed(wide, GetLastError());
        }
    return g_orig.loadExA(name, file, flags);
}

inline HMODULE WINAPI HookLoadExA(LPCSTR name, HANDLE file, DWORD flags) { return LoadAnsi(name, file, flags); }
inline HMODULE WINAPI HookLoadA(LPCSTR name) { return LoadAnsi(name, nullptr, 0); }

// ---- the export tables ------------------------------------------------------------------

struct Hook { const char* name; void* hook; };

inline const Hook* Hooks()
{
    static const Hook list[] = {
        { "LoadLibraryA", reinterpret_cast<void*>(&HookLoadA) },
        { "LoadLibraryW", reinterpret_cast<void*>(&HookLoadW) },
        { "LoadLibraryExA", reinterpret_cast<void*>(&HookLoadExA) },
        { "LoadLibraryExW", reinterpret_cast<void*>(&HookLoadExW) },
    };
    return list;
}
inline constexpr size_t HookCount = 4;

// Export RVAs are unsigned 32-bit, so a stub must lie within 4 GB above the module. One block
// of four stubs per module ("jmp [rip]; dq hook"), never freed: a thread may be inside a hook
// when it is disarmed.
inline uint8_t* StubsNear(const uint8_t* base, DWORD imageSize)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t step = si.dwAllocationGranularity;
    const uintptr_t first = (reinterpret_cast<uintptr_t>(base) + imageSize + step - 1) & ~(step - 1);
    for (uintptr_t at = first; at < reinterpret_cast<uintptr_t>(base) + 0xF0000000ull; at += step)
    {
        auto stubs = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(at), 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        if (!stubs) continue;
        for (size_t i = 0; i < HookCount; i++)
        {
            static const uint8_t jmp[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
            memcpy(stubs + i * 16, jmp, sizeof jmp);
            memcpy(stubs + i * 16 + sizeof jmp, &Hooks()[i].hook, sizeof(void*));
        }
        DWORD old;
        VirtualProtect(stubs, 64, PAGE_EXECUTE_READ, &old);
        FlushInstructionCache(GetCurrentProcess(), stubs, 64);
        return stubs;
    }
    return nullptr;
}

inline DWORD* ExportSlot(uint8_t* base, const IMAGE_EXPORT_DIRECTORY* ex, const char* name)
{
    auto names = reinterpret_cast<const DWORD*>(base + ex->AddressOfNames);
    auto ordinals = reinterpret_cast<const WORD*>(base + ex->AddressOfNameOrdinals);
    auto functions = reinterpret_cast<DWORD*>(base + ex->AddressOfFunctions);
    for (DWORD n = 0; n < ex->NumberOfNames; n++)
        if (!strcmp(reinterpret_cast<const char*>(base + names[n]), name)) return &functions[ordinals[n]];
    return nullptr;
}

inline bool WriteSlot(DWORD* slot, DWORD rva)
{
    DWORD old;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) return false;
    *slot = rva;
    VirtualProtect(slot, sizeof *slot, old, &old);
    return true;
}

// Points the four exports of one module at the stubs. A name that is a forwarder in this module
// is skipped: the module it forwards to is patched on its own.
inline bool PatchModule(HMODULE module)
{
    auto base = reinterpret_cast<uint8_t*>(module);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    auto ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    uint8_t* stubs = StubsNear(base, nt->OptionalHeader.SizeOfImage);
    if (!stubs) return false;
    for (size_t i = 0; i < HookCount; i++)
    {
        DWORD* slot = ExportSlot(base, ex, Hooks()[i].name);
        if (!slot) return false;
        const DWORD old = *slot;
        if (old >= dir.VirtualAddress && old < dir.VirtualAddress + dir.Size) continue;
        if (!WriteSlot(slot, DWORD(stubs + i * 16 - base))) return false;
        g_patches[g_patchCount++] = { slot, old };
    }
    return true;
}

inline void Restore()
{
    while (g_patchCount)
    {
        const ExportPatch& p = g_patches[--g_patchCount];
        WriteSlot(p.slot, p.oldRva);
    }
}
}   // namespace detail

// ---- the interface ----------------------------------------------------------------------

// Turns the redirect on. moduleDir is the folder of gthruster64-ingame.dll with a trailing
// slash (<GarrysMod>\gthruster64\); the game folder is its parent. isOn answers the switches,
// log writes one line. Nothing is hooked when every mod_* switch is 0 or in original mode.
// Returns true when the hooks are in place.
inline bool Arm(const wchar_t* moduleDir, SwitchFn isOn, LogFn log)
{
    using namespace detail;
    if (g_armed) return true;
    g_isOn = isOn;
    g_log = log;

    wchar_t mode[8] = L"";
    GetEnvironmentVariableW(L"GT64_LAUNCH", mode, 8);
    if (!_wcsicmp(mode, L"off")) { log("redirect: original mode, not armed"); return false; }

    bool any = false;
    for (const Dll& r : Replacements) any |= isOn(r.key);
    if (!any) { log("redirect: every mod_* switch is 0, not armed"); return false; }

    std::wstring folder = moduleDir;
    while (!folder.empty() && IsSeparator(folder.back())) folder.pop_back();
    g_gameDir = gtl::DirOf(folder);
    g_hashCache = gtl::Join(folder, L"gamehash-cache.txt");
    for (size_t i = 0; i < Count; i++)
    {
        g_ours[i] = gtl::Join(gtl::Join(folder, L"bin\\win64"), Replacements[i].file);
        g_verdict[i] = Verdict::Undecided;
    }

    HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll"), kernel32 = GetModuleHandleW(L"kernel32.dll");
    g_orig = { reinterpret_cast<decltype(g_orig.loadExA)>(GetProcAddress(kernelbase, "LoadLibraryExA")),
               reinterpret_cast<decltype(g_orig.loadExW)>(GetProcAddress(kernelbase, "LoadLibraryExW")) };
    if (!g_orig.loadExA || !g_orig.loadExW || !PatchModule(kernelbase) || !PatchModule(kernel32))
    {
        Restore();
        log("redirect: the loader's export tables could not be changed, not armed");
        return false;
    }
    g_armed.store(true, std::memory_order_release);
    log("redirect: armed");
    return true;
}

// Puts the export tables back. A load already inside a hook finishes normally.
inline void Disarm()
{
    using namespace detail;
    if (!g_armed.exchange(false)) return;
    Restore();
}
}   // namespace redirect
