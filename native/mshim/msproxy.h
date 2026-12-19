// Recording proxy for the stock materialsystem.dll's interfaces.
//
// The shim asks the stock DLL for an interface (Shim::createInterface) and hands out a proxy in its
// place: an object with the same vtable shape whose slots forward to the real object. The typed slots
// of mstyped.inc record their arguments and results; every other slot goes through a thunk
// (msthunks.asm) that records the slot number and tail-jumps to the real slot with all registers and
// stack arguments unchanged. Objects the stock DLL returns are proxied where the design asks for it
// (IMatRenderContext from GetRenderContext, IMaterialSystemHardwareConfig from GetHardwareConfig);
// IMaterial, ITexture, IMesh and IMaterialVar pointers are passed through and recorded by identity,
// because a pointer handed back into a thunked slot must still be the stock object (docs/materialsystem-
// shim.md, "Why objects are not proxied").
#pragma once
#include "mstrace.h"
#include <array>
#include <memory>
#include <mutex>

extern "C" void ms_rec_simple(void* self, unsigned code);

namespace msc {

class Shim;

// Layout the thunks rely on: the real object at +16 (and, for the second base of the stub, at +24, which
// is where the thunk finds it when it is entered with self = &proxy + 8).
struct Proxy {
    void* const* vptr;      // +0
    void* const* vptr2;     // +8: second base of the stub (the stub's IMatRenderContext), else unused
    void* real;             // +16
    void* real2;            // +24
    Shim* shim;             // +32
    Iface iface;
};
static_assert(offsetof(Proxy, real) == 16 && offsetof(Proxy, real2) == 24, "msthunks.asm loads the real object from [self+16]");

class Shim {
public:
    using CreateFn = void* (*)(const char* name, int* returnCode);

    // realCreate: the stock DLL's CreateInterface. ourCvar and stockCvar: the data export `cvar` of the
    // shim and of the stock DLL (the engine writes the first; the stock DLL reads the second).
    Shim(CreateFn realCreate, void** ourCvar, void** stockCvar);
    ~Shim();
    Shim(const Shim&) = delete;
    Shim& operator=(const Shim&) = delete;

    // CreateInterface of the stock DLL, with the interfaces of the design wrapped (see the file comment).
    void* createInterface(const char* name, int* returnCode);

    // The proxy for a real object, made on first use. Null when the table of proxies is full.
    Proxy* proxyFor(Iface iface, void* real);

    Recorder rec;

private:
    static constexpr size_t kMaxProxies = 64;

    struct Entry {
        std::atomic<void*> real{nullptr};   // published last, so a reader that sees it sees the proxy
        std::unique_ptr<Proxy> proxy;
    };

    void syncCvar();

    CreateFn realCreate_;
    void** ourCvar_;
    void** stockCvar_;
    std::mutex createMutex_;
    std::array<Entry, kMaxProxies> entries_;
    std::atomic<size_t> entryCount_{0};
};

} // namespace msc
