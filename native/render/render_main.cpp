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
#include "frame_records.h"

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
// the game thread's total wait for the render thread (pacing, drains, synchronous calls) and its number, the render thread's
// total busy time (executing what the game thread recorded), and the render
// thread's id (0 while the queue runs inline).
extern "C" uint64_t Sa12IdleNanoseconds();

extern "C" bool G64RenderQueueState(uint64_t* waitNanoseconds, uint64_t* waits, uint64_t* executeNanoseconds, unsigned long* renderThreadId) {
    if (!g_served.load(std::memory_order_acquire)) return false;
    g64ms::RenderBackend* live = g64ms::MaterialSystem::instance().live();
    g64ms::RenderQueue* queue = live ? live->queue() : nullptr;
    if (!queue) return false;
    const g64ms::RenderQueueStats s = queue->stats();
    *waitNanoseconds = s.waitNanoseconds;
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

// Written by the thread that presents, one record per Present; emptied by the recorder's worker.
class PresentRecords {
public:
    void write(const G64PresentTotals& now);
    uint32_t take(G64PresentRecord* out, uint32_t capacity, uint64_t* dropped);
    bool gpuPasses(G64GpuPasses* out);

private:
    static constexpr uint64_t kCapacity = 4096;         // several seconds of frames
    static constexpr uint64_t kGpuPassPeriod = 32;      // presents between two copies of the GPU's time per kind of work

    // The writer's: the totals at the end of the Present before.
    struct Before {
        G64PresentTotals totals{};
        uint64_t end = 0, starvedNanoseconds = 0, slotWaitNanoseconds = 0;
    } before_;
    double nanosecondsPerTick_ = 0;

    std::atomic<uint64_t> written_{0}, taken_{0}, dropped_{0};
    G64PresentRecord records_[kCapacity] = {};

    // Two copies: the writer fills the one `gpuPassesShown_` does not name, then names it. The reader copies within the
    // kGpuPassPeriod frames before the writer comes back to that one, and checks that it did.
    std::atomic<uint64_t> gpuPassesShown_{0};
    uint64_t gpuPassesTaken_ = 0;                       // reader
    G64GpuPasses gpuPassCopies_[2] = {};
};

uint32_t nanosecondsBetween(uint64_t before, uint64_t now, double nanosecondsPerTick) {
    if (now <= before) return 0;
    const double nanoseconds = double(now - before) * nanosecondsPerTick;
    return nanoseconds >= double(UINT32_MAX) ? UINT32_MAX : uint32_t(nanoseconds);
}
uint32_t countBetween(uint64_t before, uint64_t now) {
    return now <= before ? 0 : uint32_t(std::min<uint64_t>(now - before, UINT32_MAX));
}

void PresentRecords::write(const G64PresentTotals& now) {
    const uint64_t started = sa12::ProfNow();
    const uint64_t end = __rdtsc();
    const bool first = before_.end == 0;
    if (first || now.presents % 1024 == 0) nanosecondsPerTick_ = 1e9 / sa12::ProfFrequency();
    const double ns = nanosecondsPerTick_;

    g64ms::RenderBackend* const live = g_served.load(std::memory_order_acquire) ? g64ms::MaterialSystem::instance().live() : nullptr;
    const g64ms::RenderQueue* const queue = live ? live->queue() : nullptr;
    const uint64_t starved = queue ? queue->starvedNanoseconds() : 0;
    const uint64_t slotWait = g64ms::StudioServices::slotWaitNanoseconds();

    const uint64_t at = written_.load(std::memory_order_relaxed);
    if (at - taken_.load(std::memory_order_acquire) >= kCapacity) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
    } else if (!first) {
        const G64PresentTotals& last = before_.totals;
        G64PresentRecord& r = records_[at % kCapacity];
        r = {};
        r.end = end;
        r.queueFrame = queue ? queue->framesExecuted() : G64PresentRecord::NoQueueFrame;   // the frame whose last command this is
        r.present = now.presents;
        if (now.gpuFrames > last.gpuFrames && now.gpuFrequency) {
            constexpr uint64_t kPresentsUntilTimed = 2;     // Frame::Frames slots less one: the slot that Present frees is that old
            r.gpuPresent = now.presents > kPresentsUntilTimed ? now.presents - kPresentsUntilTimed : 0;
            r.gpuNs = nanosecondsBetween(last.gpu, now.gpu, 1e9 / double(now.gpuFrequency) / double(now.gpuFrames - last.gpuFrames));
        }
        r.wallNs = nanosecondsBetween(before_.end, end, ns);
        r.starvedNs = countBetween(before_.starvedNanoseconds, starved);
        r.slotWaitNs = countBetween(before_.slotWaitNanoseconds, slotWait);
        r.gpuWaitNs = nanosecondsBetween(last.gpuWait, now.gpuWait, ns);
        r.swapWaitNs = nanosecondsBetween(last.swapWait, now.swapWait, ns);
        r.swapCallNs = nanosecondsBetween(last.swapCall, now.swapCall, ns);
        r.drawNs = nanosecondsBetween(last.draw, now.draw, ns);
        r.commitNs = nanosecondsBetween(last.commit, now.commit, ns);
        r.passNs = nanosecondsBetween(last.pass, now.pass, ns);
        r.texturesNs = nanosecondsBetween(last.textures, now.textures, ns);
        r.recordNs = nanosecondsBetween(last.record, now.record, ns);
        r.pipelinesNs = nanosecondsBetween(last.pipelines, now.pipelines, ns);
        r.presentNs = nanosecondsBetween(last.present, now.present, ns);
        r.draws = countBetween(last.draws, now.draws);
        r.drawCalls = countBetween(last.drawCalls, now.drawCalls);
        r.passes = countBetween(last.passes, now.passes);
        r.skipped = countBetween(last.skipped, now.skipped);
        r.waiting = countBetween(last.waiting, now.waiting);
        r.pipelinesMade = countBetween(last.pipelinesMade, now.pipelinesMade);
        r.shadersCompiled = countBetween(last.shadersCompiled, now.shadersCompiled);
        r.shadersLoaded = countBetween(last.shadersLoaded, now.shadersLoaded);
        r.uploads = countBetween(last.uploads, now.uploads);
        r.uploadBytes = countBetween(last.uploadBytes, now.uploadBytes);
        r.constantBytes = countBetween(last.constantBytes, now.constantBytes);
        r.submits = countBetween(last.submits, now.submits);
        r.threaded = queue && queue->threaded();
        r.ownNs = nanosecondsBetween(started, sa12::ProfNow(), ns);
        written_.store(at + 1, std::memory_order_release);
    }
    if (now.presents % kGpuPassPeriod == 0) {
        const uint64_t next = gpuPassesShown_.load(std::memory_order_relaxed) + 1;
        Sa12GpuPassTimes(&gpuPassCopies_[next % 2]);
        gpuPassesShown_.store(next, std::memory_order_release);
    }
    before_ = {now, end, starved, slotWait};
}

uint32_t PresentRecords::take(G64PresentRecord* out, uint32_t capacity, uint64_t* dropped) {
    uint64_t at = taken_.load(std::memory_order_relaxed);
    const uint64_t written = written_.load(std::memory_order_acquire);
    uint32_t count = 0;
    while (at < written && count < capacity) out[count++] = records_[at++ % kCapacity];
    taken_.store(at, std::memory_order_release);
    *dropped = dropped_.load(std::memory_order_relaxed);
    return count;
}

bool PresentRecords::gpuPasses(G64GpuPasses* out) {
    const uint64_t shown = gpuPassesShown_.load(std::memory_order_acquire);
    if (shown == gpuPassesTaken_) return false;
    *out = gpuPassCopies_[shown % 2];
    std::atomic_thread_fence(std::memory_order_acquire);
    if (gpuPassesShown_.load(std::memory_order_relaxed) != shown) return false;     // it may be half written: the next call takes the newer one
    gpuPassesTaken_ = shown;
    return true;
}

PresentRecords g_presentRecords;

}   // namespace

extern "C" void G64RenderRecordFrames(bool on, void (*enterWait)(bool begins)) {
    g64ms::RenderQueue::setWaitObserver(on ? enterWait : nullptr);
    Sa12SetPresentSink(on ? [](const G64PresentTotals& totals) { g_presentRecords.write(totals); } : nullptr);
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
