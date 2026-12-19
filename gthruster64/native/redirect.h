// Redirect loader: our own drop-in DLLs in place of the game's engine DLLs.
//
// <GarrysMod>\gthruster64\bin\win64\ holds replacements with the same file names as the game's
// filesystem_stdio, materialsystem, shaderapidx9, studiorender and datacache. When the game asks
// the loader for one of them (by bare name, or by a path ending in bin\win64\<name>), the request
// is changed to our file, if all of this holds:
//   - the module's switch is on in gthruster-options.txt (mod_filesystem, mod_materialsystem,
//     mod_shaderapi, mod_studiorender, mod_datacache; all 0 by default),
//   - our file exists, and so do the files it needs beside it (g64stream.dll for the file system and
//     the data cache, g64render.dll for the material system, the shader API and studiorender),
//   - the replacement it depends on is redirected too: our data cache reads through the file
//     system's G64StreamResolver001, so mod_datacache without mod_filesystem loads the game's own
//     files for both (the reason is logged),
//   - the build lock: our file exports G64TestedBuilds, a NUL-terminated char array (data, not a
//     function), listing the SHA-256 of the game's engine.dll, client.dll and of the stock DLL it
//     replaces ("<sha256> <path from the game folder>" per line). Any file not listed refuses
//     the redirect.
// The game's own files are never touched. The decision is made once per DLL and logged once.
//
// The build list is read from our file mapped as an image that cannot run (SEC_IMAGE_NO_EXECUTE),
// not through the loader: no code of the DLL runs before its real load, and a load of the same
// file on another thread can never be handed a module that was mapped without its imports, as it
// could with LoadLibraryEx(DONT_RESOLVE_DLL_REFERENCES).
//
// How the loader is hooked: the export tables of kernelbase.dll and kernel32.dll are pointed at
// small stubs for LoadLibraryA/W and LoadLibraryExA/W. The loader reads an export table when it
// binds a module's imports, so every module that loads afterwards (launcher.dll, engine.dll,
// materialsystem.dll, filesystem_stdio.dll, which are the ones that load engine DLLs) calls the
// hook, and so does GetProcAddress. Code in memory is not patched, so there is no trampoline to
// build and no prologue to relocate, and disarming writes the old RVAs back. Imports bound before
// the module armed (gmod_win64.exe's own) are not covered; the exe loads none of these DLLs.
// Both modules are patched because kernel32's exports are real stubs on current Windows, not
// forwarders to kernelbase; a forwarder is left alone, and arming checks that every name, looked
// up in either module, ends at a hook.
//
// A decision hashes the game files (cached by size and write time) on the thread that asked for
// the load. The Source engine loads these DLLs from ordinary code, not from a DllMain; if one
// were loaded under the loader lock, the hashing only reads files and takes no other lock.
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
inline constexpr size_t MaxNeededFiles = 2;

struct Dll
{
    const wchar_t* file;
    const char* key;                                       // the switch in gthruster-options.txt
    const wchar_t* needsModule;                            // another replacement that must be redirected too, or nullptr
    const wchar_t* needsFiles[MaxNeededFiles];             // DLLs of ours that must sit beside this one
};
inline constexpr Dll Replacements[] = {
    { L"filesystem_stdio.dll", "mod_filesystem", nullptr, { L"g64stream.dll" } },
    { L"materialsystem.dll", "mod_materialsystem", nullptr, { L"g64render.dll", L"g64stream.dll" } },
    { L"shaderapidx9.dll", "mod_shaderapi", nullptr, { L"g64render.dll" } },
    { L"studiorender.dll", "mod_studiorender", nullptr, { L"g64render.dll", L"g64stream.dll" } },
    { L"datacache.dll", "mod_datacache", L"filesystem_stdio.dll", { L"g64stream.dll" } },
};
inline constexpr size_t Count = std::size(Replacements);
inline constexpr size_t NoMatch = Count;

inline constexpr wchar_t EngineRel[] = L"bin\\win64\\engine.dll";
inline constexpr wchar_t ClientRel[] = L"garrysmod\\bin\\win64\\client.dll";
inline constexpr wchar_t StockDir[] = L"bin\\win64\\";
inline constexpr char ExportName[] = "G64TestedBuilds";

// Loads that do not run the DLL's code: nothing to replace there.
inline constexpr DWORD NotLoadedAsCode = DONT_RESOLVE_DLL_REFERENCES | LOAD_LIBRARY_AS_DATAFILE |
                                         LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE;

enum class Verdict : int { Undecided, Redirect, Refused };

struct Originals
{
    decltype(&LoadLibraryExA) loadExA;
    decltype(&LoadLibraryExW) loadExW;
};

inline std::atomic<bool> g_armed;
inline std::atomic<Verdict> g_verdict[Count];
inline std::wstring g_gameDir;
inline std::wstring g_hashCache;
inline std::wstring g_ours[Count];     // full path of each replacement
inline SwitchFn g_isOn;
inline LogFn g_log;
inline Originals g_orig;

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

// ---- export tables ----------------------------------------------------------------------

inline const IMAGE_NT_HEADERS64* Headers(const uint8_t* image)
{
    return reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + reinterpret_cast<const IMAGE_DOS_HEADER*>(image)->e_lfanew);
}

inline const IMAGE_DATA_DIRECTORY& ExportDirectory(const uint8_t* image)
{
    return Headers(image)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
}

// Both arguments are below 2^33 here, so the sum cannot wrap.
inline bool InImage(const uint8_t* image, uint64_t rva, uint64_t size)
{
    return rva + size <= Headers(image)->OptionalHeader.SizeOfImage;
}

// An export RVA inside the export directory is the text of a forwarder, not code or data.
inline bool IsForwarder(const uint8_t* image, DWORD rva)
{
    const IMAGE_DATA_DIRECTORY& dir = ExportDirectory(image);
    return rva >= dir.VirtualAddress && rva - dir.VirtualAddress < dir.Size;
}

// The function-table entry of an exported name, or nullptr. Every table is checked against the
// image size: the build list is read from a file on disk.
inline const DWORD* ExportSlot(const uint8_t* image, const char* name)
{
    const IMAGE_DATA_DIRECTORY& dir = ExportDirectory(image);
    if (!dir.VirtualAddress || !InImage(image, dir.VirtualAddress, sizeof(IMAGE_EXPORT_DIRECTORY))) return nullptr;
    auto ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(image + dir.VirtualAddress);
    if (!InImage(image, ex->AddressOfNames, uint64_t(ex->NumberOfNames) * sizeof(DWORD)) ||
        !InImage(image, ex->AddressOfNameOrdinals, uint64_t(ex->NumberOfNames) * sizeof(WORD)) ||
        !InImage(image, ex->AddressOfFunctions, uint64_t(ex->NumberOfFunctions) * sizeof(DWORD)))
        return nullptr;
    auto names = reinterpret_cast<const DWORD*>(image + ex->AddressOfNames);
    auto ordinals = reinterpret_cast<const WORD*>(image + ex->AddressOfNameOrdinals);
    auto functions = reinterpret_cast<const DWORD*>(image + ex->AddressOfFunctions);
    const size_t length = strlen(name) + 1;
    for (DWORD n = 0; n < ex->NumberOfNames; n++)
        if (InImage(image, names[n], length) && !memcmp(image + names[n], name, length) && ordinals[n] < ex->NumberOfFunctions)
            return &functions[ordinals[n]];
    return nullptr;
}

// ---- the build lock ---------------------------------------------------------------------

inline bool CopyBuildList(const uint8_t* image, std::string& list)
{
    const DWORD* slot = ExportSlot(image, ExportName);
    if (!slot || IsForwarder(image, *slot) || !InImage(image, *slot, 1)) return false;
    const char* text = reinterpret_cast<const char*>(image + *slot);
    const size_t room = Headers(image)->OptionalHeader.SizeOfImage - *slot;
    const size_t length = strnlen(text, room);
    if (length == room) return false;
    list.assign(text, length);
    return true;
}

// The G64TestedBuilds text of our file, mapped as an image that cannot run: the kernel checks the
// headers and lays the sections out at their RVAs, and the loader is not involved.
inline bool ReadBuildList(const std::wstring& file, std::string& list)
{
    HANDLE f = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    HANDLE section = CreateFileMappingW(f, nullptr, PAGE_READONLY | SEC_IMAGE_NO_EXECUTE, 0, 0, nullptr);
    CloseHandle(f);
    if (!section) return false;
    auto image = static_cast<const uint8_t*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0));
    CloseHandle(section);
    if (!image) return false;
    const bool ok = Headers(image)->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC && CopyBuildList(image, list);
    UnmapViewOfFile(image);
    return ok;
}

inline bool Listed(const std::string& list, const std::wstring& rel, const std::string& sha)
{
    const std::string path = gtl::Narrow(rel);
    for (const std::string& line : gtl::Lines(list))
    {
        size_t space = line.find(' ');
        if (space != sha.size()) continue;
        if (!_strnicmp(line.c_str(), sha.c_str(), space) && !_stricmp(line.c_str() + space + 1, path.c_str())) return true;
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

inline size_t IndexOf(const wchar_t* file)
{
    for (size_t i = 0; i < Count; i++)
        if (!_wcsicmp(file, Replacements[i].file)) return i;
    return NoMatch;
}

inline Verdict Decide(size_t i);

// Why this DLL is not redirected; empty when it is. A replacement is refused when one it depends
// on is: the pair then loads the game's own files, which agree with each other.
inline std::string Refusal(size_t i)
{
    const Dll& dll = Replacements[i];
    if (!g_isOn(dll.key)) return std::string(dll.key) + " is 0";
    if (!gtl::Exists(g_ours[i])) return "file missing: " + gtl::Narrow(g_ours[i]);
    for (const wchar_t* needed : dll.needsFiles)
        if (needed && !gtl::Exists(gtl::Join(gtl::DirOf(g_ours[i]), needed)))
            return "file missing: " + gtl::Narrow(gtl::Join(gtl::DirOf(g_ours[i]), needed)) + ", which " + gtl::Narrow(dll.file) + " needs beside it";
    if (dll.needsModule)
    {
        // The dependency's verdict, not only its switches and files: it may have been refused when its load failed
        // (LoadFailed), or the game's own may have been loaded before the redirect was armed.
        const size_t needed = IndexOf(dll.needsModule);
        Verdict verdict = g_verdict[needed].load(std::memory_order_acquire);
        if (verdict == Verdict::Undecided) verdict = Decide(needed);
        if (verdict != Verdict::Redirect)
        {
            std::string why = Refusal(needed);
            if (why.empty()) why = "it was refused when it loaded";
            return gtl::Narrow(dll.file) + " needs our " + gtl::Narrow(dll.needsModule) + ": " + why;
        }
    }
    std::string list;
    if (!ReadBuildList(g_ours[i], list)) return "build unknown: " + gtl::Narrow(g_ours[i]) + " has no readable " + ExportName + " export";
    return BuildUnknown(i, list);
}

// Decided once per DLL. Threads that race compute the same answer; the first to store it logs it.
// No lock is held while hashing: a caller could be inside a DllMain, holding the loader lock.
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

// ---- patching the loader's export tables ------------------------------------------------

struct Hook { const char* name; void* hook; };
inline const Hook Hooks[] = {
    { "LoadLibraryA", reinterpret_cast<void*>(&HookLoadA) },
    { "LoadLibraryW", reinterpret_cast<void*>(&HookLoadW) },
    { "LoadLibraryExA", reinterpret_cast<void*>(&HookLoadExA) },
    { "LoadLibraryExW", reinterpret_cast<void*>(&HookLoadExW) },
};
inline constexpr size_t HookCount = std::size(Hooks);

// A stub is "jmp [rip+0]" followed by the hook's address, in a 16-byte slot.
inline constexpr uint8_t StubJump[] = { 0xFF, 0x25, 0, 0, 0, 0 };
inline constexpr size_t StubSize = 16;
inline constexpr size_t StubBlockSize = StubSize * HookCount;
static_assert(sizeof StubJump + sizeof(void*) <= StubSize);

struct ExportPatch { DWORD* slot; DWORD oldRva; };
inline ExportPatch g_patches[2 * HookCount];   // each hook in kernelbase and kernel32
inline size_t g_patchCount;

// An export RVA is an unsigned 32-bit offset from the module base, so the stubs must lie less
// than 4 GB above it. One block per module, never freed: a thread may be inside a stub when the
// redirect is disarmed, and a module that bound its imports while armed keeps calling it.
inline uint8_t* StubsNear(const uint8_t* base, DWORD imageSize)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t step = si.dwAllocationGranularity;
    const uintptr_t lowest = (reinterpret_cast<uintptr_t>(base) + imageSize + step - 1) & ~(step - 1);
    const uintptr_t highest = reinterpret_cast<uintptr_t>(base) + MAXDWORD - StubBlockSize;
    for (uintptr_t at = lowest; at <= highest; at += step)
    {
        auto stubs = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(at), StubBlockSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!stubs) continue;
        for (size_t i = 0; i < HookCount; i++)
        {
            memcpy(stubs + i * StubSize, StubJump, sizeof StubJump);
            memcpy(stubs + i * StubSize + sizeof StubJump, &Hooks[i].hook, sizeof(void*));
        }
        DWORD old;
        if (!VirtualProtect(stubs, StubBlockSize, PAGE_EXECUTE_READ, &old))
        {
            VirtualFree(stubs, 0, MEM_RELEASE);
            return nullptr;
        }
        FlushInstructionCache(GetCurrentProcess(), stubs, StubBlockSize);
        return stubs;
    }
    return nullptr;
}

// An aligned 32-bit store: a thread binding imports at the same time reads the old or the new RVA.
inline bool WriteSlot(DWORD* slot, DWORD rva)
{
    DWORD old;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) return false;
    *slot = rva;
    VirtualProtect(slot, sizeof *slot, old, &old);
    return true;
}

// Points the four exports of one module at its stubs; a forwarder is left alone.
inline bool PatchModule(HMODULE module)
{
    auto base = reinterpret_cast<uint8_t*>(module);
    uint8_t* stubs = StubsNear(base, Headers(base)->OptionalHeader.SizeOfImage);
    if (!stubs) return false;
    for (size_t i = 0; i < HookCount; i++)
    {
        // The table is in the module's own mapped image; it is written through WriteSlot.
        auto slot = const_cast<DWORD*>(ExportSlot(base, Hooks[i].name));
        if (!slot) return false;
        const DWORD old = *slot;
        if (IsForwarder(base, old)) continue;
        if (!WriteSlot(slot, DWORD(stubs + i * StubSize - base))) return false;
        g_patches[g_patchCount++] = { slot, old };
    }
    return true;
}

inline bool JumpsTo(FARPROC code, const void* hook)
{
    auto bytes = reinterpret_cast<const uint8_t*>(code);
    void* target;
    memcpy(&target, bytes + sizeof StubJump, sizeof target);
    return !memcmp(bytes, StubJump, sizeof StubJump) && target == hook;
}

// Every name, looked up in either module (forwarders followed), ends at its hook.
inline bool AllExportsHooked(HMODULE kernelbase, HMODULE kernel32)
{
    for (const Hook& h : Hooks)
        for (HMODULE m : { kernelbase, kernel32 })
        {
            FARPROC code = GetProcAddress(m, h.name);
            if (!code || !JumpsTo(code, h.hook)) return false;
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
// The module holding the hooks is pinned, as the export tables point into it for the rest of
// the process. Returns true when the hooks are in place.
inline bool Arm(const wchar_t* moduleDir, SwitchFn isOn, LogFn log)
{
    using namespace detail;
    if (g_armed) return true;
    g_isOn = isOn;
    g_log = log;

    wchar_t mode[8] = L"";
    GetEnvironmentVariableW(L"GT64_LAUNCH", mode, DWORD(std::size(mode)));
    if (!_wcsicmp(mode, L"off")) { log("redirect: original mode, not armed"); return false; }

    bool any = false;
    for (const Dll& r : Replacements) any |= isOn(r.key);
    if (!any) { log("redirect: every mod_* switch is 0, not armed"); return false; }

    HMODULE pinned;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&HookLoadExW), &pinned))
    {
        log("redirect: could not pin the module (error %lu), not armed", GetLastError());
        return false;
    }

    std::wstring folder = moduleDir;
    while (!folder.empty() && IsSeparator(folder.back())) folder.pop_back();
    g_gameDir = gtl::DirOf(folder);
    g_hashCache = gtl::Join(folder, L"gamehash-cache.txt");
    for (size_t i = 0; i < Count; i++)
    {
        g_ours[i] = gtl::Join(gtl::Join(folder, L"bin\\win64"), Replacements[i].file);
        g_verdict[i] = Verdict::Undecided;
        // Already in the process: that copy stays, and what depends on this replacement must see which one it is.
        if (HMODULE loaded = GetModuleHandleW(Replacements[i].file))
        {
            wchar_t path[MAX_PATH];
            const DWORD length = GetModuleFileNameW(loaded, path, MAX_PATH);
            const bool ours = length > 0 && length < MAX_PATH && !_wcsicmp(path, g_ours[i].c_str());
            g_verdict[i] = ours ? Verdict::Redirect : Verdict::Refused;
            if (!ours) log("redirect: %ls refused: the game's own was loaded before the redirect was armed", Replacements[i].file);
        }
    }

    HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll"), kernel32 = GetModuleHandleW(L"kernel32.dll");
    g_orig = { reinterpret_cast<decltype(g_orig.loadExA)>(GetProcAddress(kernelbase, "LoadLibraryExA")),
               reinterpret_cast<decltype(g_orig.loadExW)>(GetProcAddress(kernelbase, "LoadLibraryExW")) };
    if (!g_orig.loadExA || !g_orig.loadExW || !PatchModule(kernelbase) || !PatchModule(kernel32) || !AllExportsHooked(kernelbase, kernel32))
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
