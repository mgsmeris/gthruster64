// The proxy vtables, the typed slot forwarders and Shim (msproxy.h).
#include "msproxy.h"
#include <cstdio>

extern "C" {
extern void* const ms_thunks_ms[147];
extern void* const ms_thunks_ctx[236];
extern void* const ms_thunks_hwcfg[78];
extern void* const ms_thunks_cc[29];
extern void* const ms_thunks_shsys[7];
extern void* const ms_thunks_shdll[6];
extern void* const ms_thunks_stub[148];
extern void* const ms_thunks_stubctx[200];
}

// Called from msthunks.asm for every slot without a typed forwarder: records the slot number only.
extern "C" void ms_rec_simple(void* self, unsigned code) {
    using namespace msc;
    const bool secondBase = (code >> 8) == IF_STUBCTX;
    Proxy* proxy = reinterpret_cast<Proxy*>(static_cast<char*>(self) - (secondBase ? offsetof(Proxy, vptr2) : 0));
    Call event(&proxy->shim->rec, static_cast<uint16_t>(code));
    event.finishUntimed();
}

namespace msc {
namespace {

constexpr int slotOf(Iface iface, const char* name) {
    return iface == IF_MS ? msSlot(name) : ctxSlot(name);
}

// Forwards slot `Slot` of interface `I` with the signature `R(A...)` and records the call.
template <Iface I, int Slot, class Signature> struct Forward;

template <Iface I, int Slot, class R, class... A> struct Forward<I, Slot, R(A...)> {
    static R call(void* self, A... args) {
        Proxy* proxy = static_cast<Proxy*>(self);
        Call event(&proxy->shim->rec, makeCode(I, Slot));
        if constexpr (std::is_void_v<R>) {
            conform::vcall<void>(proxy->real, Slot, args...);
            event.finish(args...);
        } else {
            const R result = conform::vcall<R>(proxy->real, Slot, args...);
            event.finishWithResult(result, args...);
            return result;
        }
    }
};

// ---- slots with hand-written forwarders -------------------------------------------------------------

// The CreateInterface function the engine gave to Connect: the stock DLL's requests for other
// modules' interfaces (filesystem, cvar, the shader API) are recorded under IF_FACTORY. One Connect at
// a time is served: a later Connect replaces the factory.
Shim* g_factoryOwner = nullptr;
Shim::CreateFn g_engineFactory = nullptr;

void* recordingFactory(const char* name, int* returnCode) {
    Call event(&g_factoryOwner->rec, makeCode(IF_FACTORY, 0));
    int code = 0;
    void* result = g_engineFactory(name, &code);
    if (returnCode) *returnCode = code;
    event.finishWithResult(result, name, code);
    return result;
}

bool connect(void* self, void* factory) {
    Proxy* proxy = static_cast<Proxy*>(self);
    Call event(&proxy->shim->rec, makeCode(IF_MS, msSlot("Connect")));
    void* passed = factory;
    if (factory) {
        g_factoryOwner = proxy->shim;
        g_engineFactory = reinterpret_cast<Shim::CreateFn>(factory);
        passed = reinterpret_cast<void*>(&recordingFactory);
    }
    const bool result = conform::vcall<bool>(proxy->real, msSlot("Connect"), passed);
    event.finishWithResult(result, factory);
    return result;
}

void beginFrame(void* self, float frameTime) {
    static_cast<Proxy*>(self)->shim->rec.frame.fetch_add(1, std::memory_order_relaxed);
    Forward<IF_MS, msSlot("BeginFrame"), void(float)>::call(self, frameTime);
}

// Returns the proxy of what the real call returned, recording the real pointer.
void* proxiedResult(void* self, Iface kind, void* real) {
    Proxy* proxy = static_cast<Proxy*>(self);
    if (!real) return nullptr;
    Proxy* wrapper = proxy->shim->proxyFor(kind, real);
    return wrapper ? static_cast<void*>(wrapper) : real;
}

void* getHardwareConfig(void* self, const char* version, int* returnCode) {
    Proxy* proxy = static_cast<Proxy*>(self);
    Call event(&proxy->shim->rec, makeCode(IF_MS, msSlot("GetHardwareConfig")));
    void* real = conform::vcall<void*>(proxy->real, msSlot("GetHardwareConfig"), version, returnCode);
    event.finishWithResult(real, version, returnCode);
    return proxiedResult(self, IF_HWCFG, real);
}

void* getRenderContext(void* self) {
    Proxy* proxy = static_cast<Proxy*>(self);
    Call event(&proxy->shim->rec, makeCode(IF_MS, msSlot("GetRenderContext")));
    void* real = conform::vcall<void*>(proxy->real, msSlot("GetRenderContext"));
    event.finishWithResult(real);
    return proxiedResult(self, IF_CTX, real);
}

// GetShaderFallback(const char* shader, char* fallback, int length): the text the stock DLL wrote.
void getShaderFallback(void* self, const char* shader, char* fallback, int length) {
    Proxy* proxy = static_cast<Proxy*>(self);
    Call event(&proxy->shim->rec, makeCode(IF_MS, msSlot("GetShaderFallback")));
    conform::vcall<void>(proxy->real, msSlot("GetShaderFallback"), shader, fallback, length);
    size_t written = 0;
    const bool readable = fallback && length > 0 && measureString(fallback, size_t(length), &written);
    event.finish(shader, length, static_cast<const char*>(readable ? fallback : nullptr));
}

// ---- the proxy vtables ---------------------------------------------------------------------------------

struct Vtables {
    void* ms[147];
    void* ctx[236];
    void* hwcfg[78];
    void* cc[29];
    void* shsys[7];
    void* shdll[6];
    void* stub[148];
    void* stubctx[200];

    Vtables() {
        copy(ms, ms_thunks_ms);
        copy(ctx, ms_thunks_ctx);
        copy(hwcfg, ms_thunks_hwcfg);
        copy(cc, ms_thunks_cc);
        copy(shsys, ms_thunks_shsys);
        copy(shdll, ms_thunks_shdll);
        copy(stub, ms_thunks_stub);
        copy(stubctx, ms_thunks_stubctx);

        ms[msSlot("Connect")] = reinterpret_cast<void*>(&connect);
        ms[msSlot("BeginFrame")] = reinterpret_cast<void*>(&beginFrame);
        ms[msSlot("GetHardwareConfig")] = reinterpret_cast<void*>(&getHardwareConfig);
        ms[msSlot("GetRenderContext")] = reinterpret_cast<void*>(&getRenderContext);
        ms[msSlot("GetShaderFallback")] = reinterpret_cast<void*>(&getShaderFallback);

#define TYPED(IFACE, NAME, ...) install<IFACE, slotOf(IFACE, NAME), __VA_ARGS__>();
#include "mstyped.inc"
#undef TYPED
    }

    template <size_t N> static void copy(void* (&to)[N], void* const (&from)[N]) {
        for (size_t i = 0; i < N; ++i) to[i] = from[i];
    }

    template <Iface I, int Slot, class Signature> void install() {
        static_assert(Slot >= 0, "a typed slot name that is not in msslots.h");
        void** table = I == IF_MS ? ms : ctx;
        table[Slot] = reinterpret_cast<void*>(&Forward<I, Slot, Signature>::call);
    }
};

const Vtables& vtables() {
    static const Vtables tables;
    return tables;
}

struct KnownInterface { const char* name; Iface iface; };
constexpr KnownInterface kWrapped[] = {
    { "VMaterialSystem080", IF_MS },
    { "MaterialSystemHardwareConfig012", IF_HWCFG },
    { "VMaterialSystemStub001", IF_STUB },
    { "COLORCORRECTION_VERSION_1", IF_CC },
    { "ShaderSystem002", IF_SHSYS },
    { "ShaderDLL004", IF_SHDLL },
};

void* const* tableOf(Iface iface) {
    const Vtables& v = vtables();
    switch (iface) {
    case IF_MS: return v.ms;
    case IF_CTX: return v.ctx;
    case IF_HWCFG: return v.hwcfg;
    case IF_CC: return v.cc;
    case IF_SHSYS: return v.shsys;
    case IF_SHDLL: return v.shdll;
    default: return v.stub;     // IF_STUB, the only proxied interface left
    }
}

} // namespace

Shim::Shim(CreateFn realCreate, void** ourCvar, void** stockCvar)
    : realCreate_(realCreate), ourCvar_(ourCvar), stockCvar_(stockCvar) {}

Shim::~Shim() {
    if (g_factoryOwner == this) g_factoryOwner = nullptr;
}

Proxy* Shim::proxyFor(Iface iface, void* real) {
    for (size_t i = 0, n = entryCount_.load(std::memory_order_acquire); i < n; ++i)
        if (entries_[i].real.load(std::memory_order_acquire) == real && entries_[i].proxy->iface == iface)
            return entries_[i].proxy.get();

    std::lock_guard<std::mutex> lock(createMutex_);
    const size_t n = entryCount_.load(std::memory_order_relaxed);
    for (size_t i = 0; i < n; ++i)
        if (entries_[i].real.load(std::memory_order_relaxed) == real && entries_[i].proxy->iface == iface)
            return entries_[i].proxy.get();
    if (n == kMaxProxies) return nullptr;

    auto proxy = std::make_unique<Proxy>();
    proxy->vptr = tableOf(iface);
    proxy->real = real;
    proxy->shim = this;
    proxy->iface = iface;
    if (iface == IF_STUB) {
        // The stub object has a second base at +8: the stub's IMatRenderContext.
        proxy->vptr2 = vtables().stubctx;
        proxy->real2 = static_cast<char*>(real) + sizeof(void*);
    }
    Proxy* result = proxy.get();
    entries_[n].proxy = std::move(proxy);
    entries_[n].real.store(real, std::memory_order_release);
    entryCount_.store(n + 1, std::memory_order_release);
    return result;
}

void Shim::syncCvar() {
    void* ours = *ourCvar_;
    void* stock = *stockCvar_;
    if (!ours || ours == stock) return;
    *stockCvar_ = ours;
    recordControl(&rec, CTL_CVAR_SYNC, std::move(conform::Rec().h(ours).h(stock)));
}

void* Shim::createInterface(const char* name, int* returnCode) {
    syncCvar();
    int code = 0;
    void* real = realCreate_(name, &code);
    Iface wrapped = IF_CTL;
    if (real)
        for (const KnownInterface& k : kWrapped)
            if (name && strcmp(name, k.name) == 0) wrapped = k.iface;
    Proxy* proxy = wrapped != IF_CTL ? proxyFor(wrapped, real) : nullptr;
    recordControl(&rec, CTL_CREATE_INTERFACE, std::move(conform::Rec().s(name).h(real).i(proxy != nullptr).i(code)));
    if (returnCode) *returnCode = code;
    return proxy ? static_cast<void*>(proxy) : real;
}

} // namespace msc
