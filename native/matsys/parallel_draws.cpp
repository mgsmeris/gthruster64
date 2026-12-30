#include "parallel_draws.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <numeric>
#include <string>
#include <utility>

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
constexpr int kMaxDropsInARow = 6;      // the wait after runs that kept nothing doubles up to 31 buffers
constexpr int kMaxCutsPerStretch = 4;   // each cut costs up to a slice drawn twice: after this many the render thread draws the rest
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
    Hazard hazard;                      // the worker's first in the last run
    std::thread worker;
};

// What the render thread's context held when a run began, to go back to when the run is not kept whole. The context here only holds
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
    DrawValues materialValues;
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
        kit->thread = DrawRunThread{k + 1, &self->cut_, 0, nullptr, kit->context.get()};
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
        size_t i = kit.begin;
        for (; i < kit.end && !cut_.Covers(kit.thread.slice); ++i) commands_[i].run(kit.context.get(), commands_[i].payload);
        const char* apiHazard = Sa12RecorderLeave(kit.recorder);
        t_drawRun = nullptr;
        kit.hazard = {kit.thread.hazard ? kit.thread.hazard : apiHazard, kit.thread.slice, i > kit.begin ? i - 1 : i};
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
    // The commands between two that no run can hold; its runs share a backoff.
    struct Stretch {
        bool begun = false;
        bool waiting = false;
        bool sceneEndTaken = false;
        int cuts = 0;
    } stretch;
    size_t stretches = 0;
    const auto drawsOf = [this](size_t from, size_t to) {
        return std::accumulate(weights_.begin() + static_cast<ptrdiff_t>(from), weights_.begin() + static_cast<ptrdiff_t>(to), uint64_t{0});
    };
    for (size_t i = 0; i < commands_.size();) {
        const int first = weightOf(commands_[i], true);
        if (first < 0) {
            commands_[i].run(executor, commands_[i].payload);
            ++i;
            stretch = {};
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
        RunOutcome outcome;
        if (draws >= minRun && executor == &parts_.context) {
            if (!stretch.begun) {
                stretch.begun = true;
                if (++stretches > backoff_.size()) backoff_.resize(stretches);
                uint16_t& wait = backoff_[stretches - 1].wait;
                stretch.waiting = wait > 0;
                if (stretch.waiting) --wait;
            }
            if (!stretch.waiting && stretch.cuts < kMaxCutsPerStretch) {
                // The scene's passes come with the next draw of the interface, and a run whose first slice holds that draw keeps
                // nothing. The render thread takes the commands through the first one that draws itself and the run starts with
                // the rest, weighed again. Once in a stretch: a first draw that is not the interface's leaves the passes pending.
                if (!stretch.sceneEndTaken && Sa12SceneEndPending()) {
                    stretch.sceneEndTaken = true;
                    size_t taken = i;
                    while (weights_[taken] == 0) ++taken;   // there is one: the stretch has draws
                    ++taken;
                    runSerial(i, taken, executor);
                    tally(0, drawsOf(i, taken));
                    i = taken;
                    continue;
                }
                outcome = runParallel(i, end, draws);
            }
        }
        if (outcome.result == RunResult::NotRun) {
            outcome.kept = i;
            outcome.resume = end;
        } else {
            Backoff& backoff = backoff_[stretches - 1];
            if (outcome.kept > i) {
                backoff = {};
            } else {
                backoff.drops = static_cast<uint8_t>((std::min)(backoff.drops + 1, kMaxDropsInARow));
                backoff.wait = static_cast<uint16_t>((1u << (backoff.drops - 1)) - 1);
            }
            if (outcome.result == RunResult::Cut) ++stretch.cuts;
        }
        runSerial(outcome.kept, outcome.resume, executor);
        tally(drawsOf(i, outcome.kept), drawsOf(outcome.kept, outcome.resume));
        i = outcome.resume;
    }
}

// The slice's state commands on the render thread, without its draws: until the slice is known not to be kept.
void ParallelDraws::replayState(size_t begin, size_t end, int slice) {
    replayThread_.slice = slice;
    for (size_t i = begin; i < end && !cut_.Covers(slice); ++i) {
        if (commands_[i].kind == CommandKind::Draw) continue;
        commands_[i].run(&parts_.context, commands_[i].payload);
        const char* hazard = replayThread_.hazard ? replayThread_.hazard : Sa12RunReplayHazard();
        if (!hazard) continue;
        replayHazard_ = {hazard, slice, i};
        return;
    }
}

bool ParallelDraws::rewindTo(size_t begin, size_t to) {
    const SavedState& saved = *saved_;
    Sa12RunRewind();
    parts_.context.copyDrawState(saved.context);
    parts_.util.copySettingsFrom(saved.util);
    parts_.lightmaps.setCurrentPage(saved.lightmapPage);
    if (saved.material) saved.material->setDrawValues(saved.materialValues);
    if (to == begin) return true;
    cut_.Reset();
    replayThread_.hazard = nullptr;
    ForcedHazard* const forced = std::exchange(replayThread_.forced, nullptr);
    t_drawRun = &replayThread_;
    Sa12RunReplay(true);
    replayState(begin, to, 0);
    Sa12RunReplay(false);
    t_drawRun = nullptr;
    replayThread_.forced = forced;
    return !cut_.Covers(0);
}

ParallelDraws::RunOutcome ParallelDraws::runParallel(size_t begin, size_t end, uint64_t draws) {
    const int slices = static_cast<int>((std::min<uint64_t>)(kits_.size(), draws / static_cast<uint64_t>((std::max)(parts_.minSliceDraws, 1))));
    if (slices < 2) return {};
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
    if (n < 2) return {};

    std::array<Sa12Recorder*, kMaxDrawWorkers> recorders{};
    for (int k = 0; k < n; ++k) recorders[static_cast<size_t>(k)] = kits_[static_cast<size_t>(k)]->recorder;
    parts_.shaders.prepareDrawSlots();
    cut_.Reset();
    if (!Sa12RunBegin(recorders.data(), n, &cut_)) return {};

    RenderContext& primary = parts_.context;
    SavedState* const saved = saved_.get();
    saved->context.copyDrawState(primary);
    saved->util.copySettingsFrom(parts_.util);
    saved->lightmapPage = parts_.lightmaps.currentPage();
    saved->material = primary.immediate().currentMaterial();
    saved->materialValues = saved->material ? saved->material->drawValues() : DrawValues{};

    // Each slice's worker starts from the state the render thread has reached when it gets there; the render thread goes on through
    // the slice's commands without their draws.
    replayThread_.hazard = nullptr;
    replayThread_.deferred.clear();
    replayHazard_ = {};
    t_drawRun = &replayThread_;
    Sa12RunReplay(true);
    int started = 0;
    for (; started < n && !cut_.Covers(started); ++started) {
        Kit& kit = *kits_[static_cast<size_t>(started)];
        Sa12RecorderLoad(kit.recorder);
        kit.context->copyDrawState(primary);
        kit.util->copySettingsFrom(parts_.util);
        parts_.lightmaps.copyCurrentPage(0, kit.thread.slot);
        if (Material* current = primary.immediate().currentMaterial()) current->copyDrawValues(0, kit.thread.slot);
        kit.thread.slice = started;
        kit.begin = bounds[static_cast<size_t>(started)];
        kit.end = bounds[static_cast<size_t>(started) + 1];
        kit.go.fetch_add(1, std::memory_order_release);
        kit.go.notify_one();
        replayState(kit.begin, kit.end, started);
    }
    Sa12RunReplay(false);
    t_drawRun = nullptr;
    for (int k = 0; k < started; ++k) {
        Kit& kit = *kits_[static_cast<size_t>(k)];
        const uint32_t expected = kit.go.load(std::memory_order_relaxed);
        for (uint32_t done = kit.done.load(std::memory_order_acquire); done != expected; done = kit.done.load(std::memory_order_acquire))
            kit.done.wait(done, std::memory_order_acquire);
    }

    const int whole = (std::min)(n, cut_.First());
    int keep = Sa12RunKeepable(recorders.data(), whole);
    RunOutcome outcome{RunResult::Kept, end, end};
    if (keep < n) {
        outcome = {RunResult::Cut, bounds[static_cast<size_t>(keep)], bounds[static_cast<size_t>(keep) + 1]};
        const char* hazard = "the end of the scene between slices";
        if (keep == whole) {
            // through the command that met the hazard; both threads that ran the slice may have met one
            const Hazard& drawn = kits_[static_cast<size_t>(keep)]->hazard;
            const Hazard& replayed = replayHazard_.slice == keep ? replayHazard_ : Hazard{};
            const Hazard& last = replayed.why && (!drawn.why || replayed.command > drawn.command) ? replayed : drawn;
            hazard = last.why;
            outcome.resume = last.command + 1;
        }
        if (!rewindTo(begin, outcome.kept)) {
            keep = 0;
            outcome.kept = begin;
            rewindTo(begin, begin);
        }
        totals_.lastHazard = hazard;
        countHazard(hazard);
    }
    Sa12RunEnd(recorders.data(), n, keep);
    if (keep > 0) primary.forgetDynamicUpload();
    const auto applyDeferred = [](DrawRunThread& thread) {
        for (const DrawRunThread::Deferred& d : thread.deferred) d.apply(d.owner, d.item, d.value);
    };
    applyDeferred(replayThread_);
    for (int k = 0; k < keep; ++k) applyDeferred(kits_[static_cast<size_t>(k)]->thread);
    ++(keep == n ? totals_.runs : keep > 0 ? totals_.cut : totals_.dropped);
    ++(keep == n ? window_.runs : keep > 0 ? window_.cut : window_.dropped);
    return outcome;
}

void ParallelDraws::forceHazard(ForcedHazard* hazard) {
    replayThread_.forced = hazard;
    for (auto& kit : kits_) kit->thread.forced = hazard;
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
    Note("parallel draws in the last %lld s: %llu on %d workers, %llu on the render thread; %llu runs, %llu cut short, %llu dropped%s",
         static_cast<long long>(now - w.since), static_cast<unsigned long long>(w.workerDraws), workers(),
         static_cast<unsigned long long>(w.renderThreadDraws), static_cast<unsigned long long>(w.runs),
         static_cast<unsigned long long>(w.cut), static_cast<unsigned long long>(w.dropped),
         reasons.c_str());
    w = Window{};
    w.since = now;
}

}   // namespace g64ms
