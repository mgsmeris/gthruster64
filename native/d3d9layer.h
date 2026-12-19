// Direct3D 9 layer, stage 1 of the D3D12 backend (docs/d3d12-backend.md).
//
// Every Direct3D 9 object shaderapidx9 gets is a wrapper of ours. Each method counts its
// call and the time spent in the system runtime and driver, unwraps interface arguments,
// forwards, and wraps interface results. Stage 3 replaces the forwarding with a D3D12
// device behind the same classes.
//
// Install: the export Direct3DCreate9 of d3d9.dll is pointed at a stub near d3d9 the
// moment d3d9.dll is mapped, before shaderapidx9's imports are bound to it. Only calls
// from the chosen module (shaderapidx9.dll) get the layer; every other caller gets the
// system object. The export is restored on removal; callers bound meanwhile keep the stub,
// which stays.
//
// Object identity: one wrapper per system object and interface type, found again through a
// map, so Get* calls return what Set* calls were given. A wrapper lives as long as its
// object: it is freed when Release returns 0. Surfaces and volumes of a texture count
// through their texture in D3D9, so they are freed with it. Everything is freed with the
// device.
#pragma once
#include <windows.h>
#include <winternl.h>
#include <d3d9.h>
#include <intrin.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace d3dl
{
constexpr uint32_t Magic = 0x57343647;   // "G64W"

struct WrapHead
{
    void* real;
    uint32_t magic;
    int type;
    WrapHead* parent;
    std::vector<WrapHead*> children;
    void (*destroy)(WrapHead*);
};

// Wrapper layout: the interface's vtable pointer at 0, then WrapHead (real at +8, magic at +10h).
template <class I> struct Wrapped : I, WrapHead
{
    using Iface = I;
    I* r;
    Wrapped(I* real_, int type_) : WrapHead{ real_, Magic, type_, nullptr, {}, nullptr }, r(real_) {}
};

// System object of a wrapper; anything else passes unchanged.
template <class T> inline T* Unwrap(T* p)
{
    if (!p) return nullptr;
    auto h = reinterpret_cast<unsigned char*>(p) + sizeof(void*);
    if (*reinterpret_cast<uint32_t*>(h + offsetof(WrapHead, magic)) != Magic) return p;
    return static_cast<T*>(*reinterpret_cast<void**>(h + offsetof(WrapHead, real)));
}
template <class T> inline bool IsWrapper(T* p) { return p && Unwrap(p) != p; }

// ---- census ------------------------------------------------------------------------------
struct Stat { std::atomic<uint64_t> calls[2], ticks[2]; };   // [0] render thread, [1] others
constexpr int MaxMethods = 320;
inline Stat g_stats[MaxMethods];
inline bool g_census;
inline volatile DWORD g_renderThread;   // the thread that presents
inline std::atomic<uint64_t> g_unknownQi;

struct CallTimer
{
    int m; uint64_t t0;
    explicit CallTimer(int method) : m(method), t0(g_census ? __rdtsc() : 0) {}
    ~CallTimer()
    {
        if (!t0) return;
        uint64_t d = __rdtsc() - t0;
        int b = GetCurrentThreadId() == g_renderThread ? 0 : 1;
        g_stats[m].calls[b].fetch_add(1, std::memory_order_relaxed);
        g_stats[m].ticks[b].fetch_add(d, std::memory_order_relaxed);
    }
};

// ---- object identity -------------------------------------------------------------------
struct Key { void* p; int t; bool operator==(const Key& o) const { return p == o.p && t == o.t; } };
struct KeyHash { size_t operator()(const Key& k) const { return std::hash<void*>()(k.p) * 31 + k.t; } };
inline SRWLOCK g_lock = SRWLOCK_INIT;
inline std::unordered_map<Key, WrapHead*, KeyHash>& Map() { static auto* m = new std::unordered_map<Key, WrapHead*, KeyHash>(); return *m; }
inline std::atomic<long> g_live;

template <class W> inline void DestroyAs(WrapHead* h) { delete static_cast<W*>(h); g_live--; }

template <class W> inline typename W::Iface* WrapNew(typename W::Iface* real, int type, WrapHead* parent)
{
    if (IsWrapper(real)) return real;
    AcquireSRWLockExclusive(&g_lock);
    auto& m = Map();
    auto it = m.find({ real, type });
    W* w;
    if (it != m.end()) w = static_cast<W*>(it->second);
    else
    {
        w = new W(real);
        w->destroy = &DestroyAs<W>;
        w->parent = parent;
        if (parent) parent->children.push_back(w);
        m[{ real, type }] = w;
        g_live++;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return w;
}

// Under the lock: unlinks a wrapper and its children from the map, collecting them.
inline void Unlink(WrapHead* h, std::vector<WrapHead*>& dead)
{
    Map().erase({ h->real, h->type });
    dead.push_back(h);
    for (WrapHead* c : h->children) Unlink(c, dead);
    h->children.clear();
}

inline void DestroyTree(WrapHead* h)
{
    std::vector<WrapHead*> dead;
    AcquireSRWLockExclusive(&g_lock);
    while (h->parent) h = h->parent;   // a texture level reaching 0 means its texture did
    Unlink(h, dead);
    ReleaseSRWLockExclusive(&g_lock);
    for (WrapHead* d : dead) d->destroy(d);
}

// Frees every wrapper but those of the given type (the device going away).
inline void DestroyAllBut(int keep)
{
    std::vector<WrapHead*> dead;
    AcquireSRWLockExclusive(&g_lock);
    for (auto it = Map().begin(); it != Map().end();)
    {
        if (it->first.t == keep) { ++it; continue; }
        it->second->children.clear();
        dead.push_back(it->second);
        it = Map().erase(it);
    }
    ReleaseSRWLockExclusive(&g_lock);
    for (WrapHead* d : dead) d->destroy(d);
}

inline int TypeOfDevice();
inline int TypeOfD3D();

template <class W> inline ULONG ReleaseWrapped(W* w)
{
    ULONG n = w->r->Release();
    if (n) return n;
    if (w->type == TypeOfDevice()) DestroyAllBut(TypeOfD3D());
    else DestroyTree(w);
    return 0;
}

template <class W> inline HRESULT QueryWrapped(W* self, REFIID own, REFIID riid, void** ppv)
{
    using I = typename W::Iface;
    if (!ppv) return E_POINTER;
    bool ok = riid == __uuidof(IUnknown) || riid == own;
    if constexpr (std::is_base_of_v<IDirect3DResource9, I>) ok = ok || riid == __uuidof(IDirect3DResource9);
    if constexpr (std::is_base_of_v<IDirect3DBaseTexture9, I>) ok = ok || riid == __uuidof(IDirect3DBaseTexture9);
    if (!ok) { *ppv = nullptr; g_unknownQi++; return E_NOINTERFACE; }
    self->AddRef();
    *ppv = static_cast<I*>(self);
    return S_OK;
}

template <class R> HRESULT GetContainerWrapped(R* r, REFIID riid, void** pp);
}

#include "d3d9wrap.h"

namespace d3dl
{
inline int TypeOfDevice() { return Type_Direct3DDevice9; }
inline int TypeOfD3D() { return Type_Direct3D9; }

template <class R> inline HRESULT GetContainerWrapped(R* r, REFIID riid, void** pp)
{
    HRESULT hr = r->GetContainer(riid, pp);
    if (FAILED(hr) || !pp || !*pp) return hr;
    if (riid == __uuidof(IDirect3DTexture9)) WrapOut(reinterpret_cast<IDirect3DTexture9**>(pp), nullptr);
    else if (riid == __uuidof(IDirect3DCubeTexture9)) WrapOut(reinterpret_cast<IDirect3DCubeTexture9**>(pp), nullptr);
    else if (riid == __uuidof(IDirect3DVolumeTexture9)) WrapOut(reinterpret_cast<IDirect3DVolumeTexture9**>(pp), nullptr);
    else if (riid == __uuidof(IDirect3DBaseTexture9)) WrapOut(reinterpret_cast<IDirect3DBaseTexture9**>(pp), nullptr);
    else if (riid == __uuidof(IDirect3DDevice9)) WrapOut(reinterpret_cast<IDirect3DDevice9**>(pp), nullptr);
    else if (riid == __uuidof(IDirect3DSwapChain9)) WrapOut(reinterpret_cast<IDirect3DSwapChain9**>(pp), nullptr);
    else g_unknownQi++;
    return hr;
}

static_assert(M_Count <= MaxMethods, "raise MaxMethods");

// The layer over a system IDirect3D9.
inline IDirect3D9* Wrap(IDirect3D9* real) { return real ? WrapNew<WDirect3D9>(real, Type_Direct3D9, nullptr) : nullptr; }
inline long LiveWrappers() { return g_live.load(); }

// ---- census report -----------------------------------------------------------------------
inline uint64_t g_tsc0, g_qpc0;
inline void StartCensus()
{
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    g_qpc0 = q.QuadPart; g_tsc0 = __rdtsc();
    g_census = true;
}

// One report per window; counters restart. log receives finished lines.
inline void Report(void (*log)(const char*), double seconds)
{
    if (!g_census) return;
    LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
    double tscPerMs = double(__rdtsc() - g_tsc0) / (double(q.QuadPart - g_qpc0) * 1000.0 / double(f.QuadPart));
    struct Row { int m; uint64_t c[2], t[2]; };
    std::vector<Row> rows;
    uint64_t calls[2] = {}, ticks[2] = {};
    for (int m = 0; m < M_Count; m++)
    {
        Row r{ m, {}, {} };
        for (int b = 0; b < 2; b++) { r.c[b] = g_stats[m].calls[b].exchange(0); r.t[b] = g_stats[m].ticks[b].exchange(0); calls[b] += r.c[b]; ticks[b] += r.t[b]; }
        if (r.c[0] + r.c[1]) rows.push_back(r);
    }
    uint64_t presents = 0;
    for (auto& r : rows) if (r.m == M_Direct3DDevice9_Present || r.m == M_Direct3DSwapChain9_Present) presents += r.c[0] + r.c[1];
    char line[256];
    snprintf(line, sizeof line, "d3d9 (%.0f s): %llu frames; presenting thread %llu calls, %.1f ms in D3D9 and the driver (%.2f ms/frame); other threads %llu calls, %.1f ms; %ld objects; %llu unknown interface requests",
             seconds, presents, calls[0], ticks[0] / tscPerMs, presents ? ticks[0] / tscPerMs / presents : 0.0,
             calls[1], ticks[1] / tscPerMs, LiveWrappers(), g_unknownQi.load());
    log(line);
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.t[0] + a.t[1] > b.t[0] + b.t[1]; });
    for (size_t i = 0; i < rows.size() && i < 16; i++)
    {
        auto& r = rows[i];
        snprintf(line, sizeof line, "d3d9   %-42s %9llu calls %8.1f ms  (other threads %llu calls %.1f ms)",
                 MethodNames[r.m], r.c[0] + r.c[1], (r.t[0] + r.t[1]) / tscPerMs, r.c[1], r.t[1] / tscPerMs);
        log(line);
    }
}

// ---- install: the export Direct3DCreate9 of d3d9.dll ------------------------------------
using Create9Fn = IDirect3D9*(WINAPI*)(UINT);
inline Create9Fn g_realCreate;
inline DWORD* g_exportSlot;          // d3d9's export address table entry
inline DWORD g_exportRva;            // its original value
inline wchar_t g_forModule[64] = L"shaderapidx9.dll";
inline void (*g_report)(bool ok, const char* why);
inline std::atomic<long> g_layered, g_passed;
// When set, shaderapidx9 gets what this returns for the system object instead of the census
// wrapper (the D3D12 device, d3d9on12.h). It owns the system object; nullptr keeps the wrapper.
inline IDirect3D9* (*g_replace)(IDirect3D9* sys);

inline bool CallerIs(void* ret)
{
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(ret), &m)) return false;
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(m, path, MAX_PATH);
    if (!n) return false;
    const wchar_t* base = wcsrchr(path, L'\\');
    return !_wcsicmp(base ? base + 1 : path, g_forModule);
}

inline IDirect3D9* WINAPI Create9(UINT sdk)
{
    IDirect3D9* real = g_realCreate(sdk);
    if (!real || !CallerIs(_ReturnAddress())) { g_passed++; return real; }
    g_layered++;
    if (g_replace)
        if (IDirect3D9* r = g_replace(real)) return r;
    return Wrap(real);
}

// Stub within 4 GB above d3d9 (export RVAs are unsigned 32-bit): jmp [rip]; dq Create9.
inline void* StubNear(unsigned char* base, DWORD imageSize)
{
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t g = si.dwAllocationGranularity;
    for (uintptr_t a = (reinterpret_cast<uintptr_t>(base) + imageSize + g - 1) & ~(g - 1);
         a < reinterpret_cast<uintptr_t>(base) + 0xF0000000ull; a += g)
    {
        auto p = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(a), 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        if (!p) continue;
        static const unsigned char jmp[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
        memcpy(p, jmp, 6);
        void* to = reinterpret_cast<void*>(&Create9);
        memcpy(p + 6, &to, 8);
        DWORD old; VirtualProtect(p, 64, PAGE_EXECUTE_READ, &old);
        FlushInstructionCache(GetCurrentProcess(), p, 64);
        return p;
    }
    return nullptr;
}

// Points the export at the layer. why: nullptr when done, else the reason.
inline const char* PatchExport(HMODULE d3d9)
{
    auto base = reinterpret_cast<unsigned char*>(d3d9);
    __try
    {
        auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        auto nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        auto ex = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
        auto names = reinterpret_cast<DWORD*>(base + ex->AddressOfNames);
        auto ords = reinterpret_cast<WORD*>(base + ex->AddressOfNameOrdinals);
        auto funcs = reinterpret_cast<DWORD*>(base + ex->AddressOfFunctions);
        for (DWORD i = 0; i < ex->NumberOfNames; i++)
        {
            if (strcmp(reinterpret_cast<char*>(base + names[i]), "Direct3DCreate9")) continue;
            DWORD* slot = &funcs[ords[i]];
            DWORD rva = *slot;
            if (rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size) return "Direct3DCreate9 is forwarded";
            if (rva >= nt->OptionalHeader.SizeOfImage) return "Direct3DCreate9 lies outside d3d9.dll";
            void* stub = StubNear(base, nt->OptionalHeader.SizeOfImage);
            if (!stub) return "no memory near d3d9.dll";
            g_realCreate = reinterpret_cast<Create9Fn>(base + rva);
            DWORD old;
            if (!VirtualProtect(slot, 4, PAGE_READWRITE, &old)) return "could not unprotect the export table";
            g_exportRva = rva;
            g_exportSlot = slot;
            *slot = static_cast<DWORD>(static_cast<unsigned char*>(stub) - base);
            VirtualProtect(slot, 4, old, &old);
            return nullptr;
        }
        return "d3d9.dll has no Direct3DCreate9";
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return "d3d9.dll headers unreadable"; }
}

inline void RestoreExport()
{
    if (!g_exportSlot) return;
    DWORD old;
    if (VirtualProtect(g_exportSlot, 4, PAGE_READWRITE, &old)) { *g_exportSlot = g_exportRva; VirtualProtect(g_exportSlot, 4, old, &old); }
    g_exportSlot = nullptr;
}

struct DllLoaded { ULONG flags; const UNICODE_STRING* fullName; const UNICODE_STRING* baseName; void* base; ULONG size; };
inline void* g_cookie;

inline VOID CALLBACK OnDllLoaded(ULONG reason, const DllLoaded* d, void*)
{
    constexpr wchar_t name[] = L"d3d9.dll";
    if (reason != 1 || g_exportSlot || !d || !d->baseName) return;
    if (d->baseName->Length != sizeof name - sizeof(wchar_t) || _wcsnicmp(d->baseName->Buffer, name, _countof(name) - 1)) return;
    const char* why = PatchExport(static_cast<HMODULE>(d->base));
    if (!why) StartCensus();
    if (g_report) g_report(!why, why ? why : "d3d9.dll mapped: Direct3DCreate9 goes through the layer");
}

// Arms the layer for module forModule (its calls to Direct3DCreate9 get it). Refused when
// that module is loaded already: its device may exist (the test arms for itself).
inline bool Arm(const wchar_t* forModule, void (*report)(bool ok, const char* why), char* why, size_t n, bool mayBeLoaded = false)
{
    wcsncpy_s(g_forModule, forModule, _TRUNCATE);
    if (!mayBeLoaded && GetModuleHandleW(forModule)) { snprintf(why, n, "%ls is loaded already", forModule); return false; }
    g_report = report;
    if (HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll"))
    {
        const char* w = PatchExport(d3d9);
        if (w) { snprintf(why, n, "%s", w); return false; }
        StartCensus();
        snprintf(why, n, "d3d9.dll was loaded: Direct3DCreate9 goes through the layer");
        return true;
    }
    using DllNotify = VOID(CALLBACK*)(ULONG, const DllLoaded*, void*);
    using Register = LONG(NTAPI*)(ULONG, DllNotify, void*, void**);
    auto reg = reinterpret_cast<Register>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"));
    if (!reg) { snprintf(why, n, "no loader notification"); return false; }
    if (reg(0, OnDllLoaded, nullptr, &g_cookie) < 0) { snprintf(why, n, "loader notification refused"); return false; }
    snprintf(why, n, "waiting for d3d9.dll");
    return true;
}
}
