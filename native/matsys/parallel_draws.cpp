#include "parallel_draws.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <string>

#include "../sa12/sa12_parallel.h"
#include "diag.h"
#include "immediate_context.h"
#include "lightmaps.h"
#include "material.h"
#include "render_context.h"
#include "shader_system.h"
#include "shader_util.h"

namespace g64ms {

namespace {
constexpr int kMaxDropsInARow = 6;   // the wait after a drop doubles up to 31 buffers
}

// One worker: its recorder (sa12's API, renderer and command lists), the material system's context over it, and its thread.
struct ParallelDraws::Kit {
    Sa12Recorder* recorder = nullptr;
    std::unique_ptr<ShaderUtil> util;
    std::unique_ptr<ImmediateContext> immediate;
    std::unique_ptr<RenderContext> context;
    DrawRunThread thread;
    std::atomic<uint32_t> go{0};
    std::atomic<uint32_t> done{0};
    size_t begin = 0, end = 0;          // the slice: commands_[begin, end)
    const char* hazard = nullptr;       // the worker's first in the last run
    std::thread worker;
};

// What the render thread's context holds that a dropped run has to put back before it is drawn again. The context here only holds
// state: nothing draws with it.
struct ParallelDraws::SavedState {
    explicit SavedState(const ParallelDrawsParts& parts)
        : util(parts.config, parts.lightmaps),
          immediate(parts.api, parts.device),
          context(RenderContextParts{parts.api, parts.device, immediate, parts.lightmaps, util, parts.textures, parts.queries,
                                     parts.hiddenMaterial, nullptr, parts.hardware}) {}
    ShaderUtil util;
    ImmediateContext immediate;
    RenderContext context;
    int lightmapPage = LightmapPages::kInvalidPage;
    Material* material = nullptr;
    IMaterialVar** materialParams = nullptr;
};

ParallelDraws::ParallelDraws(const ParallelDrawsParts& parts) : parts_(parts) {}

std::unique_ptr<ParallelDraws> ParallelDraws::create(const ParallelDrawsParts& parts) {
    int workers = parts.workers > 0 ? parts.workers : static_cast<int>(std::thread::hardware_concurrency() / 2);
    workers = (std::min)(workers, kMaxDrawWorkers);
    if (workers < 2) return nullptr;
    std::unique_ptr<ParallelDraws> self(new ParallelDraws(parts));
    for (int k = 0; k < workers; ++k) {
        auto kit = std::make_unique<Kit>();
        kit->util = std::make_unique<ShaderUtil>(parts.config, parts.lightmaps);
        kit->util->copySettingsFrom(parts.util);
        kit->recorder = Sa12CreateRecorder(kit->util.get());
        IShaderAPI& api = *Sa12RecorderApi(kit->recorder);
        kit->util->setShaderApi(&api);
        kit->immediate = std::make_unique<ImmediateContext>(api, parts.device);
        kit->context = std::make_unique<RenderContext>(RenderContextParts{api, parts.device, *kit->immediate, parts.lightmaps, *kit->util,
                                                                          parts.textures, parts.queries, parts.hiddenMaterial, nullptr,
                                                                          parts.hardware});
        kit->thread = DrawRunThread{k + 1, &self->abort_, nullptr, kit->context.get()};
        Kit& made = *kit;
        self->kits_.push_back(std::move(kit));
        std::string error;
        if (!parts.shaders.addDrawSlot(k + 1, api, *made.util, parts.copiesFolder, error)) {
            Warn("parallel draws: off, %s\n", error.c_str());
            return nullptr;
        }
    }
    for (auto& kit : self->kits_) {
        Kit& k = *kit;
        k.worker = std::thread([raw = self.get(), &k] { raw->workerMain(k); });
        SetThreadDescription(static_cast<HANDLE>(k.worker.native_handle()), L"g64 draw worker");
    }
    self->saved_ = std::make_unique<SavedState>(parts);
    Note("parallel draws: %d workers", workers);
    return self;
}

ParallelDraws::~ParallelDraws() {
    stopping_.store(true, std::memory_order_release);
    for (auto& kit : kits_) {
        if (!kit->worker.joinable()) continue;
        kit->go.fetch_add(1, std::memory_order_release);
        kit->go.notify_one();
        kit->worker.join();
    }
    for (auto& kit : kits_) {
        kit->context.reset();
        kit->immediate.reset();
        Sa12DestroyRecorder(kit->recorder);
    }
}

void ParallelDraws::workerMain(Kit& kit) {
    uint32_t seen = 0;
    for (;;) {
        kit.go.wait(seen, std::memory_order_acquire);
        seen = kit.go.load(std::memory_order_acquire);
        if (stopping_.load(std::memory_order_acquire)) return;
        kit.thread.hazard = nullptr;
        kit.thread.deferred.clear();
        t_drawRun = &kit.thread;
        Sa12RecorderEnter(kit.recorder);
        for (size_t i = kit.begin; i < kit.end && !abort_.load(std::memory_order_relaxed); ++i)
            commands_[i].run(kit.context.get(), commands_[i].payload);
        const char* apiHazard = Sa12RecorderLeave(kit.recorder);
        t_drawRun = nullptr;
        kit.hazard = kit.thread.hazard ? kit.thread.hazard : apiHazard;
        kit.done.store(seen, std::memory_order_release);
        kit.done.notify_one();
    }
}

int ParallelDraws::weightOf(const CommandRef& command, bool wait) const {
    switch (command.kind) {
    case CommandKind::State: return 0;
    case CommandKind::Draw: return 1;
    case CommandKind::Slot: {
        if (!parts_.slotWeight) return -1;
        const SlotWeight slot = parts_.slotWeight(command.payload, wait);
        return slot.filled && slot.parallel ? static_cast<int>(slot.draws) : -1;
    }
    case CommandKind::Serial: break;
    }
    return -1;
}

void ParallelDraws::runSerial(size_t begin, size_t end, void* executor) {
    for (size_t i = begin; i < end; ++i) commands_[i].run(executor, commands_[i].payload);
}

// A run is [first, last) of state and draw commands. The render thread does not wait for a model slot the game thread is still
// filling: the run ends before it, and the slot starts the next run once it is filled (the serial path would wait for it there too).
void ParallelDraws::execute(const FrameBuffer& buffer, void* executor) {
    buffer.collect(commands_);
    weights_.assign(commands_.size(), 0);
    const uint64_t minRun = 2 * static_cast<uint64_t>((std::max)(parts_.minSliceDraws, 1));
    size_t ordinal = 0;
    for (size_t i = 0; i < commands_.size();) {
        const int first = weightOf(commands_[i], true);
        if (first < 0) {
            commands_[i].run(executor, commands_[i].payload);
            ++i;
            continue;
        }
        uint64_t draws = static_cast<uint64_t>(first);
        weights_[i] = first;
        size_t end = i + 1;
        for (; end < commands_.size(); ++end) {
            const int weight = weightOf(commands_[end], false);
            if (weight < 0) break;
            weights_[end] = weight;
            draws += static_cast<uint64_t>(weight);
        }
        bool kept = false;
        if (draws >= minRun && executor == &parts_.context) {
            if (ordinal >= backoff_.size()) backoff_.resize(ordinal + 1);
            Backoff& backoff = backoff_[ordinal++];
            if (backoff.wait > 0) {
                --backoff.wait;
            } else {
                const RunResult result = runParallel(i, end, draws);
                kept = result == RunResult::Kept;
                if (kept) {
                    backoff.drops = 0;
                } else if (result == RunResult::Dropped) {
                    backoff.drops = static_cast<uint8_t>((std::min)(backoff.drops + 1, kMaxDropsInARow));
                    backoff.wait = static_cast<uint16_t>((1u << (backoff.drops - 1)) - 1);
                }
            }
        }
        if (kept) {
            tally(draws, 0);
        } else {
            runSerial(i, end, executor);
            tally(0, draws);
        }
        i = end;
    }
}

ParallelDraws::RunResult ParallelDraws::runParallel(size_t begin, size_t end, uint64_t draws) {
    const int slices = static_cast<int>((std::min<uint64_t>)(kits_.size(), draws / static_cast<uint64_t>((std::max)(parts_.minSliceDraws, 1))));
    if (slices < 2) return RunResult::NotRun;
    // Slice bounds by draws: a boundary follows the command that reaches the slice's share.
    std::array<size_t, kMaxDrawWorkers + 1> bounds{};
    bounds[0] = begin;
    int made = 1;
    uint64_t reached = 0;
    for (size_t i = begin; i < end && made < slices; ++i) {
        reached += static_cast<uint64_t>(weights_[i]);
        if (reached * static_cast<uint64_t>(slices) >= draws * static_cast<uint64_t>(made)) bounds[static_cast<size_t>(made++)] = i + 1;
    }
    const int n = made;
    bounds[static_cast<size_t>(n)] = end;
    if (n < 2) return RunResult::NotRun;

    std::array<Sa12Recorder*, kMaxDrawWorkers> recorders{};
    for (int k = 0; k < n; ++k) recorders[static_cast<size_t>(k)] = kits_[static_cast<size_t>(k)]->recorder;
    parts_.shaders.prepareDrawSlots();
    abort_.store(false, std::memory_order_relaxed);
    if (!Sa12RunBegin(recorders.data(), n, &abort_)) return RunResult::NotRun;

    RenderContext& primary = parts_.context;
    SavedState* const saved = saved_.get();
    saved->context.copyDrawState(primary);
    saved->util.copySettingsFrom(parts_.util);
    saved->lightmapPage = parts_.lightmaps.currentPage();
    saved->material = primary.immediate().currentMaterial();
    saved->materialParams = saved->material ? saved->material->renderParams() : nullptr;

    // Each slice's worker starts from the state the render thread has reached when it gets there; the render thread goes on through
    // the slice's commands without their draws.
    replayThread_.hazard = nullptr;
    t_drawRun = &replayThread_;
    Sa12RunReplay(true);
    for (int k = 0; k < n; ++k) {
        Kit& kit = *kits_[static_cast<size_t>(k)];
        Sa12RecorderLoad(kit.recorder);
        kit.context->copyDrawState(primary);
        kit.util->copySettingsFrom(parts_.util);
        parts_.lightmaps.copyCurrentPage(0, kit.thread.slot);
        if (Material* current = primary.immediate().currentMaterial()) current->copyRenderParams(0, kit.thread.slot);
        kit.begin = bounds[static_cast<size_t>(k)];
        kit.end = bounds[static_cast<size_t>(k) + 1];
        kit.hazard = nullptr;
        kit.go.fetch_add(1, std::memory_order_release);
        kit.go.notify_one();
        for (size_t i = kit.begin; i < kit.end && !abort_.load(std::memory_order_relaxed); ++i)
            if (commands_[i].kind != CommandKind::Draw) commands_[i].run(&primary, commands_[i].payload);
    }
    Sa12RunReplay(false);
    t_drawRun = nullptr;
    const char* hazard = replayThread_.hazard;
    for (int k = 0; k < n; ++k) {
        Kit& kit = *kits_[static_cast<size_t>(k)];
        const uint32_t expected = kit.go.load(std::memory_order_relaxed);
        for (uint32_t done = kit.done.load(std::memory_order_acquire); done != expected; done = kit.done.load(std::memory_order_acquire))
            kit.done.wait(done, std::memory_order_acquire);
        if (!hazard) hazard = kit.hazard;
    }
    const bool keep = !abort_.load(std::memory_order_acquire);
    if (Sa12RunEnd(recorders.data(), n, keep)) {
        primary.forgetDynamicUpload();
        for (int k = 0; k < n; ++k)
            for (const DrawRunThread::Deferred& d : kits_[static_cast<size_t>(k)]->thread.deferred) d.apply(d.owner, d.item, d.value);
        ++totals_.runs;
        ++window_.runs;
        return RunResult::Kept;
    }

    primary.copyDrawState(saved->context);
    parts_.util.copySettingsFrom(saved->util);
    parts_.lightmaps.setCurrentPage(saved->lightmapPage);
    if (saved->material) saved->material->setRenderParams(saved->materialParams);
    if (!hazard) hazard = "the end of the scene between slices";
    ++totals_.dropped;
    ++window_.dropped;
    totals_.lastHazard = hazard;
    countHazard(hazard);
    return RunResult::Dropped;
}

void ParallelDraws::countHazard(const char* why) {
    for (Window::Reason& reason : window_.reasons) {
        if (!reason.why) reason.why = why;
        if (reason.why == why || !std::strcmp(reason.why, why)) {
            ++reason.count;
            return;
        }
    }
    ++window_.otherReasons;
}

void ParallelDraws::tally(uint64_t workerDraws, uint64_t renderThreadDraws) {
    totals_.workerDraws += workerDraws;
    totals_.renderThreadDraws += renderThreadDraws;
    Window& w = window_;
    w.workerDraws += workerDraws;
    w.renderThreadDraws += renderThreadDraws;
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (w.since == 0) w.since = now;
    if (now - w.since < 10) return;
    std::string reasons;
    for (const Window::Reason& reason : w.reasons) {
        if (!reason.why) break;
        reasons += (reasons.empty() ? " (" : ", ") + std::string(reason.why) + ": " + std::to_string(reason.count);
    }
    if (w.otherReasons) reasons += ", other: " + std::to_string(w.otherReasons);
    if (!reasons.empty()) reasons += ")";
    Note("parallel draws in the last %lld s: %llu on %d workers, %llu on the render thread; %llu runs, %llu dropped%s",
         static_cast<long long>(now - w.since), static_cast<unsigned long long>(w.workerDraws), workers(),
         static_cast<unsigned long long>(w.renderThreadDraws), static_cast<unsigned long long>(w.runs), static_cast<unsigned long long>(w.dropped),
         reasons.c_str());
    w = Window{};
    w.since = now;
}

}   // namespace g64ms
