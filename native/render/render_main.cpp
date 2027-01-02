// g64render.dll: the entry points the thin fronts (materialsystem.dll, shaderapidx9.dll, studiorender.dll) and the in-game module
// call. The Valve-layout objects the engine and the client use are made here and handed out through G64RenderCreateInterface; the
// fronts only carry the stock file names and exports (docs/dll-regroup.md).
#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "../core/g64core.h"
#include "../matsys/diag.h"
#include "../matsys/material.h"
#include "../matsys/material_system.h"
#include "../matsys/queued_mesh.h"
#include "../matsys/render_backend.h"
#include "../matsys/studio_services.h"
#include "../sa12/proftime.h"
#include "present_records.h"

extern "C" const G64Core* G64CoreGet();   // core_link.cpp

namespace {

using PrintFn = void (*)(const char* format, ...);
PrintFn g_warning = nullptr;
void** g_cvarSlot = nullptr;   // the front's data export "cvar": the shader DLLs and vguimatsurface read it from materialsystem.dll

// To the engine's console and to the module's log: the engine's console has no file yet while the app systems start.
thread_local bool t_forwarding = false;   // a material warning on its way to the console: logged already, the spew hook skips it

void forwardWarning(const char* message) {
    if (const G64Core* core = G64CoreGet()) core->Log("materialsystem: %.*s", static_cast<int>(std::strcspn(message, "\n")), message);
    if (g_warning) {
        t_forwarding = true;
        g_warning("%s", message);
        t_forwarding = false;
    }
    else if (!G64CoreGet()) std::fputs(message, stderr);   // no engine log (offline tests)
}

// tier0's spew hook (SpewOutputFunc_t): warnings, asserts and errors of every DLL also go to the module's log, ahead of the handler
// that was there. The engine's own errors ("Could not ...") then show in the log, not only in a message box that may never paint.
using SpewFn = int (*)(int type, const char* message);
SpewFn g_previousSpew = nullptr;
constexpr int kSpewWarning = 1, kSpewError = 3;

int logSpew(int type, const char* message) {
    if (type >= kSpewWarning && type <= kSpewError && message && !t_forwarding)
        if (const G64Core* core = G64CoreGet()) core->Log("spew %d: %.*s", type, static_cast<int>(std::strcspn(message, "\n")), message);
    if (type == kSpewError)
        if (const G64Core* core = G64CoreGet()) core->LogFlush();
    return g_previousSpew ? g_previousSpew(type, message) : 0;
}

// The warnings of the material code go to the engine's log, which tier0 exports.
void connectDiagnostics() {
    if (HMODULE tier0 = GetModuleHandleA("tier0.dll")) {
        g_warning = reinterpret_cast<PrintFn>(GetProcAddress(tier0, "Warning"));
        using GetSpew = SpewFn (*)();
        using SetSpew = void (*)(SpewFn);
        const auto get = reinterpret_cast<GetSpew>(GetProcAddress(tier0, "GetSpewOutputFunc"));
        const auto set = reinterpret_cast<SetSpew>(GetProcAddress(tier0, "SpewOutputFunc"));
        if (get && set && G64CoreGet()) {
            g_previousSpew = get();
            set(&logSpew);
        }
    }
    g64ms::SetWarnSink(&forwardWarning);
    g64ms::SetNoteSink([](const char* message) {
        if (const G64Core* core = G64CoreGet()) core->Log("materialsystem: %.*s", static_cast<int>(std::strcspn(message, "\n")), message);
        else std::fprintf(stderr, "%.*s\n", static_cast<int>(std::strcspn(message, "\n")), message);   // offline tests
    });
}

}   // namespace

namespace g64ms {
void PublishCvar(ICvar* cvar) {
    if (g_cvarSlot) *g_cvarSlot = cvar;
}
}   // namespace g64ms

// The front hands over the address of its exported `cvar` variable before the first interface request.
extern "C" void G64RenderSetCvarSlot(void** slot) { g_cvarSlot = slot; }

static std::atomic<bool> g_served{ false };   // a front asked for an interface: the material system here is the game's

extern "C" void* G64RenderCreateInterface(const char* name, int* returnCode) {
    static std::once_flag diagnostics;
    std::call_once(diagnostics, connectDiagnostics);
    g_served.store(true, std::memory_order_release);
    return g64ms::MaterialSystem::instance().interfaceByName(name, returnCode);
}

// For code that binds a material only to have its proxies run (translucency.h): runs them without a bind, on the game thread, as
// QueuedRenderContext::prepareBind does. False when the material has no shader state yet, which the render thread makes in a bind: the
// caller then has to bind it.
extern "C" bool G64RenderRunProxies(g64ms::IMaterial* material, void* proxyData) {
    auto* target = static_cast<g64ms::Material*>(material);
    target->requestLoad(G64_LOAD);
    if (target->IsManuallyCreated()) target->awaitLoad();
    if (target->loadPending() || target->loadFailed()) return true;   // a bind would stand in for it and run no proxies either
    if (g64ms::Material* page = target->subRectPage()) return G64RenderRunProxies(page, proxyData);
    if (!target->shaderReady()) return false;
    target->ensureProxies();
    if (target->HasProxy()) target->CallBindProxy(proxyData);
    return true;
}

// For code of ours that writes finished vertices into a dynamic mesh (dispshadow.h). Null while another material system draws the game.
extern "C" const g64ms::KeptVerticesApi* G64RenderKeptVertices() {
    return g_served.load(std::memory_order_acquire) ? &g64ms::KeptVerticesOfMeshes() : nullptr;
}

// For the module's telemetry, game thread, once per frame: whether this material system draws the game (its device is up),
// the game thread's total wait for the render thread (pacing, drains, synchronous calls, the limit while frames are generated) and its number, the render thread's
// total busy time (executing what the game thread recorded), and the render
// thread's id (0 while the queue runs inline).
extern "C" uint64_t Sa12IdleNanoseconds();

extern "C" bool G64RenderQueueState(uint64_t* waitNanoseconds, uint64_t* waits, uint64_t* executeNanoseconds, unsigned long* renderThreadId) {
    if (!g_served.load(std::memory_order_acquire)) return false;
    g64ms::RenderBackend* live = g64ms::MaterialSystem::instance().live();
    g64ms::RenderQueue* queue = live ? live->queue() : nullptr;
    if (!queue) return false;
    const g64ms::RenderQueueStats s = queue->stats();
    *waitNanoseconds = s.waitNanoseconds + live->generatedFrameLimit().waitedNanoseconds();
    *waits = s.gameWaits;
    // Busy: time in jobs less the waits inside them (for model slots the game thread fills, for the GPU and the swap chain).
    const uint64_t idle = g64ms::StudioServices::slotWaitNanoseconds() + Sa12IdleNanoseconds();
    *executeNanoseconds = s.executeNanoseconds > idle ? s.executeNanoseconds - idle : 0;
    *renderThreadId = queue->nativeThreadId();
    return true;
}

// ---- session recording (frame_records.h)

extern "C" void Sa12SetPresentSink(void (*sink)(const G64PresentTotals&));
extern "C" void Sa12GpuPassTimes(G64GpuPasses* out);

namespace {

using g64render::PresentRecords;

PresentRecords g_presentRecords;
std::atomic<void (*)(G64GamePart, bool)> g_gamePart{nullptr};

void presented(const G64PresentTotals& totals) {
    g64ms::RenderBackend* const live = g_served.load(std::memory_order_acquire) ? g64ms::MaterialSystem::instance().live() : nullptr;
    const g64ms::RenderQueue* const queue = live ? live->queue() : nullptr;
    PresentRecords::Queue state;
    if (queue) state = {queue->framesExecuted(), queue->starvedNanoseconds(), queue->threaded()};
    state.slotWaitNanoseconds = g64ms::StudioServices::slotWaitNanoseconds();
    g_presentRecords.write(totals, state, Sa12GpuPassTimes);
}

}   // namespace

extern "C" void G64RenderRecordFrames(bool on, void (*part)(G64GamePart part, bool begins)) {
    if (on && part) g_gamePart.store(part, std::memory_order_release);      // kept afterwards: the game thread may be inside a wait
    g64ms::RenderQueue::setWaitObserver(on && part ? [](bool begins) { g_gamePart.load(std::memory_order_acquire)(G64GamePart::RenderWait, begins); } : nullptr);
    g64ms::MaterialSystem::setPartObserver(on ? part : nullptr);
    Sa12SetPresentSink(on ? presented : nullptr);
}

extern "C" uint32_t G64RenderTakeFrames(G64PresentRecord* out, uint32_t capacity, uint64_t* dropped) {
    return g_presentRecords.take(out, capacity, dropped);
}

extern "C" bool G64RenderGpuPasses(G64GpuPasses* out) { return g_presentRecords.gpuPasses(out); }

extern "C" bool G64RenderClosedFrames(uint64_t* closed, unsigned long* renderThread) {
    if (!g_served.load(std::memory_order_acquire)) return false;
    g64ms::RenderBackend* const live = g64ms::MaterialSystem::instance().live();
    const g64ms::RenderQueue* const queue = live ? live->queue() : nullptr;
    if (!queue) return false;
    *closed = queue->frameNumber();
    *renderThread = queue->nativeThreadId();
    return true;
}
