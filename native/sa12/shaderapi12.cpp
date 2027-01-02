// Native D3D12 shader API for GMod x64 (docs/shaderapi-d3d12.md).
//
// Implements the shader API interfaces the material system loads from shaderapidx9.dll
// (IShaderDeviceMgr, IShaderDevice, IShaderAPI, IShaderShadow, the hardware config) directly on
// Direct3D 12. Compiled against the reference interface headers (sdk2013) in a translation unit
// of its own; the module reaches it through the C functions at the end (sa12_hook.h).
//
// Interface methods that are not implemented yet are counted stubs (sa12_stubs.h, generated):
// each logs its name once when reached.
#include <unordered_map>
#include <windows.h>
#include <intrin.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <algorithm>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "shaderapi/ishaderapi.h"
#include "shaderapi/IShaderDevice.h"
#include "shaderapi/ishadershadow.h"
#include "shaderapi/ishaderutil.h"
#include "sa12_import.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/materialsystem_config.h"
#include "IHardwareConfigInternal.h"
#include "materialsystem/idebugtextureinfo.h"
#include "materialsystem/ivballoctracker.h"
#include "materialsystem/imesh.h"
#include "sa12_stubs.h"
#include "parallel.h"
#include "sa12_parallel.h"
#include "shadow.h"
#include "frame.h"
#include "shaders.h"
#include "vertexdesc.h"
#include "dynamic.h"
#include "mesh.h"
#include "memory_pools.h"
#include "ff.h"
#include "draw.h"
#include "warmup.h"
#include "normalization_cube.h"
#include "vtf/vtf.h"
#include "pixelwriter.h"
#include "texture.h"
#include "queries.h"
#include "../telemetry.h"
#include "../render/frame_records.h"
#include "shaderapi/commandbuffer.h"
#include "mathlib/lightdesc.h"
#include "renderparm.h"
#include "materialsystem/ishadersystem_declarations.h"

using Microsoft::WRL::ComPtr;

#pragma comment(lib, "advapi32.lib")     // RegGetValueW: the processor's clock for dxsupport.cfg

extern "C" void* Sa12CreateInterfaceImpl(const char* name, int* rc);

namespace sa12
{
// ---------------------------------------------------------------- log

static void (*g_log)(const char*) = nullptr;
// The shared frame profiler (core/g64core.h), set by the module once the core is loaded: render-thread
// stages per frame, so a slow frame's report shows where the render thread spent it.
// g_profAdd is published last (release), so a thread that sees it also sees the ids and the namer.
enum ProfStage { ProfPresent, ProfDrawMesh, ProfCommit, ProfPass, ProfTextures, ProfGpuWait, ProfStages };
static std::atomic<void (*)(int id, uint64_t ticks)> g_profAdd{ nullptr };
static void (*g_profName)(const char* name) = nullptr;
static int g_profIds[ProfStages] = { -1, -1, -1, -1, -1, -1 };
static inline void Prof(ProfStage stage, uint64_t ticks)
{
    const auto add = g_profAdd.load(std::memory_order_acquire);
    if (!add) return;
    static thread_local bool named;         // a thread that draws; the core keeps the first name a thread gets
    if (!named)
    {
        named = true;
        g_profName("render");
    }
    add(g_profIds[stage], ProfToQpc(ticks));   // the core counts in QueryPerformanceCounter ticks
}
// Called at the end of every Present on the thread that presents, with all totals so far; null until a session is recorded
// (render/render_main.cpp). While it is set the 10 s report lines, which say the same, are left out of the log.
static std::atomic<void (*)(const G64PresentTotals&)> g_presentSink{ nullptr };
static void TellPresent();
static CreateInterfaceFn g_stockFactory = nullptr;

static void Say(const char* fmt, ...)
{
    char b[1024];
    va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    if (g_log) g_log(b); else OutputDebugStringA(b);
}

static std::atomic<uint8_t> g_stubSeen[StubCount];

// ---- One-frame draw trace (diagnostic) -------------------------------------------------------
// A file named trace-frame in the gthruster64 folder (beside bin\win64, which holds this module) asks for it: Present looks
// every 30 frames, deletes the file, and the next whole frame logs each draw (material, shaders, state, target, viewport, the
// textures of samplers 0-7), 4000 lines at most. Present and the draws run on the same thread; the state is atomic anyway.
enum TraceState { TraceIdle, TraceArmed, TraceOn };
static std::atomic<int> g_traceFrame{ TraceIdle };
static int g_traceLines = 0;
static std::unordered_map<uint64_t, int> g_traceConstantDumps;   // draws whose constants a trace has written, per shader pair
static constexpr int TraceMaxLines = 4000;

static std::wstring TraceRequestPath()
{
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&TraceRequestPath), &self) || !GetModuleFileNameW(self, path, MAX_PATH))
        return {};
    std::wstring dir = path;
    for (int up = 0; up < 3; up++) dir.resize(dir.find_last_of(L"\\/"));   // module, win64, bin
    return dir + L"\\trace-frame";
}

static void TraceHdrState();     // after the hardware config

static void TraceFrameTick()
{
    static unsigned presents = 0;
    static const std::wstring request = TraceRequestPath();
    switch (g_traceFrame.load(std::memory_order_relaxed))
    {
    case TraceOn: g_traceFrame.store(TraceIdle, std::memory_order_relaxed); Say("trace: frame ends, %d draws", g_traceLines); return;
    case TraceArmed: g_traceFrame.store(TraceOn, std::memory_order_relaxed); g_traceLines = 0; g_traceConstantDumps.clear(); Say("trace: frame begins"); TraceHdrState(); return;
    default: break;
    }
    if (++presents % 30 || request.empty() || GetFileAttributesW(request.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    DeleteFileW(request.c_str());
    g_traceFrame.store(TraceArmed, std::memory_order_relaxed);
}

// LOCK_SHADERAPI: with the queued material system (mat_queue_mode 2) draws come from the render
// thread while texture uploads and snapshots can come from the main thread; every entry point
// that records into the command list holds this (recursive: the API calls itself).
static std::recursive_mutex g_apiLock;
// A parallel run's threads take no lock: the render thread holds it for the whole run (Sa12RunBegin to Sa12RunEnd), and one doing
// the render thread's work (HomeWork) does it under that hold.
struct ApiLock
{
    ApiLock() : held(!InRun() && !t_homeWork) { if (held) g_apiLock.lock(); }
    ~ApiLock() { if (held) g_apiLock.unlock(); }
    ApiLock(const ApiLock&) = delete;
    ApiLock& operator=(const ApiLock&) = delete;
    const bool held;
};
static std::atomic<uint64_t> g_stubCalls{ 0 };
static std::atomic<DWORD> g_presentTid{ 0 };   // the thread that called Present last
void Unimplemented(int id, const char* name)
{
    g_stubCalls++;
    if (id >= 0 && id < StubCount && !g_stubSeen[id].exchange(1)) Say("shaderapi12: not implemented yet: %s", name);
}

// ---------------------------------------------------------------- D3D12 entry points

struct Apis
{
    HMODULE d3d12 = nullptr, dxgi = nullptr;
    PFN_D3D12_CREATE_DEVICE createDevice = nullptr;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize = nullptr;
    HRESULT(WINAPI* createFactory2)(UINT, REFIID, void**) = nullptr;
    const char* Load()
    {
        if (createDevice) return nullptr;
        d3d12 = LoadLibraryW(L"d3d12.dll");
        dxgi = LoadLibraryW(L"dxgi.dll");
        if (!d3d12 || !dxgi) return "d3d12.dll or dxgi.dll is missing";
        createDevice = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice"));
        createFactory2 = reinterpret_cast<decltype(createFactory2)>(GetProcAddress(dxgi, "CreateDXGIFactory2"));
        serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(d3d12, "D3D12SerializeRootSignature"));
        if (!createDevice || !createFactory2) return "D3D12CreateDevice or CreateDXGIFactory2 not exported";
        return nullptr;
    }
};
static Apis g_apis;

// ---------------------------------------------------------------- dxsupport.cfg

// The text config the stock shader API reads for recommended settings, parsed into a tree of
// our own. Values keep their text; numbers are typed as KeyValues types them.
struct Kv
{
    std::string name, value;
    bool leaf = false;
    std::vector<Kv> sub;
    const Kv* Find(const char* n) const { for (auto& k : sub) if (!_stricmp(k.name.c_str(), n)) return &k; return nullptr; }
    const char* Str(const char* n, const char* def) const { const Kv* k = Find(n); return k && k->leaf ? k->value.c_str() : def; }
    int Int(const char* n, int def) const { const char* s = Str(n, nullptr); return s ? atoi(s) : def; }
    int Hex(const char* n) const
    {
        const char* s = Str(n, nullptr);
        if (!s) return -1;
        char* e; long v = strtol(s, &e, 16);
        return e != s ? int(v) : -1;
    }
};

// Q_stristr: s contains what, case ignored.
static bool StrIStr(const char* s, const char* what)
{
    size_t n = strlen(what);
    for (; *s; s++) if (!_strnicmp(s, what, n)) return true;
    return false;
}

static bool KvCondition(const std::string& c)
{
    // [$WIN32], [!$X360], [$WIN32 && !$X360] ...: Windows PC conditions hold, console and other
    // platform ones do not
    bool result = true;
    size_t i = 0;
    while (i < c.size())
    {
        bool neg = false;
        while (i < c.size() && (c[i] == ' ' || c[i] == '&' || c[i] == '|')) i++;
        if (i < c.size() && c[i] == '!') { neg = true; i++; }
        if (i < c.size() && c[i] == '$') i++;
        size_t s = i;
        while (i < c.size() && (isalnum(uint8_t(c[i])) || c[i] == '_')) i++;
        std::string t = c.substr(s, i - s);
        if (t.empty()) { i++; continue; }
        bool v = t == "WIN32" || t == "WINDOWS" || t == "WIN64";
        if (neg) v = !v;
        result = result && v;
    }
    return result;
}

static bool KvParse(const char*& p, const char* e, Kv& into, int depth)
{
    auto skip = [&]
    {
        for (;;)
        {
            while (p < e && isspace(uint8_t(*p))) p++;
            if (p + 1 < e && p[0] == '/' && p[1] == '/') { while (p < e && *p != '\n') p++; continue; }
            break;
        }
    };
    auto token = [&](std::string& t, bool& quoted) -> bool
    {
        skip();
        if (p >= e) return false;
        quoted = false;
        if (*p == '{' || *p == '}') { t.assign(p, 1); p++; return true; }
        if (*p == '"')
        {
            quoted = true; p++;
            const char* s = p;
            while (p < e && *p != '"') p++;
            t.assign(s, p);
            if (p < e) p++;
            return true;
        }
        const char* s = p;
        while (p < e && !isspace(uint8_t(*p)) && *p != '{' && *p != '}' && *p != '"') p++;
        t.assign(s, p);
        return true;
    };
    for (;;)
    {
        std::string name; bool q;
        if (!token(name, q)) return depth == 0;
        if (!q && name == "}") return depth > 0;
        std::string val;
        if (!token(val, q)) return false;
        Kv k; k.name = name;
        if (!q && val == "{")
        {
            if (!KvParse(p, e, k, depth + 1)) return false;
            // an optional condition after the block
            const char* save = p; skip();
            if (p < e && *p == '[') { const char* s = ++p; while (p < e && *p != ']') p++; std::string c(s, p); if (p < e) p++; if (!KvCondition(c)) continue; }
            else p = save;
            into.sub.push_back(std::move(k));
            continue;
        }
        k.leaf = true; k.value = val;
        const char* save = p; skip();
        if (p < e && *p == '[') { const char* s = ++p; while (p < e && *p != ']') p++; std::string c(s, p); if (p < e) p++; if (!KvCondition(c)) continue; }
        else p = save;
        into.sub.push_back(std::move(k));
    }
}

static std::unique_ptr<Kv> LoadDxSupport(const wchar_t* exeDir = nullptr)
{
    // the stock module reads it from EXECUTABLE_PATH: the game's bin folder (the exe is in bin\win64)
    std::wstring dir;
    if (exeDir) { dir = exeDir; dir += L"\\"; }
    else
    {
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        dir = exe; dir.resize(dir.find_last_of(L"\\/") + 1);
    }
    const wchar_t* tries[] = { L"bin\\dxsupport.cfg", L"..\\dxsupport.cfg", L"dxsupport.cfg", L"..\\..\\bin\\dxsupport.cfg" };
    for (auto* t : tries)
    {
        FILE* f = nullptr;
        if (_wfopen_s(&f, (dir + t).c_str(), L"rb") || !f) continue;
        std::string text;
        char buf[65536]; size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
        fclose(f);
        auto root = std::make_unique<Kv>();
        const char* p = text.data();
        if (!KvParse(p, p + text.size(), *root, 0) || root->sub.empty()) continue;
        Say("shaderapi12: read %ls (%zu groups)", t, root->sub[0].sub.size());
        auto top = std::make_unique<Kv>(std::move(root->sub[0]));   // "dxsupport" { ... }
        return top;
    }
    Say("shaderapi12: dxsupport.cfg not found: no recommended settings");
    return nullptr;
}

// ---------------------------------------------------------------- the game's KeyValues

// GMod's KeyValues (tier1, linked into each module): 0x40 bytes, made and freed through
// vstdlib's KeyValuesSystem. Layout observed in materialsystem.dll's KeyValues constructor:
// +0 key symbol, +8 string, +0x10 wide string, +0x18 value, +0x20 type, +0x21 escapes,
// +0x22 conditionals, +0x28 peer, +0x30 first subkey, +0x38 chain.
struct KvNode
{
    int32_t key, pad0;
    char* str;
    wchar_t* wstr;
    union { int i; float f; void* p; uint8_t c[4]; } v;
    uint8_t type, escapes, conditionals, pad1;
    uint32_t pad2;
    KvNode *peer, *sub, *chain;
};
static_assert(sizeof(KvNode) == 0x40, "KeyValues layout");
enum { KvNone = 0, KvString, KvInt, KvFloat };

struct KvSystem
{
    struct Vt
    {
        void (*registerSize)(void*, int);
        void* (*alloc)(void*, int);
        void (*free_)(void*, void*);
        int (*symbol)(void*, const char*, bool);
    };
    void* self = nullptr;
    bool Init()
    {
        if (self) return true;
        HMODULE v = GetModuleHandleW(L"vstdlib.dll");
        auto get = v ? reinterpret_cast<void* (*)()>(GetProcAddress(v, "KeyValuesSystem")) : nullptr;
        self = get ? get() : nullptr;
        return self != nullptr;
    }
    const Vt& vt() const { return **reinterpret_cast<Vt* const*>(self); }
    int Symbol(const char* s, bool create) { return vt().symbol(self, s, create); }
    KvNode* New(const char* name)
    {
        auto* k = static_cast<KvNode*>(vt().alloc(self, int(sizeof(KvNode))));
        if (!k) return nullptr;
        memset(k, 0, sizeof *k);
        k->key = Symbol(name, true);
        k->conditionals = 1;
        return k;
    }
};
static KvSystem g_kvs;

static KvNode* KvFind(KvNode* parent, const char* name, bool create)
{
    int sym = g_kvs.Symbol(name, create);
    if (sym == -1 && !create) return nullptr;
    KvNode* last = nullptr;
    for (KvNode* k = parent->sub; k; k = k->peer) { if (k->key == sym) return k; last = k; }
    if (!create) return nullptr;
    KvNode* k = g_kvs.New(name);
    if (!k) return nullptr;
    if (last) last->peer = k; else parent->sub = k;
    return k;
}

// AddKey of the reference: numbers become ints or floats as KeyValues parsing types them; other
// text is left out (the configuration's string values are not read back as strings).
static void KvAdd(KvNode* dst, const Kv& src)
{
    if (!src.leaf) return;
    const char* s = src.value.c_str();
    char* e;
    long iv = strtol(s, &e, 10);
    if (*s && !*e)
    {
        if (KvNode* k = KvFind(dst, src.name.c_str(), true)) { k->v.i = int(iv); k->type = KvInt; }
        return;
    }
    double fv = strtod(s, &e);
    if (*s && !*e && !strchr(s, 'x') && !strchr(s, 'X'))
    {
        if (KvNode* k = KvFind(dst, src.name.c_str(), true)) { k->v.f = float(fv); k->type = KvFloat; }
    }
}

// ---------------------------------------------------------------- adapters

struct Adapter
{
    ComPtr<IDXGIAdapter1> dxgi;
    DXGI_ADAPTER_DESC1 desc{};
    std::vector<DXGI_MODE_DESC> modes;
    std::wstring outputName;   // the GDI name of the adapter's first monitor (\\.\DISPLAY1); empty without one
    int dxLevel = 95, maxDxLevel = 95;
    LARGE_INTEGER driver{};
};

static void StopWarmup();
static void CloseGameFiles();
static void ArmLossReport();
static bool SceneMultisampled();     // the anti-aliasing method draws the scene multisampled
class DeviceMgr;
static DeviceMgr* g_mgr = nullptr;
class HwConfig;
static HwConfig* g_hw = nullptr;
IShaderUtil* Util();

// The engine's ConVars are found through vstdlib's ICvar, which GMod registers as VEngineCvar004
// (the 2013 SDK's version; checked in the shipped vstdlib: slots 12 and 13 are FindVar, through
// FindCommandBase at 10 and 11). GMod's ConVar keeps the reference's x64 layout (name +0x18,
// parent +0x38, int value +0x58: qms.h).
enum class ConVarLookup { NotLoaded, NoInterface, NotRegistered, Found };
static ConVarLookup FindConVar(const char* name, void*& var)
{
    var = nullptr;
    HMODULE v = GetModuleHandleW(L"vstdlib.dll");
    auto create = v ? reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(v, "CreateInterface")) : nullptr;
    if (!create) return ConVarLookup::NotLoaded;
    void* cvar = nullptr;
    for (const char* version : { "VEngineCvar004", "VEngineCvar007" })
        if ((cvar = create(version, nullptr)) != nullptr) break;
    if (!cvar) return ConVarLookup::NoInterface;
    using Find = void* (__fastcall*)(void*, const char*);
    void** vt = *static_cast<void***>(cvar);
    for (int slot : { 12, 13 })
    {
        __try
        {
            void* p = reinterpret_cast<Find>(vt[slot])(cvar, name);
            const char* found = p ? *reinterpret_cast<const char**>(static_cast<char*>(p) + 0x18) : nullptr;
            if (found && !strcmp(found, name)) { var = p; return ConVarLookup::Found; }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return ConVarLookup::NotRegistered;
}

// mat_hdr_level, the engine's ConVar (the reference's GetHDRType reads it). 2, the ConVar's
// default, when it cannot be read (offline tests).
// The shader DLL asks for the HDR type several times per draw (on the render thread), so the
// lookup must never repeat per call: it is resolved once, and while vstdlib is not loaded it is
// retried at most once a second.
static int HdrLevel()
{
    static std::atomic<void*> found{ nullptr };
    static std::atomic<int> state{ 0 };            // 0 not tried, 1 resolved (found or not), 2 resolving
    static std::atomic<ULONGLONG> retryAt{ 0 };
    void* var = found.load(std::memory_order_acquire);
    if (!var && state.load(std::memory_order_acquire) != 1)
    {
        int expect = 0;
        ULONGLONG now = GetTickCount64();
        if (now >= retryAt.load(std::memory_order_relaxed) && state.compare_exchange_strong(expect, 2))
        {
            ConVarLookup lookup = FindConVar("mat_hdr_level", var);
            if (lookup == ConVarLookup::NotLoaded || lookup == ConVarLookup::NoInterface)
            {
                // not loaded yet (or no ICvar at all): try again in a second
                retryAt.store(now + 1000, std::memory_order_relaxed);
                state.store(lookup == ConVarLookup::NoInterface ? 1 : 0, std::memory_order_release);
                return 2;
            }
            // the ConVar is registered by a DLL that may load after the first call: look again
            // later while it is missing, else never again
            if (var) { found.store(var, std::memory_order_release); state.store(1, std::memory_order_release); }
            else { retryAt.store(now + 1000, std::memory_order_relaxed); state.store(0, std::memory_order_release); }
        }
    }
    if (!var) return 2;
    __try
    {
        void* parent = *reinterpret_cast<void**>(static_cast<char*>(var) + 0x38);
        return *reinterpret_cast<int*>(static_cast<char*>(parent ? parent : var) + 0x58);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 2; }
}

// ---------------------------------------------------------------- hardware config

static std::atomic<bool> g_gpuFlex{false};   // gfx_gpu_flex (Sa12SetGpuFlex)
static thread_local bool t_stockVertexTextures = false;   // Sa12StockVertexTextures

// What the D3D12 device can do, on Source's scale. Shader model 3.0 paths, 4096 vertex
// constants' worth of headroom reported as the reference's maximum for SM3, floating-point HDR.
class HwConfig final : public Stub_IHardwareConfigInternal<Stub_IMaterialSystemHardwareConfig<IHardwareConfigInternal>>
{
public:
    int dxLevel = 95, maxDxLevel = 95;
    std::atomic<bool> hdrEnabled{ false };   // set by the engine, read by the threads that load textures and draw
    int vramMB = 0;
    // fog colour in linear space (CShaderDeviceMgrDx8::ComputeCapsFromD3D): NVIDIA, DX10-class
    // AMD and Intel's DX10-blending parts; every D3D12 part of the first two is DX10-class
    bool fogLinear = true, fogAlwaysLinear = true;

    bool HasDestAlphaBuffer() const override { return true; }
    bool HasStencilBuffer() const override { return true; }
    int GetFrameBufferColorDepth() const override { return 4; }
    int GetSamplerCount() const override { return 16; }
    bool HasSetDeviceGammaRamp() const override { return false; }
    bool SupportsCompressedTextures() const override { return true; }
    VertexCompressionType_t SupportsCompressedVertices() const override { return VERTEX_COMPRESSION_ON; }
    bool SupportsVertexAndPixelShaders() const override { return true; }
    bool SupportsPixelShaders_1_4() const override { return true; }
    bool SupportsStaticControlFlow() const override { return true; }
    bool SupportsPixelShaders_2_0() const override { return true; }
    bool SupportsVertexShaders_2_0() const override { return true; }
    int MaximumAnisotropicLevel() const override { return 16; }
    int MaxTextureWidth() const override { return 16384; }
    int MaxTextureHeight() const override { return 16384; }
    int TextureMemorySize() const override { return vramMB > 2047 ? 0x7FFFFFFF : vramMB << 20; }
    bool SupportsOverbright() const override { return true; }
    bool SupportsCubeMaps() const override { return true; }
    bool SupportsMipmappedCubemaps() const override { return true; }
    bool SupportsNonPow2Textures() const override { return true; }
    // clamped to 2 as the reference does (fixed function only); the fixed-function emulation
    // keeps its own 8 stages (ff.h)
    int GetTextureStageCount() const override { return 2; }
    int NumVertexShaderConstants() const override { return 256; }   // below 1536: MorphAccumulate reads its weights from the texture
    int NumPixelShaderConstants() const override { return 32; }     // ps 2.0 and later, as the reference counts them
    int MaxNumLights() const override { return 4; }
    bool SupportsHardwareLighting() const override { return true; }
    int MaxBlendMatrices() const override { return 4; }
    int MaxBlendMatrixIndices() const override { return 256; }
    int MaxTextureAspectRatio() const override { return 16384; }
    int MaxVertexShaderBlendMatrices() const override { return 53; }
    int MaxUserClipPlanes() const override { return 6; }
    bool UseFastClipping() const override { return false; }
    // the configured level (mat_dxlevel) when it is lower, as CHardwareConfig::GetDXSupportLevel
    int GetDXSupportLevel() const override
    {
        IShaderUtil* u = Util();
        int cfg = u ? u->GetConfig().dxSupportLevel : 0;
        return cfg ? (std::min)(cfg, dxLevel) : dxLevel;
    }
    const char* GetShaderDLLName() const override { return "DEFAULT"; }
    bool ReadPixelsFromFrontBuffer() const override { return false; }
    bool PreferDynamicTextures() const override { return true; }      // D3DCAPS2_DYNAMICTEXTURES
    bool SupportsHDR() const override { return false; }
    bool HasProjectedBumpEnv() const override { return false; }
    bool SupportsSpheremapping() const override { return false; }
    bool NeedsAAClamp() const override { return false; }
    bool NeedsATICentroidHack() const override { return false; }
    bool SupportsColorOnSecondStream() const override { return true; }
    bool SupportsStaticPlusDynamicLighting() const override { return true; }
    bool PreferReducedFillrate() const override { return false; }
    int GetMaxDXSupportLevel() const override { return maxDxLevel; }
    bool SpecifiesFogColorInLinearSpace() const override { return fogLinear; }
    bool SupportsSRGB() const override { return true; }
    bool FakeSRGBWrite() const override { return false; }
    bool CanDoSRGBReadFromRTs() const override { return true; }
    bool SupportsGLMixedSizeTargets() const override { return false; }
    bool IsAAEnabled() const override { return SceneMultisampled(); }
    int GetVertexTextureCount() const override { return 4; }
    int GetMaxVertexTextureDimension() const override { return 4096; }
    int MaxTextureDepth() const override { return 2048; }
    // integer HDR, as the reference picks it unless mat_hdr_level is 3 (shaders tone-map for it);
    // on when enabled, mat_hdr_level is 2 or more and the level is 90 or more (CHardwareConfig)
    HDRType_t GetHDRType() const override
    {
        return hdrEnabled && HdrLevel() >= 2 && GetDXSupportLevel() >= 90 ? HDR_TYPE_INTEGER : HDR_TYPE_NONE;
    }
    HDRType_t GetHardwareHDRType() const override { return HDR_TYPE_INTEGER; }
    bool SupportsPixelShaders_2_b() const override { return true; }
    bool SupportsStreamOffset() const override { return true; }
    int StencilBufferBits() const override { return 8; }
    int MaxViewports() const override { return 1; }
    void OverrideStreamOffsetSupport(bool, bool) override {}
    int GetShadowFilterMode() const override { return 0; }
    int NeedsShaderSRGBConversion() const override { return 0; }
    bool UsesSRGBCorrectBlending() const override { return true; }
    bool SupportsShaderModel_3_0() const override { return true; }
    // Stock answers false on every card (CHardwareConfig slot 65 is a shared `return false`), so stock shaders take their
    // vs20/ps20b paths and flex on the CPU. gfx_gpu_flex (and our studiorender, which has no CPU flex) turns on the
    // vs30/ps30 paths with their hardware morph.
    bool HasFastVertexTextures() const override { return g_gpuFlex.load(std::memory_order_relaxed) && !t_stockVertexTextures; }
    // 0: the stock studiorender then marks every flexed group as not for hardware morphing (0x60be0) and never makes a morph; it flexes
    // through the flex mesh. Our studiorender does not ask: it has one morph per draw.
    int MaxHWMorphBatchCount() const override { return 0; }
    bool ActuallySupportsPixelShaders_2_b() const override { return true; }
    bool SupportsHDRMode(HDRType_t t) const override { return t == HDR_TYPE_NONE || t == HDR_TYPE_FLOAT || t == HDR_TYPE_INTEGER; }
    bool GetHDREnabled() const override { return hdrEnabled; }
    void SetHDREnabled(bool b) override { hdrEnabled = b; }
    bool SupportsBorderColor() const override { return false; }      // CheckBorderColorSupport: false on PC
    bool SupportsFetch4() const override { return false; }
    const char* GetHWSpecificShaderDLLName() const override { return nullptr; }
};

// ---------------------------------------------------------------- device manager

class DeviceMgr final : public Stub_IShaderDeviceMgr<Stub_IAppSystem<IShaderDeviceMgr>>
{
public:
    std::vector<Adapter> adapters;
    ComPtr<IDXGIFactory6> factory;
    std::unique_ptr<Kv> dxsupport;
    bool dxsupportRead = false;
    int current = 0;
    std::vector<ShaderModeChangeCallbackFunc_t> modeCallbacks;
    CreateInterfaceFn appFactory = nullptr;

    // IAppSystem
    bool Connect(CreateInterfaceFn f) override { appFactory = f; return true; }
    void Disconnect() override { appFactory = nullptr; }
    void* QueryInterface(const char* name) override
    {
        if (!_stricmp(name, SHADER_DEVICE_MGR_INTERFACE_VERSION)) return static_cast<IShaderDeviceMgr*>(this);
        if (!_stricmp(name, MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION)) return static_cast<IMaterialSystemHardwareConfig*>(g_hw);
        return nullptr;
    }
    InitReturnVal_t Init() override
    {
        if (const char* why = g_apis.Load()) { Say("shaderapi12: %s", why); return INIT_FAILED; }
        if (FAILED(g_apis.createFactory2(0, IID_PPV_ARGS(&factory)))) { Say("shaderapi12: no DXGI 1.6 factory"); return INIT_FAILED; }
        Enumerate();
        return adapters.empty() ? INIT_FAILED : INIT_OK;
    }
    void Shutdown() override { StopWarmup(); CloseGameFiles(); adapters.clear(); factory.Reset(); }

    void Enumerate()
    {
        adapters.clear();
        ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)) != DXGI_ERROR_NOT_FOUND; i++, a.Reset())
        {
            Adapter ad;
            a->GetDesc1(&ad.desc);
            if (ad.desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            if (FAILED(g_apis.createDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr))) continue;
            ad.dxgi = a;
            a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &ad.driver);
            ComPtr<IDXGIOutput> out;
            if (SUCCEEDED(a->EnumOutputs(0, &out)))
            {
                DXGI_OUTPUT_DESC outDesc{};
                if (SUCCEEDED(out->GetDesc(&outDesc))) ad.outputName = outDesc.DeviceName;
                UINT n = 0;
                out->GetDisplayModeList(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &n, nullptr);
                ad.modes.resize(n);
                if (n) out->GetDisplayModeList(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &n, ad.modes.data());
                // whole hertz, as D3D9 lists them (59.94 is 60), one entry per size and rate
                std::vector<DXGI_MODE_DESC> u;
                for (auto m : ad.modes)
                {
                    m.RefreshRate = { WholeHz(m.RefreshRate), 1 };
                    bool dup = false;
                    for (auto& x : u) if (x.Width == m.Width && x.Height == m.Height && x.RefreshRate.Numerator == m.RefreshRate.Numerator) dup = true;
                    if (!dup) u.push_back(m);
                }
                ad.modes.swap(u);
            }
            adapters.push_back(std::move(ad));
        }
        Say("shaderapi12: %zu D3D12 adapters", adapters.size());
        for (auto& ad : adapters) Say("shaderapi12:   %ls, %llu MB, %zu modes", ad.desc.Description, (unsigned long long)(ad.desc.DedicatedVideoMemory >> 20), ad.modes.size());
    }

    static UINT WholeHz(DXGI_RATIONAL r) { return r.Denominator ? (r.Numerator + r.Denominator / 2) / r.Denominator : r.Numerator; }

    const Kv* DxSupport()
    {
        if (!dxsupportRead) { dxsupportRead = true; dxsupport = LoadDxSupport(); }
        return dxsupport.get();
    }

    // IShaderDeviceMgr
    int GetAdapterCount() const override { return int(adapters.size()); }
    void GetAdapterInfo(int n, MaterialAdapterInfo_t& info) const override
    {
        memset(&info, 0, sizeof info);
        if (n < 0 || n >= int(adapters.size())) return;
        auto& a = adapters[n];
        WideCharToMultiByte(CP_UTF8, 0, a.desc.Description, -1, info.m_pDriverName, sizeof info.m_pDriverName, nullptr, nullptr);
        info.m_VendorID = a.desc.VendorId; info.m_DeviceID = a.desc.DeviceId; info.m_SubSysID = a.desc.SubSysId; info.m_Revision = a.desc.Revision;
        info.m_nDXSupportLevel = a.dxLevel; info.m_nMaxDXSupportLevel = a.maxDxLevel;
        info.m_nDriverVersionHigh = a.driver.HighPart; info.m_nDriverVersionLow = a.driver.LowPart;
    }
    static int ClosestDxLevel(int l)
    {
        if (l < 90) return 90;
        if (l <= 94) return 90;
        if (l <= 99) return 95;
        return 100;
    }
    bool GetRecommendedConfigurationInfo(int n, int dxLevel, KeyValues* conf) override
    {
        if (n < 0 || n >= int(adapters.size()) || !conf) return false;
        auto& a = adapters[n];
        if (!dxLevel) dxLevel = a.dxLevel;
        dxLevel = ClosestDxLevel(dxLevel);
        if (dxLevel > a.maxDxLevel) return false;
        const Kv* cfg = DxSupport();
        if (!cfg) return true;
        if (!g_kvs.Init()) { Say("shaderapi12: no KeyValuesSystem: recommended settings left out"); return true; }
        auto* dst = reinterpret_cast<KvNode*>(conf);
        int vendor = int(a.desc.VendorId), device = int(a.desc.DeviceId);
        const Kv *byLevel = nullptr, *byLevelVendor = nullptr, *byCard = nullptr;
        for (auto& g : cfg->sub)
        {
            int lvl = g.Int("name", 0);
            if (!byLevel && lvl == dxLevel) byLevel = &g;
            if (!byLevelVendor && lvl == dxLevel && g.Hex("VendorID") == vendor) byLevelVendor = &g;
            if (!byCard && g.Hex("VendorID") == vendor && device >= g.Hex("MinDeviceID") && device <= g.Hex("MaxDeviceID")) byCard = &g;
        }
        auto load = [&](const Kv* g) { if (g) for (auto& k : g->sub) KvAdd(dst, k); };
        if (byCard && byCard->Hex("MinDeviceID") == 0 && byCard->Hex("MaxDeviceID") == 0xffff) { load(byLevel); load(byCard); load(byLevelVendor); }
        else { load(byLevel); load(byCard); }
        // CPU, memory and video memory groups
        {
            // the processor's vendor (CPUID) and clock: the AMD or Intel group of its speed
            int r[4]; __cpuid(r, 0);
            char vendorId[13] = {}; memcpy(vendorId, &r[1], 4); memcpy(vendorId + 4, &r[3], 4); memcpy(vendorId + 8, &r[2], 4);
            bool amd = strstr(vendorId, "AMD") != nullptr;
            DWORD mhz = 0, size = sizeof mhz;
            RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"~MHz", RRF_RT_REG_DWORD, nullptr, &mhz, &size);
            for (auto& g : cfg->sub)
            {
                const char* name = g.Str("name", nullptr);
                if (!name || !StrIStr(name, amd ? "AMD" : "Intel")) continue;
                int lo = g.Int("min megahertz", -1), hi = g.Int("max megahertz", -1);
                if (lo == -1 || hi == -1) continue;
                if (lo <= int(mhz) && int(mhz) < hi) { load(&g); break; }
            }
        }
        MEMORYSTATUSEX ms{ sizeof ms }; GlobalMemoryStatusEx(&ms);
        int ramMB = int(ms.ullTotalPhys >> 20);
        int vidMB = int((std::min<uint64_t>)(a.desc.DedicatedVideoMemory >> 20, 0x7FFFFFFF));
        for (auto& g : cfg->sub)
        {
            int lo = g.Int("min megabytes", -1), hi = g.Int("max megabytes", -1);
            if (lo != -1 && hi != -1 && lo <= ramMB && ramMB < hi) { load(&g); break; }
        }
        for (auto& g : cfg->sub)
        {
            int lo = g.Int("min megatexels", -1), hi = g.Int("max megatexels", -1);
            if (lo == -1 || hi == -1 || !(lo <= vidMB && vidMB < hi)) continue;
            const char* pm = g.Str("ConVar.mat_picmip", nullptr);
            if (pm && (dxLevel == a.maxDxLevel || vidMB < 100))
            {
                KvNode* cur = KvFind(dst, "ConVar.mat_picmip", false);
                int old = cur && cur->type == KvInt ? cur->v.i : 0;
                if (KvNode* k = KvFind(dst, "ConVar.mat_picmip", true)) { k->v.i = (std::max)(atoi(pm), old); k->type = KvInt; }
            }
            break;
        }
        if (KvNode* k = KvFind(dst, "ConVar.mat_dxlevel", true)) { k->v.i = dxLevel; k->type = KvInt; }
        return true;
    }
    int GetModeCount(int n) const override { return n >= 0 && n < int(adapters.size()) ? int(adapters[n].modes.size()) : 0; }
    void GetModeInfo(ShaderDisplayMode_t* info, int n, int mode) const override
    {
        if (!info || n < 0 || n >= int(adapters.size()) || mode < 0 || mode >= int(adapters[n].modes.size())) return;
        auto& m = adapters[n].modes[mode];
        info->m_nWidth = int(m.Width); info->m_nHeight = int(m.Height); info->m_Format = IMAGE_FORMAT_BGRX8888;
        info->m_nRefreshRateNumerator = int(m.RefreshRate.Numerator); info->m_nRefreshRateDenominator = 1;
    }
    // The mode the adapter's monitor shows now; the primary monitor's for an adapter without one (as D3D9's
    // GetAdapterDisplayMode, which answers per adapter).
    void GetCurrentModeInfo(ShaderDisplayMode_t* info, int n) const override
    {
        if (!info) return;
        const wchar_t* device = n >= 0 && n < int(adapters.size()) && !adapters[n].outputName.empty() ? adapters[n].outputName.c_str() : nullptr;
        DEVMODEW dm{}; dm.dmSize = sizeof dm;
        if (!EnumDisplaySettingsW(device, ENUM_CURRENT_SETTINGS, &dm) && device) EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm);
        info->m_nWidth = int(dm.dmPelsWidth); info->m_nHeight = int(dm.dmPelsHeight); info->m_Format = IMAGE_FORMAT_BGRX8888;
        info->m_nRefreshRateNumerator = int(dm.dmDisplayFrequency); info->m_nRefreshRateDenominator = 1;
    }
    bool SetAdapter(int n, int) override
    {
        if (n < 0 || n >= int(adapters.size())) return false;
        current = n;
        g_hw->dxLevel = adapters[n].dxLevel; g_hw->maxDxLevel = adapters[n].maxDxLevel;
        g_hw->vramMB = int((std::min<uint64_t>)(adapters[n].desc.DedicatedVideoMemory >> 20, 0x7FFFFFFF));
        // ComputeCapsFromD3D's fog colour space: NVIDIA (G80 and later: always linear), AMD
        // DX10-class parts, Intel's DX10-blending device ranges; other vendors gamma
        UINT vendor = adapters[n].desc.VendorId, device = adapters[n].desc.DeviceId;
        bool intelDx10 = vendor == 0x8086 && ((device >= 0x29A2 && device <= 0x2A43) || (device >= 0x0042 && device <= 0x2500));
        g_hw->fogLinear = g_hw->fogAlwaysLinear = vendor == 0x10DE || vendor == 0x1002 || intelDx10;
        return true;
    }
    CreateInterfaceFn SetMode(void* hwnd, int n, const ShaderDeviceInfo_t& mode) override;
    void AddModeChangeCallback(ShaderModeChangeCallbackFunc_t f) override { modeCallbacks.push_back(f); }
    void RemoveModeChangeCallback(ShaderModeChangeCallbackFunc_t f) override
    {
        for (size_t i = 0; i < modeCallbacks.size(); i++) if (modeCallbacks[i] == f) { modeCallbacks.erase(modeCallbacks.begin() + ptrdiff_t(i)); break; }
    }
};

// ---------------------------------------------------------------- device, shader API, shadow

static SnapshotTable s_snapshots;
static ShaderManager s_shaders;

// The game's file system as the shader files are read through it: the first slots of its base interface (VBaseFileSystem011) in
// Garry's Mod's 64-bit build. The two forms of Size are in MSVC's order, the one by name first. A file handle is a pointer.
class GameFileSlots
{
public:
    virtual int Read(void* output, int size, void* file) = 0;
    virtual int Write(const void* input, int size, void* file) = 0;
    virtual void* Open(const char* fileName, const char* options, const char* pathId) = 0;
    virtual void Close(void* file) = 0;
    virtual void Seek(void* file, int position, int seekType) = 0;
    virtual unsigned int Tell(void* file) = 0;
    virtual unsigned int SizeByName(const char* fileName, const char* pathId) = 0;
    virtual unsigned int SizeByHandle(void* file) = 0;
};
static std::atomic<GameFileSlots*> s_gameFiles{ nullptr };
// ShaderManager::gameFile: the whole file as the search paths of pathId have it; false when none has it.
static bool ReadGameFile(const char* path, const char* pathId, std::vector<uint8_t>& out)
{
    GameFileSlots* files = s_gameFiles;
    void* file = files->Open(path, "rb", pathId);
    if (!file) return false;
    out.resize(files->SizeByHandle(file));
    const bool whole = !out.empty() && files->Read(out.data(), int(out.size()), file) == int(out.size());
    files->Close(file);
    return whole;
}
// The file system outlives the shader API only until the game unloads it: from the shader API's shutdown on, the shader manager's
// threads no longer read through it.
static void CloseGameFiles() { s_shaders.SetGameFilesOpen(false); }
static void* ShaderFactory(const char* name, int* rc);     // what DeviceMgr::SetMode returns
static void InvokeModeChangeCallbacks();
static std::wstring g_gameRoot;   // the GarrysMod folder; empty: from the executable's path
// The folder of shadercache\ and gpu-lost.txt (Sa12SetDataFolder); empty: the folder of the module
// this code is linked into, which is <GarrysMod>\gthruster64\ for gthruster64-ingame.dll.
static std::wstring g_dataFolder;
static std::wstring DataFolder() { return g_dataFolder.empty() ? ShaderManager::ModuleFolder() : g_dataFolder; }
// gthruster-options.txt switches (Sa12SetSwitches, before the device is made)
static bool g_constantReuse = true, g_depthOnlyDraws = true, g_textureHeaps = true;
static bool g_instancing = false;         // shaderapi_instanced_props (docs/instanced-props.md)
static std::atomic<bool> g_skyCoverage{ false }; // gfx_sky_coverage (docs/skybox-coverage.md)
static std::atomic<bool> g_occlusion{ false };   // shaderapi_occluded_props (docs/hiz-occlusion.md); read by the game thread
static std::atomic<bool> g_farImpostors{ false };   // gfx_far_impostors (docs/impostors.md); read by the game thread
static ImageQuality g_quality;         // gfx_* switches (Sa12SetImageQuality), for the device made next
static std::atomic<bool> g_frameGeneration{ false };     // gfx_frame_generation as set (Sa12SetFrameGeneration)
// shaderapi_warmup: pipelines made ahead of their first draw (warmup.h)
static bool g_warmup = false;
static std::wstring g_warmupDir;  // tests: the folder of its files; empty: the shader cache folder
static Warmup s_warm(s_shaders, s_snapshots);

// With the validation layer on (SA12_DEBUG=1) every message of severity warning or worse goes to the log as it happens.
static void CALLBACK LogValidationMessage(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id, LPCSTR text, void*)
{
    // 820: a clear to a colour other than the resource's optimised one (the game clears to any colour)
    if (severity <= D3D12_MESSAGE_SEVERITY_WARNING && id != D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE)
        Say("shaderapi12: validation %s %d: %s", severity <= D3D12_MESSAGE_SEVERITY_ERROR ? "error" : "warning", int(id), text);
}
static void ReportValidationMessages(ID3D12Device* device)
{
    ComPtr<ID3D12InfoQueue1> queue;
    DWORD cookie = 0;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&queue))))
        queue->RegisterMessageCallback(LogValidationMessage, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
}

class Device final : public Stub_IShaderDevice<>
{
public:
    HWND wnd = nullptr;
    int adapter = 0;
    ShaderDeviceInfo_t info;
    ShaderDeviceInfo_t pendingInfo;     // ChangeVideoMode's, applied at the end of the next Present
    std::atomic<bool> pendingMode{ false };
    std::mutex pendingLock;
    Frame frame;
    Renderer render;
    Textures tex;
    Queries queries;

    bool Create(HWND w, int n, Adapter& a, const ShaderDeviceInfo_t& m)
    {
        StopWarmup();
        frame.Drain();
        queries.Destroy();
        tex.Destroy();
        render.Destroy();
        frame.Destroy();
        wnd = w; info = m; adapter = n; pendingMode = false;
        ComPtr<ID3D12Device> d;
        // offline tests: the D3D12 validation layer (SA12_DEBUG=1 in the test's environment)
        char dbg[4] = {};
        if (GetEnvironmentVariableA("SA12_DEBUG", dbg, sizeof dbg) && dbg[0] == '1')
            if (auto get = reinterpret_cast<PFN_D3D12_GET_DEBUG_INTERFACE>(GetProcAddress(g_apis.d3d12, "D3D12GetDebugInterface")))
            {
                ComPtr<ID3D12Debug> debug;
                if (SUCCEEDED(get(IID_PPV_ARGS(&debug))))
                {
                    debug->EnableDebugLayer();
                    // SA12_GPUVAL=1: also validate on the GPU (resource states and descriptors as the card reads them)
                    ComPtr<ID3D12Debug1> debug1;
                    if (GetEnvironmentVariableA("SA12_GPUVAL", dbg, sizeof dbg) && dbg[0] == '1' && SUCCEEDED(debug.As(&debug1)))
                        debug1->SetEnableGPUBasedValidation(TRUE);
                }
            }
        ArmLossReport();
        if (FAILED(g_apis.createDevice(a.dxgi.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d)))) { Say("shaderapi12: D3D12CreateDevice failed"); return false; }
        ReportValidationMessages(d.Get());
        UINT width, height;
        WindowSize(width, height);
        if (m.m_DisplayMode.m_nWidth && m.m_DisplayMode.m_nHeight) { width = UINT(m.m_DisplayMode.m_nWidth); height = UINT(m.m_DisplayMode.m_nHeight); }
        // before any other module of ours uses AMD's loader, which the anti-aliasing modules' start below does
        g_quality.frameGeneration = g_frameGeneration && frame.frameGen.Start(ShaderManager::ModuleFolder(), d.Get(), [](const char* line) { Say("shaderapi12: %s", line); });
        frame.wantReadableDepth = g_quality.ReadsDepth() || g_occlusion;
        frame.reversedDepth = g_quality.reversedZ;
        if (const char* why = frame.Create(d.Get(), g_mgr->factory.Get(), w, width, height, m.m_bWaitForVSync, m.m_bWindowed))
        {
            Say("shaderapi12: %s", why);
            frame.Destroy();
            return false;
        }
        g_quality.frameGeneration = frame.frameGen.Chain();
        // The base interface of the file system the material system connected. It is asked for under its own name first: a
        // stand-in for the file system (the material system's offline tests) has no more than this interface, whatever name it
        // is asked under. The stock material system itself serves the full interface only (stock shaderapidx9 asks for that
        // one); its object holds the base interface one pointer in. Taken with every device: the shader API may have been shut
        // down and started again.
        void* baseFiles = g_mgr->appFactory ? g_mgr->appFactory("VBaseFileSystem011", nullptr) : nullptr;
        if (!baseFiles && g_mgr->appFactory)
            if (void* fileSystem = g_mgr->appFactory("VFileSystem022", nullptr)) baseFiles = static_cast<void**>(fileSystem) + 1;
        if (baseFiles)
        {
            s_gameFiles = static_cast<GameFileSlots*>(baseFiles);
            if (!s_shaders.Opened()) s_shaders.gameFile = ReadGameFile;
            s_shaders.SetGameFilesOpen(true);
        }
        if (!s_shaders.Opened())
        {
            s_shaders.log = Say;
            s_shaders.SetCacheDir(DataFolder() + L"\\shadercache");
            // combos compile in the background; SA12_SYNC_SHADERS=1 (offline tests): at first draw
            char sync[4] = {};
            s_shaders.async = !(GetEnvironmentVariableA("SA12_SYNC_SHADERS", sync, sizeof sync) && sync[0] == '1');
            Say("shaderapi12: shader files are read %s", s_shaders.gameFile ? "through the game's file system" : "from the game's folder and packs (no file system connected)");
            s_shaders.Open(g_gameRoot.empty() ? ShaderManager::GameRoot() : g_gameRoot);
        }
        render.log = Say;
        render.constantReuse = g_constantReuse; render.depthOnlyDraws = g_depthOnlyDraws; render.textureHeaps = g_textureHeaps;
        render.instancing = g_instancing;
        render.occlusion = g_occlusion;
        render.sky.enabled = g_skyCoverage;
        render.sky.StartFrame();
        render.farImpostors = g_farImpostors;
        render.quality = g_quality;
        if (const char* why = render.Init(frame, g_apis.serialize))
        {
            Say("shaderapi12: %s", why);
            render.Destroy(); frame.Destroy();
            return false;
        }
        if (!tex.Init(render)) { Say("shaderapi12: texture descriptor heaps not made"); render.Destroy(); frame.Destroy(); return false; }
        MakeUnboundTextures();
        if (!queries.Init(frame.dev.Get())) Say("shaderapi12: occlusion queries not available");
        // the anti-aliasing method: the one chosen (gfx_aa, Sa12SetAaMethod), or the game's own multisampling setting
        // (mat_antialias) when that asks for samples
        sampleCounts = SupportedSampleCounts(frame.dev.Get(), frame.DepthFormat());
        for (AaModuleRuntime* module : { &render.taa.dlaa, &render.taa.fsr })
            module->Start(ShaderManager::ModuleFolder(), frame.dev.Get(), frame.queue.Get(), DataFolder(), [](const char* line) { Say("shaderapi12: %s", line); });
        aaRequest = NoAaRequest;
        stockSamples = m.m_nAASamples;
        render.quality.aa = AaMethod::None;
        if (!AaAvailable(g_quality.aa)) ChooseSmaaInstead();
        UseAaMethod(stockSamples > 1 ? MultisampledMethod(stockSamples) : g_quality.aa);
        StartAaFrame();
        PrepareSkyCoverage();
        if (g_warmup) StartWarmup(a);
        PrepareRecorders();
        Say("shaderapi12: D3D12 device, %ux%u flip-model swap chain%s%s%s", width, height, frame.frameGen.Chain() ? " of AMD's frame generation" : "",
            frame.tearing ? ", tearing allowed" : "", m.m_bWaitForVSync ? ", vsync" : "");
        return true;
    }
    // What a sampler without a texture reads: opaque black in Direct3D 9, where a null view of
    // Direct3D 12 gives alpha 0 (a blended or alpha-tested pass would draw nothing).
    void MakeUnboundTextures()
    {
        static const uint8_t black[2 * 4] = { 0, 0, 0, 255, 0, 0, 0, 255 };
        for (int type = 2; type <= 4; type++)        // 2D, cube, volume
        {
            Texture* t = tex.Get(tex.Create(1, 1, type == 4 ? 2 : 1, IMAGE_FORMAT_BGRA8888, 1, type == 3 ? TEXTURE_CREATE_CUBEMAP : 0, "[gthruster64 unbound sampler]"));
            if (!t || t->srv == ~0u) continue;       // the null view stays
            for (int face = 0; face < t->faces; face++)
                for (int z = 0; z < t->depth; z++) tex.Upload(*t, 0, face, 0, 0, z, 1, 1, black, 4);
            tex.To(frame.List(), *t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            render.nullSrv[type] = tex.srvs.GpuAt(t->srv);
        }
    }
    void StartWarmup(const Adapter& a)
    {
        AdapterId id;
        id.vendor = a.desc.VendorId; id.device = a.desc.DeviceId; id.subsys = a.desc.SubSysId; id.revision = a.desc.Revision;
        id.driver = a.driver.QuadPart;
        std::wstring dir = g_warmupDir.empty() ? s_shaders.CacheDir() : g_warmupDir;
        render.PrepareBlits();
        s_warm.log = Say;
        s_warm.SetInstancedRoot(render.instancedRoot.Get());
        s_warm.Start(frame.dev.Get(), render.root.Get(), wnd, id, dir);
        render.pipelineWaitUnlimited = !s_shaders.async;
        render.source = &s_warm;
    }
    // The swap chain's size when the mode gives none: never zero.
    void WindowSize(UINT& w, UINT& h) const
    {
        RECT r{}; GetClientRect(wnd, &r);
        w = UINT(r.right > 0 ? r.right : 1); h = UINT(r.bottom > 0 ? r.bottom : 1);
    }

    void ReleaseResources() override { ApiLock lock; frame.Idle(); }
    void ReacquireResources() override {}
    ImageFormat GetBackBufferFormat() const override { return IMAGE_FORMAT_BGRA8888; }
    void GetBackBufferDimensions(int& w, int& h) const override { w = int(frame.width); h = int(frame.height); }
    int GetCurrentAdapter() const override { return adapter; }
    bool IsUsingGraphics() const override { return frame.dev != nullptr; }
    void SpewDriverInfo() const override { Say("shaderapi12: Direct3D 12 shader API, %ux%u", frame.width, frame.height); }
    int StencilBufferBits() const override { return 8; }
    bool IsAAEnabled() const override { return IsMultisampled(render.quality.aa); }
    // The back buffer keeps the size SetMode or ChangeVideoMode gave it; a window of another
    // size shows it stretched (DXGI_SCALING_STRETCH), as D3D9's Present(0, 0, 0, 0) does.
    void Present() override
    {
        ApiLock lock;      // the render thread presents while the main thread may upload
        g_presentTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
        if (!frame.dev) return;
        TraceFrameTick();
        const uint64_t pt0 = ProfNow();
        struct PresentEnd
        {
            Renderer::Prof& p; uint64_t t0;
            ~PresentEnd()
            {
                const uint64_t ticks = ProfNow() - t0;
                p.presentTicks += ticks;
                Prof(ProfPresent, ticks);
                TellPresent();
            }
        } presentEnd{ render.prof, pt0 };
        const bool sessionRecorded = g_presentSink.load(std::memory_order_acquire) != nullptr;
        if (!sessionRecorded) ReportFrameCost();
        if (TracksScene()) EndFrameScene();
        if (render.quality.shadowRes && !shadowMapRaised) RaiseShadowMapSize();
        // shader compile cost, every 10 s while shaders are being made (first use of each combo)
        {
            static ULONGLONG next = 0; static uint64_t lastN = 0, lastMs = 0, lastDisk = 0, lastPre = 0, lastWaits = 0;
            ULONGLONG now = GetTickCount64();
            if (now >= next && !sessionRecorded)
            {
                next = now + 10000;
                uint64_t n = s_shaders.compiled, ms = s_shaders.compileMs, disk = s_shaders.diskHits, pre = s_shaders.prefetched, waits = render.shaderWaits;
                if (n != lastN || disk != lastDisk || waits != lastWaits)
                    Say("shaderapi12: shaders in the last 10 s: %llu compiled in %llu ms (%llu of them prefetched), %llu from the disk cache, %llu draws skipped waiting (%llu compiled in total, %llu failed, %zu queued)",
                        (unsigned long long)(n - lastN), (unsigned long long)(ms - lastMs), (unsigned long long)(pre - lastPre),
                        (unsigned long long)(disk - lastDisk), (unsigned long long)(waits - lastWaits),
                        (unsigned long long)n, (unsigned long long)s_shaders.failed.load(), s_shaders.QueueLength());
                lastN = n; lastMs = ms; lastDisk = disk; lastPre = pre; lastWaits = waits;
                if (render.source) ReportWarmup();
                if (render.instancing) ReportInstancing();
                if (render.sky.enabled) ReportSkyCoverage();
            }
        }
        if (frame.frameGen.Chain()) SettleGeneration();
        HRESULT hr = frame.Present();
        StartRecordersFrame();
        if (!frame.hdr.report.empty()) { Say("shaderapi12: %s", frame.hdr.report.c_str()); frame.hdr.report.clear(); }
        render.BeginFrame();
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG || (FAILED(hr) && frame.frameGen.Chain())) DeviceLost("present", hr);
        if (FAILED(hr) && hr != DXGI_STATUS_OCCLUDED) Say("shaderapi12: Present failed (0x%08x)", unsigned(hr));
        if (pendingMode) ApplyModeChange();
        TakeStartedModules();
        if (int asked = aaRequest.exchange(NoAaRequest); asked != NoAaRequest) UseAaMethod(AaMethod(asked));
        if (frame.frameGen.Chain()) TendGeneration();
        StartAaFrame();
    }
    // The passes over the scene (gfx_ssao, gfx_hdr_tonemap, the anti-aliasing method) run once a frame, before the
    // first draw of the interface (sceneFinished is set by ShaderApi::TrackSceneBoundary). A frame with scene draws
    // and no interface draws gets them here, before it is presented. HDR output copies the finished scene there.
    bool sceneDrawn = false, sceneFinished = false, sceneHdr = false;
    // The frame's main view has not drawn its world yet: a two-dimensional draw now is one of a sky hook, not the interface, and does not
    // end the scene. Set before the buffer that has the world runs, so workers read a value that no run changes.
    bool mainWorldAhead = false;
    // Nor is a two-dimensional draw of a script inside the main view (cam.Start2D in a hook after the opaque or the translucent pass).
    // The client ends every main view with the view model's pass, which narrows the depth range and restores it whether or not a view
    // model is drawn (client.dll, CViewRender::DrawViewModels), so from the main view's world to that restore the scene goes on. Should
    // a main view come without the pass, the frame ends its scene when it is presented and the views after it end theirs at the first
    // two-dimensional draw, until one has the pass again. Changed outside parallel runs only, like mainWorldAhead.
    bool viewModelPassAhead = false, viewModelRangeNarrowed = false, viewModelPassExpected = true;
    bool InsideMainView() const { return mainWorldAhead || (viewModelPassAhead && viewModelPassExpected); }
    void BeginMainView()
    {
        mainWorldAhead = false;
        viewModelPassAhead = true;
        viewModelRangeNarrowed = false;
        render.mainView.announced = true;
    }
    // The far end of the depth range set for the back buffer.
    void NoteDepthRange(float maxZ)
    {
        if (!viewModelPassAhead) return;
        if (maxZ < 1.0f) viewModelRangeNarrowed = true;
        else if (viewModelRangeNarrowed) { viewModelPassAhead = false; viewModelPassExpected = true; }
    }
    // Of the back buffer's depth since its last clear: whether the view's world has begun, and whether something else was drawn into it
    // before. Such a thing may move, and must not hide a prop.
    bool worldBegan = false, foreignDepth = false;
    std::atomic<uint64_t> capturesAfterScene{ 0 }, capturesOverForeignDepth{ 0 };      // refused; the game thread reads them
    // The frame slot Present has freed is free for the parallel runs' workers too (shaderapi12.cpp, after the recorders).
    void StartRecordersFrame();
    void PrepareRecorders();
    // With occluded props on the scene's end is tracked too. A capture after it is refused only when the scene was scaled or
    // multisampled (Sa12CaptureOccluderDepth), and those are scene passes already.
    bool TracksScene() const { return render.quality.ScenePasses() || frame.hdr.Active() || render.occlusion; }
    void FinishScene()
    {
        sceneFinished = true;
        render.interfaceBeforeScene = interfaceDrawn;
        render.FinishScene(sceneHdr);
        frame.CaptureScene();
        if (!render.ssao.Error().empty()) { Say("shaderapi12: %s; ambient occlusion is off", render.ssao.Error().c_str()); render.quality.ssao = false; }
        if (!render.tonemapper.Error().empty()) { Say("shaderapi12: %s; the HDR curve is off", render.tonemapper.Error().c_str()); render.quality.hdrTonemap = false; }
        if (const std::string& why = AaError(render.quality.aa); !why.empty())
        {
            Say("shaderapi12: %s; anti-aliasing (%s) is off", why.c_str(), InfoOf(render.quality.aa).name);
            UseAaMethod(AaMethod::None);        // its pictures go with it
        }
    }
    // ---- gfx_render_scale (render_scale.h): the scene is drawn small from its first draw on, when nothing speaks against it.
    // A frame that begins with the interface (a menu with a model in it) is drawn at full size, as are multisampled ones.
    bool interfaceDrawn = false;                // an interface draw to the back buffer in this frame, before any of the scene
    bool sceneScaleDecided = false;
    std::string renderScaleState;               // what the log last said about it
    int renderScaleLines = 0;
    void NoteRenderScale(const char* state)
    {
        constexpr int MaxLines = 40;            // a server that changes between the states would fill the log
        if (renderScaleState == state || renderScaleLines >= MaxLines) return;
        renderScaleState = state;
        renderScaleLines++;
        Say("shaderapi12: render scale %d%%: %s", render.quality.renderScale, state);
    }
    uint32_t JitterPhases() const { return render.quality.aa == AaMethod::Taa ? Jitter::TaaPhases : Jitter::ModulePhases; }
    bool SceneScaleUndecided() const { return render.quality.Scales() && !sceneScaleDecided && !sceneDrawn && !sceneFinished; }
    void DecideSceneScale()
    {
        sceneScaleDecided = true;
        const char* fullSize = interfaceDrawn ? "the interface was drawn before the scene; full size" : queries.Open() ? "an occlusion query was open; full size" : nullptr;
        if (!fullSize && render.BeginRenderScale())
        {
            sceneDrawn = true;
            const SceneTargets& scene = *frame.scaled;
            if (IsTemporal(render.quality.aa)) render.sceneView.jitter = Jitter::OfFrame(temporalFrames - 1, JitterPhases(), scene.width, scene.height);
            char state[96];
            snprintf(state, sizeof state, "scene drawn at %ux%u for %ux%u", scene.width, scene.height, frame.width, frame.height);
            NoteRenderScale(state);
            return;
        }
        if (!render.scaler.Error().empty())
        {
            Say("shaderapi12: %s; the scene is drawn at full size", render.scaler.Error().c_str());
            render.quality.renderScale = g_quality.renderScale = RenderScaleOff;
            render.samplerGeneration++;
        }
        else if (fullSize) NoteRenderScale(fullSize);
    }
    // ---- generated frames (frame_generation.h)
    // What is drawn over the finished scene while the option is on. AMD's runtime takes every pixel that differs between the presented
    // picture and the one without the interface for interface, and copies it where it stands. A picture over the whole screen, such as an
    // effect a script draws in its HUD hook, would undo the generated frame that way: as long as nothing of the interface is there, the
    // picture without it is taken again after such a draw. Later it cannot be, and the policy is told when the scene is covered.
    enum class OverScene { Interface, Picture, Cover };     // Cover: an opaque Picture
    struct { bool interfaceDrawn = false, takeAgain = false, covered = false; } overScene;
    // Before the draw is recorded.
    void NoteOverScene(OverScene what)
    {
        if (what == OverScene::Interface)
        {
            TakePictureAgain();
            overScene.interfaceDrawn = true;
        }
        else if (!overScene.interfaceDrawn) overScene.takeAgain = true;
        else if (what == OverScene::Cover) overScene.covered = true;
    }
    void TakePictureAgain()
    {
        if (!std::exchange(overScene.takeAgain, false) || !frame.frameGen.IsGenerating()) return;
        render.ReleaseHeld();
        frame.TakeInterfaceFreePicture();
        render.generation = ~0ull;
    }
    // Before Present, on AMD's chain: a frame without a scene is decided here, and what the frame leaves for the next is kept.
    void SettleGeneration()
    {
        TakePictureAgain();
        if (!frame.frameGen.Decided()) frame.frameGen.Decide({}, render.quality.frameGeneration, frame.PresentsWithVsync());
        render.sceneCoveredBefore = overScene.covered;
        overScene = {};
        render.lastMainView = render.mainView;
        render.mainView.valid = render.mainView.announced = false;
    }
    // Between frames, on AMD's chain: the option as it was set meanwhile, and what generation needs is made.
    void TendGeneration()
    {
        const bool on = g_frameGeneration;
        if (on != render.quality.frameGeneration)
        {
            g_quality.frameGeneration = render.quality.frameGeneration = on;
            frame.wantReadableDepth = render.quality.ReadsDepth() || render.occlusion;
            if (!on)
            {
                frame.QuiesceGeneration();
                if (!IsTemporal(render.quality.aa)) render.motion.ReleaseTargets(render.retire, frame.Pending());
            }
            else if (!frame.depthReadable) frame.RemakeDepth();
            Say("shaderapi12: generated frames: %s", on ? "on" : "off");
        }
        if (on) frame.WantGeneration();
    }
    void EndFrameScene()
    {
        if (sceneDrawn && !sceneFinished) FinishScene();
        else render.EndMultisampling();      // a frame without a scene (a menu) drawn into the multisampled targets
        sceneDrawn = sceneFinished = mainWorldAhead = false;
        if (viewModelPassAhead) viewModelPassExpected = false;
        viewModelPassAhead = false;
        render.viewModelDepth = 0.0f;
    }

    // ---- the anti-aliasing method (quality.h)
    static constexpr int NoAaRequest = -1;
    std::atomic<int> aaRequest{ NoAaRequest };  // Sa12SetAaMethod's, from any thread: taken at the start of the next frame
    uint32_t sampleCounts = 1;                  // the multisampling the device can draw the scene with (SupportedSampleCounts)
    int stockSamples = 0;                       // the game's own setting (mat_antialias) at the last mode set
    uint64_t temporalFrames = 0;                // frames of a temporal method: the phase of the jitter
    UINT samplesBefore = 1;                     // the scene's samples per pixel before the last method change

    // The method of a module that is still starting is available: it is not refused so far, and TAA stands in for it.
    bool AaAvailable(AaMethod m)
    {
        if (int(m) < 0 || m >= AaMethod::Count) return false;
        if (IsMultisampled(m)) return (sampleCounts & InfoOf(m).samples) != 0;
        if (const AaModuleRuntime* module = render.AaModuleOf(m)) return module->Available();
        return true;
    }
    // The method chosen does not run on this device.
    void ChooseSmaaInstead()
    {
        Say("shaderapi12: anti-aliasing %s is not available on this device; SMAA instead", InfoOf(g_quality.aa).name);
        g_quality.aa = AaMethod::Smaa;
    }
    // Between frames: the modules whose start has ended (AaModuleRuntime::TakeStart). Where a refused one's method was chosen,
    // for the frames now or for when the game's own multisampling goes off, SMAA takes its place.
    void TakeStartedModules()
    {
        for (AaMethod m : { AaMethod::Dlaa, AaMethod::Fsr })
        {
            if (!render.AaModuleOf(m)->TakeStart() || g_quality.aa != m) continue;
            ChooseSmaaInstead();
            int asked = int(m);
            const bool pending = aaRequest.compare_exchange_strong(asked, NoAaRequest);
            if (pending || render.quality.aa == m) UseAaMethod(AaMethod::Smaa);
        }
    }
    // The multisampled method of the most samples the device has, up to `samples` (None when it has none).
    AaMethod MultisampledMethod(int samples)
    {
        for (AaMethod m : { AaMethod::Msaa8x, AaMethod::Msaa4x, AaMethod::Msaa2x })
            if (int(InfoOf(m).samples) <= samples && AaAvailable(m)) return m;
        return AaMethod::None;
    }
    // Why the method's pass stopped; empty while it runs.
    const std::string& AaError(AaMethod m)
    {
        static const std::string none;
        switch (m)
        {
        case AaMethod::Msaa2x: case AaMethod::Msaa4x: case AaMethod::Msaa8x: return render.msaa.Error();
        case AaMethod::Smaa: return render.smoother.Error();
        case AaMethod::Taa: return render.taa.Error();
        case AaMethod::Dlaa: case AaMethod::Fsr: return render.taa.Error().empty() ? render.AaModuleOf(m)->error : render.taa.Error();
        case AaMethod::Sharpen: return render.sharpener.Error();
        default: return none;
        }
    }
    // Another method, between frames (Present, or the device being made). Its resources are made on worker threads from
    // its first frame, which goes without it until they are there; the old method's go once the frames in flight are
    // done with them. A method that reads depth (the temporal ones) needs the depth buffer readable: when it is not yet, a
    // readable one is made beside it and put in at the start of a later frame (Frame::RemakeDepth).
    void UseAaMethod(AaMethod m)
    {
        if (!AaAvailable(m)) { Say("shaderapi12: anti-aliasing method %d is not available on this device; it stays %s", int(m), InfoOf(render.quality.aa).name); return; }
        const AaMethod old = render.quality.aa;
        if (m == old) return;
        const uint64_t fence = frame.Pending();
        samplesBefore = render.msaa.Samples();        // 1 when the frames were not multisampled
        if (IsMultisampled(old)) render.msaa.ReleaseTargets(render.retire, fence);
        if (IsTemporal(old))
        {
            render.taa.ReleaseTargets(render.retire, fence);
            if (!render.quality.frameGeneration) render.motion.ReleaseTargets(render.retire, fence);
        }
        if (AaModuleRuntime* module = render.AaModuleOf(m)) module->error.clear();
        render.quality.aa = m;
        if (render.quality.renderScale < RenderScaleOff) render.samplerGeneration++;     // the mip choice follows whether the scene is scaled
        // a buffer no method reads any more stays readable until the next mode change makes it as the reference does
        frame.wantReadableDepth = render.quality.ReadsDepth() || render.occlusion;
        if (frame.wantReadableDepth && !frame.depthReadable) frame.RemakeDepth();
        Say("shaderapi12: anti-aliasing: %s", InfoOf(m).name);
        PrepareSkyCoverage();
    }
    // With gfx_sky_coverage: the pipelines of its masks for the scene's depth buffer, without samples (as long as the multisampled
    // targets are being made) and with the anti-aliasing method's.
    void PrepareSkyCoverage()
    {
        if (!render.sky.enabled || !frame.dev) return;
        const UINT samples = IsMultisampled(render.quality.aa) ? InfoOf(render.quality.aa).samples : 1;
        for (const UINT count : { 1u, samples }) render.sky.Prepare(frame.dev.Get(), render.ScreenTriangle(), frame.DepthFormat(), count);
    }
    // The start of a frame: a depth buffer made readable is put in; the multisampled targets become the back buffer's
    // once they and the scene's pipelines for their sample count are made, or this frame's jitter is picked.
    void StartAaFrame()
    {
        ComPtr<ID3D12Resource> oldDepth;
        if (const char* why = frame.TakeDepth(oldDepth)) DeviceLost(why, E_OUTOFMEMORY);
        if (oldDepth) render.retire.Add(std::move(oldDepth), frame.Pending());
        interfaceDrawn = sceneScaleDecided = false;
        render.sceneView.valid = false;
        render.sceneView.jitter = IsTemporal(render.quality.aa) ? Jitter::OfFrame(temporalFrames++, JitterPhases(), frame.width, frame.height) : Jitter{};
        if (!IsMultisampled(render.quality.aa)) return;
        const UINT samples = InfoOf(render.quality.aa).samples;
        const bool pipelinesReady = render.msaa.Ready(frame, samples) || !render.source || render.source->PrepareSamples(samplesBefore, samples, frame.DepthFormat());
        if (render.msaa.Begin(frame, render.retire, samples, pipelinesReady)) { render.sceneTargetsVersion++; return; }
        if (render.msaa.Error().empty()) return;      // the targets are being made: this frame is drawn without
        Say("shaderapi12: %s; anti-aliasing (%s) is off", render.msaa.Error().c_str(), InfoOf(render.quality.aa).name);
        UseAaMethod(AaMethod::None);
    }
    // The game's own multisampling setting (mat_antialias, through the mode): followed when it changes, so that a
    // method chosen in our settings stays while the game sets other modes.
    void FollowStockSamples(int samples)
    {
        if (samples == stockSamples) return;
        stockSamples = samples;
        if (samples > 1) UseAaMethod(MultisampledMethod(samples));
        else if (IsMultisampled(render.quality.aa)) UseAaMethod(IsMultisampled(g_quality.aa) ? AaMethod::None : g_quality.aa);
    }
    // gfx_shadow_res: once the client has registered its flashlight depth ConVar, its size is raised
    // (quality.h). The client makes its shadow textures again at the new size.
    bool shadowMapRaised = false;
    void RaiseShadowMapSize()
    {
        static ULONGLONG retryAt = 0;
        ULONGLONG now = GetTickCount64();
        if (now < retryAt) return;
        void* var = nullptr;
        if (FindConVar("r_flashlightdepthres", var) != ConVarLookup::Found) { retryAt = now + 1000; return; }
        __try
        {
            if (RaiseConVarInt(var, ShadowMapSize)) Say("shaderapi12: flashlight shadow maps raised to %d", ShadowMapSize);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { Say("shaderapi12: r_flashlightdepthres not writable; shadow maps stay as they are"); }
        shadowMapRaised = true;
    }
    // shaderapi_instanced_props, every 10 s: the static-prop draws held for grouping, the instanced draws made of them with their
    // instances, and the held draws recorded alone (no other of their group came, or their registers lay in another upload block).
    void ReportSkyCoverage()
    {
        static uint64_t lastSkies = 0, lastMasked = 0, lastCover = 0, lastOut = 0;
        const SkyCoverage& s = render.sky;
        if (s.skies != lastSkies)
            Say("shaderapi12: sky coverage in the last 10 s: %llu skybox views, %llu masked with %llu world draws (%llu taken out again); the last hold ended because: %s",
                (unsigned long long)(s.skies - lastSkies), (unsigned long long)(s.masked - lastMasked), (unsigned long long)(s.coverDraws - lastCover),
                (unsigned long long)(s.takenOut - lastOut), s.lastWhy.c_str());
        lastSkies = s.skies; lastMasked = s.masked; lastCover = s.coverDraws; lastOut = s.takenOut;
    }
    void ReportInstancing()
    {
        static uint64_t lastIn = 0, lastOut = 0, lastInstances = 0;
        const uint64_t in = render.heldIn, out = render.instancedOut, instances = render.instancesDrawn;
        if (in != lastIn)
            Say("shaderapi12: instanced props in the last 10 s: %llu static-prop draws in, %llu instanced draws out with %llu instances, %llu drawn alone; %llu instanced pipelines failed",
                (unsigned long long)(in - lastIn), (unsigned long long)(out - lastOut), (unsigned long long)(instances - lastInstances),
                (unsigned long long)((in - lastIn) - (instances - lastInstances)), (unsigned long long)render.instancedPipelines.Failed());
        lastIn = in; lastOut = out; lastInstances = instances;
        ReportGrouping();
    }
    // Why the held draws were not all grouped (group_tally.h), a frame's mean over the sampled frames of the last 10 s.
    void ReportGrouping()
    {
        static GroupTotals last;
        const GroupTotals now = render.groupTally.totals;
        const double frames = double(now.frames - last.frames);
        if (frames > 0)
        {
            const auto alone = [&](AloneBecause why) { return double(now.alone[size_t(why)] - last.alone[size_t(why)]) / frames; };
            Say("shaderapi12: instanced props, per frame over %.0f sampled frames: %.1f held draws in %.1f batches made %.1f draws, in one batch %.1f; drawn alone: "
                "only one of its mesh %.1f, other pipeline %.1f, other textures %.1f, other colour buffer %.1f, other fixed constants or upload block %.1f; "
                "kept from its kind by a slice's bound %.1f, a blended draw %.1f, another draw %.1f, other work on the list %.1f",
                frames, double(now.held - last.held) / frames, double(now.batches - last.batches) / frames, double(now.drawn - last.drawn) / frames,
                double(now.kinds - last.kinds) / frames, alone(AloneBecause::OnlyOfItsMesh), alone(AloneBecause::OtherPipeline),
                alone(AloneBecause::OtherTextures), alone(AloneBecause::OtherColorBuffer), alone(AloneBecause::OtherConstants),
                alone(AloneBecause::AfterSliceBound), alone(AloneBecause::AfterBlendedDraw), alone(AloneBecause::AfterOtherDraw),
                alone(AloneBecause::AfterListWork));
        }
        last = now;
    }
    // With it: the pipelines made in the last 10 s, and those a draw had to ask for.
    void ReportWarmup()
    {
        static uint64_t lastMade = 0, lastLoaded = 0, lastUrgent = 0, lastWaits = 0;
        uint64_t made = s_warm.count.made, loaded = s_warm.count.loaded, urgent = s_warm.count.urgent, waits = render.pipelineWaits;
        if (made != lastMade || loaded != lastLoaded || urgent != lastUrgent || waits != lastWaits)
            Say("shaderapi12: pipelines in the last 10 s: %llu made and %llu loaded by workers, %llu of them not foreseen (a draw asked), %llu draws skipped waiting; %llu still to do",
                (unsigned long long)(made - lastMade), (unsigned long long)(loaded - lastLoaded), (unsigned long long)(urgent - lastUrgent),
                (unsigned long long)(waits - lastWaits), (unsigned long long)s_warm.Outstanding());
        lastMade = made; lastLoaded = loaded; lastUrgent = urgent; lastWaits = waits;
    }
    // CShaderDeviceDx8::ResizeWindow, run from CheckDeviceLost at the end of Present: the
    // mode-change callbacks, the material system's textures released, the swap chain reset to
    // the new mode, the textures restored. A resizing (tools) window only takes the new mode.
    void PublishMemoryPools();   // for Sa12MemoryPools; needs the recorders below
    // Every 10 s: where the render thread's frame goes (per frame averages)
    void ReportFrameCost()
    {
        static ULONGLONG next = 0; static uint64_t frames = 0, lastDraws = 0, lastPsos = 0, lastSkipped = 0;
        frames++;
        ULONGLONG now = GetTickCount64();
        if (now < next) return;
        bool first = next == 0;
        next = now + 10000;
        // the counters are cumulative (telemetry reads them too): the window is the difference
        static Renderer::Prof lastProf{};
        Renderer::Prof now10 = render.prof, p = now10;
        p.drawMeshTicks -= lastProf.drawMeshTicks; p.recordTicks -= lastProf.recordTicks; p.psoTicks -= lastProf.psoTicks;
        p.presentTicks -= lastProf.presentTicks; p.syncTicks -= lastProf.syncTicks; p.cbBytes -= lastProf.cbBytes;
        p.commitTicks -= lastProf.commitTicks; p.passTicks -= lastProf.passTicks; p.prepTicks -= lastProf.prepTicks;
        p.texTicks -= lastProf.texTicks; p.meshCalls -= lastProf.meshCalls; p.passes -= lastProf.passes;
        lastProf = now10;
        uint64_t f = frames ? frames : 1;
        const double tickRate = ProfFrequency();
        auto ms = [&](uint64_t t) { return double(t) * 1000.0 / tickRate / double(f); };
        // the GPU's time per frame it finished in the window (frame.h's timestamps)
        static uint64_t lastGpuTicks = 0, lastGpuFrames = 0;
        const uint64_t gpuTicks = frame.gpuTicks.load(std::memory_order_relaxed), gpuFrames = frame.gpuFrames.load(std::memory_order_acquire);
        char gpu[48] = ", GPU not timed";
        if (gpuFrames > lastGpuFrames && frame.gpuFrequency)
            snprintf(gpu, sizeof gpu, ", GPU %.2f ms", double(gpuTicks - lastGpuTicks) * 1000.0 / double(frame.gpuFrequency) / double(gpuFrames - lastGpuFrames));
        lastGpuTicks = gpuTicks; lastGpuFrames = gpuFrames;
        if (!first)
            Say("shaderapi12: per frame over %llu frames: material draws %.2f ms (recording %.2f ms), pipelines made %.2f ms (%llu new), present %.2f ms, sync wait %.2f ms%s; %llu draws, %llu skipped, %.0f KB constants",
                (unsigned long long)frames, ms(p.drawMeshTicks), ms(p.recordTicks), ms(p.psoTicks), (unsigned long long)(render.psoMade - lastPsos),
                ms(p.presentTicks), ms(p.syncTicks), gpu, (unsigned long long)((render.draws - lastDraws) / f), (unsigned long long)((render.skipped - lastSkipped) / f),
                double(p.cbBytes) / 1024.0 / double(f));
        // the material draw split: material code (the shader DLL and the material system between
        // our calls) is what is left of the draws after our own stages
        if (!first)
        {
            uint64_t ours = p.commitTicks + p.passTicks;
            uint64_t material = p.drawMeshTicks > ours ? p.drawMeshTicks - ours : 0;
            uint64_t passOther = p.passTicks > p.prepTicks + p.texTicks + p.recordTicks ? p.passTicks - p.prepTicks - p.texTicks - p.recordTicks : 0;
            // what each kind of work has of the GPU's time (gpu_passes.h)
            static GpuPassTotals lastPasses;
            if (const std::string line = DescribePasses(frame.timer.totals, lastPasses, frame.gpuFrequency, uint64_t(frame.width) * frame.height); !line.empty())
                Say("shaderapi12: %s", line.c_str());
            lastPasses = frame.timer.totals;
            Say("shaderapi12: material draws split: material code %.2f ms, state commit %.2f ms, pass setup %.2f ms, targets and textures %.2f ms, recording %.2f ms, rest of pass %.2f ms; %llu draw calls, %llu passes per frame",
                ms(material), ms(p.commitTicks), ms(p.prepTicks), ms(p.texTicks), ms(p.recordTicks), ms(passOther),
                (unsigned long long)(p.meshCalls / f), (unsigned long long)(p.passes / f));
        }
        // why draws were skipped, and how the constant buffers were made
        static uint64_t lastBy[Renderer::SkipReasons] = {}, lastDepthOnly = 0, lastUploads = 0, lastReused = 0;
        if (!first)
        {
            char why[400] = ""; size_t at = 0;
            for (int r = 0; r < Renderer::SkipReasons; r++)
                if (uint64_t n = render.skippedBy[r] - lastBy[r]; n && at < sizeof why)
                    at += size_t(snprintf(why + at, sizeof why - at, "%s%s %.1f", at ? ", " : "", Renderer::SkipName(r), double(n) / double(f)));
            Say("shaderapi12: per frame: %.1f constant buffers made, %.1f reused; %.1f depth-only draws; skipped by reason: %s",
                double(render.cbUploads - lastUploads) / double(f), double(render.cbReused - lastReused) / double(f),
                double(render.depthOnly - lastDepthOnly) / double(f), at ? why : "none");
        }
        PublishMemoryPools();
        // texture memory, when its heaps changed
        static uint64_t lastHeaps = 0;
        if (const auto& h = render.heaps.Count(); h.made + h.released != lastHeaps)
        {
            lastHeaps = h.made + h.released;
            Say("shaderapi12: texture memory: %llu MB in all; %llu textures use %llu MB of %llu shared heaps with %llu MB (%llu heaps made, %llu of them ahead, %llu released)",
                (unsigned long long)(tex.bytes >> 20), (unsigned long long)h.blocks, (unsigned long long)(h.usedBytes >> 20), (unsigned long long)h.heaps,
                (unsigned long long)(h.heapBytes >> 20), (unsigned long long)h.made, (unsigned long long)h.madeAhead, (unsigned long long)h.released);
        }
        // mesh memory, when its shared buffers changed
        static uint64_t lastChunks = 0;
        if (const auto& m = render.meshHeap.Count(); m.made + m.released != lastChunks)
        {
            lastChunks = m.made + m.released;
            Say("shaderapi12: mesh memory: %llu vertex and index buffers use %llu MB of %llu shared ones with %llu MB (%llu made, %llu released)",
                (unsigned long long)m.ranges, (unsigned long long)(m.usedBytes >> 20), (unsigned long long)m.chunks,
                (unsigned long long)(m.chunks * MeshHeap::ChunkSize >> 20), (unsigned long long)m.made, (unsigned long long)m.released);
        }
        // lists submitted before the end of their frame, by cause
        static uint64_t lastSubmits[Frame::Causes] = {}, lastWait = 0;
        uint64_t s[Frame::Causes], any = 0;
        for (int k = 0; k < Frame::Causes; k++) { s[k] = frame.submits[k] - lastSubmits[k]; any += s[k]; lastSubmits[k] = frame.submits[k]; }
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);   // submitWaitTicks are QueryPerformanceCounter ticks (frame.h)
        if (!first && any)
            Say("shaderapi12: submits within frames: %llu for ReadPixels, %llu for texture locks, %llu for uploads, %llu for mode changes, %llu for occlusion queries (no wait); %.1f ms waited in %llu frames",
                (unsigned long long)s[Frame::ForReadPixels], (unsigned long long)s[Frame::ForTextureLock], (unsigned long long)s[Frame::ForUploads], (unsigned long long)s[Frame::ForMode],
                (unsigned long long)s[Frame::ForQuery], double(frame.submitWaitTicks - lastWait) * 1000.0 / double(fq.QuadPart), (unsigned long long)frames);
        lastWait = frame.submitWaitTicks;
        memcpy(lastBy, render.skippedBy, sizeof lastBy);
        lastDepthOnly = render.depthOnly; lastUploads = render.cbUploads; lastReused = render.cbReused;
        frames = 0; lastDraws = render.draws; lastPsos = render.psoMade; lastSkipped = render.skipped;
    }
    void ApplyModeChange()
    {
        ShaderDeviceInfo_t m;
        {
            std::lock_guard<std::mutex> g(pendingLock);
            m = pendingInfo;
            pendingMode = false;
        }
        // a window being resized changes nothing: the back buffer keeps its size and is stretched
        // (CShaderDeviceDx8::ResizeWindow returns at once for m_bResizing)
        if (m.m_bResizing) return;
        IShaderUtil* u = Util();
        InvokeModeChangeCallbacks();
        if (u) u->ReleaseShaderObjects();
        info = m;
        UINT w = UINT(m.m_DisplayMode.m_nWidth), h = UINT(m.m_DisplayMode.m_nHeight);
        if (!w || !h) WindowSize(w, h);
        render.DropRenderScale();
        if (const char* why = frame.Resize(w, h, m.m_bWaitForVSync, m.m_bWindowed)) Say("shaderapi12: video mode %ux%u: %s", w, h, why);
        FollowStockSamples(m.m_nAASamples);
        if (u) u->RestoreShaderObjects(ShaderFactory);
        Say("shaderapi12: video mode %ux%u %s%s", frame.width, frame.height, m.m_bWindowed ? "windowed" : "fullscreen", m.m_bWaitForVSync ? ", vsync" : "");
    }
    // the client area, 0 x 0 while minimised (CShaderDeviceBase::GetWindowSize)
    void GetWindowSize(int& w, int& h) const override
    {
        RECT r{};
        if (wnd && !IsIconic(wnd) && GetClientRect(wnd, &r)) { w = int(r.right - r.left); h = int(r.bottom - r.top); }
        else w = h = 0;
    }
    // loading screens: the reference's PC path presents a loading movie from another thread;
    // here the last frame stays on screen until the game draws again
    void EnableNonInteractiveMode(MaterialNonInteractiveMode_t, ShaderNonInteractiveInfo_t*) override {}
    // dynamic vertex and index buffers: the NEWMESH path only (see ShaderApi::BindVertexBuffer)
    IVertexBuffer* GetDynamicVertexBuffer(int, VertexFormat_t, bool) override { Say("shaderapi12: GetDynamicVertexBuffer (NEWMESH path) called"); return nullptr; }
    IIndexBuffer* GetDynamicIndexBuffer(MaterialIndexFormat_t, bool) override { Say("shaderapi12: GetDynamicIndexBuffer (NEWMESH path) called"); return nullptr; }
    void RefreshFrontBufferNonInteractive() override {}
    // shaders from source at run time (tools only in the reference): not offered
    IShaderBuffer* CompileShader(const char*, size_t, const char*) override { return nullptr; }
    VertexShaderHandle_t CreateVertexShader(IShaderBuffer*) override { return VERTEX_SHADER_HANDLE_INVALID; }
    void DestroyVertexShader(VertexShaderHandle_t) override {}
    GeometryShaderHandle_t CreateGeometryShader(IShaderBuffer*) override { return GEOMETRY_SHADER_HANDLE_INVALID; }
    void DestroyGeometryShader(GeometryShaderHandle_t) override {}
    PixelShaderHandle_t CreatePixelShader(IShaderBuffer*) override { return PIXEL_SHADER_HANDLE_INVALID; }
    void DestroyPixelShader(PixelShaderHandle_t) override {}
    void SetHardwareGammaRamp(float, float, float, float, bool) override {}
    bool AddView(void*) override { return true; }
    void RemoveView(void*) override {}
    void SetView(void*) override {}
    void HandleThreadEvent(uint32) override {}

    // meshes and buffers
    IMesh* CreateStaticMesh(VertexFormat_t fmt, const char*, IMaterial*) override { return new Mesh(fmt, false); }
    void DestroyStaticMesh(IMesh* m) override { Release(static_cast<Mesh*>(m)); }
    IVertexBuffer* CreateVertexBuffer(ShaderBufferType_t t, VertexFormat_t fmt, int, const char*) override
    {
        return new Mesh(fmt, t == SHADER_BUFFER_TYPE_DYNAMIC || t == SHADER_BUFFER_TYPE_DYNAMIC_TEMP);
    }
    void DestroyVertexBuffer(IVertexBuffer* b) override { Release(static_cast<Mesh*>(b)); }
    IIndexBuffer* CreateIndexBuffer(ShaderBufferType_t t, MaterialIndexFormat_t f, int, const char*) override
    {
        Mesh* m = new Mesh(0, t == SHADER_BUFFER_TYPE_DYNAMIC || t == SHADER_BUFFER_TYPE_DYNAMIC_TEMP);
        m->indexFormat = f;
        return m;
    }
    void DestroyIndexBuffer(IIndexBuffer* b) override { Release(static_cast<Mesh*>(b)); }
    // GPU memory of a mesh goes once the frames that may read it are done
    void Release(Mesh* m)
    {
        if (!m) return;
        render.retire.Add(std::move(m->gpuV), frame.Pending());
        render.colorPool.Free(m->pooled, frame);
        render.retire.Add(std::move(m->gpuI), frame.Pending());
        delete m;
    }
};


// A member each ShaderApi keeps for itself: assigning another API's state to it (a parallel run copies the render thread's state into
// a worker's API) leaves it as it is.
template <class T>
struct PerInstance : T
{
    template <class... Args>
    explicit PerInstance(Args&&... args) : T(std::forward<Args>(args)...) {}
    PerInstance(const PerInstance&) = delete;
    PerInstance& operator=(const PerInstance&) { return *this; }
};

class ShaderApi final : public Stub_IShaderAPI<Stub_IShaderDynamicAPI<IShaderAPI>>
{
public:
    // CMaterialSystem::SetMode creates the device through here (the reference's backward-compat
    // path, CShaderAPIDx8::SetMode); defined after the device manager.
    bool SetMode(void* hwnd, int adapter, const ShaderDeviceInfo_t& info) override;
    // video settings changed (resolution, window mode): kept, and applied at the end of the
    // next Present (CShaderAPIDx8::ChangeVideoMode); the engine moves and sizes the window itself
    void ChangeVideoMode(const ShaderDeviceInfo_t& info) override
    {
        std::lock_guard<std::mutex> g(device->pendingLock);
        device->pendingInfo = info;
        device->pendingMode = true;
    }
    // per-frame work happens at Present; the first frame in a map waits for its pipelines here
    void BeginFrame() override
    {
        // The shaders' time: the game's clock, read once a frame and kept as a float, as stock does (0x11599)
        static const auto floatTime = reinterpret_cast<double (*)()>(GetProcAddress(GetModuleHandleW(L"tier0.dll"), "Plat_FloatTime"));
        if (floatTime) frameTime = float(floatTime());
        if (device->render.source) s_warm.FrameStart();
    }
    float frameTime = 0.0f;
    // IShaderDynamicAPI's own copy (the device's is a separate slot): the back buffer's size
    void GetBackBufferDimensions(int& w, int& h) const override { w = int(device->frame.width); h = int(device->frame.height); }
    // CShaderAPIDx8::SetDefaultState, run before each pass: texture transforms 0-3 to identity,
    // matrix mode back to the model stack, white constant colour, shader indices reset
    void SetDefaultState() override
    {
        for (int i = 0; i < 4; i++) { xf.mode = 2 + i; xf.LoadIdentity(); }      // MATERIAL_TEXTURE0 + i
        xf.mode = Transforms::Model;
        Tf(255, 255, 255, 255);
        vsIndex = 0; psIndex = 0;
    }
    bool SupportsFetch4() override { return false; }       // ATI depth fetch: the shaders use comparison samplers
    // the builder shaders fill to modify a mesh's vertices (CShaderAPIDx8::m_ModifyBuilder)
    PerInstance<CMeshBuilder> modifyBuilder;
    CMeshBuilder* GetVertexModifyBuilder() override { return &modifyBuilder; }
    // The vertex and index buffer path (BindVertexBuffer, BindIndexBuffer, Draw) is used only
    // by engine code built with NEWMESH, which the 2013 engine is not (gl_rsurf.cpp,
    // shadowmgr.cpp): it draws through meshes. A call here is logged once and draws nothing.
    void BindVertexBuffer(int, IVertexBuffer*, int, int, int, VertexFormat_t, int) override { Once("BindVertexBuffer (NEWMESH path)"); }
    void BindIndexBuffer(IIndexBuffer*, int) override { Once("BindIndexBuffer (NEWMESH path)"); }
    void Draw(MaterialPrimitiveType_t, int, int) override { Once("Draw (NEWMESH path)"); }
    static void Once(const char* what)
    {
        static std::mutex m; static std::vector<const char*> seen;
        std::lock_guard<std::mutex> g(m);
        if (std::find(seen.begin(), seen.end(), what) == seen.end()) { seen.push_back(what); Say("shaderapi12: %s called: not drawn", what); }
    }
public:
    Shadow* shadow = nullptr;
    Device* device = nullptr;
    float clear[4] = { 0, 0, 0, 1 };
    int vsIndex = 0, psIndex = 0;   // dynamic combos of the current draw
    IMaterial* material = nullptr;
    Transforms xf;
    Constants consts;
    PerInstance<Mesh> dynMesh{ 0, true };
    // A parallel run's worker API records with its own renderer; the render thread's API (null) with the device's.
    struct Recording { Renderer* render = nullptr; };
    PerInstance<Recording> recording;
    Renderer& R() const { return recording.render ? *recording.render : device->render; }
    StateSnapshot_t pass = 0;
    DrawCall cur{};                 // the mesh being drawn while the material renders its passes
    ShaderViewport_t viewport{};
    bool viewportSet = false;
    MaterialCullMode_t cullMode = MATERIAL_CULLMODE_CCW;
    D3D12_RECT scissor{}; bool scissorOn = false;
    float fogStart = 0, fogEnd = 0, fogZ = 0, fogMax = 1;
    unsigned char fogColor[3] = {};
    MaterialFogMode_t sceneFog = MATERIAL_FOG_NONE;

    // ---- drawing: the mesh hands its draw here; the material then calls BeginPass/RenderPass
    void Bind(IMaterial* m) override { material = m; vertexLit = m && m->IsVertexLit(); }
    IMesh* GetDynamicMesh(IMaterial* m, int bones, bool buffered, IMesh* vo, IMesh* io) override
    {
        return GetDynamicMeshEx(m, 0, bones, buffered, vo, io);
    }
    IMesh* GetDynamicMeshEx(IMaterial* m, VertexFormat_t fmt, int bones, bool, IMesh* vo, IMesh* io) override
    {
        if (!vo && m)
        {
            VertexFormat_t mf = m->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
            if (fmt != 0 && bones < NumBoneWeights(fmt)) bones = NumBoneWeights(fmt);
            fmt = fmt != 0 ? fmt : mf;
            fmt &= ~VERTEX_BONE_WEIGHT_MASK;
            if (bones > 0) fmt |= VERTEX_BONEWEIGHT(2) | VERTEX_BONE_INDEX;
        }
        dynMesh.Begin(fmt, static_cast<Mesh*>(vo), static_cast<Mesh*>(io));
        return &dynMesh;
    }
    void FlushBufferedPrimitives() override {}
    int GetCurrentDynamicVBSize() override { return DYNAMIC_VERTEX_BUFFER_MEMORY; }
    int GetMaxVerticesToRender(IMaterial* m) override
    {
        int size = m ? VertexSize(m->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED) : 0;
        return size ? (std::min)(int(DYNAMIC_VERTEX_BUFFER_MEMORY) / size, 65535) : 0;
    }
    int GetMaxIndicesToRender() override { return INDEX_BUFFER_SIZE; }
    void GetMaxToRender(IMesh* m, bool, int* v, int* i) override
    {
        Mesh* mesh = static_cast<Mesh*>(m);
        if (!mesh) { *v = 0; *i = INDEX_BUFFER_SIZE; return; }
        if (!mesh->dynamic) { *v = 65535; *i = 65535; return; }
        *v = mesh->MaxVertices(); *i = INDEX_BUFFER_SIZE;
    }

    void DrawMesh(const DrawCall& d)
    {
        if (InRun() && t_run->replay) return;     // the run's state only: its workers draw
        ApiLock lock;
        const uint64_t t0 = ProfNow();
        struct End
        {
            Renderer::Prof& p; uint64_t t0;
            ~End()
            {
                const uint64_t t1 = ProfNow();
                const uint64_t ticks = (t1 - t0);
                p.drawMeshTicks += ticks;
                Prof(ProfDrawMesh, ticks);
            }
        } end{ R().prof, t0 };
        if (!material || !device->render.dev) return;
        if (IShaderUtil* u = Util())
            if (reinterpret_cast<const uint8_t*>(&u->GetConfig())[0x4B]) return;   // m_bSuppressRendering
        Mesh* vm = d.mesh->vertexOverride ? d.mesh->vertexOverride : d.mesh;
        cur = d;
        if (!resetDone) ResetRenderState(true);      // the reference runs it at device init
        R().prof.meshCalls++;
        if (device->SceneScaleUndecided() && DrawsScene())
        {
            if (InRun()) { RunHazard("the scene's resolution"); return; }
            device->DecideSceneScale();
        }
        // the transforms, fog and camera before the material's own constants (the reference's
        // DrawMesh commits state first); RenderPass commits only what the material changed since
        xf.CommitFastClip(clipOverride ? clipTransform : xf.Top(Transforms::View));
        {
            float fog[4];
            FogParams(fog);
            ApplySceneJitter();
            xf.Commit(consts, fog, fogZ, device->frame.reversedDepth);
        }
        {
            const uint64_t t1 = ProfNow();
            const uint64_t ticks = (t1 - t0);
            R().prof.commitTicks += ticks;
            Prof(ProfCommit, ticks);
        }
        // IMaterialInternal::DrawMesh(VertexCompressionType_t): GMod slot 72 (reference 71)
        using Fn = void(__fastcall*)(IMaterial*, VertexCompressionType_t);
        (*reinterpret_cast<Fn* const*>(material))[72](material, CompressionType(vm->format));
        cur = {};
    }
    void BeginPass(StateSnapshot_t s) override { pass = s; }
    void RenderPass(int, int) override
    {
        if (!cur.mesh) return;
        Renderer::Prof& pf = R().prof;
        pf.passes++;
        const uint64_t p0 = ProfNow();
        struct PassEnd
        {
            Renderer::Prof& p; uint64_t t0;
            ~PassEnd()
            {
                const uint64_t t1 = ProfNow();
                const uint64_t ticks = (t1 - t0);
                p.passTicks += ticks;
                Prof(ProfPass, ticks);
            }
        } passEnd{ pf, p0 };
        Frame& f = device->frame;
        xf.CommitFastClip(clipOverride ? clipTransform : xf.Top(Transforms::View));
        float fog[4];
        FogParams(fog);
        ApplySceneJitter();
        xf.Commit(consts, fog, fogZ, device->frame.reversedDepth);
        if (vertexLit) CommitVertexLighting();
        {
            // VERTEX_SHADER_FLEXSCALE: 1 when stream 2 holds flex deltas (as SetVertexStreamState does)
            Mesh* vm = cur.mesh->vertexOverride ? cur.mesh->vertexOverride : cur.mesh;
            float c[4] = { vm->flexMesh ? 1.0f : 0.0f, vm->flexMesh ? 1.0f : 0.0f, 0, 0 };
            consts.SetVs(VERTEX_SHADER_FLEXSCALE, c, 1);
        }
        DrawState st;
        eff = s_snapshots.Get(pass);
        ApplyDynamicState(eff);
        st.snap = &eff;
        ReportSnapshotOnce(eff);
        if (memcmp(&eff, &hashedSnap, sizeof eff))
        {
            // the pipeline key: the state without the refs, which are dynamic (OMSetStencilRef, b2)
            hashedSnap = eff;
            Snapshot k = eff; k.alphaRef = 0; k.stencilRef = 0;
            snapHash = Renderer::HashBytes(&k, sizeof k);
        }
        st.snapHash = snapHash;
        st.clipMask = clipEnabled & 0x3F;
        if (st.clipMask) CommitClipPlanes(st);
        st.vsIndex = vsIndex; st.psIndex = psIndex;
        if (!eff.UsesShaders() && eff.ffUsed) FixedFunctionConstants(st);
        st.c = &consts;
        if (viewportSet && viewport.m_nWidth > 0)
            st.viewport = { float(viewport.m_nTopLeftX), float(viewport.m_nTopLeftY), float(viewport.m_nWidth), float(viewport.m_nHeight), viewport.m_flMinZ, viewport.m_flMaxZ };
        else st.viewport = { 0, 0, float(f.width), float(f.height), 0, 1 };
        st.scissor = scissor; st.scissorOn = scissorOn;
        st.cullCW = cullMode == MATERIAL_CULLMODE_CW;
        const uint64_t p1 = ProfNow();
        pf.prepTicks += (p1 - p0);
        if (device->TracksScene()) { if (InRun()) TrackSceneInRun(); else TrackSceneBoundary(); }
        if (device->render.occlusion && !device->worldBegan) NoteForeignDepth(*st.snap);
        if (R().sky.Watching()) WatchCoverage(st);
        if (InRun())
        {
            // a run's targets are the ones Sa12RunBegin set up; the textures are checked, never transitioned
            if (prepRtVersion != rtVersion || prepSceneTargets != device->render.sceneTargetsVersion) { RunHazard("render targets changed"); return; }
            PrepareTextures(*st.snap, prepTexVersion != texVersion);
            prepTexVersion = texVersion;
            if (Renderer::Stopped()) return;
        }
        else
        {
            // targets and texture states as the last pass left them while nothing they come
            // from changed: bindings (texVersion), the list, and every resource state
            Frame& fr = device->frame;
            // a pass that may join the static-prop draws held for grouping (draw.h) prepares with them still held, while its targets
            // stay; any other pass has them recorded first
            Renderer& home = device->render;
            const bool mayJoin = home.grouping && home.instancing && eff.UsesShaders() && Renderer::Groupable(eff);
            if (!mayJoin) home.ReleaseHeld(eff.blend ? BatchEnd::BlendedDraw : BatchEnd::OtherDraw);
            fr.keepHeld = mayJoin;
            fr.List();
            if (prepSceneTargets != device->render.sceneTargetsVersion) texVersion++;     // pictures of a small scene are read elsewhere now
            bool sameTargets = prepGeneration == fr.generation && prepRtVersion == rtVersion && prepTransitions == T().transitions
                               && prepBack == fr.backTransitions && prepSceneTargets == device->render.sceneTargetsVersion;
            if (!sameTargets) { fr.keepHeld = false; UpdateTargets(); }
            PrepareTextures(*st.snap, !sameTargets || prepTexVersion != texVersion);
            fr.keepHeld = false;
            prepGeneration = fr.generation; prepRtVersion = rtVersion; prepTexVersion = texVersion; prepTransitions = T().transitions; prepBack = fr.backTransitions;
            prepSceneTargets = device->render.sceneTargetsVersion;
        }
        st.tex = &texSet; st.rt = &targets;
        if (R().Marks().Detailed()) st.pass = PassOfDraw(eff);
        {
            const uint64_t p2 = ProfNow();
            const uint64_t ticks = (p2 - p1);
            pf.texTicks += ticks;
            Prof(ProfTextures, ticks);
        }
        if (!(viewportSet && viewport.m_nWidth > 0)) st.viewport = { 0, 0, float(targets.width), float(targets.height), 0, 1 };
        if (f.reversedDepth) st.viewport = clearingDepth ? FarDepthViewport(st.viewport) : ReversedViewport(st.viewport);
        // D9Fixed: half pixel, alpha ref, fog, fog colour
        st.fixed[0] = 1.0f / (std::max)(st.viewport.Width, 1.0f); st.fixed[1] = -1.0f / (std::max)(st.viewport.Height, 1.0f);
        if (targets.scaleX != 1.0f || targets.scaleY != 1.0f) ScaleToTarget(st);
        if (eff.stencil && device->render.quality.Scales()) device->render.scaler.stencilUsed.store(true, std::memory_order_relaxed);
        st.fixed[4] = st.snap->alphaRef / 255.0f;
        st.fixed[8] = fogStart; st.fixed[9] = fogEnd; st.fixed[10] = fogEnd != fogStart ? 1.0f / (fogEnd - fogStart) : 1.0f; st.fixed[11] = fogMax;
        ApplyFogColor(eff);
        st.fixed[12] = fixedFog[0]; st.fixed[13] = fixedFog[1]; st.fixed[14] = fixedFog[2]; st.fixed[15] = 1;
        memcpy(&st.fixed[40], bumpEnv, sizeof bumpEnv);
        Renderer& r = R();
        r.unbound = 0;
        const uint64_t skippedBefore = r.skipped;
        r.Draw(cur.mesh, cur.prims, cur.count, st, s_shaders, s_snapshots);
        if (!InRun() && g_traceFrame.load(std::memory_order_relaxed) == TraceOn) TraceDraw(eff, st, cur.count ? cur.prims[0].m_NumIndices : 0, r.skipped != skippedBefore);
        if (r.unbound) ReportUnbound(eff, r.unbound);
    }
    // The skybox's coverage (sky_coverage.h): what the draw is, and the hold's begin at the skybox's first draw outside a run.
    void WatchCoverage(DrawState& st)
    {
        const bool backBuffer = rtColor == SHADER_RENDERTARGET_BACKBUFFER && !DrawsExtraTargets(), depth = rtDepth == SHADER_RENDERTARGET_DEPTHBUFFER;
        SkyCoverage& sky = R().sky;
        const M4& p = xf.Top(Transforms::Projection);
        const bool skyView = backBuffer && depth && !device->sceneFinished && IsSkyboxProjection(p.m[2][2], p.m[3][2], p.m[2][3]);
        if (sky.At() == SkyCoverage::Phase::Off && !InRun())
        {
            if (!skyView && depth) sky.Dirtied(st.snap->zTest && st.snap->zWrite, st.snap->stencil != 0);
            if (!skyView || device->queries.Open()) return;
            UpdateTargets();        // what the targets need first comes before the hold
            device->render.BeginSkyCoverage();
        }
        const Mesh* vertices = cur.mesh->vertexOverride ? cur.mesh->vertexOverride : cur.mesh;
        static const M4 identity = M4::Identity();
        const bool model = R().grouping || (vertices->format & VERTEX_BONE_INDEX) != 0;
        st.coverage = uint8_t((backBuffer ? CoverageSceneColor : 0) | (depth ? CoverageSceneDepth : 0) | (skyView ? CoverageSkyView : 0) | (model ? CoverageModel : 0)
                              | (!model && !memcmp(xf.Top(Transforms::Model).F(), identity.F(), sizeof(float) * 16) ? CoverageWorldPlace : 0)
                              | (device->queries.Open() ? CoverageCounted : 0));
    }
    // What the draw's GPU time is counted to (gpu_passes.h).
    GpuPass PassOfDraw(const Snapshot& s)
    {
        const M4& p = xf.Top(Transforms::Projection);
        const Mesh* vertices = cur.mesh->vertexOverride ? cur.mesh->vertexOverride : cur.mesh;
        DrawTraits d;
        switch (ClassifyProjection(p.m))
        {
        case DrawKind::Scene: d.projection = DrawTraits::Perspective; break;
        case DrawKind::Interface: d.projection = DrawTraits::Orthographic; break;
        case DrawKind::Other: d.projection = DrawTraits::Identity; break;
        }
        d.backBuffer = rtColor == SHADER_RENDERTARGET_BACKBUFFER;
        d.shadowMap = s.polyOffset == SHADER_POLYOFFSET_SHADOW_BIAS;
        d.sceneFinished = device->sceneFinished;
        d.skyboxView = IsSkyboxProjection(p.m[2][2], p.m[3][2], p.m[2][3]);
        d.compressedDepth = viewportSet && viewport.m_flMaxZ < 1.0f;
        d.staticProp = R().grouping;
        d.decalOffset = s.polyOffset == SHADER_POLYOFFSET_DECAL;
        d.blended = s.blend != 0;
        d.skinnedVertices = (vertices->format & VERTEX_BONE_INDEX) != 0;
        d.normals = (s.vertexUsage & VERTEX_NORMAL) != 0;
        d.shader = R().ShaderUseOf(s.vs, s_snapshots);
        return PassOf(d);
    }
    // A draw into the small scene (render_scale.h): the viewport and the scissor are the game's, in pixels of the full size. The
    // half pixel of Direct3D 9's pixel centres stays half a pixel of the full size (fixed[0], fixed[1]), so that the small picture
    // is the full one sampled at fewer places.
    void ScaleToTarget(DrawState& st) const
    {
        st.viewport.TopLeftX *= targets.scaleX; st.viewport.Width *= targets.scaleX;
        st.viewport.TopLeftY *= targets.scaleY; st.viewport.Height *= targets.scaleY;
        st.scissor = ScaledRect(st.scissor);
        st.fixed[2] = 1.0f / targets.scaleX - 1.0f; st.fixed[3] = 1.0f / targets.scaleY - 1.0f;     // vPos (sm3hlsl.h)
    }
    // A rectangle of the current target in the pixels drawn, grown to whole ones.
    D3D12_RECT ScaledRect(const D3D12_RECT& r) const
    {
        if (targets.scaleX == 1.0f && targets.scaleY == 1.0f) return r;
        return { LONG(floorf(float(r.left) * targets.scaleX)), LONG(floorf(float(r.top) * targets.scaleY)),
                 LONG(ceilf(float(r.right) * targets.scaleX)), LONG(ceilf(float(r.bottom) * targets.scaleY)) };
    }
    // Diagnostics: a shader that reads a sampler without a texture of its type draws black there.
    // Logged once per snapshot, whichever thread draws it, 60 at most, with the material.
    static inline std::atomic<bool> unboundReported[0x8000];
    static inline std::atomic<int> unboundReports{ 0 };
    void ReportUnbound(const Snapshot& e, uint32_t mask)
    {
        if (pass < 0 || pass >= 0x8000 || unboundReported[size_t(pass)].load(std::memory_order_relaxed) || unboundReports >= 60) return;
        if (unboundReported[size_t(pass)].exchange(true)) return;
        unboundReports++;
        int i = 0;
        while (!(mask >> i & 1)) i++;                // the first one
        Texture* t = T().Get(bound[i]);
        const char* name = material ? material->GetName() : nullptr;
        Say("shaderapi12: material %s (snapshot %d, vs %s, ps %s) reads samplers without a texture, mask %05x; the first, %d: %s%s", name ? name : "?", int(pass),
            s_snapshots.NameOf(e.vs), s_snapshots.NameOf(e.ps), mask, i, !t ? "nothing bound" : IsTarget(bound[i]) ? "the render target itself, " : "a texture of another type, ", t ? t->name.c_str() : "");
    }

    // ---- fog colour of the pass (CShaderAPIDx8::ApplyFogMode): the fog mode picks the colour; the
    // D3D9 fog colour (D9Fixed) is gamma corrected as ComputeGammaCorrectedFogColor does, the
    // pixel shader's (LINEAR_FOG_COLOR, c29) as UpdatePixelFogColorConstant does. A pass with
    // fog disabled leaves both as they were, as the reference does.
    float fixedFog[3] = {};
    static float GammaToLinearTable(float g)     // mathlib's GammaToLinear: table of 2.2, 1 from 0.95
    {
        if (g < 0) return 0;
        if (g >= 0.95f) return 1;
        return powf(float(int(g * 255.0f + 0.5f)) / 255.0f, 2.2f);
    }
    void ApplyFogColor(const Snapshot& e)
    {
        if (e.fog == SHADER_FOGMODE_DISABLED) return;
        HDRType_t hdr = hwHdr();
        bool gamma = true;
        unsigned char r = 0, g = 0, b = 0;
        switch (e.fog)
        {
        case SHADER_FOGMODE_BLACK: gamma = false; break;
        case SHADER_FOGMODE_OO_OVERBRIGHT:
        case SHADER_FOGMODE_GREY: r = g = b = 128; break;
        case SHADER_FOGMODE_WHITE: r = g = b = 255; gamma = false; break;
        default: r = fogColor[0]; g = fogColor[1]; b = fogColor[2]; break;
        }
        gamma = gamma && !e.fogGammaOff;
        bool srgb = e.srgbWrite != 0;
        float c[3] = { r / 255.0f, g / 255.0f, b / 255.0f };
        if (gamma)
        {
            bool linear = HwFogAlwaysLinear() || (srgb && (HwFogLinear() || hdr == HDR_TYPE_FLOAT));
            for (float& v : c)
            {
                if (linear) { v = GammaToLinearTable(v); if (hdr == HDR_TYPE_INTEGER) v *= toneScale[0]; }
                else if (hdr == HDR_TYPE_INTEGER) v *= toneScale[3];
                v = float(int((std::min)(v, 1.0f) * 255)) / 255.0f;      // D3DCOLOR
            }
        }
        memcpy(fixedFog, c, sizeof c);
        // the pixel shader's: from the mode's colour before gamma correction
        float p[4] = {};
        MaterialFogMode_t pixelFog = sceneFog == MATERIAL_FOG_LINEAR || sceneFog == MATERIAL_FOG_LINEAR_BELOW_FOG_Z ? sceneFog : MATERIAL_FOG_NONE;
        float raw[3] = { r / 255.0f, g / 255.0f, b / 255.0f };
        for (int i = 0; i < 3; i++)
        {
            if (pixelFog == MATERIAL_FOG_LINEAR) { p[i] = srgb ? GammaToLinear_HardwareSpecific(raw[i]) : raw[i]; if (gamma && hdr == HDR_TYPE_INTEGER) p[i] *= toneScale[0]; }
            else if (pixelFog == MATERIAL_FOG_LINEAR_BELOW_FOG_Z) { p[i] = GammaToLinear_HardwareSpecific(raw[i]); if (gamma && hdr == HDR_TYPE_INTEGER) p[i] *= toneScale[0]; }
        }
        p[3] = 1.0f / (hdr == HDR_TYPE_FLOAT ? 8192.0f : 192.0f);      // 1 / dest alpha depth range
        if (memcmp(p, consts.ps[29], sizeof p)) consts.SetPs(29, p, 1);
    }
    static bool HwFogLinear();
    static bool HwFogAlwaysLinear();

    // The draw trace's line for one draw (TraceFrameTick).
    void TraceDraw(const Snapshot& e, const DrawState& st, int indices, bool skippedDraw)
    {
        if (g_traceLines >= TraceMaxLines) return;
        g_traceLines++;
        auto describe = [&](ShaderAPITextureHandle_t h, char* out, size_t size)
        {
            if (!h) { snprintf(out, size, "-"); return; }
            if (h == SHADER_RENDERTARGET_BACKBUFFER) { snprintf(out, size, "backbuffer"); return; }
            const char* standard = "";
            for (int i = 0; i < TEXTURE_MAX_STD_TEXTURES; i++) if (stdTex[i] == h) { standard = i == TEXTURE_WHITE ? "[white]" : i == TEXTURE_BLACK ? "[black]" : "[std]"; break; }
            Texture* t = T().Get(h);
            snprintf(out, size, "%s%s %dx%d f%d", standard, t ? (t->name.empty() ? "(unnamed)" : t->name.c_str()) : "?", t ? t->width : 0, t ? t->height : 0, t ? int(t->format) : -1);
        };
        char target[160], samplers[1400];
        describe(rtColor, target, sizeof target);
        size_t used = 0;
        for (int i = 0; i < 8; i++)
        {
            if (!(e.texEnabled >> i & 1) && !bound[i]) continue;
            char one[170];
            describe(bound[i], one, sizeof one);
            const int w = snprintf(samplers + used, sizeof samplers - used, " s%d=%s", i, one);
            if (w <= 0 || size_t(w) >= sizeof samplers - used) break;
            used += size_t(w);
        }
        samplers[used] = 0;
        const char* name = material ? material->GetName() : nullptr;
        char depthTarget[160];
        describe(rtDepth, depthTarget, sizeof depthTarget);
        const M4 mvp = Mul(Mul(xf.Top(Transforms::Model), xf.Top(Transforms::View)), xf.ShaderProjection());
        const M4& proj = xf.Top(Transforms::Projection);
        Say("trace %d: %s | vs %s %d ps %s %d | blend %d %d>%d z %d/%d func %d srgb %d cw %d aw %d at %d/%d ref %d a2c %d | rt %s | depth %s dsv %d fmt %d | vp %.0f,%.0f %.0fx%.0f z %.2f-%.2f | %d idx%s |%s",
            g_traceLines, name ? name : "?", s_snapshots.NameOf(e.vs), st.vsIndex, s_snapshots.NameOf(e.ps), st.psIndex, e.blend, e.src, e.dst,
            e.zTest, e.zWrite, int(e.zFunc), e.srgbWrite, e.colorWrite, e.alphaWrite, e.alphaTest, e.alphaFunc, e.alphaRef, e.alphaToCoverage, target, depthTarget, targets.dsv.ptr ? 1 : 0, int(targets.dsvFormat),
            st.viewport.TopLeftX, st.viewport.TopLeftY, st.viewport.Width, st.viewport.Height, st.viewport.MinDepth, st.viewport.MaxDepth, indices,
            skippedDraw ? " SKIPPED" : "", samplers);
        Say("trace %d mvp: %g %g %g %g / %g %g %g %g / %g %g %g %g / %g %g %g %g | proj %g %g %g %g / %g %g %g %g / %g %g %g %g / %g %g %g %g",
            g_traceLines, mvp.m[0][0], mvp.m[0][1], mvp.m[0][2], mvp.m[0][3], mvp.m[1][0], mvp.m[1][1], mvp.m[1][2], mvp.m[1][3],
            mvp.m[2][0], mvp.m[2][1], mvp.m[2][2], mvp.m[2][3], mvp.m[3][0], mvp.m[3][1], mvp.m[3][2], mvp.m[3][3],
            proj.m[0][0], proj.m[0][1], proj.m[0][2], proj.m[0][3], proj.m[1][0], proj.m[1][1], proj.m[1][2], proj.m[1][3],
            proj.m[2][0], proj.m[2][1], proj.m[2][2], proj.m[2][3], proj.m[3][0], proj.m[3][1], proj.m[3][2], proj.m[3][3]);
        // a skinned draw: the bone state and the first matrices of the palette as the shader has them
        if (Mesh* vm = cur.mesh ? (cur.mesh->vertexOverride ? cur.mesh->vertexOverride : cur.mesh) : nullptr; vm && (xf.bones > 0 || (vm->format & VERTEX_BONE_INDEX)))
        {
            Say("trace %d bones: weights %d, %d sent | format %llx stride %d vertices %d base %d", g_traceLines, xf.bones, xf.lastBonesSent,
                static_cast<unsigned long long>(vm->format), vm->stride, vm->vertexCount, vm->baseVertex);
            for (int b = 0; b < 4 && b < xf.lastBonesSent; b++)
            {
                const float (*m)[4] = &consts.vs[VsModel + 3 * b];
                Say("trace %d bone %d: %g %g %g %g / %g %g %g %g / %g %g %g %g", g_traceLines, b, m[0][0], m[0][1], m[0][2], m[0][3], m[1][0], m[1][1], m[1][2], m[1][3],
                    m[2][0], m[2][1], m[2][2], m[2][3]);
            }
        }
        // the constants of the first two draws of each shader pair: vertex c0-c3 and c21-c47 (ambient cube, lights), pixel c0-c31
        int& dumps = g_traceConstantDumps[(uint64_t(uint32_t(e.vs)) << 32) ^ uint32_t(e.ps) ^ (uint64_t(st.vsIndex & 0xffff) << 16) ^ uint64_t(st.psIndex)];
        if (dumps < 2)
        {
            dumps++;
            // eight registers a line: the log keeps 512 characters of each
            auto dump = [&](const char* what, const float (*c)[4], int first, int end)
            {
                for (int start = first; start < end; start += 8)
                {
                    char line[1024];
                    size_t used = 0;
                    for (int r = start; r < end && r < start + 8; r++)
                        used += size_t(snprintf(line + used, sizeof line - used, " c%d=%g,%g,%g,%g", r, c[r][0], c[r][1], c[r][2], c[r][3]));
                    line[used] = 0;
                    Say("trace %d %s:%s", g_traceLines, what, line);
                }
            };
            dump("vs", consts.vs, 0, 4);
            dump("vs light", consts.vs, 21, 48);
            dump("ps", consts.ps, 0, 32);
            Say("trace %d bools vs %08x ps %08x ints vs0 %d,%d,%d,%d", g_traceLines, consts.vsBool, consts.psBool, consts.vsInt[0][0], consts.vsInt[0][1],
                consts.vsInt[0][2], consts.vsInt[0][3]);
        }
    }

    // Diagnostics: each snapshot's first draw, once whichever thread draws it (shaders, states, what sampler 0 holds)
    static inline std::atomic<bool> snapReported[0x8000];
    static inline std::atomic<int> snapReports{ 0 };
    void ReportSnapshotOnce(const Snapshot& e)
    {
        if (pass < 0 || pass >= 0x8000 || snapReported[size_t(pass)].load(std::memory_order_relaxed) || snapReports >= 400) return;
        if (snapReported[size_t(pass)].exchange(true)) return;
        snapReports++;
        Texture* t0 = T().Get(bound[0]);
        const char* std0 = "";
        for (int i = 0; i < TEXTURE_MAX_STD_TEXTURES; i++) if (bound[0] && stdTex[i] == bound[0]) { std0 = i == TEXTURE_WHITE ? " (standard white)" : i == TEXTURE_BLACK ? " (standard black)" : " (standard)"; break; }
        Say("shaderapi12: snapshot %d: vs %s %d, ps %s %d, ff %d, blend %d %d>%d, ztest %d zwrite %d, srgb write %d, fog %d, tex mask %04x; sampler 0: %llu%s %s %dx%d format %d",
            int(pass), s_snapshots.NameOf(e.vs), e.vsStatic, s_snapshots.NameOf(e.ps), e.psStatic, e.ffUsed && !e.UsesShaders() ? 1 : 0,
            e.blend, e.src, e.dst, e.zTest, e.zWrite, e.srgbWrite, e.fog, e.texEnabled,
            (unsigned long long)bound[0], std0, t0 ? t0->name.c_str() : "none", t0 ? t0->width : 0, t0 ? t0->height : 0, t0 ? int(t0->format) : -1);
    }

    // ---- fixed-function constants (ff.h): transforms, texture transforms, texture factor
    float ffVs[ff::VsConsts][4] = {}, ffPs[ff::PsConsts][4] = {};
    void FixedFunctionConstants(DrawState& st)
    {
        M4 mvp = Transpose(Mul(Mul(xf.Top(Transforms::Model), xf.Top(Transforms::View)), xf.ShaderProjection()));
        memcpy(ffVs[0], mvp.F(), 64);
        st.ffXform = 0;
        for (int i = 0; i < 8; i++)
        {
            const M4& m = xf.Top(2 + i);        // MATERIAL_TEXTURE0 + i
            static const M4 identity = M4::Identity();
            if (!memcmp(&m, &identity, sizeof m)) continue;
            st.ffXform |= uint8_t(1u << i);
            M4 t = Transpose(m);
            memcpy(ffVs[4 + 4 * i], t.F(), 64);
        }
        memcpy(ffVs[36], tfactor, 16);
        memcpy(ffPs[0], tfactor, 16);
        st.ffVs = ffVs; st.ffPs = ffPs;
    }

    // ---- dynamic render state over the snapshot's: overrides, stencil, user clip planes
    Snapshot eff{};
    bool vertexLit = false;
    bool ovDepth = false, ovDepthOn = false, ovAlpha = false, ovAlphaOn = false, ovColor = false, ovColorOn = false, depthEquals = false;
    bool ovBlend = false, ovBlendOn = false, ovBlendA = false, ovBlendAOn = false;
    uint8_t ovSrc = 0, ovDst = 0, ovOp = 0, ovSrcA = 0, ovDstA = 0, ovOpA = 0;
    struct { bool on = false; uint8_t func = SHADER_STENCILFUNC_ALWAYS, pass = SHADER_STENCILOP_KEEP, fail = SHADER_STENCILOP_KEEP, zfail = SHADER_STENCILOP_KEEP;
             uint8_t ref = 0; uint32_t mask = ~0u, write = ~0u; } stc;

    void ApplyDynamicState(Snapshot& e) const
    {
        // the reference's override holds only until the next snapshot is applied (ApplyDepthTest and
        // ApplyZWriteEnable set the snapshot's values): it acts on draws of the snapshot it was set under
        if (ovDepth && pass == ovDepthPass) { e.zTest = 1; e.zWrite = ovDepthOn; }
        if (depthEquals) { e.zFunc = SHADER_DEPTHFUNC_EQUAL; e.zWrite = 0; }
        if (ovAlpha) e.alphaWrite = ovAlphaOn;
        if (alphaToCoverage && e.alphaTest) e.alphaToCoverage = 1;
        if (e.polyOffset == SHADER_POLYOFFSET_SHADOW_BIAS) { e.shadowSlopeBias = MapSlopeBias(shadowSlopeBias, viewport.m_nWidth); e.shadowDepthBias = shadowDepthBias; }
        if (ovColor) e.colorWrite = ovColorOn;
        if (ovBlend)
        {
            e.blend = ovBlendOn; e.src = ovSrc; e.dst = ovDst; e.op = ovOp;
            if (!e.blendSeparate) { e.srcA = ovSrc; e.dstA = ovDst; e.opA = ovOp; }
        }
        if (ovBlendA)
        {
            if (!e.blendSeparate && !ovBlendAOn) { e.srcA = e.src; e.dstA = e.dst; e.opA = e.op; }
            e.blendSeparate = ovBlendAOn;
            if (ovBlendAOn) { e.srcA = ovSrcA; e.dstA = ovDstA; e.opA = ovOpA; }
        }
        // the dynamic stencil state (render.SetStencil* and the material system's) wins over the shadow's
        if (stc.on)
        {
            e.stencil = 1; e.stencilFunc = stc.func; e.stencilPass = stc.pass; e.stencilFail = stc.fail; e.stencilZFail = stc.zfail;
            e.stencilRef = stc.ref; e.stencilMask = stc.mask & 0xFF; e.stencilWriteMask = stc.write & 0xFF;
        }
        else if (!e.stencil) { e.stencilFunc = SHADER_STENCILFUNC_ALWAYS; e.stencilPass = e.stencilFail = e.stencilZFail = SHADER_STENCILOP_KEEP; e.stencilRef = 0; e.stencilMask = e.stencilWriteMask = 0xFF; }
    }
    StateSnapshot_t ovDepthPass = -1;
    // the shadow map bias as the client sets it for each flashlight; until then GMod's defaults of
    // mat_slopescaledepthbias_shadowmap and mat_depthbias_shadowmap (2 and 0.0001, not the SDK's 16 and 0.0005)
    static constexpr float DefaultShadowSlopeBias = 2.0f, DefaultShadowDepthBias = 0.0001f;
    static constexpr int DefaultShadowMapSize = 1024;       // r_flashlightdepthres
    // The slope bias covers the texels a compare reads around its own. The filter of gfx_soft_shadows reads farther than stock's by its
    // radius, so the bias grows by as many texels; without the option it is the client's.
    float MapSlopeBias(float slope, int mapWidth) const
    {
        return device->render.quality.softShadows ? slope + sm3::SoftShadowTexels * float(mapWidth) / sm3::SoftShadowMapSize : slope;
    }
    float shadowSlopeBias = DefaultShadowSlopeBias, shadowDepthBias = DefaultShadowDepthBias;
    int shadowBiasLogs = 0;
    void OverrideDepthEnable(bool on, bool depth) override { ovDepth = on; ovDepthOn = depth; ovDepthPass = pass; }
    void OverrideAlphaWriteEnable(bool on, bool w) override { ovAlpha = on; ovAlphaOn = w; }
    void OverrideColorWriteEnable(bool on, bool w) override { ovColor = on; ovColorOn = w; }
    void ForceDepthFuncEquals(bool b) override { depthEquals = b; }
    // GMod: blend state over the shadow's until released (render.OverrideBlend); ops beyond MAX are ADD
    static uint8_t BlendOpOf(int op) { return uint8_t(op >= SHADER_BLEND_OP_ADD && op <= SHADER_BLEND_OP_MAX ? op : SHADER_BLEND_OP_ADD); }
    static uint8_t FactorOf(int f) { return uint8_t(f >= SHADER_BLEND_ZERO && f <= SHADER_BLEND_ONE_MINUS_SRC_COLOR ? f : SHADER_BLEND_ONE); }
    void OverrideBlend(bool on, bool enable, int src, int dst, int op) override
    {
        ovBlend = on; ovBlendOn = enable; ovSrc = FactorOf(src); ovDst = FactorOf(dst); ovOp = BlendOpOf(op);
    }
    void OverrideBlendAlpha(bool on, bool enable, int src, int dst, int op) override
    {
        ovBlendA = on; ovBlendAOn = enable; ovSrcA = FactorOf(src); ovDstA = FactorOf(dst); ovOpA = BlendOpOf(op);
    }
    // GMod: min (bMin) or mag and mip filter for every texture bound from now on; 0 none, 1 point,
    // 2 linear, 3 anisotropic (D3DTEXTUREFILTERTYPE)
    int ovMinFilter = 0, ovMagFilter = 0;
    void OverrideTextureFilter(bool bMin, int filter) override
    {
        int& f = bMin ? ovMinFilter : ovMagFilter;
        if (filter < 0 || filter > 3) filter = 0;
        if (f != filter) { f = filter; texVersion++; }
    }
    // Per sampler, until another texture is bound there: border addressing (GMod's
    // SetSamplerBorderAddressing) and point filtering (command 2004: 1 all filters, 2 mag only).
    uint8_t stageBorder[16] = {}, stagePoint[16] = {};
    void SetSamplerBorderAddressing(int n) override
    {
        if (n >= 0 && n < 16 && !stageBorder[n]) { stageBorder[n] = 1; texVersion++; }
    }
    // The scene passes: what this draw is says where the scene ends. Scene draws to the back buffer
    // (perspective projection) mark it as drawn and give the projection the depth buffer is read with;
    // the first interface draw after that finds the scene finished. The view model is drawn with a
    // compressed depth range (viewrender.cpp: DepthRange(0, 0.1), which reaches the viewport's MaxZ)
    // and its projection is not the scene's, so it does not give one; the end of its range is kept
    // for the ambient occlusion, which leaves those depths alone.
    // The temporal methods (taa.h): the scene's perspective draws to the back buffer take this frame's sub-pixel
    // offset; render targets, the interface and the passes after the scene stay on the pixel grid.
    void ApplySceneJitter()
    {
        const Device& d = *device;
        const bool jittered = IsTemporal(d.render.quality.aa) && rtColor == SHADER_RENDERTARGET_BACKBUFFER && !d.sceneFinished;
        const Jitter& j = d.render.sceneView.jitter;
        xf.SetJitter(jittered ? j.clipX : 0.0f, jittered ? j.clipY : 0.0f);
    }
    // A scene view as the vertex shaders see it (impostors.h).
    ImpostorCamera SceneCamera(const M4& view, const M4& projection) const
    {
        const Frame& f = device->frame;
        return { view, xf.ShaderProjectionOf(projection), float(f.width), float(f.height) };
    }
    // Whether the current draw belongs to the scene in the back buffer and its own depth buffer.
    bool DrawsScene()
    {
        return rtColor == SHADER_RENDERTARGET_BACKBUFFER && rtDepth == SHADER_RENDERTARGET_DEPTHBUFFER && !DrawsExtraTargets()
            && ClassifyProjection(xf.Top(Transforms::Projection).m) == DrawKind::Scene;
    }
    // Whether what is recorded now goes over the finished scene, and generated frames have to know (Device::NoteOverScene).
    bool OverFinishedScene() const
    {
        return device->render.quality.frameGeneration && device->sceneFinished && rtColor == SHADER_RENDERTARGET_BACKBUFFER && !InRun();
    }
    bool DrawsExtraTargets() const { return rtExtra[0] > 0 || rtExtra[1] > 0 || rtExtra[2] > 0; }
    void TrackSceneBoundary()
    {
        Device& d = *device;
        if (rtColor != SHADER_RENDERTARGET_BACKBUFFER) return;
        if (d.sceneFinished) { TrackOverScene(); return; }
        const M4& projection = xf.Top(Transforms::Projection);
        switch (ClassifyProjection(projection.m))
        {
        case DrawKind::Scene:
            d.sceneDrawn = true;
            if (!viewportSet || viewport.m_flMaxZ >= 1.0f)
            {
                d.render.sceneProjection = SceneProjection::Of(projection.m);
                d.render.sceneView.viewProjection = Mul(xf.Top(Transforms::View), xf.Projection_());
                d.render.sceneView.valid = true;
                if (d.render.quality.frameGeneration && d.render.mainView.Takes(projection))
                    d.render.mainView.Set(xf.Top(Transforms::View), projection, d.render.sceneView.viewProjection);
            }
            else d.render.viewModelDepth = (std::max)(d.render.viewModelDepth, viewport.m_flMaxZ);
            d.sceneHdr = hwHdr() != HDR_TYPE_NONE;
            break;
        case DrawKind::Interface:
            if (!d.sceneDrawn) d.interfaceDrawn = true;
            else if (!d.InsideMainView()) { d.FinishScene(); TrackOverScene(); }
            break;
        case DrawKind::Other: break;
        }
    }
    // A draw to the back buffer after the scene's end, for generated frames (Device::NoteOverScene). On a worker of a parallel run, a
    // picture over the scene ends the run there: what follows it needs the frame's own list.
    void TrackOverScene()
    {
        if (!device->render.quality.frameGeneration || !eff.colorWrite) return;
        const Device::OverScene what = KindOverScene();
        if (!InRun()) device->NoteOverScene(what);
        else if (what == Device::OverScene::Interface) t_run->scene.interfaceOverScene = true;
        else RunHazard("a picture over the finished scene");
    }
    Device::OverScene KindOverScene() const
    {
        const DrawKind kind = ClassifyProjection(xf.Top(Transforms::Projection).m);
        if (kind == DrawKind::Scene) return Device::OverScene::Interface;
        if (!eff.blend && !eff.alphaTest && !eff.stencil && !scissorOn && FillsTarget()) return Device::OverScene::Cover;
        return kind == DrawKind::Other ? Device::OverScene::Picture : Device::OverScene::Interface;
    }
    // Whether the draw is one rectangle over the whole back buffer.
    bool FillsTarget() const
    {
        constexpr int CornerIndices = 6;            // of two triangles; a strip has four
        const Frame& f = device->frame;
        if (viewportSet && viewport.m_nWidth > 0 &&
            (viewport.m_nTopLeftX > 0 || viewport.m_nTopLeftY > 0 || viewport.m_nTopLeftX + viewport.m_nWidth < int(f.width) || viewport.m_nTopLeftY + viewport.m_nHeight < int(f.height)))
            return false;
        const Mesh& vertices = cur.mesh->vertexOverride ? *cur.mesh->vertexOverride : *cur.mesh;
        const Mesh& indices = cur.mesh->indexOverride ? *cur.mesh->indexOverride : *cur.mesh;
        if (cur.count != 1 || cur.prims[0].m_NumIndices < 4 || cur.prims[0].m_NumIndices > CornerIndices || !(vertices.format & VERTEX_POSITION)) return false;
        const size_t first = size_t(cur.prims[0].m_FirstIndex) * sizeof(uint16_t), count = size_t(cur.prims[0].m_NumIndices);
        if (indices.idx.size() < first + count * sizeof(uint16_t)) return false;
        const M4 toClip = Mul(Mul(xf.Top(Transforms::Model), xf.Top(Transforms::View)), xf.Top(Transforms::Projection));
        // two pixels of tolerance: Direct3D 9's pixel centres move such rectangles by half a pixel
        const float right = 1.0f - 4.0f / float(f.width), top = 1.0f - 4.0f / float(f.height);
        uint32_t corners = 0;
        for (size_t i = 0; i < count; i++)
        {
            uint16_t vertex; memcpy(&vertex, indices.idx.data() + first + i * sizeof vertex, sizeof vertex);
            const size_t at = (size_t(vertex) + size_t(vertices.baseVertex)) * size_t(vertices.stride);
            float p[3];
            if (vertices.vtx.size() < at + sizeof p) return false;
            memcpy(p, vertices.vtx.data() + at, sizeof p);      // the position is the vertex's first element
            const float x = p[0] * toClip.m[0][0] + p[1] * toClip.m[1][0] + p[2] * toClip.m[2][0] + toClip.m[3][0];
            const float y = p[0] * toClip.m[0][1] + p[1] * toClip.m[1][1] + p[2] * toClip.m[2][1] + toClip.m[3][1];
            if (fabsf(x) < right || fabsf(y) < top) return false;
            corners |= 1u << ((x > 0 ? 1 : 0) | (y > 0 ? 2 : 0));
        }
        return corners == 0xF;
    }
    // TrackSceneBoundary on a parallel run's worker: what the draw would change is kept for the end of the run, which applies the
    // slices' effects in order (Sa12RunEnd). The scene's end (its passes, recorded into the frame's list) cannot be in a run.
    void TrackSceneInRun()
    {
        const Device& d = *device;
        if (rtColor != SHADER_RENDERTARGET_BACKBUFFER) return;
        if (d.sceneFinished) { TrackOverScene(); return; }
        SceneEffects& fx = t_run->scene;
        const M4& projection = xf.Top(Transforms::Projection);
        switch (ClassifyProjection(projection.m))
        {
        case DrawKind::Scene:
            fx.sceneDraw = true;
            if (!viewportSet || viewport.m_flMaxZ >= 1.0f)
            {
                fx.hasView = true;
                memcpy(fx.projection, projection.F(), sizeof fx.projection);
                const M4 viewProjection = Mul(xf.Top(Transforms::View), xf.Projection_());
                memcpy(fx.viewProjection, viewProjection.F(), sizeof fx.viewProjection);
                if (d.render.quality.frameGeneration && !fx.hasMainView && d.render.mainView.Takes(projection))
                {
                    fx.hasMainView = true;
                    memcpy(fx.mainView, xf.Top(Transforms::View).F(), sizeof fx.mainView);
                    memcpy(fx.mainProjection, projection.F(), sizeof fx.mainProjection);
                    memcpy(fx.mainViewProjection, viewProjection.F(), sizeof fx.mainViewProjection);
                }
            }
            else fx.viewModelDepth = (std::max)(fx.viewModelDepth, viewport.m_flMaxZ);
            fx.hdr = hwHdr() != HDR_TYPE_NONE;
            break;
        case DrawKind::Interface:
            if (!fx.sceneDraw && !d.sceneDrawn) fx.interfaceFirst = true;
            else if (!d.InsideMainView()) RunHazard("the end of the scene");
            break;
        case DrawKind::Other: break;
        }
    }
    // Before a view's first brush surface the engine writes depth with the world's shaders (displacements, a sky without $ignorez) or
    // without colour (the fill of the sky's brushes), at the identity matrix. Any other depth is a script's.
    void NoteForeignDepth(const Snapshot& snap)
    {
        bool& foreign = InRun() ? t_run->scene.foreignDepth : device->foreignDepth;
        if (foreign || !snap.zTest || !snap.zWrite || clearingDepth) return;
        if (rtColor != SHADER_RENDERTARGET_BACKBUFFER || rtDepth != SHADER_RENDERTARGET_DEPTHBUFFER) return;
        static const M4 identity = M4::Identity();
        const Mesh* vertices = cur.mesh->vertexOverride ? cur.mesh->vertexOverride : cur.mesh;
        const bool placed = R().grouping || (vertices->format & VERTEX_BONE_INDEX) || memcmp(xf.Top(Transforms::Model).F(), identity.F(), sizeof(float) * 16) != 0;
        const ShaderUse use = R().ShaderUseOf(snap.vs, s_snapshots);
        foreign = placed || (use != ShaderUse::World && use != ShaderUse::Sky && snap.colorWrite);
    }
    void SamplerSettingsChanged() { texVersion++; }
    // The sampler of a bound texture with the overrides applied.
    D3D12_SAMPLER_DESC StageSampler(int i, const Texture* t) const
    {
        D3D12_SAMPLER_DESC d = T().Sampler(t, t->ShadowCompare(), anisotropy);
        if (t->depthTarget) return d;
        if (i < 16 && stageBorder[i])
        {
            d.AddressU = d.AddressV = d.AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
            if (!t->sampler.border) d.BorderColor[0] = d.BorderColor[1] = d.BorderColor[2] = d.BorderColor[3] = 0.0f;   // D3D9's default
        }
        int point = i < 16 ? stagePoint[i] : 0;
        if (!ovMinFilter && !ovMagFilter && !point) return d;
        bool aniso = d.Filter == D3D12_FILTER_ANISOTROPIC;
        int mn = aniso ? 3 : D3D12_DECODE_MIN_FILTER(d.Filter) == D3D12_FILTER_TYPE_LINEAR ? 2 : 1;
        int mg = aniso ? 3 : D3D12_DECODE_MAG_FILTER(d.Filter) == D3D12_FILTER_TYPE_LINEAR ? 2 : 1;
        int mp = aniso ? 2 : D3D12_DECODE_MIP_FILTER(d.Filter) == D3D12_FILTER_TYPE_LINEAR ? 2 : 1;
        if (ovMinFilter) mn = ovMinFilter;
        if (ovMagFilter) { mg = ovMagFilter; if (t->mips > 1) mp = ovMagFilter == 3 ? 2 : ovMagFilter; }
        if (point == 1) mn = mg = mp = 1;
        else if (point == 2) mg = 1;
        if ((mn == 3 || mg == 3) && anisotropy > 1 && mn != 1 && mg != 1) { d.Filter = D3D12_FILTER_ANISOTROPIC; d.MaxAnisotropy = UINT(anisotropy); }
        else
        {
            d.Filter = D3D12_ENCODE_BASIC_FILTER(mn >= 2 ? 1 : 0, mg >= 2 ? 1 : 0, mp >= 2 ? 1 : 0, 0);
            d.MaxAnisotropy = 1;
        }
        return d;
    }
    // stencil: StencilOperation_t and StencilComparisonFunction_t are D3D's, one above ours
    static uint8_t Dyn(int v) { return uint8_t(v > 0 ? v - 1 : 0); }
    void SetStencilEnable(bool b) override { stc.on = b; }
    void SetStencilFailOperation(StencilOperation_t o) override { stc.fail = Dyn(o); }
    void SetStencilZFailOperation(StencilOperation_t o) override { stc.zfail = Dyn(o); }
    void SetStencilPassOperation(StencilOperation_t o) override { stc.pass = Dyn(o); }
    void SetStencilCompareFunction(StencilComparisonFunction_t f) override { stc.func = Dyn(f); }
    void SetStencilReferenceValue(int r) override { stc.ref = uint8_t(r); }
    void SetStencilTestMask(uint32 m) override { stc.mask = m; }
    void SetStencilWriteMask(uint32 m) override { stc.write = m; }
    void ClearStencilBufferRectangle(int x0, int y0, int x1, int y1, int value) override
    {
        if (!device->frame.dev) return;
        UpdateTargets();
        if (!targets.dsv.ptr) return;
        D3D12_RECT rc{ LONG(x0), LONG(y0), LONG(x1), LONG(y1) };
        rc.right = (std::min)(rc.right, LONG(targets.width)); rc.bottom = (std::min)(rc.bottom, LONG(targets.height));
        if (rc.right <= rc.left || rc.bottom <= rc.top) return;
        rc = ScaledRect(rc);
        if (value) { device->render.scaler.stencilUsed.store(true, std::memory_order_relaxed); device->render.sky.Dirtied(false, true); }
        device->frame.List()->ClearDepthStencilView(targets.dsv, D3D12_CLEAR_FLAG_STENCIL, StockFarDepth, UINT8(value), 1, &rc);   // the depth value is not cleared
    }
    // the material system draws a quad that obeys the stencil state (as the reference does)
    void ClearBuffersObeyStencil(bool color, bool depth) override { ClearBuffersObeyStencilEx(color, color, depth); }
    void ClearBuffersObeyStencilEx(bool color, bool alpha, bool depth) override
    {
        if (!color && !alpha && !depth) return;
        if (IShaderUtil* u = Util())
        {
            // the quad is in clip space at the far plane; a reversed buffer (depth.h) gets the far value from its viewport's depth range
            uint32_t saved = clipEnabled; clipEnabled = 0; clearingDepth = depth;
            u->DrawClearBufferQuad(clear[0] * 255, clear[1] * 255, clear[2] * 255, clear[3] * 255, color, alpha, depth);
            clipEnabled = saved; clearingDepth = false;
        }
    }
    bool clearingDepth = false;      // ClearBuffersObeyStencilEx is drawing its quad over the depth buffer
    void PerformFullScreenStencilOperation() override
    {
        if (IShaderUtil* u = Util()) { uint32_t saved = clipEnabled; clipEnabled = 0; u->DrawClearBufferQuad(0, 0, 0, 0, false, false, false); clipEnabled = saved; }
    }

    // user clip planes: world-space planes into clip space, as CommitUserClipPlanes does
    float clipWorld[6][4] = {};
    uint32_t clipEnabled = 0;
    bool clipOverride = false;
    M4 clipTransform = M4::Identity();
    MaterialHeightClipMode_t heightClip = MATERIAL_HEIGHTCLIPMODE_DISABLE;
    float heightZ = 0;
    void SetClipPlane(int i, const float* p) override
    {
        if (i < 0 || i >= 6) return;
        clipWorld[i][0] = p[0]; clipWorld[i][1] = p[1]; clipWorld[i][2] = p[2]; clipWorld[i][3] = -p[3];
    }
    void EnableClipPlane(int i, bool b) override { if (i >= 0 && i < 6) { if (b) clipEnabled |= 1u << i; else clipEnabled &= ~(1u << i); } }
    void EnableUserClipTransformOverride(bool b) override { clipOverride = b; xf.fastClipDirty = true; }
    void UserClipTransform(const VMatrix& m) override
    {
        for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) clipTransform.m[r][c] = m.m[c][r];   // VMatrix is the transpose
        if (clipOverride) xf.fastClipDirty = true;
    }
    void CommitClipPlanes(DrawState& st)
    {
        M4 inv, m = Mul(clipOverride ? clipTransform : xf.Top(Transforms::View), xf.ShaderProjection());
        if (!Inverse(m, inv)) { st.clipMask = 0; return; }
        M4 it = Transpose(inv);
        for (int i = 0; i < 6; i++)
            if (st.clipMask >> i & 1)
            {
                // D3DXPlaneTransform: the plane as a row vector times the inverse transpose
                const float* p = clipWorld[i];
                for (int c = 0; c < 4; c++) st.fixed[16 + i * 4 + c] = p[0] * it.m[0][c] + p[1] * it.m[1][c] + p[2] * it.m[2][c] + p[3] * it.m[3][c];
            }
    }
    void UpdateHeightClip()
    {
        float plane[4] = { 0, 0, 0, 0 };
        switch (heightClip)
        {
        case MATERIAL_HEIGHTCLIPMODE_RENDER_ABOVE_HEIGHT: plane[2] = 1; plane[3] = heightZ; EnableFastClip(true); SetFastClipPlane(plane); break;
        case MATERIAL_HEIGHTCLIPMODE_RENDER_BELOW_HEIGHT: plane[2] = -1; plane[3] = -heightZ; EnableFastClip(true); SetFastClipPlane(plane); break;
        default: EnableFastClip(false); break;
        }
    }
    void SetHeightClipZ(float z) override { if (z != heightZ) { heightZ = z; UpdateHeightClip(); } }
    void SetHeightClipMode(MaterialHeightClipMode_t m) override { if (m != heightClip) { heightClip = m; UpdateHeightClip(); } }

    // ---- lighting: the vertex shader light constants and the pixel shader light state
    LightDesc_t lights[4];
    bool lightOn[4] = {};
    float ambientCube[6][4] = {};
    bool lightsDirty = true;
    Vector lightingOrigin{ 0, 0, 0 };
    int numLights = 0;
    int lightOrder[4] = {};
    int lightTypeOf[4] = {};       // LIGHT_SPOT 0, LIGHT_POINT 1, LIGHT_DIRECTIONAL 2

    void SetLight(int i, const LightDesc_t& d) override
    {
        if (i < 0 || i >= 4) return;
        lights[i] = d;
        if (g_traceFrame.load(std::memory_order_relaxed) == TraceOn && g_traceLines < TraceMaxLines)
        {
            g_traceLines++;
            Say("trace %d light %d: type %d colour %g,%g,%g", g_traceLines, i, int(d.m_Type), d.m_Color.x, d.m_Color.y, d.m_Color.z);
        }
        lightOn[i] = d.m_Type == MATERIAL_LIGHT_POINT || d.m_Type == MATERIAL_LIGHT_DIRECTIONAL || d.m_Type == MATERIAL_LIGHT_SPOT;
        lightsDirty = true;
    }
    void DisableAllLocalLights() override
    {
        for (int i = 0; i < 4; i++) if (lightOn[i]) { lights[i].m_Type = MATERIAL_LIGHT_DISABLE; lightOn[i] = false; lightsDirty = true; }
    }
    int GetMaxLights() const override { return 4; }
    const LightDesc_t& GetLight(int i) const override { return lights[i >= 0 && i < 4 ? i : 0]; }
    void SetLightingOrigin(Vector v) override { lightingOrigin = v; }
    void SetAmbientLight(float, float, float) override {}
    void SetAmbientLightCube(Vector4D cube[6]) override
    {
        memcpy(ambientCube, cube, sizeof ambientCube); ambientDirty = true;
        if (g_traceFrame.load(std::memory_order_relaxed) == TraceOn && g_traceLines < TraceMaxLines)
        {
            g_traceLines++;
            Say("trace %d cube: %g,%g,%g %g,%g,%g %g,%g,%g %g,%g,%g %g,%g,%g %g,%g,%g", g_traceLines, ambientCube[0][0], ambientCube[0][1], ambientCube[0][2],
                ambientCube[1][0], ambientCube[1][1], ambientCube[1][2], ambientCube[2][0], ambientCube[2][1], ambientCube[2][2], ambientCube[3][0],
                ambientCube[3][1], ambientCube[3][2], ambientCube[4][0], ambientCube[4][1], ambientCube[4][2], ambientCube[5][0], ambientCube[5][1],
                ambientCube[5][2]);
        }
    }
    bool ambientDirty = true;
    void SetVertexShaderStateAmbientLightCube() override
    {
        if (ambientDirty) { consts.SetVs(VERTEX_SHADER_AMBIENT_LIGHT, ambientCube[0], 6); ambientDirty = false; }
    }
    void SetPixelShaderStateAmbientLightCube(int reg, bool black) override
    {
        float zero[6][4] = {};
        consts.SetPs(reg, black ? zero[0] : ambientCube[0], 6);
    }
    float GetAmbientLightCubeLuminance() override
    {
        float l = 0;
        for (auto& c : ambientCube) l += 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2];
        return l / 6.0f;
    }
    void SortLights()
    {
        numLights = 0;
        for (int i = 0; i < 4; i++)
        {
            if (!lightOn[i]) continue;
            int type = lights[i].m_Type == MATERIAL_LIGHT_SPOT ? 0 : lights[i].m_Type == MATERIAL_LIGHT_POINT ? 1 : 2;
            int j = numLights;
            while (--j >= 0 && lightTypeOf[j] > type) { lightTypeOf[j + 1] = lightTypeOf[j]; lightOrder[j + 1] = lightOrder[j]; }
            ++j;
            lightTypeOf[j] = type; lightOrder[j] = i;
            ++numLights;
        }
    }
    void CommitVertexLighting()
    {
        if (!lightsDirty) return;
        lightsDirty = false;
        SortLights();
        for (int k = 0; k < numLights; k++)
        {
            const LightDesc_t& l = lights[lightOrder[k]];
            float st[5][4] = {};
            st[0][0] = l.m_Color.x; st[0][1] = l.m_Color.y; st[0][2] = l.m_Color.z; st[0][3] = l.m_Type == MATERIAL_LIGHT_DIRECTIONAL ? 1.0f : 0.0f;
            st[1][0] = l.m_Direction.x; st[1][1] = l.m_Direction.y; st[1][2] = l.m_Direction.z; st[1][3] = l.m_Type == MATERIAL_LIGHT_SPOT ? 1.0f : 0.0f;
            st[2][0] = l.m_Position.x; st[2][1] = l.m_Position.y; st[2][2] = l.m_Position.z; st[2][3] = 1.0f;
            if (l.m_Type == MATERIAL_LIGHT_SPOT)
            {
                float phi = (std::min)(l.m_Phi, 3.14159265f), theta = l.m_Theta;
                if (theta - phi > -1e-3f) theta = phi - 1e-3f;
                float stopdot = cosf(theta * 0.5f), stopdot2 = cosf(phi * 0.5f);
                st[3][0] = l.m_Falloff; st[3][1] = stopdot; st[3][2] = stopdot2; st[3][3] = stopdot > stopdot2 ? 1.0f / (stopdot - stopdot2) : 0.0f;
            }
            else { st[3][0] = 0; st[3][1] = 1; st[3][2] = 1; st[3][3] = 1; }
            st[4][0] = l.m_Attenuation0; st[4][1] = l.m_Attenuation1; st[4][2] = l.m_Attenuation2;
            consts.SetVs(VERTEX_SHADER_LIGHTS + k * 5, st[0], 5);
        }
        int loop[4] = { numLights, 0, 1, 0 };
        Constants::SetInts(consts.vsInt, 0, loop, 1, consts.vsIntDirty);
        int enable[4] = {};
        for (int k = 0; k < numLights; k++) enable[k] = 1;
        Constants::SetBools(consts.vsBool, VERTEX_SHADER_LIGHT_ENABLE_BOOL_CONST, enable, 4, consts.vsIntDirty);
    }
    void CommitPixelShaderLighting(int reg) override
    {
        SortLights();
        float st[6][4] = {};
        auto pos = [&](const LightDesc_t& l, float* o)
        {
            if (l.m_Type == MATERIAL_LIGHT_DIRECTIONAL)
            { o[0] = lightingOrigin.x - l.m_Direction.x * 10000.0f; o[1] = lightingOrigin.y - l.m_Direction.y * 10000.0f; o[2] = lightingOrigin.z - l.m_Direction.z * 10000.0f; }
            else { o[0] = l.m_Position.x; o[1] = l.m_Position.y; o[2] = l.m_Position.z; }
        };
        for (int k = 0; k < (std::min)(numLights, 3); k++)
        {
            const LightDesc_t& l = lights[lightOrder[k]];
            st[k * 2][0] = l.m_Color.x; st[k * 2][1] = l.m_Color.y; st[k * 2][2] = l.m_Color.z;
            pos(l, st[k * 2 + 1]);
        }
        if (numLights > 3)
        {
            const LightDesc_t& l = lights[lightOrder[3]];
            st[0][3] = l.m_Color.x; st[1][3] = l.m_Color.y; st[2][3] = l.m_Color.z;
            float p[3]; pos(l, p);
            st[3][3] = p[0]; st[4][3] = p[1]; st[5][3] = p[2];
        }
        consts.SetPs(reg, st[0], 6);
    }
    bool AmbientOn() const { for (int i = 0; i < 6; i++) if (ambientCube[i][0] != 0 || ambientCube[i][1] != 0 || ambientCube[i][2] != 0) return true; return false; }
    void GetDX9LightState(LightState_t* s) const override
    {
        const_cast<ShaderApi*>(this)->SortLights();
        s->m_bAmbientLight = AmbientOn();
        s->m_nNumLights = numLights;
        // GMod's LightState_t has the two bools in the other order: byte 5 is static vertex
        // lighting (shaderapidx9 writes HasColorMesh there), which the sdk header calls texel. A parallel run's worker keeps the
        // mesh's colour stream as its own (Mesh::RunStreams).
        s->m_bStaticLightTexel = cur.mesh && cur.mesh->DrawColorMesh() != nullptr;
        s->m_bStaticLightVertex = false;
    }
    int GetCurrentLightCombo() const override { return 0; }     // DX8 only
    void SetStandardVertexShaderConstants(float overbright) override
    {
        float c0[4] = { 0.0f, 1.0f, 2.0f, 0.5f };
        consts.SetVs(VERTEX_SHADER_MATH_CONSTANTS0, c0, 1);
        float c1[4] = { 1.0f / 2.2f, overbright, 1.0f / 3.0f, 1.0f / overbright };
        consts.SetVs(VERTEX_SHADER_MATH_CONSTANTS1, c1, 1);
        float c3[4] = {};
        consts.SetVs(VERTEX_SHADER_FLEXSCALE, c3, 1);
    }

    // ---- flashlight state (the shaders read it back; projected textures)
    // GMod's FlashlightState_t is 0x98 bytes (the reference's 0x88 plus orthographic bounds and
    // flags, gmod-dynamic.md): kept and returned as GMod's bytes
    static constexpr size_t GModFlashlightBytes = 0x98;
    static_assert(sizeof(FlashlightState_t) <= GModFlashlightBytes, "FlashlightState_t");
    alignas(16) uint8_t flashlight[GModFlashlightBytes] = {};
    float flashlightWorldToTexture[4][4] = {};   // a VMatrix, kept as floats: the API is copied (parallel runs) without mathlib
    ITexture* flashlightDepth = nullptr;
    void SetFlashlightState(const FlashlightState_t& s, const VMatrix& m) override { SetFlashlightStateEx(s, m, nullptr); }
    void SetFlashlightStateEx(const FlashlightState_t& s, const VMatrix& m, ITexture* d) override
    {
        memcpy(flashlight, &s, GModFlashlightBytes); memcpy(&flashlightWorldToTexture, &m, sizeof m); flashlightDepth = d;   // VMatrix copy without mathlib
    }
    const FlashlightState_t& GetFlashlightState(VMatrix& m) const override { memcpy(&m, &flashlightWorldToTexture, sizeof m); return *reinterpret_cast<const FlashlightState_t*>(flashlight); }
    const FlashlightState_t& GetFlashlightStateEx(VMatrix& m, ITexture** d) const override
    {
        memcpy(&m, &flashlightWorldToTexture, sizeof m); *d = flashlightDepth; return *reinterpret_cast<const FlashlightState_t*>(flashlight);
    }
    // The material system's flashlight pass flag (IMatRenderContext::SetFlashlightMode), asked of its shader util as stock does.
    // The shaders read it while drawing (CBaseShader::UsingFlashlight): false there runs a flashlight pass's dynamic state as a
    // plain lit pass, which the pass's additive blend then adds over every model in view.
    bool InFlashlightMode() const override { IShaderUtil* u = Util(); return u && u->InFlashlightMode(); }

    // ---- rendering parameters, tone mapping, depth feathering
    int intParms[MAX_INT_RENDER_PARMS] = {};
    float floatParms[MAX_FLOAT_RENDER_PARMS] = {};
    Vector vecParms[MAX_VECTOR_RENDER_PARMS];
    float toneScale[4] = { 1, 1, 1, 1 };
    void SetFloatRenderingParameter(int i, float v) override { if (i >= 0 && i < MAX_FLOAT_RENDER_PARMS) floatParms[i] = v; }
    void SetIntRenderingParameter(int i, int v) override { if (i >= 0 && i < MAX_INT_RENDER_PARMS) intParms[i] = v; }
    void SetVectorRenderingParameter(int i, const Vector& v) override { if (i >= 0 && i < MAX_VECTOR_RENDER_PARMS) vecParms[i] = v; }
    float GetFloatRenderingParameter(int i) const override { return i >= 0 && i < MAX_FLOAT_RENDER_PARMS ? floatParms[i] : 0.0f; }
    int GetIntRenderingParameter(int i) const override { return i >= 0 && i < MAX_INT_RENDER_PARMS ? intParms[i] : 0; }
    Vector GetVectorRenderingParameter(int i) const override { return i >= 0 && i < MAX_VECTOR_RENDER_PARMS ? vecParms[i] : Vector(0, 0, 0); }
    float GetLightMapScaleFactor() const override { return hwHdr() == HDR_TYPE_INTEGER ? 16.0f : hwHdr() == HDR_TYPE_FLOAT ? 1.0f : 4.5947938f; }   // GammaToLinearFullRange(2)
    HDRType_t hwHdr() const;
    void SetToneMappingScaleLinear(const Vector& v) override
    {
        HDRType_t t = hwHdr();
        toneScale[0] = t == HDR_TYPE_NONE ? 1.0f : v.x;
        toneScale[1] = GetLightMapScaleFactor();
        toneScale[2] = t == HDR_TYPE_INTEGER ? 16.0f : 1.0f;
        toneScale[3] = toneScale[0] <= 0 ? 0.0f : powf(toneScale[0], 1.0f / 2.2f);   // LinearToGammaFullRange
        consts.SetPs(30, toneScale, 1);   // TONE_MAPPING_SCALE_PSH_CONSTANT
    }
    const Vector& GetToneMappingScaleLinear() const override { return *reinterpret_cast<const Vector*>(toneScale); }
    void SetDepthFeatheringPixelShaderConstant(int reg, float scale) override
    {
        float c[4] = { (hwHdr() == HDR_TYPE_FLOAT ? 8192.0f : 192.0f) / scale, 0, 0, 0 };
        consts.SetPs(reg, c, 1);
    }
    void SetPSNearAndFarZ(int reg) override
    {
        const M4& p = xf.Top(Transforms::Projection);
        float n = p.m[3][2] / p.m[2][2];
        float v[4] = { n, (p.m[3][2] * n) / (n + p.m[3][2]), 0, 0 };
        consts.SetPs(reg, v, 1);
    }
    bool ShouldWriteDepthToDestAlpha() const override { return hwHdr() != HDR_TYPE_FLOAT; }
    bool InEditorMode() const override { return false; }
    bool IsHWMorphingEnabled() const override { return hwMorphing; }
    MorphFormat_t GetBoundMorphFormat() override { IShaderUtil* u = Util(); return u ? u->GetBoundMorphFormat() : 0; }
    void EnableHWMorphing(bool enable) override { hwMorphing = enable; }

    // The deformation stack as the stock shader API keeps it: an entry is the type, the number of floats of the payload
    // and the payload, which is the deformation structure after its type field (a box deformation: four padded vectors).
    // The shaders read the stack through GetPackedDeformationInformation, oldest entry first.
    static constexpr int MaxDeformations = 16, MaxDeformationFloats = 16, FloatsPerVector = 4;
    struct DeformationEntry { int type; int floatCount; float payload[MaxDeformationFloats]; };
    DeformationEntry deformations[MaxDeformations] = {};
    int deformationCount = 0;
    bool hwMorphing = false;

    int GetNumActiveDeformations() const override { return deformationCount; }
    int GetPackedDeformationInformation(int understoodMask, float* constantsOut, int bufferBytes, int maxDeformations, int* typesOut) const override
    {
        if (typesOut) memset(typesOut, 0, size_t(maxDeformations) * sizeof(int));
        int written = 0;
        for (int i = 0; i < deformationCount && written < maxDeformations; i++)
        {
            const DeformationEntry& e = deformations[i];
            if (!((understoodMask >> e.type) & 1)) continue;
            const int padded = (e.floatCount + FloatsPerVector - 1) / FloatsPerVector * FloatsPerVector;
            if (bufferBytes < padded * int(sizeof(float))) continue;
            memcpy(constantsOut, e.payload, size_t(e.floatCount) * sizeof(float));
            constantsOut += padded;
            bufferBytes -= padded * int(sizeof(float));
            if (typesOut) typesOut[written] = e.type;
            written++;
        }
        return written;
    }
    void PushDeformation(const DeformationBase_t* d) override
    {
        if (!d || deformationCount >= MaxDeformations) return;
        DeformationEntry& e = deformations[deformationCount++];
        e.type = d->m_eType;
        e.floatCount = MaxDeformationFloats;   // the one deformation type there is, DEFORMATION_CLAMP_TO_BOX_IN_WORLDSPACE
        memcpy(e.payload, reinterpret_cast<const uint8_t*>(d) + sizeof(int), sizeof e.payload);
    }
    void PopDeformation() override { if (deformationCount > 0) deformationCount--; }
    void MarkUnusedVertexFields(unsigned int, int, bool*) override {}

    // ---- the flex mesh: studiorender writes flex deltas into it, then SetFlexMesh on the model's mesh
    PerInstance<Mesh> flexMesh{ 0, true };
    IMesh* GetFlexMesh() override
    {
        flexMesh.SetFormat(VERTEX_POSITION | VERTEX_NORMAL | VERTEX_WRINKLE | VERTEX_FORMAT_USE_EXACT_FORMAT);   // 28 bytes
        return &flexMesh;
    }

    // ---- occlusion queries
    ShaderAPIOcclusionQuery_t CreateOcclusionQueryObject() override { ApiLock lock; return ShaderAPIOcclusionQuery_t(device->queries.Create()); }
    void DestroyOcclusionQueryObject(ShaderAPIOcclusionQuery_t h) override { ApiLock lock; device->queries.Destroy(uintptr_t(h)); }
    // In a run a query's begin and end could land in different lists and miss the other slices' draws.
    void BeginOcclusionQueryDrawing(ShaderAPIOcclusionQuery_t h) override
    {
        if (InRun() && RunHazard("an occlusion query")) return;
        ApiLock lock;
        if (!device->frame.dev) return;
        // what is counted against the skybox's depth keeps that depth (Renderer::NoteCoverage)
        if (device->render.sky.At() != SkyCoverage::Phase::Sky) device->frame.EndHold("pixels were counted");
        device->queries.Begin(uintptr_t(h), device->frame);
    }
    void EndOcclusionQueryDrawing(ShaderAPIOcclusionQuery_t h) override
    {
        if (InRun() && RunHazard("an occlusion query")) return;
        ApiLock lock; if (device->frame.dev) device->queries.End(uintptr_t(h), device->frame);
    }
    int OcclusionQuery_GetNumPixelsRendered(ShaderAPIOcclusionQuery_t h, bool flush) override
    {
        ApiLock lock;      // a flush submits the list other threads may be uploading into
        return device->frame.dev ? device->queries.Result(uintptr_t(h), flush, device->frame) : OCCLUSION_QUERY_RESULT_ERROR;
    }

    // ---- small things: answered as the reference does on PC with shaders
    double CurrentTime() const override { return frameTime; }
    void GetLightmapDimensions(int* w, int* h) override { if (IShaderUtil* u = Util()) u->GetLightmapDimensions(w, h); else { *w = *h = 1; } }
    ITexture* GetRenderTargetEx(int id) override { IShaderUtil* u = Util(); return u ? u->GetRenderTargetEx(id) : nullptr; }
    void GetCurrentColorCorrection(ShaderColorCorrectionInfo_t* i) override { if (IShaderUtil* u = Util()) u->GetCurrentColorCorrection(i); else memset(i, 0, sizeof *i); }
    void GetDXLevelDefaults(uint& maxLevel, uint& recommended) override { maxLevel = 95; recommended = 95; }
    // fixed-function only (selection, immediate colours, texture transforms): no effect with shaders
    void PickMatrix(int, int, int, int) override {}
    // the constant colour (D3DRS_TEXTUREFACTOR): fixed-function materials' SHADER_TEXARG_CONSTANTCOLOR
    float tfactor[4] = { 1, 1, 1, 1 };
    static unsigned char Byte(float f) { int v = int(f * 255); return (unsigned char)(v < 0 ? 0 : v > 255 ? 255 : v); }
    void Tf(unsigned char r, unsigned char g, unsigned char b, unsigned char a)
    {
        tfactor[0] = r / 255.0f; tfactor[1] = g / 255.0f; tfactor[2] = b / 255.0f; tfactor[3] = a / 255.0f;
    }
    void Color3f(float r, float g, float b) override { Tf(Byte(r), Byte(g), Byte(b), 255); }
    void Color3fv(float const* c) override { Tf(Byte(c[0]), Byte(c[1]), Byte(c[2]), 255); }
    void Color4f(float r, float g, float b, float a) override { Tf(Byte(r), Byte(g), Byte(b), Byte(a)); }
    void Color4fv(float const* c) override { Tf(Byte(c[0]), Byte(c[1]), Byte(c[2]), Byte(c[3])); }
    void Color3ub(unsigned char r, unsigned char g, unsigned char b) override { Tf(r, g, b, 255); }
    void Color3ubv(unsigned char const* c) override { Tf(c[0], c[1], c[2], 255); }
    void Color4ub(unsigned char r, unsigned char g, unsigned char b, unsigned char a) override { Tf(r, g, b, a); }
    void Color4ubv(unsigned char const* c) override { Tf(c[0], c[1], c[2], c[3]); }
    void SetTextureTransformDimension(TextureStage_t, int, bool) override {}
    void DisableTextureTransform(TextureStage_t) override {}
    // D3DTSS_BUMPENVMAT00-11 of a stage: read by the ps 1.x texbem and bem (D9Fixed's dx_bumpenv)
    float bumpEnv[sm3::Sm1Stages][4] = {};
    void SetBumpEnvMatrix(TextureStage_t stage, float m00, float m01, float m10, float m11) override
    {
        if (stage < 0 || stage >= sm3::Sm1Stages) return;
        bumpEnv[stage][0] = m00; bumpEnv[stage][1] = m01; bumpEnv[stage][2] = m10; bumpEnv[stage][3] = m11;
    }
    void ShadeMode(ShaderShadeMode_t) override {}
    int SelectionMode(bool) override { return 0; }
    void SelectionBuffer(unsigned int*, int) override {}
    void ClearSelectionNames() override {}
    void LoadSelectionName(int) override {}
    void PushSelectionName(int) override {}
    void PopSelectionName() override {}
    // DX10 paths, never taken on this API
    void BindVertexShader(VertexShaderHandle_t) override {}
    void BindGeometryShader(GeometryShaderHandle_t) override {}
    void BindPixelShader(PixelShaderHandle_t) override {}
    void SetRasterState(const ShaderRasterState_t&) override {}
    // device and frame
    bool DoRenderTargetsNeedSeparateDepthBuffer() const override { return false; }
    void FlushHardware() override {}
    // CMaterialSystem::BeginFrame (mat_forcehardwaresync): the CPU no more than one frame ahead
    void ForceHardwareSync() override
    {
        if (!device->frame.dev) return;
        const uint64_t t0 = ProfNow();
        device->frame.SyncPrevious();
        const uint64_t ticks = ProfNow() - t0;
        device->render.prof.syncTicks += ticks;
        Prof(ProfGpuWait, ticks);
    }
    void EndFrame() override {}
    // CShaderAPIDx8::ResetRenderState / InitVertexAndPixelShaders: every shader constant to
    // zero, then the standard ones (c0 = (0, 1, 2, 0.5) builds w in every vertex shader, c1 the
    // gamma and overbright terms), and all transforms committed again
    bool resetDone = false;
    void ResetRenderState(bool) override
    {
        Constants fresh;
        memcpy(consts.vs, fresh.vs, sizeof consts.vs); memcpy(consts.ps, fresh.ps, sizeof consts.ps);
        memcpy(consts.vsInt, fresh.vsInt, sizeof consts.vsInt); memcpy(consts.psInt, fresh.psInt, sizeof consts.psInt);
        consts.vsBool = consts.psBool = 0; consts.AllDirty();
        SetStandardVertexShaderConstants(OVERBRIGHT);
        for (auto& c : xf.changed) c = true;
        Tf(255, 255, 255, 255);
        resetDone = true;
    }
    void DestroyVertexBuffers(bool) override {}
    void EvictManagedResources() override {}
    void SyncToken(const char*) override {}
    void ClearVertexAndPixelShaderRefCounts() override {}
    void PurgeUnusedVertexAndPixelShaders() override {}
    void DXSupportLevelChanged() override {}
    void HandleDeviceLost() override {}
    void EnableLinearColorSpaceFrameBuffer(bool) override {}
    void SetFullScreenTextureHandle(ShaderAPITextureHandle_t) override {}
    // the scene's multisampling (msaa.h): 2, 4 or 8 samples as the device has them for the back buffer and depth
    bool SupportsMSAAMode(int n) override { return n <= 1 || ((n & (n - 1)) == 0 && n <= 8 && (device->sampleCounts & uint32_t(n)) != 0); }
    bool SupportsCSAAMode(int, int) override { return false; }
    bool OwnGPUResources(bool) override { return false; }
    void BeginPIXEvent(unsigned long, const char*) override {}
    void EndPIXEvent() override {}
    void SetPIXMarker(unsigned long, const char*) override {}
    void SetDisallowAccess(bool) override {}
    void EnableShaderShaderMutex(bool) override {}       // the lock is always on (it costs one uncontended lock per call)
    void ShaderLock() override { if (!InRun()) g_apiLock.lock(); }
    void ShaderUnlock() override { if (!InRun()) g_apiLock.unlock(); }
    void InvalidateDelayedShaderConstants() override {}
    void AcquireThreadOwnership() override {}
    void ReleaseThreadOwnership() override {}
    void EnableBuffer2FramesAhead(bool) override {}
    // Stock writes the weights to vertex constants c1024 and up. Only the constant variant of MorphAccumulate reads them, and the shader
    // picks that one when NumVertexShaderConstants is 1536 or more (stdshader_dx9 0x3f0d0); here it is 256, so nothing reads them.
    void SetFlexWeights(int, int, const MorphWeight_t*) override {}
    void PrintfVA(char*, va_list) override {}
    void Printf(const char*, ...) override {}
    float Knob(char*, float* v) override { return v ? *v : 0.0f; }
    void SetLinearToGammaConversionTextures(ShaderAPITextureHandle_t, ShaderAPITextureHandle_t) override {}
    float GammaToLinear_HardwareSpecific(float g) const override { return powf(g, 2.2f); }
    float LinearToGamma_HardwareSpecific(float l) const override { return powf(l, 1.0f / 2.2f); }
    // Without a level of the game's Filtering Mode, a texture with the anisotropic flag is still filtered: stock takes a quarter of the
    // card's maximum then, 2 to 8 (0x1D8C0).
    void SetAnisotropicLevel(int n) override
    {
        if (n <= 1 || n > D3D12_MAX_MAXANISOTROPY) n = DefaultAnisotropy;
        if (n != anisotropy) { anisotropy = n; texVersion++; }
    }
    bool alphaToCoverage = false;
    void EnableAlphaToCoverage() override { alphaToCoverage = true; }
    void DisableAlphaToCoverage() override { alphaToCoverage = false; }
    void SetShadowDepthBiasFactors(float slopeScale, float depthBias) override
    {
        constexpr int MaxShadowBiasLogs = 4;     // Lua's projected textures can change it per light, every frame
        if (shadowBiasLogs < MaxShadowBiasLogs && (slopeScale != shadowSlopeBias || depthBias != shadowDepthBias))
        {
            shadowBiasLogs++;
            Say("shaderapi12: shadow map depth bias: slope scale %g, bias %g", slopeScale, depthBias);
        }
        shadowSlopeBias = slopeScale; shadowDepthBias = depthBias;
    }
    void ComputeVertexDescription(unsigned char* p, VertexFormat_t f, MeshDesc_t& d) const override { ComputeVertexDesc(p, f, static_cast<VertexDesc_t&>(d)); }
    int CompareSnapshots(StateSnapshot_t a, StateSnapshot_t b) override
    {
        const Snapshot& x = s_snapshots.Get(a); const Snapshot& y = s_snapshots.Get(b);
        if (x.vs != y.vs) return x.vs - y.vs;
        if (x.vsStatic != y.vsStatic) return x.vsStatic - y.vsStatic;
        if (x.ps != y.ps) return x.ps - y.ps;
        if (x.psStatic != y.psStatic) return x.psStatic - y.psStatic;
        return int(a) - int(b);
    }

    // ---- the shaders' command buffers (CBaseVSShader's dynamic state, CCommandBufferBuilder)
    ShaderAPITextureHandle_t stdTex[TEXTURE_MAX_STD_TEXTURES] = {};
    void SetStandardTextureHandle(StandardTextureId_t id, ShaderAPITextureHandle_t h) override
    {
        if (int(id) < 0 || int(id) >= TEXTURE_MAX_STD_TEXTURES) return;
        if (stdTex[id] == h) return;
        stdTex[id] = h;
        Say("shaderapi12: standard texture %d registered: handle %llu", int(id), (unsigned long long)h);
    }
    // CShaderAPIDx8::BindStandardTexture, used by the shaders' calls and their command buffers:
    // the handle the material system registered; else the material system's own binding
    // (lightmaps, frame buffer copies); and for the constant textures and the normalisation cube
    // maps, if neither gives a texture, one made here with the material system's texel values.
    // Each id's route is logged once.
    ShaderAPITextureHandle_t ownStd[TEXTURE_MAX_STD_TEXTURES] = {};
    static inline std::atomic<bool> stdLogged[TEXTURE_MAX_STD_TEXTURES];   // by any thread
    ShaderAPITextureHandle_t OwnStandardTexture(StandardTextureId_t id)
    {
        if (ownStd[id]) return ownStd[id];
        if (id == TEXTURE_NORMALIZATION_CUBEMAP || id == TEXTURE_NORMALIZATION_CUBEMAP_SIGNED) return ownStd[id] = MakeNormalizationCube(id == TEXTURE_NORMALIZATION_CUBEMAP_SIGNED);
        unsigned char t[4] = { 0, 0, 0, 255 };     // B, G, R, A
        ImageFormat f = IMAGE_FORMAT_BGRA8888;
        switch (id)
        {
        case TEXTURE_WHITE: t[0] = t[1] = t[2] = 255; break;
        case TEXTURE_BLACK: break;
        case TEXTURE_GREY: t[0] = t[1] = t[2] = 128; break;
        case TEXTURE_GREY_ALPHA_ZERO: t[0] = t[1] = t[2] = 128; t[3] = 0; break;
        case TEXTURE_NORMALMAP_FLAT: t[0] = 255; t[1] = 127; t[2] = 127; break;
        default: return 0;
        }
        if (!device->tex.dev) return 0;
        ShaderAPITextureHandle_t h = T().Create(1, 1, 1, f, 1, 0, "[gthruster64 standard texture]");
        if (!h) return 0;
        ShaderAPITextureHandle_t keep = modify;
        modify = h;
        TexImage2D(0, 0, f, 0, 1, 1, f, false, t);
        modify = keep;
        return ownStd[id] = h;
    }
    // Stock's "normalize" (BGRX8888) or "normalizesigned" (UVWQ8888): 32x32, one level, every texel its own direction.
    ShaderAPITextureHandle_t MakeNormalizationCube(bool isSigned)
    {
        if (!device->tex.dev) return 0;
        const ImageFormat f = isSigned ? IMAGE_FORMAT_UVWQ8888 : IMAGE_FORMAT_BGRX8888;
        const int size = NormalizationCubeSize;
        ShaderAPITextureHandle_t h = T().Create(size, size, 1, f, 1, TEXTURE_CREATE_CUBEMAP,
                                                isSigned ? "[gthruster64 normalizesigned]" : "[gthruster64 normalize]");
        if (!h) return 0;
        std::vector<uint8_t> face(size_t(size) * size * 4);
        ShaderAPITextureHandle_t keep = modify;
        modify = h;
        for (int i = 0; i < 6; i++)
        {
            FillNormalizationCubeFace(i, size, isSigned, face.data());
            TexImage2D(0, i, f, 0, size, size, f, false, face.data());
        }
        modify = keep;
        return h;
    }
    void BindStd(Sampler_t s, StandardTextureId_t id)
    {
        if (int(id) < 0 || int(id) >= TEXTURE_MAX_STD_TEXTURES) return;
        const char* route;
        if (stdTex[id]) { BindTexture(s, stdTex[id]); route = "registered handle"; }
        else
        {
            int si = int(s);
            if (si >= 0 && si < 16 && bound[si]) { bound[si] = 0; texVersion++; }   // so "nothing bound" is seen
            if (IShaderUtil* u = Util()) u->BindStandardTexture(s, id);
            route = "material system";
            if (si >= 0 && si < 16 && !T().Get(bound[si]))
                if (ShaderAPITextureHandle_t own = OwnStandardTexture(id)) { BindTexture(s, own); route = "made here (nothing was bound)"; }
        }
        if (!stdLogged[id].load(std::memory_order_relaxed) && !stdLogged[id].exchange(true))
        {
            int si = int(s);
            Texture* t = si >= 0 && si < 16 ? T().Get(bound[si]) : nullptr;
            Say("shaderapi12: standard texture %d on sampler %d: %s; bound %s %dx%d", int(id), si, route, t ? t->name.c_str() : "nothing", t ? t->width : 0, t ? t->height : 0);
        }
    }
    void ExecuteCommandBuffer(uint8* p) override
    {
        auto I = [](const uint8* q, int k) { int v; memcpy(&v, q + k * 4, 4); return v; };
        for (int guard = 0; guard < 100000; guard++)
        {
            switch (I(p, 0))
            {
            case CBCMD_END: return;
            case CBCMD_JUMP: { uint8* t; memcpy(&t, p + 4, sizeof t); p = t; break; }
            case CBCMD_JSR: { uint8* t; memcpy(&t, p + 4, sizeof t); ExecuteCommandBuffer(t); p += 4 + sizeof t; break; }
            case CBCMD_SET_PIXEL_SHADER_FLOAT_CONST: { int r = I(p, 1), n = I(p, 2); consts.SetPs(r, reinterpret_cast<const float*>(p + 12), n); p += 12 + n * 16; break; }
            case CBCMD_SET_VERTEX_SHADER_FLOAT_CONST: { int r = I(p, 1), n = I(p, 2); consts.SetVs(r, reinterpret_cast<const float*>(p + 12), n); p += 12 + n * 16; break; }
            case CBCMD_SET_VERTEX_SHADER_FLOAT_CONST_REF: { int r = I(p, 1), n = I(p, 2); const float* v; memcpy(&v, p + 12, sizeof v); consts.SetVs(r, v, n); p += 12 + sizeof v; break; }
            case CBCMD_SETPIXELSHADERFOGPARAMS: SetPixelShaderFogParams(I(p, 1)); p += 8; break;
            case CBCMD_STORE_EYE_POS_IN_PSCONST: consts.SetPs(I(p, 1), xf.camera, 1); p += 8; break;
            case CBCMD_COMMITPIXELSHADERLIGHTING: CommitPixelShaderLighting(I(p, 1)); p += 8; break;
            case CBCMD_SETPIXELSHADERSTATEAMBIENTLIGHTCUBE: consts.SetPs(I(p, 1), ambientCube[0], 6); p += 8; break;
            case CBCMD_SETAMBIENTCUBEDYNAMICSTATEVERTEXSHADER: SetVertexShaderStateAmbientLightCube(); p += 4; break;
            case CBCMD_SET_DEPTH_FEATHERING_CONST: { float f; memcpy(&f, p + 8, 4); SetDepthFeatheringPixelShaderConstant(I(p, 1), f); p += 12; break; }
            case CBCMD_BIND_STANDARD_TEXTURE:
            {
                int smp = I(p, 1), id = I(p, 2);
                p += 12;
                BindStd(Sampler_t(smp), StandardTextureId_t(id));
                break;
            }
            case CBCMD_BIND_SHADERAPI_TEXTURE_HANDLE:
            {
                ShaderAPITextureHandle_t h; memcpy(&h, p + 8, sizeof h);
                BindTexture(Sampler_t(I(p, 1)), h);
                p += 8 + sizeof h;
                break;
            }
            case CBCMD_SET_PSHINDEX: psIndex = I(p, 1); p += 8; break;
            case CBCMD_SET_VSHINDEX: vsIndex = I(p, 1); p += 8; break;
            case 2004:     // GMod: point filtering on a sampler (1: min, mag and mip; 2: mag)
            {
                int smp = I(p, 1), mode = I(p, 2);
                if (smp >= 0 && smp < 16 && (mode == 1 || mode == 2) && stagePoint[smp] != mode) { stagePoint[smp] = uint8_t(mode); texVersion++; }
                p += 12; break;
            }
            default:
                Say("shaderapi12: command buffer: unknown command %d; the rest of the buffer is skipped", I(p, 0));
                return;
            }
        }
    }

    // ---- textures
    Textures& T() const { return device->tex; }
    ShaderAPITextureHandle_t modify = 0;
    ShaderAPITextureHandle_t bound[20] = {};
    uint64_t texVersion = 1, texSetVersion = 0;
    uint64_t rtVersion = 1;         // bumps when the render targets are set (the draw path's target cache)
    uint16_t texSetSrgb = 0xFFFF;
    TextureSet texSet;
    Snapshot hashedSnap{};
    uint64_t snapHash = 0;
    static constexpr int DefaultAnisotropy = D3D12_MAX_MAXANISOTROPY / 4;
    int anisotropy = DefaultAnisotropy;
    ShaderAPITextureHandle_t rtColor = SHADER_RENDERTARGET_BACKBUFFER, rtDepth = SHADER_RENDERTARGET_DEPTHBUFFER;
    ShaderAPITextureHandle_t rtExtra[3] = {};       // render targets 1-3
    bool IsTarget(ShaderAPITextureHandle_t h) const { return h == rtColor || h == rtDepth || (h > 0 && (h == rtExtra[0] || h == rtExtra[1] || h == rtExtra[2])); }
    Targets targets;
    std::vector<std::pair<uint64_t, ShaderAPITextureHandle_t>> depthBySize;   // depth buffers for targets of other sizes

    // The end of a run: this API takes the state the last kept slice's worker ended with, which is what the render thread would hold had
    // it drawn up to there (the replay leaves out what the draws set: bound textures, sampler overrides, constants, shader indices). What it had
    // prepared and uploaded was for the worker's list and constant buffers, so the next draw prepares and uploads again.
    void AdoptRunEnd(const ShaderApi& last)
    {
        *this = last;
        prepGeneration = ~0ull; readyTransitions = ~0ull; readyRtVersion = ~0ull;
        texVersion++; rtVersion++;
        device->render.cbEpoch = ~0ull;
    }
    // A parallel run starts (Sa12RunBegin): its draws find the targets set up on the frame's list, and every texture left in a state
    // no draw reads it in is made readable there, the targets drawn into excepted. The workers then only check texture states.
    void PrepareRun()
    {
        Frame& fr = device->frame;
        // The scene's resolution is not decided here: the run may change the projection before it draws, and interface drawn first
        // would end a scene not begun. A worker that comes to the first scene draw cuts the run there (DrawMesh).
        auto* l = fr.List();
        UpdateTargets();
        const auto drawnInto = [this](const Texture& t)
        {
            for (ShaderAPITextureHandle_t h : { rtColor, rtDepth, rtExtra[0], rtExtra[1], rtExtra[2] })
                if (h > 0 && T().Get(h) == &t) return true;
            for (const auto& p : depthBySize) if (T().Get(p.second) == &t) return true;
            return false;
        };
        T().MakeReadable(l, drawnInto);
        prepGeneration = fr.generation; prepRtVersion = rtVersion; prepTransitions = T().transitions; prepBack = fr.backTransitions;
        prepSceneTargets = device->render.sceneTargetsVersion;
        readyTransitions = ~0ull;      // the workers check every bound texture once
    }

    ShaderAPITextureHandle_t CreateTexture(int w, int h, int d, ImageFormat f, int mips, int, int flags, const char* name, const char*) override
    {
        ApiLock lock;
        ShaderAPITextureHandle_t t = device->tex.dev ? T().Create(w, h, d, f, mips, flags, name) : 0;
        if (!t) Say("shaderapi12: texture %s (%dx%dx%d, format %d) not made", name ? name : "?", w, h, d, int(f));
        return t;
    }
    void CreateTextures(ShaderAPITextureHandle_t* out, int n, int w, int h, int d, ImageFormat f, int mips, int copies, int flags, const char* name, const char* group) override
    {
        ApiLock lock;
        for (int i = 0; i < n; i++) out[i] = CreateTexture(w, h, d, f, mips, copies, flags, name, group);
    }
    ShaderAPITextureHandle_t CreateDepthTexture(ImageFormat f, int w, int h, const char* name, bool sampled) override
    {
        ApiLock lock;
        return device->tex.dev ? T().CreateDepth(f, w, h, name, sampled) : 0;
    }
    void DeleteTexture(ShaderAPITextureHandle_t h) override
    {
        ApiLock lock;
        for (auto& b : bound) if (b == h) { b = 0; texVersion++; }
        if (rtColor == h) rtColor = SHADER_RENDERTARGET_BACKBUFFER;
        for (auto& e : rtExtra) if (e == h) e = 0;
        if (rtDepth == h) rtDepth = SHADER_RENDERTARGET_DEPTHBUFFER;
        if (modify == h) modify = 0;
        T().Delete(h);
    }
    bool IsTexture(ShaderAPITextureHandle_t h) override { return T().Get(h) != nullptr; }
    bool IsTextureResident(ShaderAPITextureHandle_t) override { return true; }      // as the reference
    void ModifyTexture(ShaderAPITextureHandle_t h) override { modify = h; }
    void TexSetPriority(int) override {}
    ImageFormat GetNearestSupportedFormat(ImageFormat f, bool) const override { return NearestFormat(f, false); }
    ImageFormat GetNearestRenderTargetFormat(ImageFormat f) const override { return NearestFormat(f, true); }
    ImageFormat GetShadowDepthTextureFormat() override { return IMAGE_FORMAT_NV_DST24; }
    ImageFormat GetNullTextureFormat() override { return IMAGE_FORMAT_NV_NULL; }
    bool SupportsShadowDepthTextures() override { return true; }
    bool CanDownloadTextures() const override { return device->frame.dev != nullptr; }

    // Bytes of one row of w pixels (or one row of blocks) in format f.
    static size_t RowBytes(const DxFormat& d, int w) { return size_t((w + d.block - 1) / d.block) * d.bytes; }
    static size_t Rows(const DxFormat& d, int h) { return size_t((h + d.block - 1) / d.block); }
    // Source data in the texture's own format: converted by the material system's converter
    const uint8_t* Converted(const Texture& t, const void* src, ImageFormat srcFormat, int w, int h, int srcStride, std::vector<uint8_t>& tmp)
    {
        if (srcFormat == t.format && !srcStride) return static_cast<const uint8_t*>(src);
        size_t row = RowBytes(t.dx, w);
        tmp.resize(row * Rows(t.dx, h));
        IShaderUtil* u = Util();
        if (srcFormat == t.format)
        {
            for (size_t y = 0; y < Rows(t.dx, h); y++) memcpy(tmp.data() + y * row, static_cast<const uint8_t*>(src) + y * size_t(srcStride), row);
            return tmp.data();
        }
        if (!u || !u->ConvertImageFormat(static_cast<unsigned char*>(const_cast<void*>(src)), srcFormat, tmp.data(), t.format, w, h, srcStride, 0)) return nullptr;
        return tmp.data();
    }
    void TexImage2D(int level, int face, ImageFormat, int z, int w, int h, ImageFormat srcFormat, bool, void* data) override
    {
        ApiLock lock;
        Texture* t = T().Get(modify);
        if (!t || !t->res || !data || level >= t->mips) return;
        std::vector<uint8_t> tmp;
        const uint8_t* p = Converted(*t, data, srcFormat, w, h, 0, tmp);
        if (p) T().Upload(*t, level, face, 0, 0, z, w, h, p, RowBytes(t->dx, w));
    }
    void TexSubImage2D(int level, int face, int x, int y, int z, int w, int h, ImageFormat srcFormat, int srcStride, bool, void* data) override
    {
        ApiLock lock;
        Texture* t = T().Get(modify);
        if (!t || !t->res || !data || level >= t->mips) return;
        std::vector<uint8_t> tmp;
        const uint8_t* p = Converted(*t, data, srcFormat, w, h, srcStride, tmp);
        if (p) T().Upload(*t, level, face, x, y, z, w, h, p, RowBytes(t->dx, w));
    }
    void TexImageFromVTF(IVTFTexture* vtf, int frameIndex) override
    {
        ApiLock lock;
        Texture* t = T().Get(modify);
        if (!t || !t->res || !vtf) return;
        ImageFormat src = vtf->Format();
        int faces = vtf->IsCubeMap() ? 6 : 1;
        if (faces != t->faces) faces = (std::min)(faces, t->faces);
        // GMod's IVTFTexture has no GetMipmapRange (its slot runs NormalizeTopMipLevel, which
        // rewrites the image): every mip goes up, as GMod's own loader does (gmod-vtf.md)
        // a VTF larger than the texture (low-res first, picmip) starts at the mip of the texture's size
        int skip = 0, w0 = 0, h0 = 0, d0 = 0;
        vtf->ComputeMipLevelDimensions(0, &w0, &h0, &d0);
        while (skip + 1 < vtf->MipCount() && ((w0 >> skip) > t->width || (h0 >> skip) > t->height)) skip++;
        if ((std::max)(w0 >> skip, 1) != t->width && t->dx.block == 1) { Say("shaderapi12: VTF %dx%d does not fit texture %s %dx%d", w0, h0, t->name.c_str(), t->width, t->height); return; }
        int finest = 0, coarsest = (std::min)(vtf->MipCount() - skip, t->mips) - 1;
        std::vector<uint8_t> tmp;
        for (int face = 0; face < faces; face++)
            for (int mip = finest; mip <= coarsest; mip++)
            {
                int w = 0, h = 0, d = 0;
                vtf->ComputeMipLevelDimensions(mip + skip, &w, &h, &d);
                const uint8_t* data = vtf->ImageData(frameIndex, face, mip + skip);
                if (!data) continue;
                IShaderUtil* u = Util();
                DxFormat sf = FormatOf(src);
                size_t srcSlice = u ? size_t(u->GetMemRequired(w, h, 1, src, false)) : RowBytes(sf, w) * Rows(sf, h);
                for (int z = 0; z < (std::max)(d, 1); z++)
                {
                    const uint8_t* p = Converted(*t, data + srcSlice * size_t(z), src, w, h, 0, tmp);
                    if (p) T().Upload(*t, mip, face, 0, 0, z, w, h, p, RowBytes(t->dx, w));
                }
            }
    }
    bool TexLock(int level, int face, int x, int y, int w, int h, CPixelWriter& writer) override
    {
        ApiLock lock;
        Texture* t = T().Get(modify);
        if (!t || !t->res || level >= t->mips || t->dx.block > 1 || w <= 0 || h <= 0) return false;
        int lw, lh, ld; t->MipSize(level, lw, lh, ld);
        if (level < 0 || face < 0 || face >= t->faces || x < 0 || y < 0 || x + w > lw || y + h > lh) return false;
        const size_t sub = t->Sub(level, face), row = size_t(lw) * t->dx.bytes;
        if (t->kept.size() <= sub) t->kept.resize(sub + 1);
        std::vector<uint8_t>& kept = t->kept[sub];
        if (kept.empty())
        {
            kept.assign(row * size_t(lh), 0);
            if (t->uploaded && !T().Read(*t, level, face, kept)) { kept.clear(); return false; }
        }
        t->lockLevel = level; t->lockFace = face; t->lockX = x; t->lockY = y; t->lockW = w; t->lockH = h;
        writer.SetPixelMemory(t->format, kept.data() + size_t(y) * row + size_t(x) * t->dx.bytes, int(row));
        return true;
    }
    void TexUnlock() override
    {
        ApiLock lock;
        Texture* t = T().Get(modify);
        if (!t || t->lockLevel < 0) return;
        int lw, lh, ld; t->MipSize(t->lockLevel, lw, lh, ld);
        const size_t row = size_t(lw) * t->dx.bytes;
        T().Upload(*t, t->lockLevel, t->lockFace, t->lockX, t->lockY, 0, t->lockW, t->lockH,
                   t->kept[t->Sub(t->lockLevel, t->lockFace)].data() + size_t(t->lockY) * row + size_t(t->lockX) * t->dx.bytes, row);
        t->lockLevel = -1;
    }
    void TexMinFilter(ShaderTexFilterMode_t m) override { if (Texture* t = T().Get(modify)) { t->sampler.minFilter = uint8_t(m); texVersion++; } }
    void TexMagFilter(ShaderTexFilterMode_t m) override { if (Texture* t = T().Get(modify)) { t->sampler.magFilter = uint8_t(m); texVersion++; } }
    void TexWrap(ShaderTexCoordComponent_t c, ShaderTexWrapMode_t m) override
    {
        if (Texture* t = T().Get(modify)) if (int(c) >= 0 && int(c) < 3) { t->sampler.wrap[c] = uint8_t(m); texVersion++; }
    }
    void BindTexture(Sampler_t s, ShaderAPITextureHandle_t h) override
    {
        if (int(s) >= 0 && int(s) < 16 && bound[s] != h) { bound[s] = h; stageBorder[s] = stagePoint[s] = 0; texVersion++; }
    }
    void BindVertexTexture(VertexTextureSampler_t s, ShaderAPITextureHandle_t h) override
    {
        if (int(s) >= 0 && int(s) < 4 && bound[16 + s] != h) { bound[16 + s] = h; texVersion++; }
    }
    // CShaderAPIDx8::BindStandardTexture: the handle the material system registered, else its own binding
    void BindStandardTexture(Sampler_t s, StandardTextureId_t id) override { BindStd(s, id); }
    void BindStandardVertexTexture(VertexTextureSampler_t s, StandardTextureId_t id) override { if (IShaderUtil* u = Util()) u->BindStandardVertexTexture(s, id); }
    void GetStandardTextureDimensions(int* w, int* h, StandardTextureId_t id) override { if (IShaderUtil* u = Util()) u->GetStandardTextureDimensions(w, h, id); }

    // The texture tables of the next draw, and the bound textures readable by shaders.
    uint64_t prepGeneration = ~0ull, prepRtVersion = 0, prepTexVersion = 0, prepTransitions = 0, prepBack = 0, prepSceneTargets = 0;
    // The bindings the transitions below were last made for: while no texture changed state anywhere since (Textures::transitions
    // counts every change) and the targets are the same, a slot still holding its texture needs nothing, and only the slots a draw
    // bound anew are visited (each visit reads the texture, a cache miss per slot).
    ShaderAPITextureHandle_t readyBound[20] = {};
    uint64_t readyTransitions = ~0ull, readyRtVersion = ~0ull;
    void PrepareTextures(const Snapshot& s, bool transitions = true)
    {
        auto* l = InRun() ? nullptr : device->frame.List();    // a run's threads only check the states (Textures::To)
        if (transitions)
        {
            const bool unchanged = readyTransitions == T().transitions && readyRtVersion == rtVersion;
            for (int i = 0; i < 20; i++)
            {
                if (unchanged && bound[i] == readyBound[i]) continue;
                readyBound[i] = bound[i];
                if (Texture* t = T().Get(bound[i]))
                    if (!IsTarget(bound[i]))
                        T().To(l, *t, t->depthTarget ? D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                                     : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            readyTransitions = T().transitions; readyRtVersion = rtVersion;
        }
        if (texSetVersion == texVersion && texSetSrgb == s.srgbRead) return;
        texSetVersion = texVersion; texSetSrgb = s.srgbRead;
        texSet.depthMask = 0;
        const bool smallScene = device->frame.scaled && rtColor == SHADER_RENDERTARGET_BACKBUFFER;
        if (device->render.scaler.scenes && !smallScene)
            for (ShaderAPITextureHandle_t h : bound)
                if (Texture* t = T().Get(h); t && t->HoldsScenePicture() && !IsTarget(h))
                {
                    if (InRun()) { RunHazard("a picture of the scene to upscale"); return; }
                    T().FillFromScenePicture(l, *t);
                }
        for (int i = 0; i < 20; i++)
        {
            Texture* t = T().Get(bound[i]);
            if (!t || t->srv == ~0u || IsTarget(bound[i])) { texSet.srv[i] = {}; texSet.type[i] = 0; continue; }
            bool srgb = i < 16 && (s.srgbRead >> i & 1);
            texSet.srv[i] = T().srvs.GpuAt((t->HoldsScenePicture() ? t->scenePicture->srv : t->srv) + (srgb ? 1 : 0));
            texSet.type[i] = uint8_t(t->volume ? 4 : t->cube ? 3 : 2);
            // the texture's sampler descriptor, made again only when what it depends on changed
            uint64_t k = uint64_t(t->sampler.minFilter) | uint64_t(t->sampler.magFilter) << 4 | uint64_t(t->sampler.wrap[0]) << 8
                | uint64_t(t->sampler.wrap[1]) << 12 | uint64_t(t->sampler.wrap[2]) << 16 | uint64_t(t->sampler.border) << 20
                | uint64_t(t->ShadowCompare()) << 24 | uint64_t(t->depthTarget) << 25 | uint64_t(t->mips > 1) << 26
                | uint64_t(i < 16 ? stageBorder[i] : 0) << 27 | uint64_t(i < 16 ? stagePoint[i] : 0) << 28
                | uint64_t(ovMinFilter & 15) << 32 | uint64_t(ovMagFilter & 15) << 36 | uint64_t(anisotropy & 31) << 40
                | uint64_t(device->render.samplerGeneration & 0xFFFF) << 48;
            D3D12_GPU_DESCRIPTOR_HANDLE smp = t->smpGpu;
            if (t->smpKey != k)
            {
                smp = R().Sampler(StageSampler(i, t));
                if (!InRun()) { t->smpGpu = smp; t->smpKey = k; }   // a run's threads leave the texture's cached descriptor alone
            }
            texSet.smp[i] = smp;
            if (t->ShadowCompare() && i < 16) texSet.depthMask |= 1u << i;
        }
    }

    // ---- render targets
    void SetRenderTarget(ShaderAPITextureHandle_t c, ShaderAPITextureHandle_t d) override { SetRenderTargetEx(0, c, d); }
    void SetRenderTargetEx(int id, ShaderAPITextureHandle_t c, ShaderAPITextureHandle_t d) override
    {
        // D3D9's SetRenderTarget(id): 1-3 are the extra targets of multiple render target
        // output (oC1-oC3); their depth argument is unused, as in the reference
        if (id >= 1 && id <= 3) { rtExtra[id - 1] = c > 0 ? c : 0; texVersion++; rtVersion++; return; }
        if (id != 0) return;
        // a colour target that is neither the back buffer nor a texture: the reference finds no
        // surface for it and changes nothing (SHADER_RENDERTARGET_NONE, handle 0)
        if (c != SHADER_RENDERTARGET_BACKBUFFER && !T().Get(c)) return;
        rtColor = c; rtDepth = d;
        texVersion++;          // a texture that was the target may be read now
        rtVersion++;
    }
    // sRGB render target views of the swap chain's buffers (a flip-model buffer is UNORM; an
    // _SRGB view of it is allowed) or of the HDR output's typeless canvas. Kept per buffer, made again
    // when the buffers are (Frame::buffersMade: a new buffer can sit at an old one's address) or for a new device.
    ComPtr<ID3D12DescriptorHeap> backSrgbHeap;
    struct BackSrgb { ID3D12Resource* res = nullptr; UINT w = 0, h = 0; ID3D12Device* dev = nullptr; };
    BackSrgb backSrgb[8];
    uint64_t backSrgbBuffers = 0;
    // A device made again: the targets, textures and views the API kept belonged to the one that was (a new device can sit at its address).
    void ForgetDevice()
    {
        prepGeneration = ~0ull; texVersion++; rtVersion++; readyTransitions = ~0ull;
        rtColor = SHADER_RENDERTARGET_BACKBUFFER; rtDepth = SHADER_RENDERTARGET_DEPTHBUFFER;
        for (auto& e : rtExtra) e = 0;
        backSrgbHeap.Reset();
        for (auto& b : backSrgb) b = {};
        depthBySize.clear();
    }
    D3D12_CPU_DESCRIPTOR_HANDLE BackBufferSrgbRtv(Frame& f)
    {
        ID3D12Resource* bb = f.Back();
        if (!bb || !f.dev) return {};
        ID3D12Device* dev = f.dev.Get();
        UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        if (!backSrgbHeap || backSrgb[0].dev != dev)
        {
            backSrgbHeap.Reset();
            for (auto& b : backSrgb) b = {};
            D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
            if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&backSrgbHeap)))) return {};
            backSrgb[0].dev = dev;
        }
        if (backSrgbBuffers != f.buffersMade)
        {
            for (auto& b : backSrgb) b.res = nullptr;
            backSrgbBuffers = f.buffersMade;
        }
        int slot = -1;
        for (int i = 0; i < 8 && slot < 0; i++) if (backSrgb[i].res == bb && backSrgb[i].w == f.width && backSrgb[i].h == f.height) slot = i;
        D3D12_CPU_DESCRIPTOR_HANDLE h = backSrgbHeap->GetCPUDescriptorHandleForHeapStart();
        if (slot >= 0) { h.ptr += SIZE_T(slot) * inc; return h; }
        static int next = 0;
        slot = next++ & 7;
        backSrgb[slot].res = bb; backSrgb[slot].w = f.width; backSrgb[slot].h = f.height; backSrgb[slot].dev = dev;
        h.ptr += SIZE_T(slot) * inc;
        D3D12_RENDER_TARGET_VIEW_DESC v{}; v.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev->CreateRenderTargetView(bb, &v, h);
        return h;
    }

    void UpdateTargets()
    {
        Frame& f = device->frame;
        auto* l = f.List();
        Texture* ct = rtColor > 0 ? T().Get(rtColor) : nullptr;
        Texture* dt = rtDepth > 0 ? T().Get(rtDepth) : nullptr;
        SceneMultisampling& ms = device->render.msaa;
        // the multisampled scene cannot be drawn with a depth texture of one sample: what is drawn so far is resolved,
        // and the rest of the frame is drawn into the back buffer
        if (!ct && ms.Active() && dt && dt->dsv != ~0u) device->render.EndMultisampling();
        // the small scene (render_scale.h) has one colour target and a depth buffer of its size: with a depth texture or more
        // targets the scene ends here, and the rest of the frame is drawn at full size
        if (!ct && f.scaled && ((dt && dt->dsv != ~0u) || DrawsExtraTargets())) device->FinishScene();
        const bool scaledDown = !ct && f.scaled;
        targets.scaleX = scaledDown ? float(f.scaled->width) / float(f.width) : 1.0f;
        targets.scaleY = scaledDown ? float(f.scaled->height) / float(f.height) : 1.0f;
        const bool multisampled = !ct && ms.Active();
        targets.samples = multisampled ? ms.Samples() : 1;
        if (ct && ct->rtv != ~0u)
        {
            T().To(l, *ct, D3D12_RESOURCE_STATE_RENDER_TARGET);
            targets.rtv = T().rtvs.At(ct->rtv); targets.rtvFormat = ct->dx.rtv; targets.width = UINT(ct->width); targets.height = UINT(ct->height);
            targets.rtvSrgb = T().rtvs.At(ct->rtv + 1);
            targets.rtvSrgbFormat = ct->dx.srgb != DXGI_FORMAT_UNKNOWN ? ct->dx.srgb : ct->dx.rtv;
        }
        else if (ct)
        {
            targets.rtv = {}; targets.rtvFormat = DXGI_FORMAT_UNKNOWN; targets.width = UINT(ct->width); targets.height = UINT(ct->height);
            targets.rtvSrgb = {}; targets.rtvSrgbFormat = DXGI_FORMAT_UNKNOWN;
        }
        else
        {
            f.BackTo(D3D12_RESOURCE_STATE_RENDER_TARGET);
            targets.rtv = multisampled ? ms.Rtv() : f.Rtv(); targets.rtvFormat = DXGI_FORMAT_B8G8R8A8_UNORM; targets.width = f.width; targets.height = f.height;
            targets.rtvSrgb = multisampled ? ms.SrgbRtv() : scaledDown ? f.scaled->srgbRtv : BackBufferSrgbRtv(f); targets.rtvSrgbFormat = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        }
        targets.extraCount = 0;
        for (int k = 0; k < 3 && targets.rtv.ptr && targets.extraCount == k; k++)
        {
            Texture* et = rtExtra[k] > 0 ? T().Get(rtExtra[k]) : nullptr;
            if (!et || et->rtv == ~0u) break;
            T().To(l, *et, D3D12_RESOURCE_STATE_RENDER_TARGET);
            targets.extra[k] = T().rtvs.At(et->rtv); targets.extraFormat[k] = et->dx.rtv;
            targets.extraCount++;
        }
        if (dt && dt->dsv != ~0u)
        {
            T().To(l, *dt, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            targets.dsv = T().dsvs.At(dt->dsv); targets.dsvFormat = dt->dx.dsv;
        }
        else if (rtDepth == SHADER_RENDERTARGET_NONE || (rtDepth > 0 && !dt)) { targets.dsv = {}; targets.dsvFormat = DXGI_FORMAT_UNKNOWN; }
        else if (multisampled) { targets.dsv = ms.Dsv(); targets.dsvFormat = f.DepthFormat(); }
        else if (targets.width == f.width && targets.height == f.height)
        {
            device->render.ShareDepth(scaledDown ? SceneScaler::Holder::Scene : SceneScaler::Holder::Full);
            targets.dsv = scaledDown ? f.Dsv() : f.FullDsv(); targets.dsvFormat = f.DepthFormat();
        }
        else
        {
            // the shared depth buffer, at this target's size
            uint64_t key = uint64_t(targets.width) << 32 | targets.height;
            ShaderAPITextureHandle_t h = 0;
            for (auto& p : depthBySize) if (p.first == key) h = p.second;
            if (!h) { h = T().CreateDepth(IMAGE_FORMAT_NV_DST24, int(targets.width), int(targets.height), "depth for render target", false); depthBySize.push_back({ key, h }); }
            Texture* t = T().Get(h);
            if (t && t->dsv != ~0u) { T().To(l, *t, D3D12_RESOURCE_STATE_DEPTH_WRITE); targets.dsv = T().dsvs.At(t->dsv); targets.dsvFormat = t->dx.dsv; }
            else { targets.dsv = {}; targets.dsvFormat = DXGI_FORMAT_UNKNOWN; }
        }
        targets.key = ((targets.rtv.ptr * 31 + targets.dsv.ptr) ^ (uint64_t(targets.rtvFormat) << 56) ^ targets.rtvSrgb.ptr) & ~(1ull << 63);
        for (int k = 0; k < targets.extraCount; k++) targets.key = targets.key * 0x9E3779B97F4A7C15ull ^ targets.extra[k].ptr;
        if (multisampled) targets.key = (targets.key * 0x9E3779B97F4A7C15ull ^ targets.samples) & ~(1ull << 63);
    }
    // Pixels of the current render target, read back after the GPU has drawn them.
    void ReadPixels(int x, int y, int w, int h, unsigned char* data, ImageFormat f) override
    {
        Rect_t r{ x, y, w, h };
        ReadPixels(&r, nullptr, data, f, 0);
    }
    void ReadPixels(Rect_t* srcRect, Rect_t*, unsigned char* data, ImageFormat dstFormat, int dstStride) override
    {
        ApiLock lock;
        if (!device->frame.dev || !data) return;
        UpdateTargets();
        // no source rectangle: the whole target, as the reference reads the whole window
        Rect_t whole{ 0, 0, int(targets.width), int(targets.height) };
        Rect_t* src = srcRect ? srcRect : &whole;
        if (src->width <= 0 || src->height <= 0) return;
        Frame& f = device->frame;
        Texture* ct = rtColor > 0 ? T().Get(rtColor) : nullptr;
        // the small scene (render_scale.h): what is drawn so far is upscaled into the back buffer, which is read; the scene goes on
        // small after it
        struct FullSizeView
        {
            Frame& frame; SceneTargets* scene;
            ~FullSizeView() { if (scene) frame.StandIn(scene); }
        } fullSize{ f, ct ? nullptr : f.scaled };
        if (fullSize.scene) { device->render.scaler.Show(f); device->render.generation = ~0ull; }
        ID3D12Resource* from = ct ? ct->res.Get() : f.Back();
        if (!from || (ct && ct->dx.block > 1)) return;
        ImageFormat srcFormat = ct ? ct->format : IMAGE_FORMAT_BGRA8888;
        DxFormat dx = FormatOf(srcFormat);
        int w = (std::min)(src->width, int(targets.width) - src->x), h = (std::min)(src->height, int(targets.height) - src->y);
        if (w <= 0 || h <= 0 || src->x < 0 || src->y < 0) return;
        UINT pitch = UINT(Stream::Align(uint64_t(w) * dx.bytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
        ComPtr<ID3D12Resource> rb = device->render.Readback(uint64_t(pitch) * h);
        if (!rb) return;
        auto* l = f.List();
        if (!ct) device->render.ResolveScene();
        if (ct) T().To(l, *ct, D3D12_RESOURCE_STATE_COPY_SOURCE); else f.BackTo(D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION to{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        // the footprint is in the resource's own format, whoever made the resource (an imported target has it from the texture library);
        // the back buffer's is typed, as the HDR output's canvas is not
        to.PlacedFootprint.Footprint = { ct ? from->GetDesc().Format : Frame::SdrFormat, UINT(w), UINT(h), 1, pitch };
        D3D12_TEXTURE_COPY_LOCATION fromLoc{ from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        D3D12_BOX box{ UINT(src->x), UINT(src->y), 0, UINT(src->x + w), UINT(src->y + h), 1 };
        l->CopyTextureRegion(&to, 0, 0, 0, &fromLoc, &box);
        f.Flush(Frame::ForReadPixels);   // wait for it; the list reopens with the targets set again
        uint8_t* p = nullptr;
        D3D12_RANGE all{ 0, SIZE_T(pitch) * h };
        if (FAILED(rb->Map(0, &all, reinterpret_cast<void**>(&p)))) return;
        ConvertRead(p, pitch, srcFormat, dx.bytes, data, dstFormat, dstStride, w, h);
        const D3D12_RANGE nothingWritten{};
        rb->Unmap(0, &nothingWritten);
    }
    // The w x h pixels of a read, `pitch` bytes from row to row and `bytes` each, into the caller's format and stride (0: no gap).
    void ConvertRead(uint8_t* pixels, size_t pitch, ImageFormat srcFormat, int bytes, uint8_t* data, ImageFormat dstFormat, int dstStride, int w, int h)
    {
        const size_t row = size_t(w) * bytes;
        if (dstFormat == srcFormat)
        {
            const size_t stride = dstStride ? size_t(dstStride) : row;
            for (int y = 0; y < h; y++) memcpy(data + size_t(y) * stride, pixels + size_t(y) * pitch, row);
            return;
        }
        // the converter is given rows without a gap
        std::vector<uint8_t> packed;
        if (pitch != row)
        {
            packed.resize(row * size_t(h));
            for (int y = 0; y < h; y++) memcpy(packed.data() + size_t(y) * row, pixels + size_t(y) * pitch, row);
            pixels = packed.data();
        }
        if (IShaderUtil* u = Util()) { u->ConvertImageFormat(pixels, srcFormat, data, dstFormat, w, h, 0, dstStride); return; }
        if (srcFormat == IMAGE_FORMAT_BGRA8888 && (dstFormat == IMAGE_FORMAT_RGBA8888 || dstFormat == IMAGE_FORMAT_RGB888))   // no converter (offline tests)
        {
            const int bpp = dstFormat == IMAGE_FORMAT_RGB888 ? 3 : 4, stride = dstStride ? dstStride : w * bpp;
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++)
                {
                    const uint8_t* from = pixels + (size_t(y) * w + x) * 4;
                    uint8_t* to = data + size_t(y) * stride + size_t(x) * bpp;
                    to[0] = from[2]; to[1] = from[1]; to[2] = from[0]; if (bpp == 4) to[3] = from[3];
                }
        }
    }

    void CopyRenderTargetToTexture(ShaderAPITextureHandle_t h) override { CopyRenderTargetToTextureEx(h, 0, nullptr, nullptr); }
    void CopyRenderTargetToTextureEx(ShaderAPITextureHandle_t h, int id, Rect_t* src, Rect_t* dst) override
    {
        ApiLock lock;
        Texture* t = T().Get(h);
        if (!t || !t->res || id < 0 || id > 3 || !device->frame.dev) return;
        UpdateTargets();
        Frame& f = device->frame;
        auto* l = f.List();
        // from target id: 0 the colour target, 1-3 the extra targets (GetRenderTarget(id))
        Texture* ct = id == 0 ? (rtColor > 0 ? T().Get(rtColor) : nullptr) : T().Get(rtExtra[id - 1]);
        if (id != 0 && !ct) return;
        ID3D12Resource* from = ct ? ct->res.Get() : f.Back();
        DXGI_FORMAT fromFormat = ct ? ct->dx.srv : DXGI_FORMAT_B8G8R8A8_UNORM;
        UINT fw = targets.width, fh = targets.height;
        RECT sr = src ? RECT{ src->x, src->y, src->x + src->width, src->y + src->height } : RECT{ 0, 0, LONG(fw), LONG(fh) };
        RECT dr = dst ? RECT{ dst->x, dst->y, dst->x + dst->width, dst->y + dst->height } : RECT{ 0, 0, t->width, t->height };
        if (!from || t->rtv == ~0u) { Say("shaderapi12: copy to texture %s: it is not a render target", t->name.c_str()); return; }
        const bool whole = dr.left == 0 && dr.top == 0 && dr.right == t->width && dr.bottom == t->height;
        if (whole && t->scenePicture) t->scenePicture->current = false;      // overwritten
        if (!ct && f.scaled && whole && sr.left == 0 && sr.top == 0 && sr.right == LONG(fw) && sr.bottom == LONG(fh) && T().KeepScenePicture(l, *t))
        {
            texVersion++;
            return;
        }
        if (!ct) device->render.ResolveScene();       // _rt_FullFrameFB within the multisampled scene
        if (ct) T().To(l, *ct, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE); else f.BackTo(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        f.Mark(GpuPass::Copies);
        T().To(l, *t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        device->render.Blit(from, fromFormat, fw, fh, sr, T().rtvs.At(t->rtv), t->dx.rtv, dr, true);
        texVersion++;
        UpdateTargets();       // the target goes back to being drawn to
    }
    void CopyTextureToRenderTargetEx(int id, ShaderAPITextureHandle_t h, Rect_t* src, Rect_t* dst) override
    {
        ApiLock lock;
        Texture* t = T().Get(h);
        if (!t || !t->res || id != 0 || !device->frame.dev || t->srv == ~0u) return;
        UpdateTargets();
        if (!targets.rtv.ptr) return;
        RECT sr = src ? RECT{ src->x, src->y, src->x + src->width, src->y + src->height } : RECT{ 0, 0, t->width, t->height };
        RECT dr = dst ? RECT{ dst->x, dst->y, dst->x + dst->width, dst->y + dst->height } : RECT{ 0, 0, LONG(targets.width), LONG(targets.height) };
        if (OverFinishedScene())
        {
            const bool whole = dr.left <= 0 && dr.top <= 0 && dr.right >= LONG(targets.width) && dr.bottom >= LONG(targets.height);
            device->NoteOverScene(whole ? Device::OverScene::Cover : Device::OverScene::Interface);
        }
        device->frame.Mark(GpuPass::Copies);
        // back into the small scene goes the small picture itself; every other target gets the texture at full size
        const bool intoScaled = device->frame.scaled && rtColor == SHADER_RENDERTARGET_BACKBUFFER;
        if (t->HoldsScenePicture() && !intoScaled) T().FillFromScenePicture(device->frame.List(), *t);
        T().To(device->frame.List(), *t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        dr = ScaledRect(dr);
        ID3D12Resource* from = t->HoldsScenePicture() ? t->scenePicture->res.Get() : t->res.Get();
        device->render.Blit(from, t->dx.srv, UINT(t->width), UINT(t->height), sr, targets.rtv, targets.rtvFormat, dr, true, targets.samples);
        texVersion++;
    }

    // ---- matrices
    void MatrixMode(MaterialMatrixMode_t m) override { xf.SetMode(int(m)); }
    void PushMatrix() override { xf.Push(); }
    void PopMatrix() override { xf.Pop(); }
    void LoadMatrix(float* m) override { xf.Load(m); }
    void MultMatrix(float* m) override { M4 a; memcpy(a.F(), m, 64); xf.Mult(a); }
    void MultMatrixLocal(float* m) override { M4 a; memcpy(a.F(), m, 64); xf.MultLocal(a); }
    void LoadIdentity() override { xf.LoadIdentity(); }
    void LoadCameraToWorld() override { xf.LoadCameraToWorld(); }
    void GetMatrix(MaterialMatrixMode_t m, float* dst) override { memcpy(dst, xf.Top(int(m) < Transforms::Modes ? int(m) : Transforms::Model).F(), 64); }
    void Ortho(double a, double b, double c, double d, double zn, double zf) override { xf.Ortho(a, b, c, d, zn, zf); }
    void PerspectiveX(double fovx, double aspect, double zn, double zf) override { xf.PerspectiveX(fovx, aspect, zn, zf); }
    void PerspectiveOffCenterX(double fovx, double aspect, double zn, double zf, double bottom, double top, double left, double right) override
    {
        xf.PerspectiveOffCenterX(fovx, aspect, zn, zf, bottom, top, left, right);
    }
    void Rotate(float angle, float x, float y, float z) override { xf.Rotate(angle, x, y, z); }
    void Translate(float x, float y, float z) override { xf.Translate(x, y, z); }
    void Scale(float x, float y, float z) override { xf.Scale(x, y, z); }
    void ScaleXY(float x, float y) override { xf.MultLocal(Scaling(x, y, 1)); }
    void LoadBoneMatrix(int i, const float* m) override
    {
        if (i < 0 || i >= 53) return;
        memcpy(xf.boneMatrices[i], m, 48);
        if (i > xf.maxBoneLoaded) xf.maxBoneLoaded = i;
        if (i == 0)
        {
            xf.mode = Transforms::Model;
            M4 t = M4::Identity();   // the transpose of the 3x4 (row vectors)
            for (int r = 0; r < 3; r++) for (int c = 0; c < 4; c++) t.m[c][r] = m[r * 4 + c];
            xf.Load(t.F());
        }
    }
    void SetNumBoneWeights(int n) override { xf.bones = n; }
    int GetCurrentNumBones() const override { return xf.bones; }
    void SetSkinningMatrices() override { xf.CommitBones(consts); }
    void GetWorldSpaceCameraPosition(float* p) const override { memcpy(p, xf.camera, 12); }
    void SetFastClipPlane(const float* p) override
    {
        float q[4] = { p[0], p[1], p[2], -p[3] };
        if (memcmp(q, xf.fastClipPlane, 16)) { memcpy(xf.fastClipPlane, q, 16); xf.fastClipDirty = true; xf.changed[Transforms::Projection] = true; }
    }
    void EnableFastClip(bool b) override
    {
        if (xf.fastClip != b) { xf.fastClip = b; xf.fastClipDirty = true; xf.changed[Transforms::Projection] = true; }
    }

    // ---- constants
    void SetVertexShaderConstant(int r, const float* v, int n, bool) override { consts.SetVs(r, v, n); }
    void SetPixelShaderConstant(int r, const float* v, int n, bool) override { consts.SetPs(r, v, n); }
    void SetBooleanVertexShaderConstant(int r, const BOOL* v, int n, bool) override { Constants::SetBools(consts.vsBool, r, v, n, consts.vsIntDirty); }
    void SetBooleanPixelShaderConstant(int r, const BOOL* v, int n, bool) override { Constants::SetBools(consts.psBool, r, v, n, consts.psIntDirty); }
    void SetIntegerVertexShaderConstant(int r, const int* v, int n, bool) override { Constants::SetInts(consts.vsInt, r, v, n, consts.vsIntDirty); }
    void SetIntegerPixelShaderConstant(int r, const int* v, int n, bool) override { Constants::SetInts(consts.psInt, r, v, n, consts.psIntDirty); }

    // ---- viewport, scissor, culling
    // clamped to the current target as CShaderAPIDx8::SetViewports does: the back buffer, or a
    // texture target (its depth buffer's size when it has one)
    void SetViewports(int n, const ShaderViewport_t* v) override
    {
        if (n != 1 || !v) return;
        viewport = v[0]; viewportSet = true;
        // the material system sets a depth range through the viewport, outside the runs its workers record
        if (rtColor == SHADER_RENDERTARGET_BACKBUFFER && !InRun()) device->NoteDepthRange(viewport.m_flMaxZ);
        int maxW = int(device->frame.width), maxH = int(device->frame.height);
        if (rtColor > 0 && device->tex.dev)
        {
            const Texture* t = rtDepth > 0 ? T().Get(rtDepth) : nullptr;
            if (!t) t = T().Get(rtColor);
            if (t) { maxW = t->width; maxH = t->height; }
        }
        if (unsigned(viewport.m_nWidth) > unsigned(maxW) && maxW > 0) viewport.m_nWidth = maxW;
        if (unsigned(viewport.m_nHeight) > unsigned(maxH) && maxH > 0) viewport.m_nHeight = maxH;
    }
    int GetViewports(ShaderViewport_t* v, int n) const override
    {
        if (n <= 0 || !v) return 1;
        if (viewportSet) v[0] = viewport;
        else v[0].Init(0, 0, int(device->frame.width), int(device->frame.height));
        return 1;
    }
    void SetScissorRect(const int l, const int t, const int r, const int b, const bool on) override { scissor = { l, t, r, b }; scissorOn = on; }
    void CullMode(MaterialCullMode_t m) override { cullMode = m; }

    // ---- fog
    void FogStart(float v) override { fogStart = v; xf.changed[Transforms::View] = true; }
    void FogEnd(float v) override { fogEnd = v; xf.changed[Transforms::View] = true; }
    void SetFogZ(float v) override { fogZ = v; xf.changed[Transforms::View] = true; }
    void FogMaxDensity(float v) override { fogMax = v; xf.changed[Transforms::View] = true; }
    float GetFogMaxDensity() const override { return fogMax; }
    void GetFogDistances(float* s, float* e, float* z) override { if (s) *s = fogStart; if (e) *e = fogEnd; if (z) *z = fogZ; }
    void SceneFogColor3ub(unsigned char r, unsigned char g, unsigned char b) override { fogColor[0] = r; fogColor[1] = g; fogColor[2] = b; }
    void GetSceneFogColor(unsigned char* rgb) override { memcpy(rgb, fogColor, 3); }
    void SceneFogMode(MaterialFogMode_t m) override { sceneFog = m; }
    MaterialFogMode_t GetSceneFogMode() override { return sceneFog; }
    MaterialFogMode_t GetCurrentFogType() const override { return sceneFog; }
    int GetPixelFogCombo() override { return sceneFog != MATERIAL_FOG_NONE ? int(sceneFog) - 1 : int(MATERIAL_FOG_NONE); }
    void SetPixelShaderFogParams(int reg) override
    {
        float p[4];
        if (sceneFog != MATERIAL_FOG_NONE && s_snapshots.Get(pass).fog != SHADER_FOGMODE_DISABLED)
        {
            float oo = fogEnd != fogStart ? 1.0f / (fogEnd - fogStart) : 1.0f;
            p[0] = fogStart * oo; p[1] = fogZ; p[2] = (std::min)((std::max)(fogMax, 0.0f), 1.0f); p[3] = oo;
            if (sceneFog == MATERIAL_FOG_LINEAR_BELOW_FOG_Z) { p[0] = 0; p[2] = 1; }
        }
        else { p[0] = 0; p[1] = fogZ; p[2] = 1; p[3] = 0; }
        consts.SetPs(reg, p, 1);
    }
    void FogParams(float* p) const      // UpdateVertexShaderFogParams
    {
        float oo = fogEnd != fogStart ? 1.0f / (fogEnd - fogStart) : 1.0f;
        p[0] = oo * fogEnd; p[1] = 1; p[2] = 1 - (std::min)((std::max)(fogMax, 0.0f), 1.0f); p[3] = oo;
    }

    void SetVertexShaderIndex(int i) override { vsIndex = i; }
    void SetPixelShaderIndex(int i) override { psIndex = i; }

    // clears
    void ClearColor3ub(unsigned char r, unsigned char g, unsigned char b) override { ClearColor4ub(r, g, b, 255); }
    void ClearColor4ub(unsigned char r, unsigned char g, unsigned char b, unsigned char a) override
    {
        clear[0] = r / 255.0f; clear[1] = g / 255.0f; clear[2] = b / 255.0f; clear[3] = a / 255.0f;
    }
    void ClearBuffers(bool color, bool depth, bool stencil, int, int) override
    {
        ApiLock lock;
        if (!device->frame.dev) return;
        UpdateTargets();
        auto* l = device->frame.List();
        device->frame.Mark(GpuPass::Copies);
        const D3D12_RECT all{ 0, 0, LONG(targets.width), LONG(targets.height) };
        D3D12_RECT rc = all;
        if (viewportSet && viewport.m_nWidth > 0)
            rc = { LONG(viewport.m_nTopLeftX), LONG(viewport.m_nTopLeftY), LONG(viewport.m_nTopLeftX + viewport.m_nWidth), LONG(viewport.m_nTopLeftY + viewport.m_nHeight) };
        rc.right = (std::min)(rc.right, LONG(targets.width)); rc.bottom = (std::min)(rc.bottom, LONG(targets.height));
        if (rc.right <= rc.left || rc.bottom <= rc.top) return;
        const bool wholeTarget = rc.left <= 0 && rc.top <= 0 && rc.right == all.right && rc.bottom == all.bottom;
        // a target of another size has a depth buffer of its own
        if (depth && wholeTarget && rtColor == SHADER_RENDERTARGET_BACKBUFFER && rtDepth == SHADER_RENDERTARGET_DEPTHBUFFER) device->worldBegan = device->foreignDepth = false;
        if (stencil && targets.dsv.ptr == device->frame.Dsv().ptr && wholeTarget)
            device->render.scaler.stencilUsed.store(false, std::memory_order_relaxed);
        rc = ScaledRect(rc);
        if (color && OverFinishedScene()) device->NoteOverScene(wholeTarget ? Device::OverScene::Cover : Device::OverScene::Interface);
        if (color && targets.rtv.ptr)
        {
            l->ClearRenderTargetView(targets.rtv, clear, 1, &rc);
            for (int k = 0; k < targets.extraCount; k++) l->ClearRenderTargetView(targets.extra[k], clear, 1, &rc);   // D3D9 clears every target
        }
        D3D12_CLEAR_FLAGS f = D3D12_CLEAR_FLAGS(0);
        if (depth) f |= D3D12_CLEAR_FLAG_DEPTH;
        if (stencil) f |= D3D12_CLEAR_FLAG_STENCIL;
        if (f && targets.dsv.ptr) l->ClearDepthStencilView(targets.dsv, f, ToBufferDepth(StockFarDepth, IsReversedDepth(targets.dsvFormat)), 0, 1, &rc);
        if (wholeTarget && rtColor == SHADER_RENDERTARGET_BACKBUFFER && rtDepth == SHADER_RENDERTARGET_DEPTHBUFFER) device->render.sky.Cleared(depth, stencil);
        if (g_traceFrame.load(std::memory_order_relaxed) == TraceOn && g_traceLines < TraceMaxLines)
        {
            g_traceLines++;
            Say("trace %d clear: colour %d depth %d stencil %d | rtv %d dsv %d fmt %d | rect %ld,%ld-%ld,%ld | colour %.2f %.2f %.2f %.2f",
                g_traceLines, color, depth, stencil, targets.rtv.ptr ? 1 : 0, targets.dsv.ptr ? 1 : 0, int(targets.dsvFormat), rc.left, rc.top, rc.right,
                rc.bottom, clear[0], clear[1], clear[2], clear[3]);
        }
    }

    // snapshots (shadow state)
    StateSnapshot_t TakeSnapshot() override
    {
        Snapshot t = shadow->s;
        ff::Compute(t);         // fixed-function materials: the stage setup the reference computes
        // ComputeAggregateShadowState: alpha to coverage only with alpha test on and blending off
        if (t.alphaToCoverage && (t.blend || !t.alphaTest)) t.alphaToCoverage = 0;
        int id = s_snapshots.Take(t);
        if (id < 0) Say("shaderapi12: snapshot table full");
        // the snapshot's shader combos compile in the background (materials are precached at map load)
        if (id >= 0 && t.UsesShaders())
            s_shaders.PrefetchSnapshot(s_snapshots.NameOf(t.vs), t.vsStatic, s_snapshots.NameOf(t.ps), t.psStatic,
                                       t.alphaTest && t.alphaFunc != SHADER_ALPHAFUNC_ALWAYS ? uint32_t(t.alphaFunc) + 1 : 0);
        if (id >= 0 && device->render.source)
        {
            // warmed as drawn (ApplyDynamicState); the client's current factors belong to the render
            // thread, so a shadow depth pass is guessed with the defaults and the client's own map
            Snapshot drawn = t;
            if (drawn.polyOffset == SHADER_POLYOFFSET_SHADOW_BIAS) { drawn.shadowSlopeBias = MapSlopeBias(DefaultShadowSlopeBias, device->render.quality.shadowRes ? ShadowMapSize : DefaultShadowMapSize); drawn.shadowDepthBias = DefaultShadowDepthBias; }
            s_warm.Snapshotted(drawn);
        }
        return StateSnapshot_t(id < 0 ? 0 : id);
    }
    void ClearSnapshots() override { s_snapshots.Clear(); }
    bool IsTranslucent(StateSnapshot_t id) const override { return s_snapshots.Get(id).blend != 0; }
    bool IsAlphaTested(StateSnapshot_t id) const override { return s_snapshots.Get(id).alphaTest != 0; }
    bool UsesVertexAndPixelShaders(StateSnapshot_t id) const override { return s_snapshots.Get(id).UsesShaders(); }
    bool IsDepthWriteEnabled(StateSnapshot_t id) const override { return s_snapshots.Get(id).zWrite != 0; }
    VertexFormat_t ComputeVertexFormat(int n, StateSnapshot_t* ids) const override { return AggregateVertexFormat(s_snapshots, n, ids); }
    VertexFormat_t ComputeVertexUsage(int n, StateSnapshot_t* ids) const override { return AggregateVertexFormat(s_snapshots, n, ids); }
    MorphFormat_t ComputeMorphFormat(int n, StateSnapshot_t* ids) const override
    {
        MorphFormat_t f = 0;
        for (int i = 0; i < n; i++) f |= VertexFlags(s_snapshots.Get(ids[i]).morphUsage);
        return f;
    }
};

// mat_texture_list's data source: there is no debug texture list (as when it is switched off).
class DebugTextures final : public Stub_IDebugTextureInfo<>
{
public:
    void EnableDebugTextureList(bool) override {}
    void EnableGetAllTextures(bool) override {}
    KeyValues* GetDebugTextureList() override { return nullptr; }
    int GetTextureMemoryUsed(IDebugTextureInfo::TextureMemoryType) override { return 0; }
    bool IsDebugTextureListFresh(int) override { return false; }
    bool SetDebugTextureRendering(bool) override { return false; }
};

// VBAllocTracker001: the engine names its static buffer allocations for a memory report; the
// report is not kept, so the calls do nothing.
class VbTracker final : public Stub_IVBAllocTracker<>
{
public:
    void CountVB(void*, bool, int, int, VertexFormat_t) override {}
    void UnCountVB(void*) override {}
    bool TrackMeshAllocations(const char*) override { return false; }
};
static VbTracker s_vbTracker;

static HwConfig s_hw;
static void TraceHdrState()
{
    Say("trace hdr: enabled %d, mat_hdr_level %d, type %d, hardware type %d, dx level %d", s_hw.GetHDREnabled() ? 1 : 0, HdrLevel(), int(s_hw.GetHDRType()),
        int(s_hw.GetHardwareHDRType()), s_hw.GetDXSupportLevel());
}
HDRType_t ShaderApi::hwHdr() const { return s_hw.GetHDRType(); }
// Never destroyed: at process exit the other threads are gone and the Steam overlay, which hooks
// the swap chain, is already shut down; releasing the device then crashed on closing the game.
static DeviceMgr& s_mgr = *new DeviceMgr;
static Device& s_dev = *new Device;
static ShaderApi s_api;
static Shadow s_shadow;
static struct Wire { Wire() { s_shadow.table = &s_snapshots; s_api.shadow = &s_shadow; s_api.device = &s_dev; s_shadow.SetDefaultState(); } } s_wire;
static DebugTextures s_dbg;

// ---- a lost graphics device
// The report of what the card was doing costs some speed, so it is only collected in the sessions
// after a loss: the loss leaves a file beside the shader cache.
static std::wstring LossFile() { return DataFolder() + L"\\gpu-lost.txt"; }
static void ArmLossReport()
{
    if (GetFileAttributesW(LossFile().c_str()) == INVALID_FILE_ATTRIBUTES) return;
    auto get = reinterpret_cast<PFN_D3D12_GET_DEBUG_INTERFACE>(GetProcAddress(g_apis.d3d12, "D3D12GetDebugInterface"));
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings> s;
    if (!get || FAILED(get(IID_PPV_ARGS(&s)))) return;
    s->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    s->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    Say("shaderapi12: the graphics device was lost in an earlier session: this one records what the card does");
}
static void SayLossReport()
{
    ComPtr<ID3D12DeviceRemovedExtendedData> d;
    if (!s_dev.frame.dev || FAILED(s_dev.frame.dev.As(&d))) return;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT b{};
    if (SUCCEEDED(d->GetAutoBreadcrumbsOutput(&b)))
        for (auto* n = b.pHeadAutoBreadcrumbNode; n; n = n->pNext)
        {
            UINT done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
            if (!done || done >= n->BreadcrumbCount) continue;
            std::string ops;
            for (UINT i = done > 6 ? done - 6 : 0; i < n->BreadcrumbCount && i < done + 4; i++)
                ops += (i == done ? " [" : " ") + std::to_string(int(n->pCommandHistory[i])) + (i == done ? "]" : "");
            Say("shaderapi12: the card stopped at operation %u of %u; operations around it (D3D12_AUTO_BREADCRUMB_OP):%s", done, n->BreadcrumbCount, ops.c_str());
        }
    D3D12_DRED_PAGE_FAULT_OUTPUT p{};
    if (SUCCEEDED(d->GetPageFaultAllocationOutput(&p)) && p.PageFaultVA)
    {
        int live = 0, freed = 0;
        for (auto* n = p.pHeadExistingAllocationNode; n; n = n->pNext) live++;
        for (auto* n = p.pHeadRecentFreedAllocationNode; n; n = n->pNext) freed++;
        Say("shaderapi12: the card read address %llx, where nothing is mapped; there now: %d allocations, freed shortly before: %d", (unsigned long long)p.PageFaultVA, live, freed);
    }
}
void DeviceLost(const char* where, HRESULT hr)
{
    static std::atomic<bool> once{ false };
    if (once.exchange(true)) Sleep(INFINITE);           // another thread is reporting it
    HRESULT why = s_dev.frame.dev ? s_dev.frame.dev->GetDeviceRemovedReason() : S_OK;
    Say("shaderapi12: the graphics device is lost (%s: 0x%08x, reason 0x%08x); frame %llu, %llu submits", where, unsigned(hr), unsigned(why),
        (unsigned long long)s_dev.frame.presents, (unsigned long long)s_dev.frame.generation);
    if (FAILED(why))
    {
        SayLossReport();
        HANDLE f = CreateFileW(LossFile().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    }
    if (!GetEnvironmentVariableW(L"SA12_LOSE", nullptr, 0))      // the offline test reads the log instead
    MessageBoxW(nullptr, FAILED(why) ? L"The graphics card stopped responding, so the game has to close.\n\nThe cause was written to gthruster64-dll.log."
                                     : L"There is no graphics memory left, so the game has to close.\n\nDetails are in gthruster64-dll.log.",
                L"gThruster64", MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
    TerminateProcess(GetCurrentProcess(), 1);
    for (;;) Sleep(INFINITE);
}
static void StopWarmup() { s_dev.render.source = nullptr; s_warm.Stop(true); }
static bool SceneMultisampled() { return IsMultisampled(s_dev.render.quality.aa); }

IShaderUtil* Util()
{
    if (InRun() && t_run->util) return t_run->util;
    static IShaderUtil* u = nullptr;
    if (!u && s_mgr.appFactory) u = static_cast<IShaderUtil*>(s_mgr.appFactory(SHADER_UTIL_INTERFACE_VERSION, nullptr));
    return u;
}
void ApiDrawMesh(const DrawCall& d) { (InRun() && t_run->api ? *t_run->api : s_api).DrawMesh(d); }
void UploadToBuffer(GpuBuffer& dst, uint64_t offset, const void* src, uint64_t bytes) { s_dev.render.Copy(dst, offset, src, bytes); }
Alloc UploadTemp(const void* src, uint64_t bytes, uint64_t align) { return (InRun() && t_run->render ? *t_run->render : s_dev.render).Temp(src, bytes, align); }

CreateInterfaceFn DeviceMgr::SetMode(void* hwnd, int n, const ShaderDeviceInfo_t& mode)
{
    if (n < 0 || n >= int(adapters.size())) return nullptr;
    SetAdapter(n, 0);
    // no mode-change callbacks here: the reference runs them only when an existing device
    // changes mode (CShaderDeviceDx8::ResizeWindow). The engine's callback reaches the client
    // DLL, which is not loaded at the first SetMode (it crashed in engine.dll on a null g_ClientDLL).
    if (!s_dev.Create(static_cast<HWND>(hwnd), n, adapters[n], mode)) return nullptr;
    s_api.ForgetDevice();   // also when the engine calls the device manager directly, not through ShaderApi::SetMode
    return ShaderFactory;
}

static void* ShaderFactory(const char* name, int* rc) { return Sa12CreateInterfaceImpl(name, rc); }
static void InvokeModeChangeCallbacks() { for (auto f : s_mgr.modeCallbacks) f(); }
bool ShaderApi::HwFogLinear() { return s_hw.fogLinear; }
bool ShaderApi::HwFogAlwaysLinear() { return s_hw.fogAlwaysLinear; }

// CShaderAPIDx8::SetMode: the requested DX level, or the adapter's, clamped to what this API
// draws (SM2 and SM3 shaders: 90 and 95), then the device through the device manager.
bool ShaderApi::SetMode(void* hwnd, int adapter, const ShaderDeviceInfo_t& info)
{
    if (adapter < 0 || adapter >= int(s_mgr.adapters.size())) { Say("shaderapi12: SetMode: no adapter %d", adapter); return false; }
    ShaderDeviceInfo_t m = info;
    int level = m.m_nDXLevel ? m.m_nDXLevel : s_mgr.adapters[size_t(adapter)].dxLevel;
    int maxLevel = s_mgr.adapters[size_t(adapter)].maxDxLevel;
    if (level > maxLevel) level = maxLevel;
    if (level < 90) level = 90;
    m.m_nDXLevel = level >= 95 ? 95 : 90;
    bool ok = s_mgr.SetMode(hwnd, adapter, m) != nullptr;
    if (ok) s_hw.dxLevel = m.m_nDXLevel;          // the hardware config takes the chosen level (SetupHardwareCaps)
    Say("shaderapi12: SetMode %dx%d, DX level %d, %s: %s", m.m_DisplayMode.m_nWidth, m.m_DisplayMode.m_nHeight, m.m_nDXLevel,
        m.m_bWindowed ? "windowed" : "fullscreen", ok ? "device ready" : "failed");
    return ok;
}

}  // namespace sa12

// CPixelWriter::SetPixelMemory (inline, pixelwriter.h) reports unknown formats through tier0's
// Msg; the module does not import tier0, so that one import is served here, into the log.
static void LocalMsg(const char* fmt, ...)
{
    char b[512];
    va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    sa12::Say("shaderapi12: %s", b);
}
extern "C" void (*__imp_Msg)(const char*, ...) = LocalMsg;

// ---------------------------------------------------------------- the module's entry points

extern "C" void* Sa12CreateInterfaceImpl(const char* name, int* rc)
{
    using namespace sa12;
    g_mgr = &s_mgr; g_hw = &s_hw;
    void* p = nullptr;
    if (!_stricmp(name, SHADER_DEVICE_MGR_INTERFACE_VERSION)) p = static_cast<IShaderDeviceMgr*>(&s_mgr);
    else if (!_stricmp(name, MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION)) p = static_cast<IMaterialSystemHardwareConfig*>(&s_hw);
    else if (!_stricmp(name, SHADERAPI_INTERFACE_VERSION)) p = static_cast<IShaderAPI*>(&s_api);
    else if (!_stricmp(name, SHADER_DEVICE_INTERFACE_VERSION)) p = static_cast<IShaderDevice*>(&s_dev);
    else if (!_stricmp(name, SHADERSHADOW_INTERFACE_VERSION)) p = static_cast<IShaderShadow*>(&s_shadow);
    else if (!_stricmp(name, DEBUG_TEXTURE_INFO_VERSION)) p = static_cast<IDebugTextureInfo*>(&s_dbg);
    else if (!_stricmp(name, VB_ALLOC_TRACKER_INTERFACE_VERSION)) p = static_cast<IVBAllocTracker*>(&s_vbTracker);
    if (rc) *rc = p ? IFACE_OK : IFACE_FAILED;
    if (!p)
    {
        // a name this API does not serve: logged once each, so a game that needs it shows up in the log
        static std::mutex m; static std::vector<std::string> seen;
        std::lock_guard<std::mutex> g(m);
        if (std::find(seen.begin(), seen.end(), name) == seen.end()) { seen.push_back(name); Say("shaderapi12: %s asked for, not served", name); }
    }
    static std::atomic<bool> logged[6];
    int which = p == static_cast<void*>(static_cast<IShaderDeviceMgr*>(&s_mgr)) ? 0 : p == static_cast<void*>(static_cast<IMaterialSystemHardwareConfig*>(&s_hw)) ? 1
              : p == static_cast<void*>(static_cast<IShaderAPI*>(&s_api)) ? 2 : p == static_cast<void*>(static_cast<IShaderDevice*>(&s_dev)) ? 3
              : p == static_cast<void*>(static_cast<IShaderShadow*>(&s_shadow)) ? 4 : 5;
    if (p && !logged[which].exchange(true)) Say("shaderapi12: %s served", name);
    return p;
}

extern "C" void* Sa12CreateInterface(const char* name, int* rc) { return Sa12CreateInterfaceImpl(name, rc); }

// The module hands over the shared profiler: the add function and a scope id per render stage.
extern "C" void Sa12SetProfiler(void (*add)(int id, uint64_t ticks), int (*idOf)(const char* name), void (*nameThread)(const char* name))
{
    using namespace sa12;
    static const char* const names[ProfStages] = { "render: present", "render: draw mesh (material code and ours)", "render: commit state",
                                                    "render: pass setup", "render: textures", "render: wait for the GPU" };
    for (int i = 0; i < ProfStages; i++) g_profIds[i] = idOf(names[i]);
    g_profName = nameThread;
    g_profAdd.store(add, std::memory_order_release);
}

// ---- telemetry (telemetry.h): the module reads these at the end of each game frame
// The renderer's work since the last call: render-thread times, draws, shader and pipeline work.
extern "C" void Sa12FrameStats(telemetry::Frame& f)
{
    using namespace sa12;
    static Renderer::Prof last{};
    static uint64_t lastDraws = 0, lastSkipped = 0, lastWaits = 0, lastCompiled = 0, lastCompileMs = 0, lastDisk = 0, lastPsos = 0;
    Renderer& r = s_dev.render;
    Renderer::Prof p = r.prof;
    const double tickRate = ProfFrequency();
    auto ms = [&](uint64_t now, uint64_t before) { return float(double(now - before) * 1000.0 / tickRate); };
    f.drawMs = ms(p.drawMeshTicks, last.drawMeshTicks);
    f.recordMs = ms(p.recordTicks, last.recordTicks);
    f.presentMs = ms(p.presentTicks, last.presentTicks);
    f.gpuWaitMs = ms(p.syncTicks, last.syncTicks);
    f.pipelineMs = ms(p.psoTicks, last.psoTicks);
    f.constantKB = uint32_t((p.cbBytes - last.cbBytes) / 1024);
    last = p;
    {
        // the GPU frames finished since the last call; their average (usually one frame)
        static uint64_t lastGpuTicks = 0, lastGpuFrames = 0;
        Frame& fr = s_dev.frame;
        const uint64_t frames = fr.gpuFrames.load(std::memory_order_acquire), ticks = fr.gpuTicks.load(std::memory_order_relaxed);
        if (frames > lastGpuFrames && fr.gpuFrequency)
            f.gpuMs = float(double(ticks - lastGpuTicks) * 1000.0 / double(fr.gpuFrequency) / double(frames - lastGpuFrames));
        lastGpuTicks = ticks; lastGpuFrames = frames;
    }
    uint64_t draws = r.draws, skipped = r.skipped, waits = r.shaderWaits + r.pipelineWaits, compiled = s_shaders.compiled, compileMs = s_shaders.compileMs,
             disk = s_shaders.diskHits, psos = r.psoMade + s_warm.count.urgent;     // those a draw needed first
    f.draws = uint32_t(draws - lastDraws); f.skipped = uint32_t(skipped - lastSkipped); f.waitingShaders = uint32_t(waits - lastWaits);
    f.shadersCompiled = uint32_t(compiled - lastCompiled); f.shaderMs = float(compileMs - lastCompileMs);
    f.shadersFromCache = uint32_t(disk - lastDisk); f.pipelinesMade = uint32_t(psos - lastPsos);
    lastDraws = draws; lastSkipped = skipped; lastWaits = waits; lastCompiled = compiled; lastCompileMs = compileMs; lastDisk = disk; lastPsos = psos;
}
// ---- session recording (session/recorder.h, render/frame_records.h)
namespace sa12
{
static void TellPresent()
{
    const auto sink = g_presentSink.load(std::memory_order_acquire);
    if (!sink) return;
    const Renderer& r = s_dev.render;
    const Frame& f = s_dev.frame;
    G64PresentTotals t{};
    t.draw = r.prof.drawMeshTicks; t.commit = r.prof.commitTicks; t.pass = r.prof.passTicks; t.textures = r.prof.texTicks;
    t.record = r.prof.recordTicks; t.pipelines = r.prof.psoTicks; t.present = r.prof.presentTicks;
    t.gpuWait = f.idleTicks.load(std::memory_order_relaxed) - f.swapWaitTicks;
    t.swapWait = f.swapWaitTicks; t.swapCall = f.swapCallTicks;
    t.gpu = f.gpuTicks.load(std::memory_order_relaxed); t.gpuFrames = f.gpuFrames.load(std::memory_order_acquire); t.gpuFrequency = f.gpuFrequency;
    t.presents = f.presents;
    t.draws = r.draws; t.drawCalls = r.prof.meshCalls; t.passes = r.prof.passes; t.skipped = r.skipped; t.waiting = r.shaderWaits + r.pipelineWaits;
    t.pipelinesMade = r.psoMade + s_warm.count.urgent;
    t.shadersCompiled = s_shaders.compiled; t.shadersLoaded = s_shaders.diskHits;
    t.uploads = s_dev.tex.uploads; t.uploadBytes = s_dev.tex.uploadedBytes; t.constantBytes = r.prof.cbBytes;
    for (const uint64_t submits : f.submits) t.submits += submits;
    t.generated = f.frameGen.generated; t.generationGpu = f.frameGen.generationTicks;
    sink(t);
}
}
extern "C" void Sa12SetPresentSink(void (*sink)(const G64PresentTotals&)) { sa12::g_presentSink.store(sink, std::memory_order_release); }
// The thread that presents (from the sink): the GPU's time per kind of work so far.
extern "C" void Sa12GpuPassTimes(G64GpuPasses* out)
{
    using namespace sa12;
    static_assert(GpuPassCount <= G64GpuPasses::MaxPasses);
    const GpuPassTotals& totals = s_dev.frame.timer.totals;
    const double msPerTick = s_dev.frame.gpuFrequency ? 1000.0 / double(s_dev.frame.gpuFrequency) : 0.0;
    out->count = uint32_t(GpuPassCount);
    out->frames = totals.frames;
    for (size_t p = 0; p < GpuPassCount; p++)
    {
        out->names[p] = NameOf(GpuPass(p));
        out->ms[p] = double(totals.ticks[p]) * msPerTick;
    }
}
// The draw path's cumulative stage ticks (tests): drawMesh, commit, pass, prep, tex, record, passes
// Nanoseconds the drawing thread has waited in total for the GPU and the swap chain (not busy).
extern "C" uint64_t Sa12IdleNanoseconds()
{
    const uint64_t ticks = sa12::s_dev.frame.idleTicks.load(std::memory_order_relaxed);
    return uint64_t(double(ticks) * 1e9 / sa12::ProfFrequency());
}

extern "C" void Sa12DrawSplit(uint64_t out[7])
{
    const sa12::Renderer::Prof& p = sa12::s_dev.render.prof;
    using sa12::ProfToQpc;
    out[0] = ProfToQpc(p.drawMeshTicks); out[1] = ProfToQpc(p.commitTicks); out[2] = ProfToQpc(p.passTicks); out[3] = ProfToQpc(p.prepTicks);
    out[4] = ProfToQpc(p.texTicks); out[5] = ProfToQpc(p.recordTicks); out[6] = p.passes;   // in QueryPerformanceCounter ticks
}
// Live shader state for the overlay: compiling now, queued, combos made, pipelines, and a file being compiled.
extern "C" void Sa12LiveState(int* compiling, int* queued, int* shaders, int* pipelines, char* now, size_t nowSize)
{
    using namespace sa12;
    *compiling = s_shaders.compilingCount;
    *queued = int(s_shaders.QueueLength());
    *shaders = int(s_shaders.compiled + s_shaders.diskHits);
    *pipelines = int(s_dev.render.psoMade + s_warm.count.made + s_warm.count.loaded);
    char copy[96];
    memcpy(copy, s_shaders.compilingNow, sizeof copy);
    copy[sizeof copy - 1] = 0;
    strncpy_s(now, nowSize, *compiling > 0 ? copy : "", _TRUNCATE);
}
// The thread that presents (the material system's render thread when rendering is queued): the
// module's profiler samples it.
// Applies the mode ChangeVideoMode left pending now, on the caller's thread, where Present would apply it after its next frame. The caller
// has no frame recording on another thread (the material system drains its queue first).
extern "C" void Sa12ApplyVideoMode()
{
    sa12::ApiLock lock;
    if (sa12::s_dev.frame.dev && sa12::s_dev.pendingMode) sa12::s_dev.ApplyModeChange();
}

extern "C" DWORD Sa12PresentThread() { return sa12::g_presentTid.load(std::memory_order_relaxed); }
// Each shader compiled, loaded from the disk cache or prefetched, to the module's telemetry.
extern "C" void Sa12SetShaderEvents(void (*sink)(uint32_t, float, int, int, const char*)) { sa12::s_shaders.event = sink; }

extern "C" bool Sa12Probe(char* why, size_t n)
{
    using namespace sa12;
    if (const char* w = g_apis.Load()) { snprintf(why, n, "D3D12 shader API not used: %s", w); return false; }
    ComPtr<IDXGIFactory6> f;
    if (FAILED(g_apis.createFactory2(0, IID_PPV_ARGS(&f)))) { snprintf(why, n, "D3D12 shader API not used: no DXGI 1.6 factory"); return false; }
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)) != DXGI_ERROR_NOT_FOUND; i++, a.Reset())
    {
        DXGI_ADAPTER_DESC1 d; a->GetDesc1(&d);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (SUCCEEDED(g_apis.createDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr)))
        {
            snprintf(why, n, "D3D12 shader API serves this session (%ls)", d.Description);
            return true;
        }
    }
    snprintf(why, n, "D3D12 shader API not used: no adapter makes a D3D12 device");
    return false;
}

extern "C" void Sa12SetLog(void (*log)(const char*), CreateInterfaceFn stock)
{
    sa12::g_log = log;
    sa12::g_stockFactory = stock;
}

// Validation messages of severity error or worse (with SA12_DEBUG=1), for the tests.
extern "C" int Sa12DebugErrors(char* first, size_t n)
{
    using namespace sa12;
    if (n) *first = 0;
    ComPtr<ID3D12InfoQueue> q;
    if (!s_dev.frame.dev || FAILED(s_dev.frame.dev.As(&q))) return -1;
    int errors = 0;
    for (UINT64 i = 0, c = q->GetNumStoredMessages(); i < c; i++)
    {
        SIZE_T len = 0; q->GetMessage(i, nullptr, &len);
        std::vector<char> b(len);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(b.data());
        if (FAILED(q->GetMessage(i, m, &len))) continue;
        if (m->Severity > D3D12_MESSAGE_SEVERITY_ERROR) continue;
        if (!errors++ && n) snprintf(first, n, "%s", m->pDescription);
    }
    return errors;
}

// A parallel run's thread keeps them for its own draw: the mesh is shared (Mesh::RunStreams).
extern "C" void Sa12SetMeshBaseVertex(IMesh* mesh, int baseVertex)
{
    auto* m = static_cast<sa12::Mesh*>(mesh);
    if (sa12::InRun() && m->SharedInRun()) m->RunStreams().baseVertex = baseVertex;
    else m->baseVertex = baseVertex;
}
extern "C" void Sa12SetMeshVertexIdBase(IMesh* mesh, int vertexIdBase)
{
    auto* m = static_cast<sa12::Mesh*>(mesh);
    if (sa12::InRun() && m->SharedInRun()) m->RunStreams().vertexIdBase = vertexIdBase;
    else m->vertexIdBase = vertexIdBase;
}

// ---- parallel draw recording (docs/parallel-draw-recording.md, sa12_parallel.h)
namespace sa12
{
// A worker of the material system's runs: an API with the render thread's state copied in at its slice's start, a renderer for its
// recording state and upload memory, and a list per run from an allocator per frame slot.
struct Recorder
{
    ShaderApi api;
    Renderer render;
    RunThread run;
    ComPtr<ID3D12CommandAllocator> alloc[Frame::Frames];
    ComPtr<ID3D12GraphicsCommandList> list;
    ID3D12Device* madeOn = nullptr;

    explicit Recorder(IShaderUtil* util)
    {
        api.recording.render = &render;
        run.api = &api;
        run.render = &render;
        run.util = util;
        run.ownMeshes[0] = &api.dynMesh;
        run.ownMeshes[1] = &api.flexMesh;
        render.log = Say;
    }
    // Its D3D12 objects and upload memory on the device there is now (a device made again takes new ones). Made with the recorder or
    // the device: in the first runs, all workers make them at once and the render thread waits (docs/long-frames.md).
    bool Ready(ID3D12Device* dev, UINT slot)
    {
        if (madeOn == dev && list) return true;
        list.Reset();
        for (auto& a : alloc)
        {
            a.Reset();
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
        }
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[slot].Get(), nullptr, IID_PPV_ARGS(&list)))) return false;
        list->Close();
        render.upload.Release();
        render.upload.dev = dev;
        render.upload.Reserve();
        render.upload.Begin(slot);
        run.list = list.Get();
        madeOn = dev;
        return true;
    }
};

// The list a hazard on the replaying render thread writes into; never executed.
struct DiscardedList
{
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ID3D12Device* madeOn = nullptr;
    bool open = false;

    bool Ready(ID3D12Device* dev)
    {
        if (madeOn == dev && list) return true;
        list.Reset(); alloc.Reset(); open = false;
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))))
            return false;
        list->Close();
        madeOn = dev;
        return true;
    }
    ID3D12GraphicsCommandList* Open()
    {
        if (!open) { alloc->Reset(); list->Reset(alloc.Get(), nullptr); open = true; }
        return list.Get();
    }
    void Close() { if (open) { list->Close(); open = false; } }
};

static std::vector<Recorder*> s_recorders;      // under the API's lock
static ShaderApi s_runStart;                    // the render thread's API as the run found it: put back when slices are not kept
static RunThread s_replay;                      // the render thread while it replays a run's state
static DiscardedList s_discard;

ID3D12GraphicsCommandList* RunThread::DiscardList() { return list ? list : s_discard.Open(); }

void Device::PrepareRecorders()
{
    for (Recorder* r : s_recorders) r->Ready(frame.dev.Get(), frame.slot);
}
void Device::StartRecordersFrame()
{
    for (Recorder* r : s_recorders)
    {
        if (r->madeOn != frame.dev.Get()) continue;
        r->alloc[frame.slot]->Reset();
        r->render.upload.Begin(frame.slot);
    }
}

static struct
{
    std::atomic<uint64_t> adapterLuid{ 0 }, textureBytes{ 0 }, textureHeapBytes{ 0 }, meshBytes{ 0 }, uploadBytes{ 0 };
} s_memoryPools;

void Device::PublishMemoryPools()
{
    const LUID luid = frame.dev->GetAdapterLuid();
    uint64_t adapter = 0, uploads = render.upload.BlockBytes();
    static_assert(sizeof luid == sizeof adapter);
    memcpy(&adapter, &luid, sizeof luid);
    for (const Recorder* r : s_recorders) uploads += r->render.upload.BlockBytes();
    s_memoryPools.adapterLuid.store(adapter, std::memory_order_relaxed);
    s_memoryPools.textureBytes.store(tex.bytes, std::memory_order_relaxed);
    s_memoryPools.textureHeapBytes.store(render.heaps.Count().heapBytes, std::memory_order_relaxed);
    s_memoryPools.meshBytes.store(render.meshHeap.Count().chunks * MeshHeap::ChunkSize, std::memory_order_relaxed);
    s_memoryPools.uploadBytes.store(uploads, std::memory_order_relaxed);
}
}   // namespace sa12

// Any thread: the figures of the render thread's last 10 s report.
extern "C" void Sa12MemoryPools(sa12::MemoryPools* out)
{
    const auto& p = sa12::s_memoryPools;
    out->adapterLuid = p.adapterLuid.load(std::memory_order_relaxed);
    out->textureBytes = p.textureBytes.load(std::memory_order_relaxed);
    out->textureHeapBytes = p.textureHeapBytes.load(std::memory_order_relaxed);
    out->meshBytes = p.meshBytes.load(std::memory_order_relaxed);
    out->uploadBytes = p.uploadBytes.load(std::memory_order_relaxed);
}

using sa12::Recorder;
struct Sa12Recorder : Recorder { using Recorder::Recorder; };

extern "C" Sa12Recorder* Sa12CreateRecorder(IShaderUtil* util)
{
    sa12::ApiLock lock;
    auto* r = new Sa12Recorder(util);
    sa12::s_recorders.push_back(r);
    if (ID3D12Device* dev = sa12::s_dev.frame.dev.Get()) r->Ready(dev, sa12::s_dev.frame.slot);
    return r;
}
extern "C" void Sa12DestroyRecorder(Sa12Recorder* recorder)
{
    if (!recorder) return;
    sa12::ApiLock lock;
    // Its allocators and upload blocks may still be in lists the GPU runs.
    if (recorder->madeOn && recorder->madeOn == sa12::s_dev.frame.dev.Get()) sa12::s_dev.frame.Idle();
    auto& all = sa12::s_recorders;
    all.erase(std::remove(all.begin(), all.end(), static_cast<Recorder*>(recorder)), all.end());
    delete recorder;
}
extern "C" uint64_t Sa12UploadBlocksMade() { return sa12::Stream::blocksMade.load(std::memory_order_relaxed); }
extern "C" IShaderAPI* Sa12RecorderApi(Sa12Recorder* recorder) { return &recorder->api; }

extern "C" bool Sa12SceneEndPending()
{
    const sa12::Device& d = sa12::s_dev;
    return d.TracksScene() && d.sceneDrawn && !d.sceneFinished && !d.InsideMainView();
}

extern "C" bool Sa12RunBegin(Sa12Recorder* const* recorders, int count, RunCut* cut)
{
    using namespace sa12;
    if (InRun() || !s_dev.frame.dev || count <= 0 || count > int(Frame::MaxRunLists)) return false;
    g_apiLock.lock();
    if (s_dev.queries.Open()) { g_apiLock.unlock(); return false; }
    ID3D12Device* dev = s_dev.frame.dev.Get();
    bool ready = s_discard.Ready(dev);
    for (int i = 0; ready && i < count; i++) ready = recorders[i]->Ready(dev, s_dev.frame.slot);
    if (!ready) { g_apiLock.unlock(); return false; }
    s_dev.render.ReleaseHeld(BatchEnd::SliceBound);
    s_dev.TakePictureAgain();      // the run's interface draws go into lists of their own
    s_api.PrepareRun();
    s_runStart = s_api;
    for (int i = 0; i < count; i++)
    {
        Recorder& r = *recorders[i];
        r.render.ShareFrom(s_dev.render);
        r.run.cut = cut;
        r.run.slice = i;
    }
    s_replay = RunThread{};
    s_replay.cut = cut;
    s_replay.replay = true;
    s_replay.ownMeshes[0] = &s_api.dynMesh;
    s_replay.ownMeshes[1] = &s_api.flexMesh;
    return true;
}

extern "C" void Sa12RunReplay(bool on) { sa12::t_run = on ? &sa12::s_replay : nullptr; }
extern "C" const char* Sa12RunReplayHazard() { return sa12::s_replay.hazard; }

extern "C" void Sa12RecorderLoad(Sa12Recorder* recorder)
{
    recorder->api = sa12::s_api;
    sa12::s_replay.slice = recorder->run.slice;
}

extern "C" void Sa12RecorderEnter(Sa12Recorder* recorder)
{
    Recorder& r = *recorder;
    r.run.hazard = nullptr;
    r.run.scene = sa12::SceneEffects{};
    r.run.streams = sa12::MeshStreamOverride{};
    if (FAILED(r.list->Reset(r.alloc[sa12::s_dev.frame.slot].Get(), nullptr))) r.run.hazard = "the worker's list did not open";
    r.render.BeginRun(r.list.Get());
    sa12::t_run = &r.run;
    if (r.run.hazard) sa12::RunHazard(r.run.hazard);
}

extern "C" const char* Sa12RecorderLeave(Sa12Recorder* recorder)
{
    Recorder& r = *recorder;
    // the slice's held static-prop draws go on its list, unless the slice is not kept anyway
    if (r.run.hazard) r.render.DropHeld();
    else r.render.ReleaseHeld(sa12::BatchEnd::SliceBound);
    r.render.grouping = false;
    sa12::t_run = nullptr;
    r.render.runMarks.Close(r.list.Get());
    r.render.runList = nullptr;
    if (FAILED(r.list->Close()) && !r.run.hazard)
    {
        r.run.hazard = "the worker's list did not close";
        r.run.cut->At(r.run.slice);
    }
    return r.run.hazard;
}

extern "C" int Sa12RunKeepable(Sa12Recorder* const* recorders, int count)
{
    bool sceneDrawn = sa12::s_dev.sceneDrawn;
    for (int i = 0; i < count; i++)
    {
        const sa12::SceneEffects& fx = recorders[i]->run.scene;
        if (fx.interfaceFirst && sceneDrawn && !sa12::s_dev.InsideMainView()) return i;
        sceneDrawn = sceneDrawn || fx.sceneDraw;
    }
    return count;
}

extern "C" void Sa12RunRewind()
{
    sa12::s_api = sa12::s_runStart;
    sa12::s_replay.hazard = nullptr;
    sa12::s_replay.slice = 0;
}

extern "C" void Sa12RunEnd(Sa12Recorder* const* recorders, int count, int keep)
{
    using namespace sa12;
    t_run = nullptr;
    s_discard.Close();
    if (keep > 0)
    {
        ComPtr<ID3D12GraphicsCommandList>* lists[Frame::MaxRunLists];
        SkyCoverage& sky = s_dev.render.sky;
        if (sky.At() == SkyCoverage::Phase::Off && std::any_of(recorders, recorders + keep, [](const Sa12Recorder* r) { return r->render.sky.SkyDrawn(); }))
            s_dev.render.BeginSkyCoverage();
        const bool covering = sky.At() == SkyCoverage::Phase::Sky || sky.At() == SkyCoverage::Phase::Main;
        PassRecorder* marks[Frame::MaxRunLists];
        for (int i = 0; i < keep; i++)
        {
            Recorder& r = *recorders[i];
            const SceneEffects& fx = r.run.scene;
            if (fx.interfaceFirst && !s_dev.sceneDrawn) s_dev.interfaceDrawn = true;
            s_dev.foreignDepth = s_dev.foreignDepth || fx.foreignDepth;
            if (fx.sceneDraw) { s_dev.sceneDrawn = true; s_dev.sceneHdr = fx.hdr; }
            if (fx.hasView)
            {
                float m[4][4];
                memcpy(m, fx.projection, sizeof m);
                s_dev.render.sceneProjection = SceneProjection::Of(m);
                memcpy(s_dev.render.sceneView.viewProjection.F(), fx.viewProjection, sizeof fx.viewProjection);
                s_dev.render.sceneView.valid = true;
            }
            if (fx.hasMainView)
            {
                M4 view, projection, viewProjection;
                memcpy(view.F(), fx.mainView, sizeof fx.mainView);
                memcpy(projection.F(), fx.mainProjection, sizeof fx.mainProjection);
                memcpy(viewProjection.F(), fx.mainViewProjection, sizeof fx.mainViewProjection);
                if (s_dev.render.mainView.Takes(projection)) s_dev.render.mainView.Set(view, projection, viewProjection);
            }
            s_dev.overScene.interfaceDrawn = s_dev.overScene.interfaceDrawn || fx.interfaceOverScene;
            s_dev.render.viewModelDepth = (std::max)(s_dev.render.viewModelDepth, fx.viewModelDepth);
            r.render.MergeCountsInto(s_dev.render);
            if (covering) sky.Adopt(r.render.sky);
            else if (r.render.sky.Ended()) sky.Dirtied(true, true);
            lists[i] = std::addressof(r.list);      // ComPtr's own operator& would let the list go
            marks[i] = &r.render.runMarks;
        }
        s_dev.frame.SubmitWith(lists, marks, UINT(keep));
        for (int i = 0; i < keep; i++) recorders[i]->run.list = recorders[i]->list.Get();   // a held list was replaced by another
        if (sky.Ended()) s_dev.frame.EndHold(sky.Ended());
        s_api.AdoptRunEnd(recorders[keep - 1]->api);
    }
    for (int i = keep; i < count; i++) { recorders[i]->render.ClearCounts(); recorders[i]->render.runMarks.Drop(); }
    g_apiLock.unlock();
}
// While on, this thread gets stock's answer to HasFastVertexTextures: for what a shader leaves in a material, which the game reads. Returns
// what was set before.
extern "C" bool Sa12StockVertexTextures(bool on) { return std::exchange(sa12::t_stockVertexTextures, on); }
// gfx_gpu_flex: whether the hardware config reports fast vertex textures (see HasFastVertexTextures). Set before the
// material system first asks, which it does when it loads its shaders.
extern "C" void Sa12SetGpuFlex(bool on) { sa12::g_gpuFlex.store(on, std::memory_order_relaxed); }
// Where the game's shaders are (offline tests run outside the game folder).
extern "C" void Sa12SetGameRoot(const wchar_t* root) { sa12::g_gameRoot = root ? root : L""; }
// The folder of the shader cache and the lost-device marker, before the first device is made: the
// drop-in shaderapidx9.dll (in gthruster64\bin\win64\) shares the one gthruster64-ingame.dll uses.
extern "C" void Sa12SetDataFolder(const wchar_t* dir) { sa12::g_dataFolder = dir ? dir : L""; }
// shaderapi_constant_reuse, shaderapi_depth_only_draws and shaderapi_texture_heaps; applied to the device made next and the current one
extern "C" void Sa12SetSwitches(bool constantReuse, bool depthOnlyDraws, bool textureHeaps)
{
    sa12::g_textureHeaps = sa12::s_dev.render.textureHeaps = textureHeaps;
    sa12::g_constantReuse = constantReuse; sa12::g_depthOnlyDraws = depthOnlyDraws;
    sa12::s_dev.render.constantReuse = constantReuse; sa12::s_dev.render.depthOnlyDraws = depthOnlyDraws;
}
// shaderapi_instanced_props (docs/instanced-props.md): static props drawn instanced; applied to the device made next and the current one.
extern "C" void Sa12SetInstancing(bool on)
{
    sa12::ApiLock lock;
    sa12::g_instancing = on;
    // a device made already makes the instanced root signature now; one made later does in Renderer::Init
    if (sa12::s_dev.render.dev)
    {
        sa12::s_dev.render.SetInstancing(on);
        sa12::s_warm.SetInstancedRoot(sa12::s_dev.render.instancedRoot.Get());
    }
    else sa12::s_dev.render.instancing = on;
}
// shaderapi_occluded_props (docs/hiz-occlusion.md): the main view's world depth is captured for the game thread's occlusion test of
// static props. Applied to the device made next and the current one; the current one's depth buffer is made readable when it is not
// (taken at the start of a later frame, as for an anti-aliasing method that reads it).
extern "C" void Sa12SetOccludedProps(bool on)
{
    sa12::ApiLock lock;
    sa12::Device& d = sa12::s_dev;
    sa12::g_occlusion = on;
    d.render.occlusion = on;
    if (on) d.render.occluders.ClearError();
    d.frame.wantReadableDepth = d.frame.wantReadableDepth || on;
    if (d.frame.dev && d.frame.wantReadableDepth && !d.frame.depthReadable) d.frame.RemakeDepth();
}
// gfx_sky_coverage (sky_coverage.h, docs/skybox-coverage.md): the 3D skybox's pixels the main view's world covers are not shaded.
// From the next frame on.
extern "C" void Sa12SetSkyCoverage(bool on)
{
    sa12::ApiLock lock;
    sa12::g_skyCoverage = sa12::s_dev.render.sky.enabled = on;
    sa12::s_dev.PrepareSkyCoverage();
}
// The pipelines of the masks that were made at a mask's first use (the tests' view).
extern "C" uint64_t Sa12SkyCoverageMadeLate() { return sa12::s_dev.render.sky.madeLate; }
// Skybox views seen, those with a cover, and the draws that made it: covering, and taken out of it again (the tests' view).
extern "C" void Sa12SkyCoverageStats(uint64_t* skies, uint64_t* masked, uint64_t* covering, uint64_t* takenOut, char* lastEnd, int size)
{
    sa12::ApiLock lock;
    const sa12::SkyCoverage& s = sa12::s_dev.render.sky;
    *skies = s.skies; *masked = s.masked; *covering = s.coverDraws; *takenOut = s.takenOut;
    if (lastEnd && size > 0) snprintf(lastEnd, size_t(size), "%s", s.lastWhy.c_str());
}
// Any thread: whether the option is on, for the material system's studio services.
extern "C" bool Sa12OccludedProps() { return sa12::g_occlusion; }
// Render thread, before a buffer that has the main view's first world surface (matsys/occluded_props.cpp).
extern "C" void Sa12MainWorldAhead()
{
    sa12::ApiLock lock;
    sa12::s_dev.mainWorldAhead = true;
}
// Render thread, before the first world surface of a scene view; `mainWorld`: the one that was announced.
extern "C" void Sa12WorldBegins(bool mainWorld)
{
    sa12::ApiLock lock;
    sa12::s_dev.worldBegan = true;
    if (mainWorld) sa12::s_dev.BeginMainView();
}
// Any thread: the captures refused so far because the scene's depth was no longer its own, and because a script had drawn into it.
extern "C" void Sa12OccluderRefusals(uint64_t* sceneEnded, uint64_t* foreignDepth)
{
    *sceneEnded = sa12::s_dev.capturesAfterScene.load(std::memory_order_relaxed);
    *foreignDepth = sa12::s_dev.capturesOverForeignDepth.load(std::memory_order_relaxed);
}
// Render thread, where a scene view's world ends (the studio services' mark): the depth drawn so far into the scene's targets
// captured as the occluders of scene view `sceneView` of game frame `frame`, drawn with `view` and `projection` (the game's,
// Direct3D layout). Nothing when the scene's depth cannot be read, or holds more than the world.
extern "C" void Sa12CaptureOccluderDepth(const float view[16], const float projection[16], uint64_t frame, uint32_t sceneView)
{
    using namespace sa12;
    ApiLock lock;
    Device& d = s_dev;
    if (InRun() || !d.render.occlusion || !d.frame.dev) return;
    if (s_api.rtColor != SHADER_RENDERTARGET_BACKBUFFER || s_api.rtDepth != SHADER_RENDERTARGET_DEPTHBUFFER) return;
    // The 3D skybox's view: the main view's capture follows in the same frame and takes its place, and tests no prop of the skybox.
    if (IsSkyboxProjection(projection[10], projection[14], projection[11])) return;
    // A scaled or multisampled scene has given its picture away when it ended; a view drawn after that has another depth buffer.
    if (d.sceneFinished && (d.render.quality.Scales() || IsMultisampled(d.render.quality.aa))) { d.capturesAfterScene.fetch_add(1, std::memory_order_relaxed); return; }
    if (d.foreignDepth) { d.capturesOverForeignDepth.fetch_add(1, std::memory_order_relaxed); return; }
    OccluderDepth::Source source{};
    if (d.render.msaa.Active()) source = { d.render.msaa.Depth(), d.frame.DepthReadFormat(), d.render.msaa.Samples() };
    else if (d.frame.scaled)
    {
        d.render.ShareDepth(SceneScaler::Holder::Scene);
        source = { d.frame.scaled->depth.Get(), d.frame.DepthReadFormat(), 1 };
    }
    else if (d.frame.depthReadable) source = { d.frame.depth.Get(), d.frame.DepthReadFormat(), 1 };
    else return;
    d.render.ReleaseHeld();
    d.frame.Mark(GpuPass::Occluders);
    {
        const SceneSize sceneSize(d.frame);
        d.render.occluders.Capture(d.frame, d.render.retire, source, view, projection, frame, sceneView);
    }
    d.render.generation = ~0ull;    // the next draw sets its own root signature, heaps and targets again
    if (!d.render.occluders.Error().empty())
    {
        Say("shaderapi12: %s; occluded props are off", d.render.occluders.Error().c_str());
        d.render.occlusion = false;
        g_occlusion = false;
    }
}
// The captures recorded so far, and those of them over the multisampled scene (the tests' view).
extern "C" void Sa12OccluderStats(uint64_t* recorded, uint64_t* fromSamples)
{
    sa12::ApiLock lock;
    *recorded = sa12::s_dev.render.occluders.recorded;
    *fromSamples = sa12::s_dev.render.occluders.fromSamples;
}
// Game thread: the newest capture the GPU finished, or false before the first. Its texels stay valid until the next call.
extern "C" bool Sa12TakeOccluderDepth(occlusion::Capture* out)
{
    const occlusion::Capture* c = sa12::s_dev.render.occluders.Take();
    if (!c) return false;
    *out = *c;
    return true;
}
// The draws that follow are static props' model passes (sr's draw requests, through the studio services), which may be drawn
// grouped; off after each prop's. Called on the thread that draws them: a parallel run's worker marks its own renderer.
extern "C" void Sa12GroupDraws(bool on)
{
    using namespace sa12;
    if (InRun())
    {
        if (t_run->render) t_run->render->grouping = on;    // the replaying render thread draws nothing
        return;
    }
    s_dev.render.grouping = on;
}
// The GPU time per pass so far (gpu_passes.h), and which frames it is taken on (the tests' view).
extern "C" uint64_t Sa12GpuPassTotals(sa12::GpuPassTotals* out)
{
    sa12::ApiLock lock;
    *out = sa12::s_dev.frame.timer.totals;
    return sa12::s_dev.frame.gpuFrequency;
}
// The GPU time of the frames finished so far, sampled or not, and their number.
extern "C" void Sa12GpuTime(uint64_t* ticks, uint64_t* frames)
{
    sa12::ApiLock lock;
    *ticks = sa12::s_dev.frame.gpuTicks.load(std::memory_order_relaxed);
    *frames = sa12::s_dev.frame.gpuFrames.load(std::memory_order_acquire);
}
extern "C" void Sa12SampleGpuPasses(uint32_t passesEvery, uint32_t shadingEvery)
{
    sa12::ApiLock lock;
    sa12::s_dev.frame.timer.passesEvery = passesEvery;
    sa12::s_dev.frame.timer.shadingEvery = shadingEvery;
}
// Instanced props so far: static-prop draws held for grouping, the instanced draws made of them and the instances those drew.
extern "C" void Sa12InstancingStats(uint64_t* held, uint64_t* instancedDraws, uint64_t* instances)
{
    const sa12::Renderer& r = sa12::s_dev.render;
    *held = r.heldIn; *instancedDraws = r.instancedOut; *instances = r.instancesDrawn;
}
// Why held draws were drawn alone, over the sampled frames so far (group_tally.h), and which frames are sampled (the tests' view).
extern "C" void Sa12GroupTotals(sa12::GroupTotals* out)
{
    sa12::ApiLock lock;
    *out = sa12::s_dev.render.groupTally.totals;
}
extern "C" void Sa12SampleGroups(uint32_t every)
{
    sa12::ApiLock lock;
    sa12::s_dev.render.groupTally.every = every;
}
// gfx_far_impostors (docs/impostors.md): far static props drawn as pictures of themselves. Applied to the device made next and the
// current one.
extern "C" void Sa12SetFarImpostors(bool on)
{
    sa12::ApiLock lock;
    sa12::g_farImpostors = on;
    sa12::s_dev.render.farImpostors = on;
}
// Any thread: whether pictures can be taken and drawn.
extern "C" bool Sa12FarImpostorsReady() { return sa12::g_farImpostors && sa12::s_dev.render.impostors.Ready(); }
// Any thread: what became of the last picture taken into a tile (impostor::Picture's stamp, with FailedBit when it was not taken).
extern "C" uint32_t Sa12FarImpostorResult(uint32_t tile) { return sa12::s_dev.render.impostors.Result(tile); }
// Around a static prop's model pass, on the thread that draws it: the prop's draws are to be taken as a picture as well.
extern "C" void Sa12FarImpostorBegin(const impostor::Capture* capture)
{
    using namespace sa12;
    if (InRun() && t_run->replay) return;       // draws nothing
    const ShaderApi& api = InRun() ? *t_run->api : s_api;
    if (api.rtColor != SHADER_RENDERTARGET_BACKBUFFER || api.rtDepth != SHADER_RENDERTARGET_DEPTHBUFFER) return;
    api.R().impostorShots.Begin(*capture);
}
extern "C" void Sa12FarImpostorEnd(uint32_t meshDraws)
{
    using namespace sa12;
    if (InRun() && t_run->replay) return;
    const ShaderApi& api = InRun() ? *t_run->api : s_api;
    api.R().impostorShots.End(api.SceneCamera(api.xf.Top(Transforms::View), api.xf.Top(Transforms::Projection)), api.toneScale[0], meshDraws);
}
// Render thread: the pictures marked so far are taken, and `count` pictures are drawn into the scene as `view` and `projection`
// (the game's, Direct3D layout) see them.
extern "C" void Sa12DrawFarImpostors(const float view[16], const float projection[16], const impostor::Picture* pictures, uint32_t count)
{
    using namespace sa12;
    ApiLock lock;
    if (InRun() || !s_dev.frame.dev) return;
    Renderer& r = s_dev.render;
    r.ReleaseHeld();
    if (s_api.rtColor != SHADER_RENDERTARGET_BACKBUFFER || s_api.rtDepth != SHADER_RENDERTARGET_DEPTHBUFFER) { r.AbandonImpostorShots(); return; }
    if (count && s_dev.SceneScaleUndecided()) s_dev.DecideSceneScale();    // the pictures may be the first of the scene
    s_api.ApplySceneJitter();
    s_api.UpdateTargets();
    M4 v, p;
    memcpy(v.F(), view, sizeof v);
    memcpy(p.F(), projection, sizeof p);
    r.DrawImpostors(s_api.targets, s_api.SceneCamera(v, p), s_api.toneScale[0], pictures, count);
}
// Pictures taken, failed and drawn so far, and the calls that drew them.
extern "C" void Sa12FarImpostorStats(uint64_t* taken, uint64_t* failed, uint64_t* drawn, uint64_t* batches)
{
    sa12::ApiLock lock;
    const sa12::ImpostorAtlas& a = sa12::s_dev.render.impostors;
    *taken = a.taken; *failed = a.failed; *drawn = a.drawn; *batches = a.batches;
}
// The image-quality switches (gfx_aa, gfx_mip_bias, gfx_shadow_res, gfx_ssao, gfx_soft_shadows,
// gfx_hdr_tonemap, gfx_reversed_z); applied to the device made next and the current one. The depth buffer is made
// readable for gfx_ssao when the swap chain's buffers are made, so that switch reaches the buffer at the next mode change.
// gfx_reversed_z is the depth convention of every buffer, pipeline and projection of a device, so it is read when the device is made.
// gfx_aa chooses SMAA (on) or no anti-aliasing (off) when its value changes, from the next frame on; a method chosen
// through Sa12SetAaMethod stays while gfx_aa keeps its value.
extern "C" void Sa12SetImageQuality(bool antiAlias, bool mipBias, bool shadowRes, bool ssao, bool softShadows, bool hdrTonemap, bool reversedZ)
{
    using sa12::AaMethod;
    sa12::ApiLock lock;
    static int lastAntiAlias = -1;
    const bool aaChanged = lastAntiAlias != int(antiAlias);
    lastAntiAlias = int(antiAlias);
    const AaMethod chosen = aaChanged ? (antiAlias ? AaMethod::Smaa : AaMethod::None) : sa12::g_quality.aa;
    sa12::Device& d = sa12::s_dev;
    const AaMethod current = d.render.quality.aa;
    sa12::g_quality = { chosen, mipBias, shadowRes, ssao, softShadows, hdrTonemap, reversedZ, sa12::g_quality.renderScale, sa12::g_quality.frameGeneration };
    // a temporal method keeps reading the depth buffer while it runs
    d.frame.wantReadableDepth = sa12::g_quality.ReadsDepth() || sa12::IsTemporal(current) || d.render.occlusion;
    d.render.quality = sa12::g_quality;
    d.render.quality.aa = current;                   // the method changes between frames (Device::UseAaMethod)
    if (aaChanged && d.frame.dev) d.aaRequest = int(chosen);
    d.render.samplerGeneration++;                    // each texture makes its sampler again
    sa12::s_api.SamplerSettingsChanged();
}
// gfx_render_scale (render_scale.h): per cent of the back buffer's width and height the scene is drawn at, 50 to 100 (off; so is
// 0, a file without the option). Taken by the next frame's scene, once the depth buffer is readable and the passes are made.
extern "C" void Sa12SetRenderScale(int percent)
{
    sa12::ApiLock lock;
    sa12::Device& d = sa12::s_dev;
    const int scale = percent <= 0 ? sa12::RenderScaleOff : (std::min)((std::max)(percent, sa12::RenderScaleMin), sa12::RenderScaleOff);
    if (scale == sa12::g_quality.renderScale) return;
    sa12::g_quality.renderScale = d.render.quality.renderScale = scale;
    d.frame.wantReadableDepth = d.render.quality.ReadsDepth() || d.render.occlusion;
    if (d.frame.dev && d.frame.wantReadableDepth && !d.frame.depthReadable) d.frame.RemakeDepth();
    d.render.samplerGeneration++;                    // the mip choice (texture.h)
    sa12::s_api.SamplerSettingsChanged();
}
extern "C" int Sa12GetRenderScale() { return sa12::g_quality.renderScale; }
// The tests' view: scenes drawn small so far, the depth passes between the two depth buffers, and the size of the small scene now
// being drawn (0 when the frame's scene is drawn at full size, or has ended).
extern "C" void Sa12RenderScaleStats(uint64_t* scenes, uint64_t* depthPasses, uint32_t* width, uint32_t* height)
{
    sa12::ApiLock lock;
    const sa12::Device& d = sa12::s_dev;
    *scenes = d.render.scaler.scenes; *depthPasses = d.render.scaler.depthPasses;
    *width = d.frame.scaled ? d.frame.scaled->width : 0; *height = d.frame.scaled ? d.frame.scaled->height : 0;
}
// ---- generated frames (gfx_frame_generation; frame_generation_api.h), any thread. Set before the device is made, the window gets AMD's
// swap chain and the option switches generation on it, between frames (Device::TendGeneration).
extern "C" void Sa12SetFrameGeneration(bool on)
{
    sa12::ApiLock lock;
    if (sa12::g_frameGeneration.exchange(on) == on || !on) return;
    if (sa12::s_dev.frame.dev && !sa12::s_dev.frame.frameGen.Chain()) sa12::Say("shaderapi12: generated frames: after a restart of the game");
}
extern "C" void Sa12FrameGenerationState(G64FrameGenerationState* out)
{
    const sa12::FrameGeneration& g = sa12::s_dev.frame.frameGen;
    *out = {};
    out->available = g.available; out->chosen = sa12::g_frameGeneration; out->chain = g.chained; out->running = g.running;
    out->generated = g.generated;
    if (out->chain)
    {
        out->refreshHz = g.refreshHz; out->reason = g.reason;
        return;
    }
    const HWND window = sa12::s_dev.wnd;
    out->refreshHz = window ? sa12::FrameGeneration::RefreshHzOf(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST)) : 0;
    out->reason = !out->chosen ? "switched off" : !out->available ? "AMD's runtime cannot be used here" : "takes effect after a restart of the game";
}
extern "C" uint64_t Sa12FrameGenerationCapNanoseconds() { return sa12::s_dev.frame.frameGen.capNanoseconds.load(std::memory_order_relaxed); }
// Offline tests: another module file, and a display and frame time in place of the real ones (refreshHz 0: the real ones again).
extern "C" void Sa12UseFrameGenerationFile(const wchar_t* path) { sa12::s_dev.frame.frameGen.UseFile(path); }
extern "C" void Sa12FrameGenerationTestDisplay(uint32_t refreshHz, bool inFront, uint64_t frameNs)
{
    sa12::ApiLock lock;
    sa12::s_dev.frame.frameGen.SetTestDisplay({ refreshHz, inFront, frameNs });
}
// The tests' view: the pictures of the scene's motion made so far.
extern "C" uint64_t Sa12SceneMotions() { sa12::ApiLock lock; return sa12::s_dev.render.motion.passes; }
// HDR output (gfx_hdr_output; hdr_output.h), also for the settings screen. Supported: Windows has HDR on for the monitor
// the game's window is on (read once a device exists, and again when the window moves or the displays change). Enabled:
// the output is HDR10 now. The switch and the interface's brightness (paper white, 80 to 1000 nits, 200 by default) take
// effect at the next frame; the switch costs one frame's wait and a ResizeBuffers.
extern "C" bool Sa12HdrSupported() { return sa12::s_dev.frame.hdr.supported.load(); }
extern "C" bool Sa12HdrEnabled() { return sa12::s_dev.frame.hdr.active.load(); }
extern "C" void Sa12SetHdr(bool on) { sa12::s_dev.frame.hdr.wanted.store(on); }
extern "C" void Sa12SetHdrPaperWhite(float nits) { sa12::s_dev.frame.hdr.SetPaperWhite(nits); }

// ---- the anti-aliasing methods (quality.h), for the game's settings: numbered from 0 as AaMethod; the cost is
// what the method takes on the graphics card, 0 light to 3 very heavy. A method set while the game runs is taken
// at the start of the next frame.
extern "C" int Sa12AaMethodCount() { return int(sa12::AaMethod::Count); }
extern "C" const char* Sa12AaMethodName(int method)
{
    return method >= 0 && method < int(sa12::AaMethod::Count) ? sa12::InfoOf(sa12::AaMethod(method)).name : "";
}
extern "C" int Sa12AaMethodCost(int method)
{
    return method >= 0 && method < int(sa12::AaMethod::Count) ? sa12::InfoOf(sa12::AaMethod(method)).cost : 0;
}
// Before the device is made every method counts as available: the options are read then, and the device checks the one chosen.
// So does the method of a module that is still starting (aa_module.h), which takes seconds: chosen then, its frames are TAA's until
// it runs, and SMAA's when it turns out to be refused. From then on it is not available.
extern "C" bool Sa12AaMethodAvailable(int method)
{
    if (method < 0 || method >= int(sa12::AaMethod::Count)) return false;
    sa12::ApiLock lock;
    return !sa12::s_dev.frame.dev || sa12::s_dev.AaAvailable(sa12::AaMethod(method));
}
extern "C" void Sa12SetAaMethod(int method)
{
    if (method < 0 || method >= int(sa12::AaMethod::Count)) return;
    sa12::ApiLock lock;
    sa12::Device& d = sa12::s_dev;
    if (d.frame.dev && !d.AaAvailable(sa12::AaMethod(method)))
    {
        sa12::Say("shaderapi12: anti-aliasing %s is not available on this device", sa12::InfoOf(sa12::AaMethod(method)).name);
        return;
    }
    sa12::g_quality.aa = sa12::AaMethod(method);
    if (d.frame.dev) d.aaRequest = method;
}
// The tests' view: the passes of the methods so far and the sample counts the device has (bit n: n samples).
extern "C" void Sa12AaStats(uint64_t* multisampleResolves, uint64_t* temporalPasses, uint64_t* temporalResets, uint64_t* sharpenPasses, uint32_t* sampleCounts)
{
    sa12::ApiLock lock;
    const sa12::Renderer& r = sa12::s_dev.render;
    *multisampleResolves = r.msaa.resolves; *temporalPasses = r.taa.passes; *temporalResets = r.taa.resets;
    *sharpenPasses = r.sharpener.passes; *sampleCounts = sa12::s_dev.sampleCounts;
}
// The tests' view: the frames the method's module itself resolved so far (the temporal passes count TAA's too, which stands in for it).
extern "C" uint64_t Sa12AaModulePasses(int method)
{
    sa12::ApiLock lock;
    const sa12::AaModuleRuntime* module = sa12::s_dev.render.AaModuleOf(sa12::AaMethod(method));
    return module ? module->passes : 0;
}
// The tests' view: whether the method's module is still starting, and another module file in place of its own for the device made next.
extern "C" bool Sa12AaModuleStarting(int method)
{
    sa12::ApiLock lock;
    const sa12::AaModuleRuntime* module = sa12::s_dev.render.AaModuleOf(sa12::AaMethod(method));
    return module && module->Starting();
}
extern "C" void Sa12UseAaModuleFile(int method, const wchar_t* file)
{
    sa12::ApiLock lock;
    if (sa12::AaModuleRuntime* module = sa12::s_dev.render.AaModuleOf(sa12::AaMethod(method))) module->UseFile(file);
}
// The method the frames are drawn with; a method set and not yet taken is reported as set.
extern "C" int Sa12GetAaMethod()
{
    sa12::ApiLock lock;
    const int asked = sa12::s_dev.aaRequest.load();
    if (asked != sa12::Device::NoAaRequest) return asked;
    return int(sa12::s_dev.frame.dev ? sa12::s_dev.render.quality.aa : sa12::g_quality.aa);
}
// The tests' view of the image-quality options: the sampler a texture gets (false: no such texture) ...
extern "C" bool Sa12SamplerOf(ShaderAPITextureHandle_t h, D3D12_SAMPLER_DESC* out)
{
    sa12::Texture* t = sa12::s_dev.tex.Get(h);
    if (!t) return false;
    *out = sa12::s_api.StageSampler(0, t);
    return true;
}
// ... the edge smoothing's frames and whether it made its pipelines, smoothing the back buffer at once ...
extern "C" void Sa12SmoothingStats(uint64_t* passes, bool* made) { *passes = sa12::s_dev.render.smoother.passes; *made = sa12::s_dev.render.smoother.Made(); }
extern "C" bool Sa12SmoothBackBuffer()
{
    sa12::ApiLock lock;
    sa12::s_dev.render.smoother.MakePassesNow(sa12::s_dev.frame.dev.Get());
    bool done = sa12::s_dev.render.SmoothBackBuffer();
    if (!done) sa12::Say("shaderapi12: %s", sa12::s_dev.render.smoother.Error().c_str());
    return done;
}
// ... the scene passes' frames and whether the depth buffer can be read by a shader ...
extern "C" void Sa12SceneEffectStats(uint64_t* occlusionPasses, uint64_t* tonemapPasses, bool* depthReadable, bool* sceneHdr)
{
    *occlusionPasses = sa12::s_dev.render.ssao.passes; *tonemapPasses = sa12::s_dev.render.tonemapper.passes;
    *depthReadable = sa12::s_dev.frame.depthReadable; *sceneHdr = sa12::s_dev.sceneHdr;
}
// ... ambient occlusion over the back buffer from a depth the test gives (back buffer sized, stock depth values
// of the projection m00, m11, m22, m32, m23, which a reversed device gets as 1 minus them; null: the depth of the last call again) ...
extern "C" bool Sa12RunOcclusion(const float* depth, int w, int h, const float projection[5])
{
    static sa12::ComPtr<ID3D12Resource> texture;
    sa12::ApiLock lock;
    sa12::Device& d = sa12::s_dev;
    if (UINT(w) != d.frame.width || UINT(h) != d.frame.height) return false;
    ID3D12Device* dev = d.frame.dev.Get();
    ID3D12GraphicsCommandList* l = d.frame.List();
    if (depth)
    {
        D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT }, uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC td{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, UINT64(w), UINT(h), 1, 1, DXGI_FORMAT_R32_FLOAT, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE };
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT rows = 0; UINT64 rowBytes = 0, total = 0;
        dev->GetCopyableFootprints(&td, 0, 1, 0, &footprint, &rows, &rowBytes, &total);
        D3D12_RESOURCE_DESC bd{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
        sa12::ComPtr<ID3D12Resource> fresh, staging;
        if (FAILED(dev->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&fresh))) ||
            FAILED(dev->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging))))
            return false;
        uint8_t* mapped = nullptr;
        if (FAILED(staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return false;
        for (int y = 0; y < h; y++)
        {
            float* row = reinterpret_cast<float*>(mapped + size_t(y) * footprint.Footprint.RowPitch);
            for (int x = 0; x < w; x++) row[x] = sa12::ToBufferDepth(depth[size_t(y) * w + x], d.frame.reversedDepth);   // the test gives stock depths
        }
        staging->Unmap(0, nullptr);
        D3D12_TEXTURE_COPY_LOCATION dst{ fresh.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }, src{ staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        dst.SubresourceIndex = 0; src.PlacedFootprint = footprint;
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        sa12::Transition(l, { { fresh.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE } });
        d.render.retire.Add(std::move(texture), d.frame.Pending()); d.render.retire.Add(std::move(staging), d.frame.Pending());
        texture = std::move(fresh);
    }
    if (!texture) return false;
    const sa12::SceneProjection view{ projection[0], projection[1], projection[2], projection[3], projection[4] };
    constexpr float EngineViewModelDepth = 0.1f;     // viewrender.cpp's DepthRange(0, 0.1)
    d.render.ssao.MakePassesNow(dev);
    const bool done = d.render.ssao.Apply(d.frame, d.render.retire, view, { texture.Get(), DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE },
                                          EngineViewModelDepth, d.frame.reversedDepth);
    d.render.generation = ~0ull;
    if (!done) sa12::Say("shaderapi12: %s", d.render.ssao.Error().c_str());
    return done;
}
// ... the HDR curve over the back buffer ...
extern "C" bool Sa12RunTonemap()
{
    sa12::ApiLock lock;
    sa12::s_dev.render.tonemapper.MakePassesNow(sa12::s_dev.frame.dev.Get());
    const bool done = sa12::s_dev.render.tonemapper.Apply(sa12::s_dev.frame, sa12::s_dev.render.retire);
    sa12::s_dev.render.generation = ~0ull;
    if (!done) sa12::Say("shaderapi12: %s", sa12::s_dev.render.tonemapper.Error().c_str());
    return done;
}
// ... the HDR output (hdr_output.h): a monitor to take in place of the real one (kind -1: the real one again, 0: one
// without Windows HDR, 1: one with it and that peak luminance) ...
extern "C" void Sa12HdrTestDisplay(int kind, float peakNits)
{
    sa12::ApiLock lock;
    sa12::hdr::Display d;
    d.hdr = kind == 1; d.peakNits = peakNits; d.fullFrameNits = peakNits; d.minNits = 0.05f;
    sa12::s_dev.frame.hdr.SetTestDisplay(kind < 0 ? nullptr : &d);
}
// ... the swap chain's format and colour space, and the scenes copied for the output pass ...
extern "C" void Sa12HdrState(DXGI_FORMAT* swapFormat, DXGI_COLOR_SPACE_TYPE* colourSpace, uint64_t* scenesCaptured)
{
    sa12::ApiLock lock;
    const sa12::Frame& f = sa12::s_dev.frame;
    DXGI_SWAP_CHAIN_DESC1 sd{};
    *swapFormat = f.swap && SUCCEEDED(f.swap->GetDesc1(&sd)) ? sd.Format : DXGI_FORMAT_UNKNOWN;
    *colourSpace = f.hdr.colourSpace; *scenesCaptured = f.hdr.scenesCaptured;
}
// ... the back buffer copied as the finished scene ...
extern "C" bool Sa12HdrCaptureScene()
{
    sa12::ApiLock lock;
    if (!sa12::s_dev.frame.hdr.Active()) return false;
    sa12::s_dev.frame.CaptureScene();
    return true;
}
// ... and the output pass run into a texture of the swap chain's format, its pixels read back (back buffer sized).
extern "C" bool Sa12HdrCompose(uint32_t* pixels)
{
    sa12::ApiLock lock;
    sa12::Device& d = sa12::s_dev;
    sa12::Frame& f = d.frame;
    if (!f.hdr.Active()) return false;
    ID3D12Device* dev = f.dev.Get();
    D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, f.width, f.height, 1, 1, sa12::HdrOutput::SwapFormat, { 1, 0 },
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
    sa12::ComPtr<ID3D12Resource> target;
    sa12::ComPtr<ID3D12DescriptorHeap> rtvHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PRESENT, nullptr, IID_PPV_ARGS(&target))) ||
        FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap))))
        return false;
    dev->CreateRenderTargetView(target.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
    const UINT pitch = UINT(sa12::Stream::Align(uint64_t(f.width) * 4, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
    sa12::ComPtr<ID3D12Resource> readback = d.render.Readback(uint64_t(pitch) * f.height);
    if (!readback) return false;
    ID3D12GraphicsCommandList* l = f.List();
    f.BackTo(sa12::HdrOutput::CanvasIdleState);
    f.hdr.Compose(l, target.Get(), rtvHeap->GetCPUDescriptorHandleForHeapStart(), f.hdr.Constants());
    sa12::Transition(l, { { target.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE } });
    D3D12_TEXTURE_COPY_LOCATION to{ readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, from{ target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    to.PlacedFootprint.Footprint = { sa12::HdrOutput::SwapFormat, f.width, f.height, 1, pitch };
    l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    d.render.generation = ~0ull;
    f.Flush(sa12::Frame::ForReadPixels);
    uint8_t* mapped = nullptr;
    D3D12_RANGE all{ 0, SIZE_T(pitch) * f.height };
    if (FAILED(readback->Map(0, &all, reinterpret_cast<void**>(&mapped)))) return false;
    for (UINT y = 0; y < f.height; y++) memcpy(pixels + size_t(y) * f.width, mapped + size_t(y) * pitch, size_t(f.width) * 4);
    readback->Unmap(0, nullptr);
    return true;
}
// ... what a projection (row-major, 16 floats) says about a draw (0 scene, 1 other, 2 interface) ...
extern "C" int Sa12ClassifyProjection(const float m[16]) { return int(sa12::ClassifyProjection(reinterpret_cast<const float (*)[4]>(m))); }
// ... and the shadow map size raised in a ConVar.
extern "C" bool Sa12RaiseConVar(void* conVar, int size) { return sa12::RaiseConVarInt(conVar, size); }
// shaderapi_warmup, for the device made next. dir: where its files go (tests), null for the shader cache folder.
extern "C" void Sa12SetWarmup(bool on, const wchar_t* dir) { sa12::g_warmup = on; sa12::g_warmupDir = dir ? dir : L""; }
// The tests' view: the engine state to report (EngineState::State, -1: the engine's own), the map and the wait's cap ...
extern "C" void Sa12WarmTest(int state, const char* map, int capMs)
{
    strncpy_s(sa12::s_warm.engine.testMap, map, _TRUNCATE);
    sa12::s_warm.engine.testState = state; sa12::s_warm.capMs = capMs;
}
// ... the numbers ...
struct Sa12WarmNumbers { uint64_t made, loaded, shared, failed, urgent, makeUs, loadUs, outstanding, recorded, waits, left, skipped, onDraw, rejected; double waitMs, worstFrameMs; };
extern "C" void Sa12WarmStats(Sa12WarmNumbers* o)
{
    auto& w = sa12::s_warm; auto& r = sa12::s_dev.render;
    *o = { w.count.made, w.count.loaded, w.count.shared, w.count.failed, w.count.urgent, w.count.makeUs, w.count.loadUs, w.Outstanding(), w.RecordCount(),
           w.last.waits, w.last.left, r.pipelineWaits, r.psoMade, w.library.rejected, w.last.ms, r.pipelineWaitWorstMs };
}
// ... and the checks of the engine's methods and of file contents.
extern "C" const char* Sa12EngineMethods(void* const* vt) { return sa12::EngineState::CheckMethods(vt); }
extern "C" uint64_t Sa12Hash(const void* p, size_t n) { return sa12::Renderer::HashBytes(p, n); }
// The self-test's constant check: each draw's constant buffers compared with the register file.
extern "C" void Sa12ConstantCheck(bool on, uint64_t* checked, uint64_t* bad, uint64_t* uploads, uint64_t* reused)
{
    auto& r = sa12::s_dev.render;
    r.verifyConstants = on;
    if (checked) *checked = r.verifyChecked;
    if (bad) *bad = r.verifyBad;
    if (uploads) *uploads = r.cbUploads;
    if (reused) *reused = r.cbReused;
}

// The fence the last retired buffer waits for, and the one the frame being recorded signals.
extern "C" void Sa12RetireFences(uint64_t* newest, uint64_t* pending) { *newest = sa12::s_dev.render.retire.Newest(); *pending = sa12::s_dev.frame.Pending(); }
// Lists submitted within frames by cause (Frame::Cause: query, ReadPixels, lock, uploads, mode), and the time waited in them.
extern "C" double Sa12Submits(uint64_t out[5])
{
    auto& f = sa12::s_dev.frame;
    static_assert(sa12::Frame::Causes == 5, "the tests read five");
    memcpy(out, f.submits, sizeof f.submits);
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    return double(f.submitWaitTicks) * 1000.0 / double(fq.QuadPart);
}
// Shared texture heaps: heaps, their bytes, bytes used, textures, heaps made, made ahead, released.
extern "C" void Sa12TextureHeaps(uint64_t out[7])
{
    static_assert(sizeof(sa12::TextureHeaps::Numbers) == 7 * sizeof(uint64_t), "the tests read seven");
    memcpy(out, &sa12::s_dev.render.heaps.Count(), 7 * sizeof(uint64_t));
}
// Offline test: the shared buffers of static meshes (MeshHeap::Numbers).
extern "C" void Sa12MeshHeap(uint64_t out[5])
{
    static_assert(sizeof(sa12::MeshHeap::Numbers) == 5 * sizeof(uint64_t), "the tests read five");
    memcpy(out, &sa12::s_dev.render.meshHeap.Count(), 5 * sizeof(uint64_t));
}
// Offline test: the device is removed, as after a hang of the card.
extern "C" void Sa12LoseDevice()
{
    ComPtr<ID3D12Device5> d;
    if (sa12::s_dev.frame.dev && SUCCEEDED(sa12::s_dev.frame.dev.As(&d))) d->RemoveDevice();
}
// The depth bias a draw of this snapshot gets with a depth buffer of this format (tests).
extern "C" void Sa12PolygonOffset(StateSnapshot_t snapshot, int depthFormat, int* bias, float* slope)
{
    sa12::Snapshot eff = sa12::s_snapshots.Get(snapshot);
    sa12::s_api.ApplyDynamicState(eff);
    *bias = 0; *slope = 0;
    sa12::Renderer::PolygonOffset(eff, DXGI_FORMAT(depthFormat), *bias, *slope);
}
// The depth convention of the device and the depth state of a pipeline made from a snapshot for a depth buffer of this format
// (D3D12_COMPARISON_FUNC, bias, slope): the format of the frame's depth buffer and whether its values are reversed.
extern "C" void Sa12DepthConvention(bool* reversed, int* frameDepthFormat)
{
    *reversed = sa12::s_dev.frame.reversedDepth;
    *frameDepthFormat = sa12::s_dev.frame.depth ? int(sa12::s_dev.frame.depth->GetDesc().Format) : 0;
}
extern "C" void Sa12DepthState(StateSnapshot_t snapshot, int depthFormat, int* depthFunc, bool* depthEnable, int* bias, float* slope)
{
    sa12::Snapshot eff = sa12::s_snapshots.Get(snapshot);
    sa12::s_api.ApplyDynamicState(eff);
    sa12::Compiled vs;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    const DXGI_FORMAT rtf[1] = { DXGI_FORMAT_B8G8R8A8_UNORM };
    sa12::Renderer::Describe(d, nullptr, eff, &vs, nullptr, nullptr, 0, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, false, rtf, 1, DXGI_FORMAT(depthFormat));
    *depthFunc = int(d.DepthStencilState.DepthFunc); *depthEnable = d.DepthStencilState.DepthEnable != FALSE;
    *bias = d.RasterizerState.DepthBias; *slope = d.RasterizerState.SlopeScaledDepthBias;
}
extern "C" int Sa12LoopCount(int reg) { return sa12::s_api.consts.vsInt[reg][0]; }
extern "C" uint64_t Sa12ConstantBytes() { return sa12::s_dev.render.prof.cbBytes; }
// Draw counters, for the log and the tests.
extern "C" sa12::ShaderManager* Sa12Shaders() { return &sa12::s_shaders; }   // the self-test's view
extern "C" void Sa12DrawStats(uint64_t* draws, uint64_t* pipelines, uint64_t* skipped, const char** lastError)
{
    auto& r = sa12::s_dev.render;
    *draws = r.draws; *pipelines = r.psoMade + r.pipelinesReady; *skipped = r.skipped; *lastError = r.lastError.c_str();
}

// Textures made by the texture library (sa12_import.h).
extern "C" ID3D12Device* Sa12Device() { return sa12::s_dev.frame.dev.Get(); }
extern "C" bool Sa12ReversedDepth() { return sa12::s_dev.frame.reversedDepth; }
extern "C" bool Sa12IntegerHdr() { return sa12::s_hw.GetHDRType() == HDR_TYPE_INTEGER; }
extern "C" intptr_t Sa12ImportTexture(ID3D12Resource* resource, const Sa12ImportInfo* info, Sa12ImportedViews* views)
{
    return sa12::s_dev.tex.Import(resource, *info, *views);
}
extern "C" bool Sa12RetargetTexture(intptr_t handle, ID3D12Resource* resource, Sa12ImportedViews* views)
{
    if (!sa12::s_dev.tex.Retarget(handle, resource, *views)) return false;
    sa12::s_api.texVersion++;
    return true;
}
extern "C" void Sa12SetImportedSampler(intptr_t handle, const Sa12ImportSampler* sampler)
{
    sa12::Texture* t = sa12::s_dev.tex.Get(handle);
    if (!t) return;
    sa12::Textures::SetImportedSampler(*t, *sampler);
    sa12::s_api.texVersion++;
}
extern "C" void Sa12ClearImportedTarget(intptr_t handle, const float rgba[4])
{
    sa12::Texture* t = sa12::s_dev.tex.Get(handle);
    if (t && t->imported && t->renderTarget && t->res) sa12::s_dev.tex.Clear(sa12::s_dev.frame.List(), *t, rgba);
}
extern "C" void Sa12ReleaseImportedTexture(intptr_t handle) { sa12::s_api.DeleteTexture(handle); }

// The stub counters, for the log and the self-test.
extern "C" uint64_t Sa12StubCalls() { return sa12::g_stubCalls.load(); }

// For the offline test: reads the installed dxsupport.cfg with the shader API's own reader.
extern "C" int Sa12TestDxSupport(const wchar_t* exeDir, int* groups, int* dx95, int* vendorGroups)
{
    auto cfg = sa12::LoadDxSupport(exeDir);
    if (!cfg) return 0;
    *groups = int(cfg->sub.size()); *dx95 = 0; *vendorGroups = 0;
    for (auto& g : cfg->sub)
    {
        if (g.Int("name", 0) == 95) *dx95 = int(g.sub.size());
        if (g.Hex("VendorID") >= 0 && g.Hex("MinDeviceID") >= 0) (*vendorGroups)++;
    }
    return 1;
}

// ---------------------------------------------------------------- audit (offline tests)
// Every interface method this API serves, checked at compile time: a method its class does not
// override still resolves to the generated stub, so &Class::Method names the stub's class.
// Sa12Audit reports those methods and returns their count (sa12_audit.inc, from gen_audit.py).
namespace sa12::audit
{
// The class that declares the member function with exactly signature Sig that &Class::Method names.
template <class Sig, class C> C* Owner(Sig C::*) { return nullptr; }
}
extern "C" int Sa12Audit(void (*report)(const char*))
{
    using namespace sa12;
    int missing = 0;
#define AUDIT(id, cls, label, method, ...) \
    if (!std::is_same_v<decltype(audit::Owner<__VA_ARGS__>(&cls::method)), cls*>) { missing++; if (report) report(label); }
#include "sa12_audit.inc"
#undef AUDIT
    return missing;
}
