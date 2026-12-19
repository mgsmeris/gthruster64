// Self test of the material system recording shim, and a dump of its traces.
//
//   msconform                     self test: the shim (msproxy.cpp, linked in) against the fake DLL (fakems.dll),
//                                 then end to end through materialsystem.dll beside this program
//   msconform --dump <trace>      prints a trace with slot names
//   msconform --stock <dll>       loads the stock materialsystem.dll in place and probes what runs without an engine
//   msconform --shim <dir>        end to end only, with <dir>\materialsystem.dll
//
// The self test calls every slot of every proxied interface twice, directly on the fake and through the
// shim, and checks that the fake saw the same arguments, that the result and the out-parameters are the
// same, and that the shim recorded the call with the fields mstrace.h documents.
#include "msfake.h"
#include "msproxy.h"
#include <cstdarg>
#include <psapi.h>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>
#include <tuple>
#include <vector>

using namespace msc;
using conform::Rec;
using conform::RecReader;
using conform::Trace;

namespace {

// ---- the checks -------------------------------------------------------------------------------------------------

constexpr int kMaxReportedFailures = 40;

struct Checks {
    int total = 0;
    int failed = 0;
    void expect(bool ok, const char* format, ...) {
        ++total;
        if (ok) return;
        if (++failed > kMaxReportedFailures) return;
        va_list args;
        va_start(args, format);
        printf("FAIL: ");
        vprintf(format, args);
        va_end(args);
        printf("\n");
    }
};

struct Fake {
    HMODULE module = nullptr;
    FakeLogClear clear = nullptr;
    FakeLogCount count = nullptr;
    FakeLogGet get = nullptr;
    Shim::CreateFn create = nullptr;
    void** cvarCell = nullptr;
    void* (*connectFactory)() = nullptr;
    void* (*connectAnswer)() = nullptr;
    int (*connectCode)() = nullptr;
};

// A KeyValues tree in the layout the shim reads (mstrace.h, namespace kv), and its name function.
//   "root" { "key1" "value"  "n" 42 }
unsigned char g_kvNodes[3][kv::kNodeBytes];
const char* const g_kvNames[3] = { "root", "key1", "n" };
const char* kvName(uint32_t symbol) { return symbol < 3 ? g_kvNames[symbol] : nullptr; }
void* g_kvNameCell = reinterpret_cast<void*>(&kvName);
const char kKvValue[] = "value";
const char kExpectedKvText[] = "\"root\"\n{\n  \"key1\" \"value\"\n  \"n\" \"42\"\n}\n";
constexpr int kKvInt = 42;

template <class T> void setField(unsigned char* node, size_t offset, T v) { memcpy(node + offset, &v, sizeof v); }

void buildKeyValues() {
    memset(g_kvNodes, 0, sizeof g_kvNodes);
    setField<uint32_t>(g_kvNodes[0], kv::kNameSymbol, 0);
    setField<void*>(g_kvNodes[0], kv::kSub, g_kvNodes[1]);
    setField<uint32_t>(g_kvNodes[1], kv::kNameSymbol, 1);
    setField<const char*>(g_kvNodes[1], kv::kString, kKvValue);
    setField<uint8_t>(g_kvNodes[1], kv::kType, kv::TYPE_STRING);
    setField<void*>(g_kvNodes[1], kv::kPeer, g_kvNodes[2]);
    setField<uint32_t>(g_kvNodes[2], kv::kNameSymbol, 2);
    setField<int32_t>(g_kvNodes[2], kv::kValue, kKvInt);
    setField<uint8_t>(g_kvNodes[2], kv::kType, kv::TYPE_INT);
}

// ---- generating arguments ----------------------------------------------------------------------------------------

template <class T> T makeArg(int seed, int pos) {
    if constexpr (std::is_same_v<T, bool>) {
        return ((seed + pos) & 1) == 0;
    } else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
        return static_cast<T>((seed * 7 + pos + 1) & 0x7f);
    } else if constexpr (std::is_floating_point_v<T>) {
        return static_cast<T>(1.5 + pos + (seed % 8) * 0.25);
    } else if constexpr (std::is_same_v<T, const char*>) {
        static std::deque<std::string> pool;
        pool.push_back("arg" + std::to_string(seed) + "_" + std::to_string(pos));
        return pool.back().c_str();
    } else {
        static_assert(std::is_pointer_v<T>);
        using Target = std::remove_cv_t<std::remove_pointer_t<T>>;
        if constexpr (std::is_same_v<Target, int> || std::is_same_v<Target, unsigned>) {
            static Target store[kMaxArgs];
            store[pos] = Target(seed * 3 + pos);
            return &store[pos];
        } else if constexpr (std::is_same_v<Target, float>) {
            static float store[kMaxArgs];
            store[pos] = 0.5f + float(seed % 16) + float(pos);
            return &store[pos];
        } else if constexpr (IsBytes<Target>::value) {
            static Target store[kMaxArgs];
            for (size_t i = 0; i < sizeof store[pos].b; ++i) store[pos].b[i] = static_cast<unsigned char>(seed + pos + int(i));
            return reinterpret_cast<T>(&store[pos]);
        } else if constexpr (std::is_same_v<Target, Kv>) {
            return reinterpret_cast<T>(g_kvNodes[0]);
        } else if constexpr (std::is_same_v<Target, char>) {
            static char store[kMaxArgs][64];
            snprintf(store[pos], sizeof store[pos], "buffer%d_%d", seed, pos);
            return store[pos];
        } else {
            return reinterpret_cast<T>(uintptr_t(0x100000 + seed * 4096 + pos * 64));
        }
    }
}

// The memory the out-parameters of a call refer to, as bytes, to compare two calls.
template <class T> void snapshot(T v, std::string& into) {
    if constexpr (std::is_pointer_v<T>) {
        using Target = std::remove_cv_t<std::remove_pointer_t<T>>;
        if constexpr (std::is_same_v<Target, int> || std::is_same_v<Target, unsigned> || std::is_same_v<Target, float> ||
                      IsBytes<Target>::value) {
            if (v) into.append(reinterpret_cast<const char*>(v), sizeof(Target));
        }
    }
}

// ---- checking a record -------------------------------------------------------------------------------------------------

struct Env {
    Checks checks;
    Fake fake;
    Shim* shim = nullptr;
    uint32_t frames = 0;        // BeginFrame calls made through the shim
    const char* what = "";      // the slot under test
};

Rec lastRecord(Env& env) {
    Trace trace;
    const std::string& bytes = env.shim->rec.writer.memory();
    if (!trace.parse(bytes.data(), bytes.size(), conform::kMsMagic) || trace.recs.empty()) {
        env.checks.expect(false, "%s: the trace does not parse (%s)", env.what, trace.error.c_str());
        return Rec();
    }
    return trace.recs.back();
}

void checkHeader(Env& env, RecReader& rd, bool timed) {
    const int64_t frame = rd.nextInt();
    const int64_t start = rd.nextInt();
    const int64_t ticks = rd.nextInt();
    env.checks.expect(frame == int64_t(env.frames), "%s: frame %lld, expected %u", env.what, (long long)frame, env.frames);
    env.checks.expect(start > 0, "%s: start time %lld", env.what, (long long)start);
    env.checks.expect(timed ? ticks >= 0 : ticks == kNotTimed, "%s: ticks %lld", env.what, (long long)ticks);
}

template <class T> void expectArg(Env& env, RecReader& rd, T v) {
    if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
        const int64_t got = rd.nextInt();
        env.checks.expect(got == int64_t(v), "%s: integer %lld, expected %lld", env.what, (long long)got, (long long)v);
    } else if constexpr (std::is_floating_point_v<T>) {
        const double got = rd.nextFloat();
        env.checks.expect(got == double(v), "%s: float %g, expected %g", env.what, got, double(v));
    } else if constexpr (std::is_same_v<T, const char*>) {
        bool isNull = false;
        const std::string got = rd.nextString(&isNull);
        env.checks.expect(!isNull && got == v, "%s: string '%s', expected '%s'", env.what, got.c_str(), v);
    } else {
        using Target = std::remove_cv_t<std::remove_pointer_t<T>>;
        if constexpr (std::is_same_v<Target, int> || std::is_same_v<Target, unsigned>) {
            const int64_t got = rd.nextInt();
            env.checks.expect(got == int64_t(*v), "%s: pointee %lld, expected %lld", env.what, (long long)got, (long long)*v);
        } else if constexpr (std::is_same_v<Target, float>) {
            const double got = rd.nextFloat();
            env.checks.expect(got == double(*v), "%s: float pointee %g, expected %g", env.what, got, double(*v));
        } else if constexpr (IsBytes<Target>::value) {
            bool isNull = false;
            const std::string got = rd.nextBytes(&isNull);
            env.checks.expect(!isNull && got.size() == sizeof(Target) && memcmp(got.data(), v, sizeof(Target)) == 0,
                              "%s: bytes differ (%zu recorded)", env.what, got.size());
        } else if constexpr (std::is_same_v<Target, Kv>) {
            const int64_t handle = rd.nextInt();
            bool isNull = false;
            const std::string text = rd.nextString(&isNull);
            env.checks.expect(handle == int64_t(reinterpret_cast<uintptr_t>(v)), "%s: KeyValues handle", env.what);
            env.checks.expect(!isNull && text == kExpectedKvText, "%s: KeyValues text '%s'", env.what, text.c_str());
        } else {
            const int64_t got = rd.nextInt();
            env.checks.expect(got == int64_t(reinterpret_cast<uintptr_t>(v)), "%s: handle %llx, expected %p", env.what,
                              (unsigned long long)got, (const void*)v);
        }
    }
}

template <class R> void expectResult(Env& env, RecReader& rd, R v) {
    if constexpr (std::is_same_v<R, Mat*> || std::is_same_v<R, Tex*>) {
        const FakeNamed* named = reinterpret_cast<const FakeNamed*>(v);
        const int64_t handle = rd.nextInt();
        bool isNull = false;
        const std::string name = rd.nextString(&isNull);
        env.checks.expect(handle == int64_t(reinterpret_cast<uintptr_t>(v)), "%s: result handle", env.what);
        env.checks.expect(!isNull && name == named->name, "%s: result name '%s'", env.what, name.c_str());
        if constexpr (std::is_same_v<R, Tex*>) {
            const int64_t width = rd.nextInt();
            const int64_t height = rd.nextInt();
            env.checks.expect(width == named->width && height == named->height, "%s: result size %lldx%lld", env.what,
                              (long long)width, (long long)height);
        }
    } else {
        expectArg(env, rd, v);
    }
}

bool sameEntry(const FakeLogEntry& a, const FakeLogEntry& b) {
    return a.code == b.code && a.digest == b.digest && a.result == b.result;
}

// ---- one typed slot -------------------------------------------------------------------------------------------------------

template <Iface I, int Slot, class Signature> struct Run;

template <Iface I, int Slot, class R, class... A> struct Run<I, Slot, R(A...)> {
    template <size_t... Is> static std::tuple<A...> makeArgs(int seed, std::index_sequence<Is...>) {
        return std::tuple<A...>{ makeArg<A>(seed, int(Is))... };
    }

    static void run(Env& env, void* real, void* proxy, int seed) {
        constexpr auto kIndices = std::index_sequence_for<A...>{};
        static_assert(sizeof...(A) <= kMaxArgs);
        const auto call = [](void* object, const std::tuple<A...>& t) {
            return std::apply([&](auto... a) { return conform::vcall<R>(object, Slot, a...); }, t);
        };

        FakeLogEntry first{}, second{};
        std::string firstOut, secondOut;
        std::conditional_t<std::is_void_v<R>, char, R> firstResult{};

        auto args = makeArgs(seed, kIndices);
        env.fake.clear();
        if constexpr (std::is_void_v<R>) call(real, args); else firstResult = call(real, args);
        env.checks.expect(env.fake.count() == 1 && env.fake.get(0, &first), "%s: the fake saw %zu calls (direct)", env.what, env.fake.count());
        std::apply([&](auto... a) { (snapshot(a, firstOut), ...); }, args);

        args = makeArgs(seed, kIndices);
        env.fake.clear();
        if constexpr (std::is_void_v<R>) {
            call(proxy, args);
        } else {
            const R result = call(proxy, args);
            env.checks.expect(memcmp(&result, &firstResult, sizeof result) == 0, "%s: result differs", env.what);
        }
        env.checks.expect(env.fake.count() == 1 && env.fake.get(0, &second), "%s: the fake saw %zu calls (shim)", env.what, env.fake.count());
        std::apply([&](auto... a) { (snapshot(a, secondOut), ...); }, args);
        env.checks.expect(sameEntry(first, second), "%s: the fake saw other arguments through the shim", env.what);
        env.checks.expect(firstOut == secondOut, "%s: out-parameters differ", env.what);

        const Rec rec = lastRecord(env);
        env.checks.expect(rec.code == makeCode(I, Slot), "%s: record code %x", env.what, rec.code);
        RecReader rd(rec);
        checkHeader(env, rd, true);
        std::apply([&](auto... a) { (expectArg(env, rd, a), ...); }, args);
        if constexpr (!std::is_void_v<R>) expectResult(env, rd, firstResult);
        env.checks.expect(!rd.malformed() && rd.atEnd(), "%s: the record has other fields than the signature", env.what);
    }
};

struct TypedCase {
    Iface iface;
    int slot;
    const char* name;
    void (*run)(Env&, void*, void*, int);
};

constexpr int slotOfName(Iface iface, const char* name) { return iface == IF_MS ? msSlot(name) : ctxSlot(name); }

std::vector<TypedCase> typedCases() {
    std::vector<TypedCase> cases;
#define TYPED(IFACE, NAME, ...) \
    cases.push_back({ IFACE, slotOfName(IFACE, NAME), NAME, &Run<IFACE, slotOfName(IFACE, NAME), __VA_ARGS__>::run });
#include "mstyped.inc"
#undef TYPED
    return cases;
}

// ---- the slots that go through thunks ---------------------------------------------------------------------------------------

constexpr uint64_t kUntypedArg[6] = { 0x1111111111111111ull, 0x2222222222222222ull, 0x3333333333333333ull,
                                      0x4444444444444444ull, 0x5555555555555555ull, 0x6666666666666666ull };

void runThunked(Env& env, void* real, void* proxy, Iface iface, int slot) {
    char name[64];
    snprintf(name, sizeof name, "%s slot %d", ifaceName(iface), slot);
    env.what = name;
    FakeLogEntry first{}, second{};
    const auto call = [&](void* object) {
        return conform::vcall<uint64_t>(object, slot, kUntypedArg[0], kUntypedArg[1], kUntypedArg[2], kUntypedArg[3],
                                        kUntypedArg[4], kUntypedArg[5]);
    };
    env.fake.clear();
    const uint64_t a = call(real);
    env.checks.expect(env.fake.count() == 1 && env.fake.get(0, &first), "%s: the fake saw %zu direct calls", name, env.fake.count());
    env.fake.clear();
    const uint64_t b = call(proxy);
    env.checks.expect(env.fake.count() == 1 && env.fake.get(0, &second), "%s: the fake saw %zu calls through the shim", name, env.fake.count());
    env.checks.expect(a == b && sameEntry(first, second), "%s: result or arguments differ (six integer arguments, two on the stack)", name);
    const Rec rec = lastRecord(env);
    env.checks.expect(rec.code == makeCode(iface, slot), "%s: record code %x", name, rec.code);
    RecReader rd(rec);
    checkHeader(env, rd, false);
    env.checks.expect(!rd.malformed() && rd.atEnd(), "%s: a thunk record is the header only", name);
}

bool isHandWritten(Iface iface, int slot) {
    if (iface != IF_MS) return false;
    return slot == msSlot("Connect") || slot == msSlot("BeginFrame") || slot == msSlot("GetHardwareConfig") ||
           slot == msSlot("GetRenderContext") || slot == msSlot("GetShaderFallback");
}

// ---- the other tests ----------------------------------------------------------------------------------------------------------

constexpr int kFactoryCode = 7;
constexpr uintptr_t kTestCvar = 0x1234;

void* testFactory(const char* name, int* returnCode) {
    if (returnCode) *returnCode = kFactoryCode;
    return const_cast<char*>(name) + 1;
}

template <class F> F symbol(HMODULE module, const char* name) { return reinterpret_cast<F>(GetProcAddress(module, name)); }

bool loadFake(Fake& fake, const std::string& path) {
    fake.module = LoadLibraryA(path.c_str());
    if (!fake.module) return false;
    fake.clear = symbol<FakeLogClear>(fake.module, "fake_log_clear");
    fake.count = symbol<FakeLogCount>(fake.module, "fake_log_count");
    fake.get = symbol<FakeLogGet>(fake.module, "fake_log_get");
    fake.create = symbol<Shim::CreateFn>(fake.module, "CreateInterface");
    fake.cvarCell = symbol<void**>(fake.module, "cvar");
    fake.connectFactory = symbol<void* (*)()>(fake.module, "fake_connect_factory");
    fake.connectAnswer = symbol<void* (*)()>(fake.module, "fake_connect_answer");
    fake.connectCode = symbol<int (*)()>(fake.module, "fake_connect_code");
    return fake.clear && fake.count && fake.get && fake.create && fake.cvarCell && fake.connectFactory &&
           fake.connectAnswer && fake.connectCode;
}

void testControl(Env& env, void** ourCvarCell) {
    env.what = "control";
    Shim& shim = *env.shim;
    *ourCvarCell = reinterpret_cast<void*>(kTestCvar);
    void* ms = shim.createInterface("VMaterialSystem080", nullptr);
    env.checks.expect(*env.fake.cvarCell == reinterpret_cast<void*>(kTestCvar), "the cvar cell is copied to the stock DLL");
    env.checks.expect(ms != nullptr, "VMaterialSystem080 is served");
    int code = 0;
    env.checks.expect(shim.createInterface("NoSuchInterface", &code) == nullptr && code != 0, "an unknown name fails with a code");

    Trace trace;
    const std::string& bytes = shim.rec.writer.memory();
    env.checks.expect(trace.parse(bytes.data(), bytes.size(), conform::kMsMagic), "the control records parse");
    int syncs = 0, creates = 0;
    for (const Rec& r : trace.recs) {
        if (r.iface() != IF_CTL) continue;
        syncs += r.slot() == CTL_CVAR_SYNC;
        creates += r.slot() == CTL_CREATE_INTERFACE;
    }
    env.checks.expect(syncs == 1 && creates == 2, "control records: %d syncs, %d creates", syncs, creates);
}

struct Objects {
    void* msReal = nullptr;
    void* msProxy = nullptr;
    void* ctxReal = nullptr;
    void* ctxProxy = nullptr;
    void* hwReal = nullptr;
    void* hwProxy = nullptr;
};

void testHandWritten(Env& env, Objects& o) {
    env.what = "BeginFrame";
    env.fake.clear();
    conform::vcall<void>(o.msProxy, msSlot("BeginFrame"), 0.016f);
    ++env.frames;
    {
        const Rec rec = lastRecord(env);
        env.checks.expect(rec.code == makeCode(IF_MS, msSlot("BeginFrame")), "BeginFrame record code");
        RecReader rd(rec);
        checkHeader(env, rd, true);
        expectArg(env, rd, 0.016f);
        env.checks.expect(!rd.malformed() && rd.atEnd(), "BeginFrame fields");
    }
    env.checks.expect(env.fake.count() == 1, "BeginFrame reaches the stock DLL");

    env.what = "Connect";
    env.fake.clear();
    env.checks.expect(conform::vcall<bool>(o.msProxy, msSlot("Connect"), reinterpret_cast<void*>(&testFactory)),
                      "Connect returns the stock result");
    env.checks.expect(env.fake.count() == 1, "Connect reaches the stock DLL once");
    const void* given = env.fake.connectFactory();
    const void* answer = env.fake.connectAnswer();
    env.checks.expect(given != nullptr && given != reinterpret_cast<void*>(&testFactory), "the stock DLL got the recording factory");
    env.checks.expect(answer != nullptr && env.fake.connectCode() == kFactoryCode,
                      "the recording factory forwards to the engine factory (code %d)", env.fake.connectCode());
    {
        Trace trace;
        const std::string& bytes = env.shim->rec.writer.memory();
        trace.parse(bytes.data(), bytes.size(), conform::kMsMagic);
        const Rec* factoryRec = nullptr;
        const Rec* connectRec = nullptr;
        for (const Rec& r : trace.recs) {
            if (r.code == makeCode(IF_FACTORY, 0)) factoryRec = &r;
            if (r.code == makeCode(IF_MS, msSlot("Connect"))) connectRec = &r;
        }
        env.checks.expect(factoryRec && connectRec, "Connect and factory records exist");
        if (factoryRec) {
            RecReader rd(*factoryRec);
            checkHeader(env, rd, true);
            bool isNull = false;
            const std::string name = rd.nextString(&isNull);
            const int64_t code = rd.nextInt();
            const int64_t result = rd.nextInt();
            env.checks.expect(name == "FileSystem_Stdio" && result == int64_t(reinterpret_cast<uintptr_t>(answer)) && code == kFactoryCode,
                              "factory record: '%s' %llx %lld", name.c_str(), (unsigned long long)result, (long long)code);
        }
        if (connectRec) {
            RecReader rd(*connectRec);
            checkHeader(env, rd, true);
            const int64_t arg = rd.nextInt();
            const int64_t result = rd.nextInt();
            env.checks.expect(arg == int64_t(reinterpret_cast<uintptr_t>(&testFactory)) && result == 1, "Connect record");
        }
    }

    env.what = "GetHardwareConfig";
    int rc = -1;
    constexpr const char* kHwName = "MaterialSystemHardwareConfig012";
    o.hwReal = conform::vcall<void*>(o.msReal, msSlot("GetHardwareConfig"), kHwName, &rc);
    o.hwProxy = conform::vcall<void*>(o.msProxy, msSlot("GetHardwareConfig"), kHwName, &rc);
    env.checks.expect(o.hwProxy && o.hwProxy != o.hwReal && rc == 0, "GetHardwareConfig returns a proxy");
    env.checks.expect(o.hwProxy == conform::vcall<void*>(o.msProxy, msSlot("GetHardwareConfig"), kHwName, &rc),
                      "GetHardwareConfig returns the same proxy twice");

    env.what = "GetRenderContext";
    o.ctxReal = conform::vcall<void*>(o.msReal, msSlot("GetRenderContext"));
    o.ctxProxy = conform::vcall<void*>(o.msProxy, msSlot("GetRenderContext"));
    env.checks.expect(o.ctxProxy && o.ctxProxy != o.ctxReal, "GetRenderContext returns a proxy");
    env.checks.expect(o.ctxProxy == conform::vcall<void*>(o.msProxy, msSlot("GetRenderContext")),
                      "GetRenderContext returns the same proxy twice");
    {
        const Rec rec = lastRecord(env);
        RecReader rd(rec);
        checkHeader(env, rd, true);
        env.checks.expect(rd.nextInt() == int64_t(reinterpret_cast<uintptr_t>(o.ctxReal)), "GetRenderContext records the real context");
    }

    env.what = "GetShaderFallback";
    char buffer[32] = {};
    conform::vcall<void>(o.msProxy, msSlot("GetShaderFallback"), "Water", buffer, int(sizeof buffer));
    env.checks.expect(strcmp(buffer, "fallback_Water") == 0, "GetShaderFallback fills the caller's buffer");
    {
        const Rec rec = lastRecord(env);
        RecReader rd(rec);
        checkHeader(env, rd, true);
        bool isNull = false;
        const std::string shader = rd.nextString(&isNull);
        const int64_t length = rd.nextInt();
        const std::string text = rd.nextString(&isNull);
        env.checks.expect(shader == "Water" && length == int64_t(sizeof buffer) && text == "fallback_Water", "GetShaderFallback record");
    }
}

// Floating point and stack arguments must reach the stock slot unchanged through a thunk.
void testFloatThunk(Env& env, const Objects& o) {
    env.what = "float probe";
    using Probe = double (*)(void*, double, float, int, double);
    const auto probe = [](void* object) { return reinterpret_cast<Probe>((*reinterpret_cast<void***>(object))[kFloatProbeSlot]); };
    constexpr double kExpected = 2.5 * 4.0 + 3 + 0.125;
    const double expected = probe(o.hwReal)(o.hwReal, 2.5, 4.0f, 3, 0.125);
    const double got = probe(o.hwProxy)(o.hwProxy, 2.5, 4.0f, 3, 0.125);
    env.checks.expect(expected == kExpected && got == expected, "floating point arguments through a thunk: %g", got);
}

// Without a known stock build a KeyValues argument is recorded as a handle and no text.
void testKeyValuesOff(Env& env) {
    void* unusedCvar = nullptr;
    Shim shim(env.fake.create, &unusedCvar, env.fake.cvarCell);
    shim.rec.writer.openMemory(conform::kMsMagic);
    Env local;
    local.fake = env.fake;
    local.shim = &shim;
    local.what = "KeyValues without a name function";
    void* ms = shim.createInterface("VMaterialSystem080", nullptr);
    conform::vcall<void*>(ms, msSlot("CreateMaterial"), "m", reinterpret_cast<Kv*>(g_kvNodes[0]));
    const Rec rec = lastRecord(local);
    RecReader rd(rec);
    checkHeader(local, rd, true);
    bool isNull = false;
    rd.nextString(&isNull);
    rd.nextInt();
    rd.nextString(&isNull);
    local.checks.expect(isNull && !rd.malformed(), "KeyValues text is NULL without the stock name function");
    env.checks.total += local.checks.total;
    env.checks.failed += local.checks.failed;
}

int selfTest(const std::string& fakePath) {
    Env env;
    if (!loadFake(env.fake, fakePath)) {
        printf("cannot load the fake DLL %s (error %lu)\n", fakePath.c_str(), GetLastError());
        return 2;
    }
    buildKeyValues();
    void* ourCvarCell = nullptr;
    Shim shim(env.fake.create, &ourCvarCell, env.fake.cvarCell);
    shim.rec.writer.openMemory(conform::kMsMagic);
    shim.rec.kvNameCell = reinterpret_cast<void* const*>(&g_kvNameCell);
    env.shim = &shim;

    testControl(env, &ourCvarCell);

    int rc = 0;
    Objects o;
    o.msReal = env.fake.create("VMaterialSystem080", &rc);
    o.msProxy = shim.createInterface("VMaterialSystem080", nullptr);
    env.checks.expect(o.msProxy && o.msProxy != o.msReal, "the material system is proxied");
    testHandWritten(env, o);
    testFloatThunk(env, o);

    // every typed slot
    std::vector<std::vector<bool>> typed(IF_COUNT);
    for (int i = 0; i < IF_COUNT; ++i) typed[size_t(i)].assign(size_t(kSlotCount[i]), false);
    int seed = 1;
    size_t typedSlots = 0;
    for (const TypedCase& c : typedCases()) {
        env.what = c.name;
        env.checks.expect(c.slot >= 0 && !typed[c.iface][size_t(c.slot)], "%s: unknown or listed twice", c.name);
        if (c.slot < 0) continue;
        typed[c.iface][size_t(c.slot)] = true;
        ++typedSlots;
        const bool ms = c.iface == IF_MS;
        c.run(env, ms ? o.msReal : o.ctxReal, ms ? o.msProxy : o.ctxProxy, seed++);
    }

    // every other slot of every proxied interface
    struct Target { Iface iface; void* real; void* proxy; };
    const auto both = [&](const char* name, Iface iface) {
        return Target{ iface, env.fake.create(name, &rc), shim.createInterface(name, nullptr) };
    };
    const Target stub = both("VMaterialSystemStub001", IF_STUB);
    const Target targets[] = {
        { IF_MS, o.msReal, o.msProxy },
        { IF_CTX, o.ctxReal, o.ctxProxy },
        { IF_HWCFG, o.hwReal, o.hwProxy },
        both("COLORCORRECTION_VERSION_1", IF_CC),
        both("ShaderSystem002", IF_SHSYS),
        both("ShaderDLL004", IF_SHDLL),
        stub,
        { IF_STUBCTX, static_cast<char*>(stub.real) + sizeof(void*), static_cast<char*>(stub.proxy) + sizeof(void*) },
    };
    int thunked = 0;
    for (const Target& t : targets) {
        env.what = ifaceName(t.iface);
        env.checks.expect(t.proxy && t.proxy != t.real, "%s is proxied", ifaceName(t.iface));
        if (!t.proxy) continue;
        for (int slot = 0; slot < kSlotCount[t.iface]; ++slot) {
            if (isHandWritten(t.iface, slot) || typed[t.iface][size_t(slot)]) continue;
            if (t.iface == IF_HWCFG && slot == kFloatProbeSlot) continue;
            runThunked(env, t.real, t.proxy, t.iface, slot);
            ++thunked;
        }
    }

    testKeyValuesOff(env);

    printf("typed slots %zu, thunked slots %d, hand-written slots 5, float probe slot 1\n", typedSlots, thunked);
    printf("%d checks, %d failed\n", env.checks.total, env.checks.failed);
    printf(env.checks.failed ? "FAIL\n" : "PASS\n");
    return env.checks.failed ? 1 : 0;
}

// ---- dump ---------------------------------------------------------------------------------------------------------------------------------

const char* slotName(int iface, int slot, char* buffer, size_t size) {
    static const char* const control[] = { "Start", "CreateInterface", "CvarSync", "Stop" };
    switch (iface) {
    case IF_MS: return slot < 147 ? kMsNames[slot] : "?";
    case IF_CTX: return slot < 236 ? kCtxNames[slot] : "?";
    case IF_SHSYS: return slot < 7 ? kShsysNames[slot] : "?";
    case IF_SHDLL: return slot < 6 ? kShdllNames[slot] : "?";
    case IF_CTL: return slot < 4 ? control[slot] : "?";
    case IF_FACTORY: return "Request";
    default: snprintf(buffer, size, "slot%d", slot); return buffer;
    }
}

int dump(const char* path) {
    Trace trace;
    if (!trace.loadFile(path, conform::kMsMagic)) {
        printf("cannot read %s: %s\n", path, trace.error.c_str());
        return 2;
    }
    for (const Rec& r : trace.recs) {
        char name[32];
        printf("%8llu t%-5u %s.%s", (unsigned long long)r.seq, r.tid, ifaceName(r.iface()), slotName(r.iface(), r.slot(), name, sizeof name));
        for (const conform::Field& f : r.f) {
            double d;
            switch (f.tag) {
            case conform::TAG_INT: printf(" %lld", (long long)f.v); break;
            case conform::TAG_HANDLE: printf(" @%llx", (unsigned long long)f.v); break;
            case conform::TAG_STR: printf(" \"%s\"", f.d.c_str()); break;
            case conform::TAG_NULL: printf(" null"); break;
            case conform::TAG_BYTES: printf(" bytes[%zu]", f.d.size()); break;
            case conform::TAG_FLOAT: memcpy(&d, &f.v, sizeof d); printf(" %g", d); break;
            default: printf(" ?"); break;
            }
        }
        printf("\n");
    }
    if (trace.truncated) printf("(the last record is cut off)\n");
    return 0;
}


// ---- the stock DLL, offline ---------------------------------------------------------------------------------------------------------------------

// Calls that may fault run in functions without C++ objects, so they can use SEH.
struct Faulted { bool raised; unsigned long code; const void* address; };

Faulted callConnect(void* object, void* factory, bool* result) {
    const void* faultAddress = nullptr;
    __try { *result = conform::vcall<bool>(object, msSlot("Connect"), factory); return { false, 0, nullptr }; }
    __except (faultAddress = GetExceptionInformation()->ExceptionRecord->ExceptionAddress, EXCEPTION_EXECUTE_HANDLER) { return { true, GetExceptionCode(), faultAddress }; }
}

Faulted callInit(void* object, int* result) {
    const void* faultAddress = nullptr;
    __try { *result = conform::vcall<int>(object, msSlot("Init")); return { false, 0, nullptr }; }
    __except (faultAddress = GetExceptionInformation()->ExceptionRecord->ExceptionAddress, EXCEPTION_EXECUTE_HANDLER) { return { true, GetExceptionCode(), faultAddress }; }
}

Faulted callSetShaderApi(void* object, const char* module) {
    const void* faultAddress = nullptr;
    __try { conform::vcall<void>(object, msSlot("SetShaderAPI"), module); return { false, 0, nullptr }; }
    __except (faultAddress = GetExceptionInformation()->ExceptionRecord->ExceptionAddress, EXCEPTION_EXECUTE_HANDLER) { return { true, GetExceptionCode(), faultAddress }; }
}

// The engine factory of the probe: what the game's own helper modules serve, nothing else. Every request is printed.
constexpr size_t kProbeModules = 2;
HMODULE g_probeModules[kProbeModules];
Shim* g_probeShim;
int g_factoryRequests;
int g_factoryServed;

void* probeFactory(const char* name, int* returnCode) {
    ++g_factoryRequests;
    void* found = nullptr;
    // the engine serves the material system's own interfaces
    if (name && g_probeShim && (strcmp(name, "VMaterialSystem080") == 0 || strcmp(name, "MaterialSystemHardwareConfig012") == 0 ||
                                strcmp(name, "COLORCORRECTION_VERSION_1") == 0)) {
        int code = 0;
        found = g_probeShim->createInterface(name, &code);
    }
    for (HMODULE m : g_probeModules) {
        if (found) break;
        const auto create = m ? symbol<Shim::CreateFn>(m, "CreateInterface") : nullptr;
        int code = 0;
        if (create && (found = create(name, &code)) != nullptr) break;
    }
    g_factoryServed += found != nullptr;
    printf("    the stock DLL asked the engine factory for \"%s\": %s\n", name ? name : "(null)", found ? "served" : "not served");
    if (returnCode) *returnCode = found ? 0 : 1;
    return found;
}

// Connect and Init of the stock filesystem, so the material system can ask for it.
void startFilesystem(const std::string& directory) {
    g_probeModules[0] = LoadLibraryExA((directory + "\\vstdlib.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    g_probeModules[1] = LoadLibraryExA((directory + "\\filesystem_stdio.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    const auto create = g_probeModules[1] ? symbol<Shim::CreateFn>(g_probeModules[1], "CreateInterface") : nullptr;
    int code = 0;
    void* fs = create ? create("VFileSystem022", &code) : nullptr;
    if (!fs) {
        printf("  the stock filesystem is not available\n");
        return;
    }
    bool connected = false;
    int initResult = -1;
    const Faulted c = callConnect(fs, reinterpret_cast<void*>(&probeFactory), &connected);
    const Faulted i = callInit(fs, &initResult);
    printf("  stock filesystem: Connect %s (%d), Init %s (%d)\n", c.raised ? "FAULT" : "ok", int(connected), i.raised ? "FAULT" : "ok", initResult);
}

void describeFault(const Faulted& f) {
    HMODULE module = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<const char*>(f.address), &module))
        GetModuleFileNameA(module, name, sizeof name);
    printf("    exception %08lx at %p in %s, RVA %llx\n", f.code, f.address, name,
           (unsigned long long)(static_cast<const char*>(f.address) - reinterpret_cast<const char*>(module)));
}

bool inModule(HMODULE module, const void* address) {
    MODULEINFO info;
    if (!GetModuleInformation(GetCurrentProcess(), module, &info, sizeof info)) return false;
    const char* base = static_cast<const char*>(info.lpBaseOfDll);
    return static_cast<const char*>(address) >= base && static_cast<const char*>(address) < base + info.SizeOfImage;
}

// Loads the stock DLL read-only from its install folder (nothing is copied or installed), serves its
// interfaces through the shim and calls what can run without an engine.
int probeStock(const std::string& dllPath) {
    const std::string directory = dllPath.substr(0, dllPath.find_last_of("\\/"));
    SetDllDirectoryA(directory.c_str());
    const HMODULE stock = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!stock) {
        printf("load: FAILED, error %lu\n", GetLastError());
        return 2;
    }
    const auto realCreate = symbol<Shim::CreateFn>(stock, "CreateInterface");
    void** stockCvar = symbol<void**>(stock, "cvar");
    printf("load: ok, CreateInterface %s, cvar export %s\n", realCreate ? "found" : "MISSING", stockCvar ? "found" : "MISSING");
    if (!realCreate || !stockCvar) return 2;

    void* ourCvar = nullptr;
    Shim shim(realCreate, &ourCvar, stockCvar);
    shim.rec.writer.openMemory(conform::kMsMagic);
    Checks checks;
    int rc = 0;
    g_probeShim = &shim;
    startFilesystem(directory);
    ourCvar = probeFactory("VEngineCvar004", &rc);   // what the engine writes into the `cvar` export
    struct Served { const char* name; bool proxied; };
    const Served names[] = { { "VMaterialSystem080", true }, { "MaterialSystemHardwareConfig012", true },
                             { "VMaterialSystemStub001", true }, { "COLORCORRECTION_VERSION_1", true },
                             { "ShaderSystem002", true }, { "ShaderDLL004", true }, { "VMaterialSystemConfig002", false },
                             { "VEngineCvar004", false } };
    for (const Served& n : names) {
        void* real = realCreate(n.name, &rc);
        void* got = shim.createInterface(n.name, &rc);
        printf("  CreateInterface(%s): real %p, shim %p (%s)\n", n.name, real, got, got != real ? "proxy" : "the stock object");
        checks.expect((real != nullptr) == (got != nullptr), "%s: served by the stock DLL and by the shim alike", n.name);
        checks.expect(n.proxied == (got != real) || !real, "%s: proxied as designed", n.name);
        if (real && n.proxied) {
            // the vtable the thunks forward to lies in the stock image
            checks.expect(inModule(stock, *static_cast<void**>(real)), "%s: the vtable is in the stock image", n.name);
        }
    }
    void* stub = realCreate("VMaterialSystemStub001", &rc);
    if (stub) {
        void* second = *reinterpret_cast<void**>(static_cast<char*>(stub) + sizeof(void*));
        printf("  stub: primary vptr %p, second base vptr at +8 %p (%s)\n", *static_cast<void**>(stub), second,
               inModule(stock, second) ? "in the stock image" : "NOT in the stock image");
        checks.expect(inModule(stock, second), "the stub's second base is at +8");
    }

    void* ms = shim.createInterface("VMaterialSystem080", &rc);
    if (ms) {
        bool connected = false;
        const std::string shaderApi = directory + "\\shaderapiempty.dll";
        Faulted f = callSetShaderApi(ms, shaderApi.c_str());
        printf("  SetShaderAPI(%s): %s\n", shaderApi.c_str(), f.raised ? "FAULT" : "ok");
        f = callConnect(ms, reinterpret_cast<void*>(&probeFactory), &connected);
        printf("  Connect: %s, returned %d, %d factory requests, %d served\n", f.raised ? "FAULT" : "ok", int(connected),
               g_factoryRequests, g_factoryServed);
        if (f.raised) describeFault(f);
        int initResult = -1;
        f = callInit(ms, &initResult);
        printf("  Init(): %s, returned %d\n", f.raised ? "FAULT" : "ok", initResult);
        if (f.raised) describeFault(f);
    }
    Trace trace;
    const std::string& bytes = shim.rec.writer.memory();
    trace.parse(bytes.data(), bytes.size(), conform::kMsMagic);
    printf("  recorded %zu records\n", trace.recs.size());
    printf("%d checks, %d failed\n%s\n", checks.total, checks.failed, checks.failed ? "FAIL" : "PASS");
    return checks.failed ? 1 : 0;
}

// ---- the shim as a DLL ---------------------------------------------------------------------------------------------------------------------

constexpr uintptr_t kEndToEndCvar = 0x77;

int endToEnd(const std::string& shimDirectory, const std::string& fakePath) {
    const std::string tracePath = shimDirectory + "\\e2e.gtrace";
    DeleteFileA(tracePath.c_str());
    SetEnvironmentVariableA("G64_MS_STOCK", fakePath.c_str());
    SetEnvironmentVariableA("G64_MS_TRACE", tracePath.c_str());
    HMODULE shim = LoadLibraryA((shimDirectory + "\\materialsystem.dll").c_str());
    if (!shim) {
        printf("cannot load the shim (error %lu)\n", GetLastError());
        return 2;
    }
    const auto create = symbol<Shim::CreateFn>(shim, "CreateInterface");
    void** cell = symbol<void**>(shim, "cvar");
    Checks checks;
    checks.expect(create && cell, "the shim exports CreateInterface and cvar");
    if (!create || !cell) return 1;
    *cell = reinterpret_cast<void*>(kEndToEndCvar);
    int rc = -1;
    void* ms = create("VMaterialSystem080", &rc);
    checks.expect(ms && rc == 0, "the shim serves VMaterialSystem080");
    int unknownCode = 0;
    checks.expect(!create("VNoSuchInterface000", &unknownCode) && unknownCode != 0, "the shim fails an unknown name");
    conform::vcall<void>(ms, msSlot("BeginFrame"), 0.5f);
    conform::vcall<int>(ms, msSlot("GetNumMaterials"));
    FreeLibrary(shim);

    Trace trace;
    checks.expect(trace.loadFile(tracePath.c_str(), conform::kMsMagic), "the trace file reads with the material system magic (%s)", trace.error.c_str());
    int starts = 0, stops = 0, frames = 0, counts = 0;
    for (const Rec& r : trace.recs) {
        starts += r.code == makeCode(IF_CTL, CTL_START);
        stops += r.code == makeCode(IF_CTL, CTL_STOP);
        frames += r.code == makeCode(IF_MS, msSlot("BeginFrame"));
        counts += r.code == makeCode(IF_MS, msSlot("GetNumMaterials"));
    }
    checks.expect(starts == 1 && stops == 1 && frames == 1 && counts == 1,
                  "trace content: %d start, %d stop, %d BeginFrame, %d GetNumMaterials", starts, stops, frames, counts);
    printf("end to end: %d checks, %d failed\n%s\n", checks.total, checks.failed, checks.failed ? "FAIL" : "PASS");
    return checks.failed ? 1 : 0;
}

std::string directoryOfExe() {
    char path[MAX_PATH];
    const DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
    const std::string s(path, n);
    return s.substr(0, s.find_last_of("\\/"));
}

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);    // the stock DLL may end the process; keep what was printed
    const std::string here = directoryOfExe();
    if (argc >= 3 && strcmp(argv[1], "--dump") == 0) return dump(argv[2]);
    if (argc >= 3 && strcmp(argv[1], "--stock") == 0) return probeStock(argv[2]);
    if (argc >= 3 && strcmp(argv[1], "--shim") == 0) return endToEnd(argv[2], here + "\\fakems.dll");
    int result = selfTest(here + "\\fakems.dll");
    if (result == 0) result = endToEnd(here, here + "\\fakems.dll");
    return result;
}
