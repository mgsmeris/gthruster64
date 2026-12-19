// Binary trace of calls on an interface proxy (filesystem or material system).
//
// File: 8 bytes magic ("GTFSTRC1" for the filesystem, "GTMSTRC1" for the material system (mstrace.h),
// "GTSRTRC1" for studiorender), then records until end of file.
// Record: u32 payloadLen, then payload = u64 seq, u32 tid, u16 code, u16 nFields, fields...
//   code    = slot number | (interface << 8); the interface numbers belong to the proxy that
//             wrote the file (filesystem: 0 = VFileSystem022 (144 slots), 1 = VBaseFileSystem011
//             (17 slots); material system: mstrace.h).
//   seq     = order in which the calls were ENTERED (taken before the call is forwarded),
//             so a trace from several threads replays in call order.
// Field: u8 tag, then
//   TAG_INT    i64                 any integer / bool / enum, sign extended
//   TAG_HANDLE u64                 a pointer or an opaque handle (file, find handle); replay maps these
//   TAG_STR    u32 len, bytes      a string (no terminator stored)
//   TAG_NULL   -                   a null string / null pointer
//   TAG_BYTES  u32 len, bytes      a buffer's contents
//   TAG_FLOAT  f64                 a float or double argument or result
// Which fields a slot has, and in which order, is defined by the proxy header (writer) and the
// replay or dump code (reader); the self tests check both sides against each other.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <algorithm>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace conform {

// Every trace file starts with 8 bytes naming the interface set it records, so a replay refuses a trace of another set.
constexpr char kFsMagic[] = "GTFSTRC1";
constexpr char kMsMagic[] = "GTMSTRC1";
constexpr size_t kMagicBytes = 8;

enum : uint8_t { TAG_INT = 1, TAG_HANDLE = 2, TAG_STR = 3, TAG_NULL = 4, TAG_BYTES = 5, TAG_FLOAT = 6 };

struct Field {
    uint8_t tag = 0;
    int64_t v = 0;          // INT / HANDLE; the bits of the double for FLOAT
    std::string d;          // STR / BYTES
};

// One call. The proxy builds it field by field (one letter per field kind); RecReader reads it back.
struct Rec {
    uint64_t seq = 0;
    uint32_t tid = 0;
    uint16_t code = 0;
    std::vector<Field> f;

    Rec() = default;
    Rec(uint64_t s, uint16_t c) : seq(s), code(c) {}
    Rec& i(int64_t x) { Field q; q.tag = TAG_INT; q.v = x; f.push_back(std::move(q)); return *this; }
    Rec& u(uint64_t x) { return i((int64_t)x); }
    Rec& h(const void* p) { Field q; q.tag = TAG_HANDLE; q.v = (int64_t)(uintptr_t)p; f.push_back(std::move(q)); return *this; }
    Rec& hv(int64_t x) { Field q; q.tag = TAG_HANDLE; q.v = x; f.push_back(std::move(q)); return *this; }
    Rec& d(double x) { Field q; q.tag = TAG_FLOAT; memcpy(&q.v, &x, sizeof x); f.push_back(std::move(q)); return *this; }
    Rec& s(const char* p) {
        Field q;
        if (!p) q.tag = TAG_NULL; else { q.tag = TAG_STR; q.d = p; }
        f.push_back(std::move(q)); return *this;
    }
    Rec& b(const void* p, size_t n) {
        Field q;
        if (!p) q.tag = TAG_NULL; else { q.tag = TAG_BYTES; q.d.assign((const char*)p, n); }
        f.push_back(std::move(q)); return *this;
    }

    int slot() const { return code & 0xFF; }
    int iface() const { return code >> 8; }
};

// Reads a record's fields in order. A missing field, or one of another kind, marks the record malformed.
class RecReader {
public:
    explicit RecReader(const Rec& r) : rec(r) {}
    const Rec& rec;

    bool malformed() const { return malformed_; }
    bool atEnd() const { return pos_ == rec.f.size(); }
    int64_t nextInt() {
        const Field* q = next();
        if (q && (q->tag == TAG_INT || q->tag == TAG_HANDLE)) return q->v;
        malformed_ = true;
        return 0;
    }
    double nextFloat() {
        const Field* q = next();
        double x = 0;
        if (q && q->tag == TAG_FLOAT) memcpy(&x, &q->v, sizeof x);
        else malformed_ = true;
        return x;
    }
    // *isNull is set when the recorded pointer was null.
    std::string nextString(bool* isNull) { return nextText(TAG_STR, isNull); }
    std::string nextBytes(bool* isNull) { return nextText(TAG_BYTES, isNull); }

private:
    size_t pos_ = 0;
    bool malformed_ = false;

    const Field* next() {
        if (pos_ < rec.f.size()) return &rec.f[pos_++];
        malformed_ = true;
        return nullptr;
    }
    std::string nextText(uint8_t tag, bool* isNull) {
        const Field* q = next();
        *isNull = q && q->tag == TAG_NULL;
        if (!q || *isNull) return {};
        if (q->tag == tag) return q->d;
        malformed_ = true;
        return {};
    }
};

namespace detail {
inline void put(std::string& o, const void* p, size_t n) { o.append((const char*)p, n); }
template <class T> inline void putv(std::string& o, T v) { put(o, &v, sizeof v); }
}

inline std::string encode(const Rec& r) {
    std::string pl;
    detail::putv<uint64_t>(pl, r.seq);
    detail::putv<uint32_t>(pl, r.tid);
    detail::putv<uint16_t>(pl, r.code);
    detail::putv<uint16_t>(pl, (uint16_t)r.f.size());
    for (const Field& q : r.f) {
        detail::putv<uint8_t>(pl, q.tag);
        switch (q.tag) {
        case TAG_INT: case TAG_HANDLE: case TAG_FLOAT: detail::putv<int64_t>(pl, q.v); break;
        case TAG_STR: case TAG_BYTES: detail::putv<uint32_t>(pl, (uint32_t)q.d.size()); pl += q.d; break;
        default: break;
        }
    }
    std::string out;
    detail::putv<uint32_t>(out, (uint32_t)pl.size());
    out += pl;
    return out;
}

// Writer: to a file, or to memory (selftest). Thread safe.
class Writer {
public:
    Writer() = default;
    ~Writer() { close(); }
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    // bufferBytes > 0 gives the file a stdio buffer of that size (a recording of many small calls).
    bool openFile(const char* path, const char* magic = kFsMagic, size_t bufferBytes = 0) {
        std::lock_guard<std::mutex> g(m_);
        close_nolock();
        f_ = fopen(path, "wb");
        if (!f_) return false;
        if (bufferBytes) setvbuf(f_, nullptr, _IOFBF, bufferBytes);
        fwrite(magic, 1, kMagicBytes, f_);
        return true;
    }
    void openMemory(const char* magic = kFsMagic) {
        std::lock_guard<std::mutex> g(m_);
        close_nolock();
        mem_ = true;
        buf_.assign(magic, kMagicBytes);
    }
    // Take the sequence number of a call. Call before forwarding.
    uint64_t begin() { return seq_.fetch_add(1, std::memory_order_relaxed); }
    void commit(Rec& r) {
        r.tid = GetCurrentThreadId();
        std::string encoded = encode(r);
        std::lock_guard<std::mutex> g(m_);
        if (f_) {
            fwrite(encoded.data(), 1, encoded.size(), f_);
            if ((count_ & (kFlushEvery - 1)) == kFlushEvery - 1) fflush(f_);
        } else if (mem_) {
            buf_ += encoded;
        }
        ++count_;
    }
    // Writes what is buffered, unless another thread is in the middle of a write (the caller may be a
    // process exit, where a thread killed inside commit() would leave the lock held).
    void flushIfIdle() {
        std::unique_lock<std::mutex> g(m_, std::try_to_lock);
        if (g.owns_lock() && f_) fflush(f_);
    }
    void close() { std::lock_guard<std::mutex> g(m_); close_nolock(); }
    const std::string& memory() const { return buf_; }
    uint64_t count() { std::lock_guard<std::mutex> g(m_); return count_; }
private:
    static constexpr uint64_t kFlushEvery = 4096;   // records between flushes of a file (a power of two)
    void close_nolock() { if (f_) { fclose(f_); f_ = nullptr; } }
    std::mutex m_;
    FILE* f_ = nullptr;
    bool mem_ = false;
    std::string buf_;
    std::atomic<uint64_t> seq_{0};
    uint64_t count_ = 0;
};

// Reader: parses a whole trace, sorts by seq. A truncated last record is dropped and flagged.
struct Trace {
    std::vector<Rec> recs;
    bool truncated = false;
    std::string error;

    bool parse(const char* p, size_t n, const char* expectedMagic = kFsMagic) {
        recs.clear(); truncated = false; error.clear();
        if (n < kMagicBytes || memcmp(p, expectedMagic, kMagicBytes) != 0) { error = "bad magic"; return false; }
        size_t o = kMagicBytes;
        while (o < n) {
            if (n - o < 4) { truncated = true; break; }
            uint32_t len; memcpy(&len, p + o, 4); o += 4;
            if (len > n - o) { truncated = true; break; }
            if (!parseRec(p + o, len)) { error = "bad record"; return false; }
            o += len;
        }
        std::stable_sort(recs.begin(), recs.end(), [](const Rec& a, const Rec& b) { return a.seq < b.seq; });
        return true;
    }
    bool loadFile(const char* path, const char* expectedMagic = kFsMagic) {
        FILE* f = fopen(path, "rb");
        if (!f) { error = "cannot open trace"; return false; }
        std::string fileBytes;
        char chunk[65536]; size_t got;
        while ((got = fread(chunk, 1, sizeof chunk, f)) > 0) fileBytes.append(chunk, got);
        fclose(f);
        return parse(fileBytes.data(), fileBytes.size(), expectedMagic);
    }
private:
    bool parseRec(const char* p, size_t n) {
        size_t o = 0;
        auto rd = [&](void* d, size_t k) { if (n - o < k) return false; memcpy(d, p + o, k); o += k; return true; };
        Rec r; uint16_t nf = 0;
        if (!rd(&r.seq, 8) || !rd(&r.tid, 4) || !rd(&r.code, 2) || !rd(&nf, 2)) return false;
        for (int k = 0; k < nf; ++k) {
            Field q;
            if (!rd(&q.tag, 1)) return false;
            switch (q.tag) {
            case TAG_INT: case TAG_HANDLE: case TAG_FLOAT: if (!rd(&q.v, 8)) return false; break;
            case TAG_STR: case TAG_BYTES: {
                uint32_t l; if (!rd(&l, 4) || n - o < l) return false;
                q.d.assign(p + o, l); o += l; break; }
            case TAG_NULL: break;
            default: return false;
            }
            r.f.push_back(std::move(q));
        }
        recs.push_back(std::move(r));
        return true;
    }
};

} // namespace conform
