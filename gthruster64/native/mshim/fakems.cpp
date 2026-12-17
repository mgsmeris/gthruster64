// A fake materialsystem.dll for the self test of the recording shim. It serves the interface names of the
// stock DLL with the right number of slots. Every typed slot of mstyped.inc has its real signature and
// derives its result and its out-parameters from a digest of the arguments it received; every other slot
// takes six integers. Each call is logged (code, digest of the arguments, result), so the test can call the
// fake directly and through the shim and compare.
#include "msfake.h"
#include "msslots.h"
#include "fsslots.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <utility>
#include <vector>
#include <windows.h>

namespace msc {
namespace {

std::mutex g_logLock;
std::vector<FakeLogEntry> g_log;

void logCall(uint16_t code, uint64_t digest, uint64_t result) {
    std::lock_guard<std::mutex> lock(g_logLock);
    g_log.push_back({ code, digest, result });
}

constexpr uint64_t kPrime = 1099511628211ull;
constexpr uint64_t kSalt = 0x9e3779b97f4a7c15ull;

constexpr uint64_t mix(uint64_t h, uint64_t x) { return (h ^ x) * kPrime + kSalt; }

uint64_t hashBytes(const void* p, size_t n) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ static_cast<const unsigned char*>(p)[i]) * kPrime;
    return h;
}

// ---- the named objects --------------------------------------------------------------------------------

const char* namedGetName(FakeNamed* self) { return self->name; }
int namedWidth(FakeNamed* self) { return self->width; }
int namedHeight(FakeNamed* self) { return self->height; }
void* const g_namedVtable[3] = { reinterpret_cast<void*>(&namedGetName), reinterpret_cast<void*>(&namedWidth),
                                 reinterpret_cast<void*>(&namedHeight) };
FakeNamed g_named[kFakeNamedCount] = {
    { g_namedVtable, "fake/material_a", 64, 32 }, { g_namedVtable, "fake/material_b", 128, 33 },
    { g_namedVtable, "fake/material_c", 256, 34 }, { g_namedVtable, "fake/material_d", 512, 35 },
};
const char* const g_strings[4] = { "alpha", "beta", "gamma", "delta" };
unsigned char g_blob[256];      // the target of results that are pointers to plain data

// ---- digest of the arguments, out-parameters and results -------------------------------------------------

template <class T> uint64_t argDigest(T v) {
    if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
        return uint64_t(int64_t(v));
    } else if constexpr (std::is_floating_point_v<T>) {
        double d = v;
        uint64_t bits;
        memcpy(&bits, &d, sizeof bits);
        return bits;
    } else if constexpr (std::is_same_v<T, const char*>) {
        return v ? hashBytes(v, strlen(v)) : 0;
    } else {
        using Target = std::remove_cv_t<std::remove_pointer_t<T>>;
        if constexpr (std::is_same_v<Target, int> || std::is_same_v<Target, unsigned> || std::is_same_v<Target, float>)
            return v ? hashBytes(v, sizeof(Target)) : 0;
        else if constexpr (IsBytes<Target>::value)
            return v ? hashBytes(v, sizeof(Target)) : 0;
        else
            return uint64_t(reinterpret_cast<uintptr_t>(v));
    }
}

// Fills the memory a non-const out-pointer refers to, from the digest.
template <class T> void fillOut(T v, uint64_t h) {
    if constexpr (std::is_pointer_v<T> && !std::is_const_v<std::remove_pointer_t<T>>) {
        using Target = std::remove_pointer_t<T>;
        if constexpr (std::is_same_v<Target, int> || std::is_same_v<Target, unsigned>) {
            if (v) *v = Target(h & 0x7fff);
        } else if constexpr (std::is_same_v<Target, float>) {
            if (v) *v = float(h & 0xff) + 0.25f;
        } else if constexpr (IsBytes<Target>::value) {
            if (v) for (size_t i = 0; i < sizeof v->b; ++i) v->b[i] = static_cast<unsigned char>((h >> ((i & 7) * 8)) ^ i);
        }
    }
}

template <class R> R makeResult(uint64_t h) {
    if constexpr (std::is_same_v<R, bool>) {
        return (h & 1) != 0;
    } else if constexpr (std::is_integral_v<R> || std::is_enum_v<R>) {
        return static_cast<R>(h & 0x7fff);
    } else if constexpr (std::is_floating_point_v<R>) {
        return static_cast<R>(h & 0xff) + R(0.5);
    } else if constexpr (std::is_same_v<R, const char*>) {
        return g_strings[h & 3];
    } else if constexpr (std::is_same_v<R, Mat*> || std::is_same_v<R, Tex*>) {
        return reinterpret_cast<R>(&g_named[h % kFakeNamedCount]);
    } else if constexpr (std::is_same_v<R, const MaterialConfig*> || std::is_same_v<R, const HardwareIdentifier*>) {
        return reinterpret_cast<R>(g_blob);
    } else {
        return reinterpret_cast<R>(uintptr_t(0x9000 + (h & 0xff) * 16));
    }
}

template <class R> uint64_t resultDigest(R r) {
    if constexpr (std::is_same_v<R, const char*>) return r ? hashBytes(r, strlen(r)) : 0;
    else return argDigest(r);
}

template <Iface I, int Slot, class Signature> struct Typed;

template <Iface I, int Slot, class R, class... A> struct Typed<I, Slot, R(A...)> {
    static R call(void*, A... a) {
        const uint16_t code = makeCode(I, Slot);
        uint64_t h = code;
        ((h = mix(h, argDigest(a))), ...);
        (fillOut(a, h), ...);
        if constexpr (std::is_void_v<R>) {
            logCall(code, h, 0);
        } else {
            const R r = makeResult<R>(h);
            logCall(code, h, resultDigest(r));
            return r;
        }
    }
};

// A slot that has no typed signature: six integers in, one out.
template <Iface I, int Slot> uint64_t untyped(void*, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    const uint16_t code = makeCode(I, Slot);
    uint64_t h = code;
    for (uint64_t x : { a, b, c, d, e, f }) h = mix(h, x);
    logCall(code, h, h);
    return h;
}

template <Iface I, size_t... Is> void fillUntyped(void** table, std::index_sequence<Is...>) {
    ((table[Is] = reinterpret_cast<void*>(&untyped<I, int(Is)>)), ...);
}

// ---- the hand-written slots ----------------------------------------------------------------------------------

struct Object { void* const* vptr; void* const* vptr2; };

void* g_msTable[147];
void* g_ctxTable[236];
void* g_hwcfgTable[78];
void* g_ccTable[29];
void* g_shsysTable[7];
void* g_shdllTable[6];
void* g_stubTable[148];
void* g_stubctxTable[200];
Object g_ms = { g_msTable }, g_ctx = { g_ctxTable }, g_hwcfg = { g_hwcfgTable }, g_cc = { g_ccTable },
       g_shsys = { g_shsysTable }, g_shdll = { g_shdllTable }, g_stub = { g_stubTable, g_stubctxTable };

using FactoryFn = void* (*)(const char*, int*);
FactoryFn g_factoryGiven;
void* g_factoryAnswer;
int g_factoryCode;

bool fakeConnect(void*, void* factory) {
    uint64_t h = mix(makeCode(IF_MS, msSlot("Connect")), argDigest(factory));
    g_factoryGiven = reinterpret_cast<FactoryFn>(factory);
    g_factoryAnswer = factory ? g_factoryGiven("FileSystem_Stdio", &g_factoryCode) : nullptr;
    logCall(makeCode(IF_MS, msSlot("Connect")), h, 1);
    return true;
}

void* fakeGetHardwareConfig(void*, const char* version, int* returnCode) {
    const uint16_t code = makeCode(IF_MS, msSlot("GetHardwareConfig"));
    if (returnCode) *returnCode = 0;
    logCall(code, mix(code, argDigest(version)), argDigest(static_cast<void*>(&g_hwcfg)));
    return &g_hwcfg;
}

void* fakeGetRenderContext(void*) {
    const uint16_t code = makeCode(IF_MS, msSlot("GetRenderContext"));
    logCall(code, code, argDigest(static_cast<void*>(&g_ctx)));
    return &g_ctx;
}

void fakeGetShaderFallback(void*, const char* shader, char* fallback, int length) {
    const uint16_t code = makeCode(IF_MS, msSlot("GetShaderFallback"));
    snprintf(fallback, size_t(length), "fallback_%s", shader);
    logCall(code, mix(mix(code, argDigest(shader)), uint64_t(length)), 0);
}

// A slot with floating point arguments in every position the thunk has to keep: the probe of the test.
double fakeFloatProbe(void*, double a, float b, int c, double d) {
    const uint16_t code = makeCode(IF_HWCFG, kFloatProbeSlot);
    const double result = a * b + c + d;
    logCall(code, code, argDigest(result));
    return result;
}

struct Tables {
    Tables() {
        fillUntyped<IF_MS>(g_msTable, std::make_index_sequence<147>());
        fillUntyped<IF_CTX>(g_ctxTable, std::make_index_sequence<236>());
        fillUntyped<IF_HWCFG>(g_hwcfgTable, std::make_index_sequence<78>());
        fillUntyped<IF_CC>(g_ccTable, std::make_index_sequence<29>());
        fillUntyped<IF_SHSYS>(g_shsysTable, std::make_index_sequence<7>());
        fillUntyped<IF_SHDLL>(g_shdllTable, std::make_index_sequence<6>());
        fillUntyped<IF_STUB>(g_stubTable, std::make_index_sequence<148>());
        fillUntyped<IF_STUBCTX>(g_stubctxTable, std::make_index_sequence<200>());

        g_msTable[msSlot("Connect")] = reinterpret_cast<void*>(&fakeConnect);
        g_msTable[msSlot("GetHardwareConfig")] = reinterpret_cast<void*>(&fakeGetHardwareConfig);
        g_msTable[msSlot("GetRenderContext")] = reinterpret_cast<void*>(&fakeGetRenderContext);
        g_msTable[msSlot("GetShaderFallback")] = reinterpret_cast<void*>(&fakeGetShaderFallback);
        g_msTable[msSlot("BeginFrame")] = reinterpret_cast<void*>(&Typed<IF_MS, msSlot("BeginFrame"), void(float)>::call);
        g_hwcfgTable[kFloatProbeSlot] = reinterpret_cast<void*>(&fakeFloatProbe);

#define TYPED(IFACE, NAME, ...) \
    (IFACE == IF_MS ? g_msTable : g_ctxTable)[IFACE == IF_MS ? msSlot(NAME) : ctxSlot(NAME)] = \
        reinterpret_cast<void*>(&Typed<IFACE, (IFACE == IF_MS ? msSlot(NAME) : ctxSlot(NAME)), __VA_ARGS__>::call);
#include "mstyped.inc"
#undef TYPED
    }
};
const Tables g_tables;

} // namespace
} // namespace msc

using namespace msc;

extern "C" {

__declspec(dllexport) void* cvar = nullptr;

__declspec(dllexport) void* CreateInterface(const char* name, int* returnCode) {
    struct Served { const char* name; void* object; };
    static const Served served[] = {
        { "VMaterialSystem080", &g_ms }, { "MaterialSystemHardwareConfig012", &g_hwcfg },
        { "VMaterialSystemStub001", &g_stub }, { "COLORCORRECTION_VERSION_1", &g_cc },
        { "ShaderSystem002", &g_shsys }, { "ShaderDLL004", &g_shdll },
    };
    for (const Served& s : served) {
        if (name && strcmp(name, s.name) == 0) {
            if (returnCode) *returnCode = 0;
            return s.object;
        }
    }
    if (returnCode) *returnCode = 1;
    return nullptr;
}

__declspec(dllexport) void fake_log_clear() {
    std::lock_guard<std::mutex> lock(g_logLock);
    g_log.clear();
}

__declspec(dllexport) size_t fake_log_count() {
    std::lock_guard<std::mutex> lock(g_logLock);
    return g_log.size();
}

__declspec(dllexport) bool fake_log_get(size_t index, FakeLogEntry* out) {
    std::lock_guard<std::mutex> lock(g_logLock);
    if (index >= g_log.size()) return false;
    *out = g_log[index];
    return true;
}

__declspec(dllexport) const FakeNamed* fake_named_at(int index) {
    return index >= 0 && index < kFakeNamedCount ? &g_named[index] : nullptr;
}

// What the fake's Connect saw: the factory it was given and what that factory answered for "FileSystem_Stdio".
__declspec(dllexport) void* fake_connect_factory() { return reinterpret_cast<void*>(g_factoryGiven); }
__declspec(dllexport) void* fake_connect_answer() { return g_factoryAnswer; }
__declspec(dllexport) int fake_connect_code() { return g_factoryCode; }

}
