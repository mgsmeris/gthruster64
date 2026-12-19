// Replay of a recorded datacache trace against another implementation of the same interfaces (through a
// proxy from shim.h, so the replay observes the target exactly as the recording observed the original).
//
// Each recorded call is decoded from the signature table, made on the target, observed with the same deep
// hashers, and compared with the recorded outcome. Pointers the recording returned (a studiohdr_t, a
// section) stand for pointers the target returned: the driver maps one to the other as it goes, so a later
// call that passes the recorded pointer passes the live one. Notifications from the target are collected and
// compared, in order, with the recorded ones. Phase 1 replays against implementations that answer at once, so
// the first answer is the settled answer (docs/datacache-rewrite.md 5.2).
#pragma once
#include "shim.h"

#include <deque>
#include <map>
#include <sstream>
#include <tuple>

namespace g64dc {
namespace shim {

inline bool g_traceReplay = false;   // prints each call before it is made, to find where a crash happened
inline bool g_dumpReplay = false;    // prints each recorded call with its arguments and recorded outcome

template <class T>
void dumpArg(const T& value) {
    if constexpr (std::is_same_v<T, const char*>) std::printf(" \"%s\"", value ? value : "(null)");
    else if constexpr (std::is_same_v<T, float>) std::printf(" %g", value);
    else if constexpr (std::is_pointer_v<T>) std::printf(" %s", value ? "ptr" : "null");
    else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) std::printf(" %lld", static_cast<long long>(value));
    else std::printf(" out");
}

struct Mismatch {
    uint64_t seq = 0;
    int iface = 0;
    int slot = 0;
    std::string detail;
};

// The objects a replay supplies where the recording passed one of the engine's own.
struct ReplayHost {
    void* factory = nullptr;       // the argument of Connect
    void* cacheClient = nullptr;   // the client of a section
};

class Replayer {
public:
    Replayer(Shim* mdlTarget, Shim* studioTarget, Shim* dataCacheTarget, NotifyProxy* notifySink, ReplayHost host)
        : notify_(notifySink), host_(host) {
        targets_[kIfaceMdl] = mdlTarget;
        targets_[kIfaceStudio] = studioTarget;
        targets_[kIfaceDataCache] = dataCacheTarget;
        notify_->sink = &Replayer::collect;
        notify_->sinkUser = this;
    }

    // Settled replay (docs/datacache-rewrite.md 5.2): the target loads asynchronously. A getter that answers null
    // where the recording has data is asked again after FinishPendingLoads; the keys of SetAsyncLoad stay on;
    // notifications are compared in order per handle, not across handles; the slots whose results the rewrite
    // changes on purpose (GetAsyncLoad, SetAsyncLoad, the data cache's Flush) are not compared.
    void settleAsynchronousLoads() { settled_ = true; }

    void run(const conform::Trace& trace);

    const std::vector<Mismatch>& mismatches() const { return mismatches_; }
    uint64_t calls() const { return calls_; }
    uint64_t callsOf(int iface, int slot) const { return perSlot_[iface][slot]; }

private:
    struct NotifyEvent {
        int slot;
        int type;
        int handle;
    };
    using ReplayFn = void (*)(Replayer&, const conform::Rec&);

    struct Tables {
        ReplayFn mdl[kMdlCacheSlotCount] = {};
        ReplayFn studio[kStudioDataCacheSlotCount] = {};
        ReplayFn dataCache[kDataCacheSlotCount] = {};
        Tables();
    };

    static void collect(void* user, int type, int handle, bool loaded) {
        static_cast<Replayer*>(user)->events_.push_back({loaded ? notify::OnDataLoaded : notify::OnDataUnloaded, type, handle});
    }

    template <int I, int S, class T>
    T decode(conform::RecReader& rd);
    template <int I, int S, class R, class... A>
    void call(const conform::Rec& rec, R (*)(A...));
    template <int I, int S>
    static void replayOne(Replayer& r, const conform::Rec& rec) {
        r.call<I, S>(rec, static_cast<typename SlotSig<I, S>::type*>(nullptr));
    }
    template <int I, int... Slots>
    static void fillTable(ReplayFn* table, std::integer_sequence<int, Slots...>) {
        ((table[Slots] = &replayOne<I, Slots>), ...);
    }

    void compareNotify(const conform::Rec& rec);
    void compareSettledNotifications();

    template <int I, int S>
    static constexpr bool isGetterThatMayPend() {
        return I == kIfaceMdl && (S == mdl::GetVertexData || S == mdl::GetHardwareData || S == mdl::GetAnimBlock || S == mdl::GetVCollide ||
                                  S == mdl::GetVCollideScaled || S == mdl::GetVCollideEx || S == mdl::GetVCollideSize);
    }
    template <int I, int S>
    static constexpr bool isChangedOnPurpose() {
        return (I == kIfaceMdl && (S == mdl::GetAsyncLoad || S == mdl::SetAsyncLoad)) || (I == kIfaceDataCache && (S == datacache::Flush || S == datacache::GetStatus));   // the stock accounting ends with negative locked counts
    }
    void report(const conform::Rec& rec, std::string detail) {
        mismatches_.push_back({rec.seq, rec.iface(), rec.slot(), std::move(detail)});
    }

    Shim* targets_[8] = {};
    NotifyProxy* notify_;
    ReplayHost host_;
    std::map<int64_t, int64_t> pointers_;   // recorded pointer -> live pointer
    std::deque<std::string> strings_;       // storage of decoded string arguments
    std::deque<std::unique_ptr<uint8_t[]>> arena_;
    std::deque<NotifyEvent> events_;
    std::vector<Mismatch> mismatches_;
    uint64_t calls_ = 0;
    bool settled_ = false;
    std::map<int, std::vector<std::pair<int, int>>> expectedNotes_;   // handle -> (slot, type) as recorded
    uint64_t perSlot_[8][kMdlCacheSlotCount] = {};
};

inline Replayer::Tables::Tables() {
    fillTable<kIfaceMdl>(mdl, std::make_integer_sequence<int, kMdlCacheSlotCount>());
    fillTable<kIfaceStudio>(studio, std::make_integer_sequence<int, kStudioDataCacheSlotCount>());
    fillTable<kIfaceDataCache>(dataCache, std::make_integer_sequence<int, kDataCacheSlotCount>());
}

// The decoder is the mirror of recordArg in shim.h.
template <int I, int S, class T>
T Replayer::decode(conform::RecReader& rd) {
    if constexpr (std::is_same_v<T, const char*>) {
        bool isNull = false;
        std::string text = rd.nextString(&isNull);
        if (isNull) return nullptr;
        strings_.push_back(std::move(text));
        return strings_.back().c_str();
    } else if constexpr (std::is_same_v<T, const DataCacheLimits*>) {
        bool isNull = false;
        const std::string bytes = rd.nextBytes(&isNull);
        if (isNull || bytes.size() != sizeof(DataCacheLimits)) return nullptr;
        arena_.push_back(std::make_unique<uint8_t[]>(sizeof(DataCacheLimits)));
        std::memcpy(arena_.back().get(), bytes.data(), bytes.size());
        return reinterpret_cast<const DataCacheLimits*>(arena_.back().get());
    } else if constexpr (std::is_same_v<T, float>) {
        const uint32_t bits = static_cast<uint32_t>(rd.nextInt());
        float value;
        std::memcpy(&value, &bits, sizeof value);
        return value;
    } else if constexpr (std::is_pointer_v<T>) {
        const int64_t recorded = rd.nextInt();
        if (recorded == 0) return nullptr;
        if constexpr (S == appsystem::Connect) {
            return static_cast<T>(host_.factory);
        } else if constexpr (I == kIfaceMdl && S == mdl::SetCacheNotify) {
            return reinterpret_cast<T>(notify_);
        } else if constexpr (I == kIfaceDataCache && S == datacache::AddSection) {
            return static_cast<T>(host_.cacheClient);
        } else {
            const auto it = pointers_.find(recorded);
            return reinterpret_cast<T>(static_cast<uintptr_t>(it != pointers_.end() ? it->second : recorded));
        }
    } else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
        return static_cast<T>(rd.nextInt());
    } else {   // Out<X>: the replay supplies the variable
        using Variable = std::remove_pointer_t<decltype(T::target)>;
        if (rd.nextInt() == 0) return T{nullptr};   // the recording passed no variable
        arena_.push_back(std::make_unique<uint8_t[]>(sizeof(Variable)));
        std::memset(arena_.back().get(), 0, sizeof(Variable));
        return T{reinterpret_cast<Variable*>(arena_.back().get())};
    }
}

inline const char* differingPart(const Outcome& a, const Outcome& b) {
    if (a.scalar != b.scalar) return "result";
    if (a.hasText != b.hasText || a.text != b.text) return "text";
    if (!(a.image == b.image)) return "image";
    return "output";
}

template <int I, int S, class R, class... A>
void Replayer::call(const conform::Rec& rec, R (*)(A...)) {
    conform::RecReader rd(rec);
    std::tuple<A...> args{decode<I, S, A>(rd)...};
    const Outcome expected = Outcome::read(rd);
    if (rd.malformed()) {
        report(rec, "malformed record");
        return;
    }
    if (g_dumpReplay) {
        std::printf("    %s::%s(", I == kIfaceMdl ? "mdl" : I == kIfaceStudio ? "studio" : "datacache", slotNameOf(I, S));
        std::apply([](const A&... a) { (dumpArg(a), ...); }, args);
        std::printf(" ) -> scalar %lld ptr %d image %d/%llu text %s\n", static_cast<long long>(expected.scalar), expected.hasPointer && expected.pointerValue != 0,
                    expected.image.present, static_cast<unsigned long long>(expected.image.size), expected.hasText ? expected.text.c_str() : "-");
    }
    if constexpr (I == kIfaceMdl && S == mdl::SetAsyncLoad) {
        if (settled_) std::get<1>(args) = true;
    }
    Shim& target = *targets_[I];
    const auto invoke = [&]() {
        if constexpr (std::is_void_v<R>) {
            std::apply([&](A... a) { conform::vcall<void>(target.object(), S, a...); }, args);
            return std::apply([&](A... a) { return observeOutcome<I, S, int>(target, 0, a...); }, args);
        } else {
            const R result = std::apply([&](A... a) { return conform::vcall<R>(target.object(), S, a...); }, args);
            return std::apply([&](A... a) { return observeOutcome<I, S>(target, result, a...); }, args);
        }
    };
    Outcome fresh = invoke();
    if constexpr (I == kIfaceDataCache && S == datacache::GetStatus) {
        if (g_dumpReplay && std::get<0>(args).target) {
            const unsigned* w = reinterpret_cast<const unsigned*>(std::get<0>(args).target);
            std::printf("      status words %u %u %u %u %u %u\n", w[0], w[1], w[2], w[3], w[4], w[5]);
        }
    }
    if constexpr (isGetterThatMayPend<I, S>()) {
        if (settled_ && !expected.sameAs(fresh)) {
            conform::vcall<void>(target.object(), mdl::FinishPendingLoads);
            fresh = invoke();
        }
    }
    if constexpr (!std::is_void_v<R>) {
        if (expected.hasPointer && expected.pointerValue != 0) pointers_[expected.pointerValue] = fresh.pointerValue;
    }
    if (settled_ && isChangedOnPurpose<I, S>()) return;
    if (!expected.sameAs(fresh)) {
        std::ostringstream text;
        text << differingPart(expected, fresh) << " differs: recorded scalar " << expected.scalar << " size "
             << expected.image.size << (expected.image.present ? " present" : " absent") << " hash " << std::hex << expected.image.hash << std::dec
             << ", replayed scalar " << fresh.scalar << " size " << fresh.image.size << (fresh.image.present ? " present" : " absent") << " hash "
             << std::hex << fresh.image.hash << std::dec;
        if (!(expected.output == fresh.output))
            text << "; output recorded size " << expected.output.size << " hash " << std::hex << expected.output.hash << ", replayed size "
                 << fresh.output.size << " hash " << fresh.output.hash;
        report(rec, text.str());
    }
}

inline void Replayer::compareNotify(const conform::Rec& rec) {
    conform::RecReader rd(rec);
    const int type = static_cast<int>(rd.nextInt());
    const int handle = static_cast<int>(rd.nextInt());
    if (g_dumpReplay) std::printf("    notify::%s( %d %d )\n", notifySlotName(rec.slot()), type, handle);
    if (settled_) {
        expectedNotes_[handle].push_back({rec.slot(), type});
        return;
    }
    if (events_.empty()) {
        report(rec, "notification missing in the replay: type " + std::to_string(type) + " handle " + std::to_string(handle));
        return;
    }
    const NotifyEvent seen = events_.front();
    events_.pop_front();
    if (seen.slot != rec.slot() || seen.type != type || seen.handle != handle)
        report(rec, "notification differs: recorded type " + std::to_string(type) + " handle " + std::to_string(handle) +
                        ", replayed slot " + std::to_string(seen.slot) + " type " + std::to_string(seen.type) + " handle " +
                        std::to_string(seen.handle));
}

inline void Replayer::compareSettledNotifications() {
    std::map<int, std::vector<std::pair<int, int>>> seen;
    for (const NotifyEvent& event : events_) seen[event.handle].push_back({event.slot, event.type});
    events_.clear();
    const auto describe = [](const std::vector<std::pair<int, int>>& list) {
        std::string text;
        for (const auto& [slot, type] : list) text += std::string(slot == notify::OnDataLoaded ? "L" : "U") + std::to_string(type) + " ";
        return text;
    };
    std::map<int, bool> handles;
    for (const auto& entry : expectedNotes_) handles[entry.first] = true;
    for (const auto& entry : seen) handles[entry.first] = true;
    for (const auto& entry : handles) {
        if (expectedNotes_[entry.first] != seen[entry.first])
            mismatches_.push_back({0, kIfaceNotify, 0, "handle " + std::to_string(entry.first) + " notifications: recorded " + describe(expectedNotes_[entry.first]) +
                                                           ", replayed " + describe(seen[entry.first])});
    }
    expectedNotes_.clear();
}

inline void Replayer::run(const conform::Trace& trace) {
    static const Tables tables;
    for (const conform::Rec& rec : trace.recs) {
        const int iface = rec.iface();
        const int slot = rec.slot();
        if (iface == kIfaceNotify) {
            compareNotify(rec);
            continue;
        }
        ReplayFn fn = nullptr;
        if (iface == kIfaceMdl && slot < kMdlCacheSlotCount) fn = tables.mdl[slot];
        else if (iface == kIfaceStudio && slot < kStudioDataCacheSlotCount) fn = tables.studio[slot];
        else if (iface == kIfaceDataCache && slot < kDataCacheSlotCount) fn = tables.dataCache[slot];
        if (!fn) continue;   // a record of the file system traces
        if (g_traceReplay) std::printf("    replay #%llu iface %d slot %d\n", static_cast<unsigned long long>(rec.seq), iface, slot);
        ++calls_;
        ++perSlot_[iface][slot];
        fn(*this, rec);
    }
    if (settled_) {
        compareSettledNotifications();
        return;
    }
    for (const NotifyEvent& extra : events_)
        mismatches_.push_back({0, kIfaceNotify, extra.slot,
                               "notification not in the recording: type " + std::to_string(extra.type) + " handle " +
                                   std::to_string(extra.handle)});
    events_.clear();
}

}   // namespace shim
}   // namespace g64dc
