// Native D3D12 shader API: the switch (docs/shaderapi-d3d12.md).
//
// materialsystem.dll loads shaderapidx9.dll and takes its factory with
// GetProcAddress(module, "CreateInterface"). When shaderapidx9.dll is mapped, its
// CreateInterface export is pointed at a stub near the module that jumps to Factory below. The
// factory decides once, on the first request, whether the D3D12 shader API serves this
// session: when no D3D12 device can be made, every request goes to the stock factory and the
// game runs on shaderapidx9 as before. The export is checked before it is written and put back
// by Disarm. Nothing on disk changes.
#pragma once
#include <windows.h>
#include <winternl.h>
#include <cstdio>
#include <cstring>

namespace sa12
{
using CreateInterfaceFn = void* (*)(const char* name, int* rc);

// From shaderapi12.cpp (in the game it is g64render.dll's, loaded by the module): our factory (nullptr
// for names it does not serve), the device probe and the log sink.
extern "C" void* Sa12CreateInterface(const char* name, int* rc);
extern "C" bool Sa12Probe(char* why, size_t n);
extern "C" void Sa12SetLog(void (*log)(const char* line), CreateInterfaceFn stock);

inline CreateInterfaceFn g_stock = nullptr;     // shaderapidx9's own CreateInterface
// Runs once before the first request is served (never from DllMain: the module loads g64render.dll in it and hands
// over its log and switches). Returns why this shader API cannot serve, or nullptr. Not set: nothing to prepare.
inline const char* (*g_prepare)() = nullptr;
inline DWORD* g_exportSlot = nullptr;
inline DWORD g_exportRva = 0;
inline void (*g_report)(bool ok, const char* why) = nullptr;
inline void* g_cookie = nullptr;
inline void (*g_log)(const char* line) = nullptr;
inline int g_mode = 0;                          // 0 undecided, 1 ours, 2 stock

inline void* Factory(const char* name, int* rc)
{
    if (!g_mode)
    {
        char why[256] = "";
        if (const char* unavailable = g_prepare ? g_prepare() : nullptr) snprintf(why, sizeof why, "%s", unavailable);
        g_mode = !why[0] && Sa12Probe(why, sizeof why) ? 1 : 2;
        if (g_report) g_report(g_mode == 1, why);
    }
    if (g_mode == 1)
    {
        if (void* p = Sa12CreateInterface(name, rc)) return p;
    }
    return g_stock ? g_stock(name, rc) : nullptr;
}

// jmp [rip]; dq target, within 4 GB above base (export RVAs are 32-bit).
inline void* StubNear(unsigned char* base, DWORD imageSize, void* target)
{
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t g = si.dwAllocationGranularity;
    for (uintptr_t a = (reinterpret_cast<uintptr_t>(base) + imageSize + g - 1) & ~(g - 1); a < reinterpret_cast<uintptr_t>(base) + 0xF0000000ull; a += g)
    {
        auto p = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(a), 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        if (!p) continue;
        static const unsigned char jmp[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
        memcpy(p, jmp, 6);
        memcpy(p + 6, &target, 8);
        DWORD old; VirtualProtect(p, 64, PAGE_EXECUTE_READ, &old);
        FlushInstructionCache(GetCurrentProcess(), p, 64);
        return p;
    }
    return nullptr;
}

// Points shaderapidx9's CreateInterface at Factory. nullptr when done, else the reason.
inline const char* PatchExport(HMODULE m)
{
    auto base = reinterpret_cast<unsigned char*>(m);
    __try
    {
        auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return "shaderapidx9.dll: no MZ header";
        auto nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) return "shaderapidx9.dll: not an x64 image";
        auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (!dir.VirtualAddress) return "shaderapidx9.dll has no exports";
        auto ex = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
        auto names = reinterpret_cast<DWORD*>(base + ex->AddressOfNames);
        auto ords = reinterpret_cast<WORD*>(base + ex->AddressOfNameOrdinals);
        auto funcs = reinterpret_cast<DWORD*>(base + ex->AddressOfFunctions);
        for (DWORD i = 0; i < ex->NumberOfNames; i++)
        {
            if (strcmp(reinterpret_cast<char*>(base + names[i]), "CreateInterface")) continue;
            DWORD* slot = &funcs[ords[i]];
            DWORD rva = *slot;
            if (rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size) return "CreateInterface is forwarded";
            if (rva >= nt->OptionalHeader.SizeOfImage) return "CreateInterface lies outside shaderapidx9.dll";
            void* stub = StubNear(base, nt->OptionalHeader.SizeOfImage, reinterpret_cast<void*>(&Factory));
            if (!stub) return "no memory near shaderapidx9.dll";
            g_stock = reinterpret_cast<CreateInterfaceFn>(base + rva);
            DWORD old;
            if (!VirtualProtect(slot, 4, PAGE_READWRITE, &old)) return "could not unprotect the export table";
            g_exportRva = rva;
            g_exportSlot = slot;
            *slot = static_cast<DWORD>(static_cast<unsigned char*>(stub) - base);
            VirtualProtect(slot, 4, old, &old);
            return nullptr;
        }
        return "shaderapidx9.dll has no CreateInterface";
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return "shaderapidx9.dll headers unreadable"; }
}

// True when the mapped shaderapidx9.dll is our drop-in (sa12/shaderapidx9_dll.cpp), which the
// redirect loader (redirect.h, mod_shaderapi) loads only when it exports a G64TestedBuilds list;
// the game's own file has none. The drop-in serves the D3D12 shader API itself, so the switch
// leaves it alone: two copies of this shader API in one process would each make a device and
// share the shader cache folder.
inline bool IsDropIn(HMODULE m)
{
    auto base = reinterpret_cast<const unsigned char*>(m);
    __try
    {
        auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (!dir.VirtualAddress) return false;
        auto ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
        auto names = reinterpret_cast<const DWORD*>(base + ex->AddressOfNames);
        for (DWORD i = 0; i < ex->NumberOfNames; i++)
            if (!strcmp(reinterpret_cast<const char*>(base + names[i]), "G64TestedBuilds")) return true;
        return false;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Puts the export back (factories already handed out stay valid: the stub is never freed).
inline void Disarm()
{
    if (!g_exportSlot) return;
    DWORD old;
    if (VirtualProtect(g_exportSlot, 4, PAGE_READWRITE, &old)) { *g_exportSlot = g_exportRva; VirtualProtect(g_exportSlot, 4, old, &old); }
    g_exportSlot = nullptr;
}

struct DllLoaded { ULONG flags; const UNICODE_STRING* fullName; const UNICODE_STRING* baseName; void* base; ULONG size; };

inline VOID CALLBACK OnDllLoaded(ULONG reason, const DllLoaded* d, void*)
{
    constexpr wchar_t name[] = L"shaderapidx9.dll";
    if (reason != 1 || g_exportSlot || !d || !d->baseName) return;
    if (d->baseName->Length != sizeof name - sizeof(wchar_t) || _wcsnicmp(d->baseName->Buffer, name, _countof(name) - 1)) return;
    if (IsDropIn(static_cast<HMODULE>(d->base)))
    {
        if (g_log) g_log("shaderapi_d3d12: stands aside, shaderapidx9.dll is gThruster64's drop-in (mod_shaderapi) and serves the D3D12 shader API");
        return;
    }
    const char* why = PatchExport(static_cast<HMODULE>(d->base));
    if (g_report) g_report(!why, why ? why : "shaderapidx9.dll mapped: its factory now goes to the D3D12 shader API");
}

// Arms the switch before shaderapidx9.dll loads (refused once it is loaded: the stock
// interfaces may be in use already).
inline bool Arm(void (*report)(bool ok, const char* why), void (*log)(const char*), char* why, size_t n)
{
    g_report = report;
    g_log = log;
    if (GetModuleHandleW(L"shaderapidx9.dll")) { snprintf(why, n, "shaderapidx9.dll is loaded already"); return false; }
    using DllNotify = VOID(CALLBACK*)(ULONG, const DllLoaded*, void*);
    using Register = LONG(NTAPI*)(ULONG, DllNotify, void*, void**);
    auto reg = reinterpret_cast<Register>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"));
    if (!reg) { snprintf(why, n, "no loader notification"); return false; }
    if (reg(0, OnDllLoaded, nullptr, &g_cookie) < 0) { snprintf(why, n, "loader notification refused"); return false; }
    snprintf(why, n, "waiting for shaderapidx9.dll");
    return true;
}
}  // namespace sa12
