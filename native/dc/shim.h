// Recording proxies for the three datacache interfaces and the notify interface (docs/datacache-rewrite.md 5.1).
//
//   dcshim::Proxies p(&writer, &deep);
//   void* mdl = p.mdl(realMdlCache);   // hand out instead of the real MDLCache004 pointer
//
// Every slot is a typed function: it forwards with the same arguments, then records the arguments and the
// outcome (the result, and a deep hash of any memory image behind it) into a conform trace. The container is
// conform/trace.h's; records of these interfaces carry the interface numbers below in the high byte of the
// code, so one reader serves both. The signature table (SlotSig) is the single description of every slot:
// the recorder here and the replay driver (replay.h) are both generated from it.
//
// A proxy can also carry a Mutation: it perturbs the outcome of one slot in the copy it hands to its caller,
// which is how the harness proves it notices a difference on exactly that slot (the self test).
#pragma once
#include "deep.h"
#include "gmod/imdlcache_gmod.h"
#include "../conform/fsslots.h"
#include "../conform/trace.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace g64dc {
namespace shim {

// High byte of a record code (the file system traces use 0 and 1).
constexpr int kIfaceMdl = 4;
constexpr int kIfaceStudio = 5;
constexpr int kIfaceDataCache = 6;
constexpr int kIfaceNotify = 7;

inline uint16_t codeOf(int iface, int slot) { return static_cast<uint16_t>(slot | (iface << 8)); }

// An output parameter: the caller passes the address of a variable the callee fills. Same ABI as a pointer;
// the type tells the recorder to read the variable after the call and the replay to supply its own.
template <class T>
struct Out {
    T* target;
};

// ---------------------------------------------------------------------------------------------
// Signatures. SlotSig<Interface, Slot>::type is the function type without `this`.

template <int Iface, int Slot>
struct SlotSig;

template <int Iface> struct SlotSig<Iface, appsystem::Connect> { using type = bool(void* factory); };
template <int Iface> struct SlotSig<Iface, appsystem::Disconnect> { using type = void(); };
template <int Iface> struct SlotSig<Iface, appsystem::QueryInterface> { using type = void*(const char*); };
template <int Iface> struct SlotSig<Iface, appsystem::Init> { using type = int(); };
template <int Iface> struct SlotSig<Iface, appsystem::Shutdown> { using type = void(); };

#define G64_DC_SIG(iface, slot, ...) \
    template <> struct SlotSig<iface, slot> { using type = __VA_ARGS__; }

using H = MdlHandle;

G64_DC_SIG(kIfaceMdl, mdl::SetCacheNotify, void(void* notify));
G64_DC_SIG(kIfaceMdl, mdl::FindMDL, H(const char*));
G64_DC_SIG(kIfaceMdl, mdl::AddRef, int(H));
G64_DC_SIG(kIfaceMdl, mdl::Release, int(H));
G64_DC_SIG(kIfaceMdl, mdl::GetRef, int(H));
G64_DC_SIG(kIfaceMdl, mdl::GetStudioHdr, void*(H));
G64_DC_SIG(kIfaceMdl, mdl::GetHardwareData, void*(H));
G64_DC_SIG(kIfaceMdl, mdl::GetVCollideScaled, void*(H, float));
G64_DC_SIG(kIfaceMdl, mdl::GetVCollide, void*(H));
G64_DC_SIG(kIfaceMdl, mdl::GetAnimBlock, void*(H, int));
G64_DC_SIG(kIfaceMdl, mdl::GetVirtualModel, void*(H));
G64_DC_SIG(kIfaceMdl, mdl::GetAutoplayList, int(H, Out<uint16_t*>));
G64_DC_SIG(kIfaceMdl, mdl::GetVertexData, void*(H));
G64_DC_SIG(kIfaceMdl, mdl::TouchAllData, void(H));
G64_DC_SIG(kIfaceMdl, mdl::SetUserData, void(H, void*));
G64_DC_SIG(kIfaceMdl, mdl::GetUserData, void*(H));
G64_DC_SIG(kIfaceMdl, mdl::IsErrorModel, bool(H));
G64_DC_SIG(kIfaceMdl, mdl::FlushHandle, void(H, int));
G64_DC_SIG(kIfaceMdl, mdl::FlushAll, void(int));
G64_DC_SIG(kIfaceMdl, mdl::GetModelName, const char*(H));
G64_DC_SIG(kIfaceMdl, mdl::GetVirtualModelFast, void*(const void* studioHdr, H));
G64_DC_SIG(kIfaceMdl, mdl::BeginLock, void());
G64_DC_SIG(kIfaceMdl, mdl::EndLock, void());
G64_DC_SIG(kIfaceMdl, mdl::GetFrameUnlockCounterPtrOld, int*());
G64_DC_SIG(kIfaceMdl, mdl::FinishPendingLoads, void());
G64_DC_SIG(kIfaceMdl, mdl::GetVCollideEx, void*(H, bool synchronous, float scale));
G64_DC_SIG(kIfaceMdl, mdl::GetVCollideSize, bool(H, Out<int>));
G64_DC_SIG(kIfaceMdl, mdl::GetAsyncLoad, bool(int));
G64_DC_SIG(kIfaceMdl, mdl::SetAsyncLoad, bool(int, bool));
G64_DC_SIG(kIfaceMdl, mdl::BeginMapLoad, void());
G64_DC_SIG(kIfaceMdl, mdl::EndMapLoad, void());
G64_DC_SIG(kIfaceMdl, mdl::MarkAsLoaded, void(H));
G64_DC_SIG(kIfaceMdl, mdl::InitPreloadData, void(bool));
G64_DC_SIG(kIfaceMdl, mdl::ShutdownPreloadData, void());
G64_DC_SIG(kIfaceMdl, mdl::IsDataLoaded, bool(H, int));
G64_DC_SIG(kIfaceMdl, mdl::GetFrameUnlockCounterPtr, int*(int));
G64_DC_SIG(kIfaceMdl, mdl::LockStudioHdr, void*(H));
G64_DC_SIG(kIfaceMdl, mdl::UnlockStudioHdr, void(H));
G64_DC_SIG(kIfaceMdl, mdl::PreloadModel, bool(H));
G64_DC_SIG(kIfaceMdl, mdl::ResetErrorModelStatus, void(H));
G64_DC_SIG(kIfaceMdl, mdl::MarkFrame, void());

G64_DC_SIG(kIfaceStudio, studio::VerifyHeaders, bool(const void* studioHdr));
G64_DC_SIG(kIfaceStudio, studio::CacheVertexData, void*(const void* studioHdr));

G64_DC_SIG(kIfaceDataCache, datacache::SetSize, void(int));
G64_DC_SIG(kIfaceDataCache, datacache::SetOptions, void(unsigned));
G64_DC_SIG(kIfaceDataCache, datacache::SetSectionLimits, void(const char*, const DataCacheLimits*));
G64_DC_SIG(kIfaceDataCache, datacache::GetStatus, void(Out<DataCacheStatus>, Out<DataCacheLimits>));
G64_DC_SIG(kIfaceDataCache, datacache::AddSection, void*(void* client, const char*, const DataCacheLimits*, bool));
G64_DC_SIG(kIfaceDataCache, datacache::RemoveSection, void(const char*, bool));
G64_DC_SIG(kIfaceDataCache, datacache::FindSection, void*(const char*));
G64_DC_SIG(kIfaceDataCache, datacache::Purge, unsigned(unsigned));
G64_DC_SIG(kIfaceDataCache, datacache::Flush, unsigned(bool, bool));
G64_DC_SIG(kIfaceDataCache, datacache::OutputReport, void(int, const char*));

#undef G64_DC_SIG

constexpr int slotCountOf(int iface) {
    return iface == kIfaceMdl ? kMdlCacheSlotCount : iface == kIfaceStudio ? kStudioDataCacheSlotCount : kDataCacheSlotCount;
}

inline const char* slotNameOf(int iface, int slot) {
    switch (iface) {
    case kIfaceMdl: return mdlSlotName(slot);
    case kIfaceStudio: return studioSlotName(slot);
    case kIfaceDataCache: return dataCacheSlotName(slot);
    case kIfaceNotify: return notifySlotName(slot);
    }
    return "?";
}

// ---------------------------------------------------------------------------------------------
// The outcome of one call: everything a replay compares.

struct Outcome {
    int64_t scalar = 0;       // integer, bool or enum result
    bool hasText = false;     // a string result
    std::string text;
    bool hasPointer = false;  // a pointer result
    int64_t pointerValue = 0; // the address, for the replay's pointer map (never compared)
    Observation image;        // deep observation of the result pointer
    Observation output;       // deep observation of an output parameter

    // Fixed field order of a result in a trace record.
    void write(conform::Rec& c) const {
        c.i(scalar).s(hasText ? text.c_str() : nullptr).hv(pointerValue);
        c.i(image.present).u(image.size).u(image.hash).i(output.present).u(output.size).u(output.hash);
    }
    static Outcome read(conform::RecReader& r) {
        Outcome o;
        o.scalar = r.nextInt();
        bool noText = false;
        o.text = r.nextString(&noText);
        o.hasText = !noText;
        o.pointerValue = r.nextInt();
        o.hasPointer = o.pointerValue != 0;
        o.image.present = r.nextInt() != 0;
        o.image.size = static_cast<uint64_t>(r.nextInt());
        o.image.hash = static_cast<uint64_t>(r.nextInt());
        o.output.present = r.nextInt() != 0;
        o.output.size = static_cast<uint64_t>(r.nextInt());
        o.output.hash = static_cast<uint64_t>(r.nextInt());
        return o;
    }
    bool sameAs(const Outcome& o) const {
        return scalar == o.scalar && hasText == o.hasText && text == o.text && image == o.image && output == o.output;
    }
};

// ---------------------------------------------------------------------------------------------
// One recording proxy: the same two-word shape as a stock interface object (vptr at +0).

struct Mutation {
    int iface = -1;
    int slot = -1;
    int remaining = 0;   // how many qualifying calls to perturb
};

struct Shim {
    void** vptr = nullptr;     // +0
    void* real = nullptr;      // +8: the object behind the proxy
    int iface = 0;
    conform::Writer* writer = nullptr;   // null: do not record
    const DeepContext* deep = nullptr;
    Mutation* mutation = nullptr;
    std::vector<std::unique_ptr<uint8_t[]>> keep;   // copies handed out by a mutation

    void* object() { return this; }
};
static_assert(offsetof(Shim, real) == 8, "the proxy has the vptr first and the real object second");

// The studiohdr_t of a handle, read from the real object without recording (an anim block's size comes from it).
inline const void* realStudioHdr(Shim& s, MdlHandle handle) {
    return conform::vcall<void*>(s.real, mdl::GetStudioHdr, handle);
}

// An anim block's bytes: its size is the span of its entry in the model's anim block table.
inline Observation observeAnimBlock(Shim& s, const void* block, MdlHandle handle, int index) {
    const void* header = realStudioHdr(s, handle);
    if (!block || !header || index < 0) return deep::bytes(block, 0);
    const ByteView head(header, hdr::Size);
    const ByteView whole(header, static_cast<size_t>(head.u32(hdr::Length)));
    const size_t entry = static_cast<size_t>(head.i32(hdr::AnimBlockIndex)) + static_cast<size_t>(index) * stride::AnimBlock;
    const int64_t span = int64_t(whole.i32(entry + field::AnimBlockDataEnd)) - whole.i32(entry + field::AnimBlockDataStart);
    return deep::bytes(block, span > 0 ? static_cast<uint64_t>(span) : 0);
}

// Deep observation of a pointer result, by slot.
template <int Iface, int Slot, class... A>
Observation observeImage(Shim& s, const void* p, A... a) {
    if constexpr (Iface == kIfaceMdl) {
        if constexpr (Slot == mdl::GetStudioHdr || Slot == mdl::LockStudioHdr) return deep::studioHdr(*s.deep, p);
        else if constexpr (Slot == mdl::GetHardwareData) return deep::hardwareData(p);
        else if constexpr (Slot == mdl::GetVCollideScaled || Slot == mdl::GetVCollide || Slot == mdl::GetVCollideEx)
            return deep::vcollide(*s.deep, p);
        else if constexpr (Slot == mdl::GetVirtualModel || Slot == mdl::GetVirtualModelFast) return deep::virtualModel(p);
        else if constexpr (Slot == mdl::GetVertexData) return deep::vertexData(p);
        else if constexpr (Slot == mdl::GetAnimBlock) return observeAnimBlock(s, p, a...);
        else return deep::bytes(p, 0);
    } else if constexpr (Iface == kIfaceStudio && Slot == studio::CacheVertexData) {
        return deep::vertexData(p);
    } else {
        Observation o;
        o.present = p != nullptr;
        return o;
    }
}

// Everything the recorder and the replay take from a finished call, built from the same code.
template <int Iface, int Slot, class R, class... A>
Outcome observeOutcome(Shim& s, R result, A... a) {
    Outcome o;
    if constexpr (std::is_same_v<R, const char*>) {
        o.hasText = result != nullptr;
        if (result) o.text = result;
    } else if constexpr (std::is_pointer_v<R>) {
        o.hasPointer = true;
        o.pointerValue = static_cast<int64_t>(reinterpret_cast<uintptr_t>(result));
        o.image = observeImage<Iface, Slot>(s, result, a...);
    } else if constexpr (std::is_integral_v<R> || std::is_enum_v<R>) {
        o.scalar = static_cast<int64_t>(result);
    }
    if constexpr (Iface == kIfaceMdl && Slot == mdl::GetAutoplayList) {
        const auto args = std::make_tuple(a...);
        const uint16_t* list = *std::get<1>(args).target;
        o.output = deep::bytes(list, result > 0 ? static_cast<uint64_t>(result) * sizeof(uint16_t) : 0);
        o.output.present = list != nullptr;
    } else if constexpr (Iface == kIfaceMdl && Slot == mdl::GetVCollideSize) {
        const auto args = std::make_tuple(a...);
        o.output = deep::bytes(std::get<1>(args).target, sizeof(int));
    } else if constexpr (Iface == kIfaceDataCache && Slot == datacache::GetStatus) {
        const auto args = std::make_tuple(a...);
        o.output = deep::bytes(std::get<0>(args).target, sizeof(DataCacheStatus));
        o.image = deep::bytes(std::get<1>(args).target, std::get<1>(args).target ? sizeof(DataCacheLimits) : 0);
    }
    return o;
}

// ---------------------------------------------------------------------------------------------
// Arguments into a record.

inline void recordArg(conform::Rec& c, const char* v) { c.s(v); }
inline void recordArg(conform::Rec& c, const DataCacheLimits* v) { c.b(v, sizeof(DataCacheLimits)); }
template <class T>
void recordArg(conform::Rec& c, T v) {
    if constexpr (std::is_same_v<T, float>) {
        uint32_t bits;
        std::memcpy(&bits, &v, sizeof bits);
        c.u(bits);
    } else if constexpr (std::is_pointer_v<T>) {
        c.h(v);
    } else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
        c.i(static_cast<int64_t>(v));
    } else {
        c.h(v.target);   // Out<T>
    }
}

// ---------------------------------------------------------------------------------------------
// Mutation: perturb the outcome the caller sees, in a private copy, for one slot.

template <class T>
T* copyOf(Shim& s, const void* p, size_t bytes) {
    s.keep.push_back(std::make_unique<uint8_t[]>(bytes));
    std::memcpy(s.keep.back().get(), p, bytes);
    return reinterpret_cast<T*>(s.keep.back().get());
}

template <int Iface, int Slot, class R, class... A>
R perturb(Shim& s, R result, A... a) {
    if (!s.mutation || s.mutation->iface != Iface || s.mutation->slot != Slot || s.mutation->remaining <= 0) return result;
    if constexpr (std::is_same_v<R, bool>) {
        --s.mutation->remaining;
        return !result;
    } else if constexpr (std::is_integral_v<R>) {
        --s.mutation->remaining;
        return static_cast<R>(result + 1);
    } else if constexpr (std::is_same_v<R, const char*>) {
        if (!result) return result;
        --s.mutation->remaining;
        return "mutated";
    } else if constexpr (std::is_pointer_v<R>) {
        if (!result) return result;
        const Observation seen = observeImage<Iface, Slot>(s, result, a...);
        if constexpr (Iface == kIfaceMdl && Slot == mdl::GetHardwareData) {
            StudioHwDataImage* copy = copyOf<StudioHwDataImage>(s, result, sizeof(StudioHwDataImage));
            ++copy->rootLod;
            --s.mutation->remaining;
            return copy;
        } else if constexpr (Iface == kIfaceMdl && (Slot == mdl::GetVCollideScaled || Slot == mdl::GetVCollide ||
                                                    Slot == mdl::GetVCollideEx)) {
            VCollideImage* copy = copyOf<VCollideImage>(s, result, sizeof(VCollideImage));
            copy->solidCountAndPacked ^= 0x8000;
            --s.mutation->remaining;
            return copy;
        } else if constexpr (Iface == kIfaceMdl && (Slot == mdl::GetVirtualModel || Slot == mdl::GetVirtualModelFast)) {
            uint8_t* copy = copyOf<uint8_t>(s, result, virtualmodel::Size);
            UtlVectorImage& sequences = *reinterpret_cast<UtlVectorImage*>(copy + virtualmodel::Sequences);
            if (sequences.size <= 0) return result;
            --sequences.size;
            --s.mutation->remaining;
            return reinterpret_cast<R>(copy);
        } else if constexpr (std::is_same_v<R, void*>) {
            if (seen.size == 0) return result;
            const bool isVertexData = Iface == kIfaceMdl && Slot == mdl::GetVertexData;
            const size_t flip = isVertexData ? ByteView(result, vvd::HeaderSize).u32(vvd::VertexDataStart) : hdr::Checksum;
            uint8_t* copy = copyOf<uint8_t>(s, result, static_cast<size_t>(seen.size));
            copy[flip < seen.size ? flip : 0] ^= 0x5A;
            --s.mutation->remaining;
            return copy;
        }
        return result;
    } else {
        return result;
    }
}

// ---------------------------------------------------------------------------------------------
// The forwarding function of one slot.

template <int Iface, int Slot, class Fn>
struct Forwarder;

template <int Iface, int Slot, class R, class... A>
struct Forwarder<Iface, Slot, R(A...)> {
    static R call(void* self, A... a) {
        Shim& s = *static_cast<Shim*>(self);
        const uint64_t seq = s.writer ? s.writer->begin() : 0;
        conform::Rec c(seq, codeOf(Iface, Slot));
        (recordArg(c, a), ...);
        if constexpr (std::is_void_v<R>) {
            conform::vcall<void>(s.real, Slot, a...);
            if (s.writer) {
                observeOutputsOnly<Iface, Slot>(s, c, a...);
                s.writer->commit(c);
            }
        } else {
            R result = conform::vcall<R>(s.real, Slot, a...);
            result = perturb<Iface, Slot>(s, result, a...);
            if (s.writer) {
                observeOutcome<Iface, Slot>(s, result, a...).write(c);
                s.writer->commit(c);
            }
            return result;
        }
    }

private:
    // A void slot has no result but may fill an output parameter (GetStatus): record it like any outcome.
    template <int I, int S>
    static void observeOutputsOnly(Shim& s, conform::Rec& c, A... a) {
        observeOutcome<I, S, int>(s, 0, a...).write(c);
    }
};

template <int Iface, int... Slots>
void fillVtable(void** vtable, std::integer_sequence<int, Slots...>) {
    ((vtable[Slots] = reinterpret_cast<void*>(&Forwarder<Iface, Slots, typename SlotSig<Iface, Slots>::type>::call)), ...);
}

// The notify interface: the engine implements it, our proxy sits between the cache and the engine's object.
struct NotifyProxy {
    void** vptr;
    void* real;                  // may be null: events are only recorded
    conform::Writer* writer;
    void (*sink)(void* user, int type, int handle, bool loaded) = nullptr;
    void* sinkUser = nullptr;
};

inline void notifyEvent(void* self, int slot, int type, MdlHandle handle) {
    NotifyProxy* p = static_cast<NotifyProxy*>(self);
    if (p->writer) {
        conform::Rec c(p->writer->begin(), codeOf(kIfaceNotify, slot));
        c.i(type).i(handle);
        p->writer->commit(c);
    }
    if (p->sink) p->sink(p->sinkUser, type, handle, slot == notify::OnDataLoaded);
    if (p->real) {
        if (slot == notify::OnDataLoaded) conform::vcall<void>(p->real, notify::OnDataLoaded, type, handle);
        else conform::vcall<void>(p->real, notify::OnDataUnloaded, type, handle);
    }
}
inline void onDataLoaded(void* self, int type, MdlHandle handle) { notifyEvent(self, notify::OnDataLoaded, type, handle); }
inline void onDataUnloaded(void* self, int type, MdlHandle handle) { notifyEvent(self, notify::OnDataUnloaded, type, handle); }

// Owns the proxies and their (shared) vtables.
class Proxies {
public:
    Proxies(conform::Writer* writer, const DeepContext* deepContext) : writer_(writer), deep_(deepContext) {
        fillVtable<kIfaceMdl>(mdlVtable_, std::make_integer_sequence<int, kMdlCacheSlotCount>());
        fillVtable<kIfaceStudio>(studioVtable_, std::make_integer_sequence<int, kStudioDataCacheSlotCount>());
        fillVtable<kIfaceDataCache>(dataCacheVtable_, std::make_integer_sequence<int, kDataCacheSlotCount>());
        notifyVtable_[notify::OnDataLoaded] = reinterpret_cast<void*>(&onDataLoaded);
        notifyVtable_[notify::OnDataUnloaded] = reinterpret_cast<void*>(&onDataUnloaded);
    }

    // A proxy for `real`. Mutation applies to the proxies made after it is set.
    Shim* wrapMdl(void* real) { return make(kIfaceMdl, mdlVtable_, real); }
    Shim* wrapStudio(void* real) { return make(kIfaceStudio, studioVtable_, real); }
    Shim* wrapDataCache(void* real) { return make(kIfaceDataCache, dataCacheVtable_, real); }

    NotifyProxy* wrapNotify(void* realOrNull) {
        notify_.push_back(std::make_unique<NotifyProxy>(NotifyProxy{notifyVtable_, realOrNull, writer_}));
        return notify_.back().get();
    }

    void setMutation(const Mutation& m) { mutation_ = m; }
    Mutation* mutation() { return &mutation_; }

private:
    Shim* make(int iface, void** vtable, void* real) {
        shims_.push_back(std::make_unique<Shim>());
        Shim* s = shims_.back().get();
        s->vptr = vtable;
        s->real = real;
        s->iface = iface;
        s->writer = writer_;
        s->deep = deep_;
        s->mutation = &mutation_;
        return s;
    }

    conform::Writer* writer_;
    const DeepContext* deep_;
    Mutation mutation_;
    void* mdlVtable_[kMdlCacheSlotCount] = {};
    void* studioVtable_[kStudioDataCacheSlotCount] = {};
    void* dataCacheVtable_[kDataCacheSlotCount] = {};
    void* notifyVtable_[kNotifySlotCount] = {};
    std::vector<std::unique_ptr<Shim>> shims_;
    std::vector<std::unique_ptr<NotifyProxy>> notify_;
};

}   // namespace shim
}   // namespace g64dc
