// Recording of material system calls into the binary trace of conform/trace.h.
//
// Every record of a material system trace starts with three INT fields (the "header"):
//   frame   number of IMaterialSystem::BeginFrame calls seen so far
//   start   QueryPerformanceCounter ticks when the call was entered
//   ticks   ticks the forwarded call took; kNotTimed for a slot that goes through a thunk
// then the arguments in declaration order, then the result (not for void). An argument is recorded
// after the call has returned, so a pointer the callee fills in shows what it wrote.
//
// How a type is recorded (put / putResult below):
//   integers, bool, enums     INT          float, double       FLOAT
//   const char*               STR or NULL  Mat*, Tex*, Mesh*, Kv*, other pointers   HANDLE
//   int*, unsigned*, float*   the value pointed to (INT / FLOAT), or NULL
//   const Bytes<N>*, Bytes<N>*   BYTES, N bytes read after the call (NULL for a null pointer)
// A returned Mat* or Tex* is followed by the object's name (STR or NULL), a Tex* also by its mapping
// width and height (INT, INT); a Kv* argument by the tree as KeyValues text when the stock build is
// known (STR, else NULL). Every read of memory the caller owns is guarded: a bad pointer is recorded as
// NULL, never a crash in the game.
#pragma once
#include "msslots.h"
#include "trace.h"
#include "fsslots.h"     // conform::vcall
#include <atomic>
#include <string>
#include <type_traits>

namespace msc {

constexpr int64_t kNotTimed = -1;
constexpr size_t kMaxStringBytes = 4096;        // strings longer than this are cut
constexpr size_t kMaxKeyValuesBytes = 16384;    // a KeyValues dump longer than this is cut
constexpr int kMaxKeyValuesDepth = 8;

// Layout of the stock DLL's KeyValues (observed: materialsystem.dll 0x180025700 walks the "config" file
// through these offsets). The key name is a symbol; the stock DLL turns it into text through a function
// pointer in its own data (kvNameCell).
namespace kv {
constexpr size_t kNameSymbol = 0x00, kString = 0x08, kValue = 0x18, kType = 0x20, kPeer = 0x28, kSub = 0x30;
constexpr size_t kNodeBytes = 0x38;
enum Type : uint8_t { TYPE_NONE = 0, TYPE_STRING = 1, TYPE_INT = 2, TYPE_FLOAT = 3, TYPE_PTR = 4, TYPE_WSTRING = 5, TYPE_COLOR = 6 };
using NameFn = const char* (*)(uint32_t symbol);
}

// ---- guarded reads of the caller's memory ----------------------------------------------------

inline bool readMemory(void* dst, const void* src, size_t n) {
    __try { memcpy(dst, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Length of the NUL-terminated string at p, at most `limit`; false when the memory is not readable.
inline bool measureString(const char* p, size_t limit, size_t* length) {
    __try {
        size_t n = 0;
        while (n < limit && p[n]) ++n;
        *length = n;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

inline bool callNameFn(kv::NameFn fn, uint32_t symbol, const char** name) {
    __try { *name = fn(symbol); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

inline bool callGetName(void* object, const char** name) {
    __try { *name = conform::vcall<const char*>(object, 0); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

inline bool callGetInt(void* object, int slot, int* value) {
    __try { *value = conform::vcall<int>(object, slot); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ---- the recorder ------------------------------------------------------------------------------

struct Recorder {
    conform::Writer writer;
    std::atomic<uint32_t> frame{0};
    // The cell holding the stock DLL's key-name function, or null when this build is not known.
    void* const* kvNameCell = nullptr;

    static int64_t now() {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return t.QuadPart;
    }
};

namespace detail {

inline std::string readString(const char* p) {
    size_t n = 0;
    if (!measureString(p, kMaxStringBytes, &n)) return {};
    std::string s(n, '\0');
    if (n && !readMemory(s.data(), p, n)) return {};
    return s;
}

inline void putString(conform::Rec& r, const char* p) {
    size_t n = 0;
    if (!p || !measureString(p, kMaxStringBytes, &n)) { r.s(nullptr); return; }
    const std::string s = readString(p);
    r.s(s.c_str());
}

// One node of a KeyValues tree, read through readMemory.
struct KvNode {
    unsigned char raw[kv::kNodeBytes];
    template <class T> T at(size_t offset) const { T v; memcpy(&v, raw + offset, sizeof v); return v; }
};

inline void appendKeyValues(const Recorder& rec, const void* node, int depth, std::string& out);

inline void appendQuoted(std::string& out, const char* text) {
    out += '"';
    out += text ? text : "";
    out += '"';
}

inline void appendValue(const KvNode& n, std::string& out) {
    char buf[40];
    switch (n.at<uint8_t>(kv::kType)) {
    case kv::TYPE_STRING: appendQuoted(out, readString(n.at<const char*>(kv::kString)).c_str()); break;
    case kv::TYPE_INT: snprintf(buf, sizeof buf, "%d", n.at<int32_t>(kv::kValue)); appendQuoted(out, buf); break;
    case kv::TYPE_FLOAT: snprintf(buf, sizeof buf, "%g", double(n.at<float>(kv::kValue))); appendQuoted(out, buf); break;
    case kv::TYPE_PTR: snprintf(buf, sizeof buf, "ptr:%p", n.at<void*>(kv::kValue)); appendQuoted(out, buf); break;
    case kv::TYPE_COLOR: {
        const uint32_t c = n.at<uint32_t>(kv::kValue);
        snprintf(buf, sizeof buf, "%u %u %u %u", c & 255, (c >> 8) & 255, (c >> 16) & 255, c >> 24);
        appendQuoted(out, buf);
        break; }
    default: appendQuoted(out, "wide-string"); break;   // TYPE_WSTRING
    }
}

// A key and its subtree, then its peers, as KeyValues text. `node` is the first of a peer chain.
inline void appendKeyValues(const Recorder& rec, const void* node, int depth, std::string& out) {
    const auto nameFn = reinterpret_cast<kv::NameFn>(*rec.kvNameCell);
    for (int guard = 0; node && guard < 4096 && out.size() < kMaxKeyValuesBytes; ++guard) {
        KvNode n;
        if (!readMemory(n.raw, node, sizeof n.raw)) { out += "<unreadable>"; return; }
        const char* name = nullptr;
        const bool named = nameFn && callNameFn(nameFn, n.at<uint32_t>(kv::kNameSymbol), &name);
        out.append(size_t(depth) * 2, ' ');
        appendQuoted(out, named ? readString(name).c_str() : "?");
        const void* sub = n.at<const void*>(kv::kSub);
        if (sub && depth < kMaxKeyValuesDepth) {
            out += "\n";
            out.append(size_t(depth) * 2, ' ');
            out += "{\n";
            appendKeyValues(rec, sub, depth + 1, out);
            out.append(size_t(depth) * 2, ' ');
            out += "}";
        } else {
            out += ' ';
            appendValue(n, out);
        }
        out += "\n";
        node = n.at<const void*>(kv::kPeer);
    }
}

} // namespace detail

// ---- recording one argument or result ----------------------------------------------------------

// Reads a T the pointer refers to; false when p is null or not readable.
template <class T> bool readPointee(const T* p, T* out) { return p && readMemory(out, p, sizeof(T)); }

template <class T> void put(const Recorder& rec, conform::Rec& r, T v) {
    if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
        r.i(static_cast<int64_t>(v));
    } else if constexpr (std::is_floating_point_v<T>) {
        r.d(v);
    } else if constexpr (std::is_same_v<T, const char*>) {
        detail::putString(r, v);
    } else {
        static_assert(std::is_pointer_v<T>, "a typed slot argument is a number or a pointer");
        using Target = std::remove_cv_t<std::remove_pointer_t<T>>;
        if constexpr (std::is_same_v<Target, int> || std::is_same_v<Target, unsigned>) {
            Target value;
            if (readPointee<Target>(v, &value)) r.i(value); else r.s(nullptr);
        } else if constexpr (std::is_same_v<Target, float>) {
            float value;
            if (readPointee<float>(v, &value)) r.d(value); else r.s(nullptr);
        } else if constexpr (IsBytes<Target>::value) {
            Target value;
            if (readPointee<Target>(v, &value)) r.b(value.b, sizeof value.b); else r.s(nullptr);
        } else if constexpr (std::is_same_v<Target, Kv>) {
            r.h(v);
            std::string text;
            if (v && rec.kvNameCell && *rec.kvNameCell) {
                detail::appendKeyValues(rec, v, 0, text);
                r.s(text.c_str());
            } else {
                r.s(nullptr);
            }
        } else {
            r.h(v);
        }
    }
}

template <class T> void putResult(const Recorder& rec, conform::Rec& r, T v) {
    if constexpr (std::is_same_v<T, Mat*>) {
        r.h(v);
        const char* name = nullptr;
        if (v && callGetName(v, &name) && name) detail::putString(r, name); else r.s(nullptr);
    } else if constexpr (std::is_same_v<T, Tex*>) {
        // ITexture: GetName is slot 0, GetMappingWidth 1, GetMappingHeight 2 (docs/gmod-materialsystem.md section 6).
        constexpr int kMappingWidthSlot = 1, kMappingHeightSlot = 2;
        r.h(v);
        const char* name = nullptr;
        int width = 0, height = 0;
        const bool ok = v && callGetName(v, &name) && callGetInt(v, kMappingWidthSlot, &width) &&
                        callGetInt(v, kMappingHeightSlot, &height);
        if (ok && name) detail::putString(r, name); else r.s(nullptr);
        r.i(width).i(height);
    } else {
        put(rec, r, v);
    }
}

// ---- one call ------------------------------------------------------------------------------------

// Takes the sequence number and the start time on construction (before the call is forwarded, so a
// trace from several threads replays in call order) and writes the record when finished.
class Call {
public:
    Call(Recorder* rec, uint16_t code) : rec_(rec), code_(code), seq_(rec->writer.begin()), start_(Recorder::now()) {}

    template <class... A> void finish(const A&... args) {
        conform::Rec r = header(Recorder::now() - start_);
        (put(*rec_, r, args), ...);
        rec_->writer.commit(r);
    }

    template <class Result, class... A> void finishWithResult(const Result& result, const A&... args) {
        conform::Rec r = header(Recorder::now() - start_);
        (put(*rec_, r, args), ...);
        putResult(*rec_, r, result);
        rec_->writer.commit(r);
    }

    // A call that was not timed: a thunked slot, which only knows the slot.
    void finishUntimed() {
        conform::Rec r = header(kNotTimed);
        rec_->writer.commit(r);
    }

    conform::Rec header(int64_t ticks) const {
        conform::Rec r(seq_, code_);
        r.i(rec_->frame.load(std::memory_order_relaxed)).i(start_).i(ticks);
        return r;
    }

private:
    Recorder* rec_;
    uint16_t code_;
    uint64_t seq_;
    int64_t start_;
};

// A control record (IF_CTL): not a call, so its header has no frame timing.
inline void recordControl(Recorder* rec, CtlEvent event, conform::Rec&& fields) {
    conform::Rec r(rec->writer.begin(), makeCode(IF_CTL, event));
    r.i(rec->frame.load(std::memory_order_relaxed)).i(Recorder::now()).i(kNotTimed);
    for (conform::Field& f : fields.f) r.f.push_back(std::move(f));
    rec->writer.commit(r);
}

} // namespace msc
