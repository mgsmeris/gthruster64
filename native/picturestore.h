// Decoded pictures kept on disk between visits: one file per picture with its pixels and those of its smaller sizes.
//
// A picture's name is a SHA-256 value that the caller forms from everything that shapes the pixels, so an entry never
// becomes wrong, only unused. Each piece of a file has a check sum; a damaged file is deleted and counts as missing.
// Finding and reading happen on the caller's thread with a few helpers. Listing the folder, writing, and deleting the
// entries that were not used for the longest time happen on one thread of the store's own.
//
// On a hard disk, where reading the pixels can take longer than decoding the picture, the store stays empty.
#pragma once
#include <windows.h>
#include <winioctl.h>
#include <intrin.h>
#include <nmmintrin.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "sharedwork.h"

namespace picturestore
{
using Key = std::array<uint8_t, 32>;
struct KeyHash
{
    size_t operator()(const Key& key) const
    {
        size_t h;
        memcpy(&h, key.data(), sizeof h);
        return h;
    }
};

struct Size
{
    uint32_t width, height;
    size_t Bytes() const { return size_t(width) * height * 4; }
    bool operator==(const Size& o) const { return width == o.width && height == o.height; }
};

constexpr uint32_t MaxLevels = 16, MaxChunks = 112;
constexpr uint32_t MaxSide = 4096;                                         // a picture of this size with all its levels has 94 chunks
constexpr size_t ChunkSize = 1 << 20, PixelsAt = 4096;

struct Header
{
    char magic[8];
    Key key;
    Size real;                                                             // of the picture in its own file, before scaling
    uint32_t levelCount, chunkCount;
    Size levels[MaxLevels];
    uint64_t sums[MaxChunks];
    uint64_t ownSum;                                                       // of all fields above
};
static_assert(sizeof(Header) <= PixelsAt);
constexpr char Magic[8] = { 'G', '6', '4', 'P', 'I', 'C', '0', '1' };

// Two CRC-32C values over alternating words.
inline uint64_t CheckSum(const void* bytes, size_t n)
{
    const uint8_t* p = static_cast<const uint8_t*>(bytes);
    const auto word = [&p](size_t i) { return reinterpret_cast<const uint64_t __unaligned*>(p)[i]; };
    uint64_t a = ~0u, b = ~0u, c = 0, d = 0;
    for (; n >= 32; n -= 32, p += 32)
    {
        a = _mm_crc32_u64(a, word(0));
        b = _mm_crc32_u64(b, word(1));
        c = _mm_crc32_u64(c, word(2));
        d = _mm_crc32_u64(d, word(3));
    }
    for (; n; n--) a = _mm_crc32_u8(static_cast<uint32_t>(a), *p++);
    return _mm_crc32_u64(b, d) << 32 | _mm_crc32_u64(a, c);
}

// The pieces of a picture's pixels, in the order they have in the file; no piece spans two levels.
struct Chunk
{
    uint32_t level;
    size_t inLevel, size;
    uint64_t inFile;
};
inline std::vector<Chunk> Chunks(const Size* levels, uint32_t count)
{
    std::vector<Chunk> chunks;
    uint64_t at = PixelsAt;
    for (uint32_t i = 0; i < count; i++)
        for (size_t from = 0, n; from < levels[i].Bytes(); from += n, at += n)
        {
            n = (std::min)(ChunkSize, levels[i].Bytes() - from);
            chunks.push_back({ i, from, n, at });
        }
    return chunks;
}

class Handle
{
public:
    explicit Handle(HANDLE h = INVALID_HANDLE_VALUE) : h_(h) {}
    Handle(Handle&& o) noexcept : h_(o.h_) { o.h_ = INVALID_HANDLE_VALUE; }
    Handle& operator=(Handle&& o) noexcept { std::swap(h_, o.h_); return *this; }
    ~Handle() { if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_); }
    HANDLE Get() const { return h_; }
    explicit operator bool() const { return h_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE h_;
};

// Opened for overlapped reads, so several threads can read from it at a time; each call waits for its own.
inline bool ReadAt(HANDLE file, uint64_t at, void* to, size_t n)
{
    const Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.Get()) return false;
    OVERLAPPED where = {};
    where.Offset = static_cast<DWORD>(at);
    where.OffsetHigh = static_cast<DWORD>(at >> 32);
    where.hEvent = event.Get();
    if (!ReadFile(file, to, static_cast<DWORD>(n), nullptr, &where) && GetLastError() != ERROR_IO_PENDING) return false;
    DWORD got = 0;
    return GetOverlappedResult(file, &where, &got, TRUE) && got == n;
}

// One entry, open for reading.
class Picture
{
public:
    static std::unique_ptr<Picture> Open(const std::wstring& path, const Key& key)
    {
        Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
        if (!file) return nullptr;
        auto picture = std::make_unique<Picture>();
        Header& h = picture->header_;
        if (!ReadAt(file.Get(), 0, &h, sizeof h) || memcmp(h.magic, Magic, sizeof Magic) || h.key != key
            || h.ownSum != CheckSum(&h, offsetof(Header, ownSum)) || h.levelCount - 1 >= MaxLevels) return nullptr;
        for (uint32_t i = 0; i < h.levelCount; i++)
            if (h.levels[i].width - 1 >= MaxSide || h.levels[i].height - 1 >= MaxSide) return nullptr;
        picture->chunks_ = Chunks(h.levels, h.levelCount);
        if (picture->chunks_.size() > MaxChunks || picture->chunks_.size() != h.chunkCount) return nullptr;
        picture->file_ = std::move(file);
        return picture;
    }
    Size Real() const { return header_.real; }
    uint32_t LevelCount() const { return header_.levelCount; }
    Size Level(uint32_t i) const { return header_.levels[i]; }

    // The pieces that hold levels first..end-1, as a range of piece numbers.
    std::pair<uint32_t, uint32_t> Pieces(uint32_t first, uint32_t end) const
    {
        const auto at = [this](uint32_t level) {
            return static_cast<uint32_t>(std::lower_bound(chunks_.begin(), chunks_.end(), level, [](const Chunk& c, uint32_t l) { return c.level < l; }) - chunks_.begin());
        };
        return { at(first), at(end) };
    }
    // One piece into the pixels of its level, to[level - first]. False when it cannot be read or is damaged.
    bool ReadPiece(uint32_t piece, uint32_t first, uint8_t* const* to) const
    {
        const Chunk& c = chunks_[piece];
        uint8_t* const pixels = to[c.level - first] + c.inLevel;
        return ReadAt(file_.Get(), c.inFile, pixels, c.size) && CheckSum(pixels, c.size) == header_.sums[piece];
    }

private:
    Handle file_;
    Header header_ = {};
    std::vector<Chunk> chunks_;
};

// Levels first..end-1 of an entry, read on several threads into to[level - first]. Finish is false when a piece is damaged.
class Reading : public sharedwork::Job
{
public:
    Reading(std::shared_ptr<const Picture> picture, uint32_t first, uint32_t end, std::vector<uint8_t*> to)
        : picture_(std::move(picture)), first_(first), to_(std::move(to)), pieces_(picture_->Pieces(first, end)), next_(pieces_.first) {}
    uint32_t UsefulHelpers() const { return pieces_.second - pieces_.first; }

private:
    sharedwork::Turn Step() override
    {
        const uint32_t piece = next_.fetch_add(1);
        if (piece >= pieces_.second) return sharedwork::Turn::Over;
        if (!picture_->ReadPiece(piece, first_, to_.data())) Fail();
        return sharedwork::Turn::Worked;
    }

    const std::shared_ptr<const Picture> picture_;
    const uint32_t first_;
    const std::vector<uint8_t*> to_;
    const std::pair<uint32_t, uint32_t> pieces_;
    std::atomic<uint32_t> next_;
};

// A picture handed over for writing. The store owns the memory and frees it with the function it came with.
struct Level
{
    Size size;
    const uint8_t* pixels;
    std::unique_ptr<void, void (*)(void*)> owner;
};
struct Record
{
    Key key;
    Size real;
    std::vector<Level> levels;
    size_t Bytes() const
    {
        size_t n = 0;
        for (const Level& l : levels) n += l.size.Bytes();
        return n;
    }
};

// Whether the disk that holds `folder` reads without moving a head; false when Windows does not know.
inline bool OnSolidState(const std::wstring& folder)
{
    wchar_t root[MAX_PATH], volume[MAX_PATH];
    if (!GetVolumePathNameW(folder.c_str(), root, MAX_PATH) || !GetVolumeNameForVolumeMountPointW(root, volume, MAX_PATH)) return false;
    volume[wcslen(volume) - 1] = 0;                                        // without the last backslash it is the device
    const Handle device(CreateFileW(volume, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
    STORAGE_PROPERTY_QUERY query = { StorageDeviceSeekPenaltyProperty, PropertyStandardQuery };
    DEVICE_SEEK_PENALTY_DESCRIPTOR answer = {};
    DWORD got = 0;
    return device && DeviceIoControl(device.Get(), IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof query, &answer, sizeof answer, &got, nullptr)
        && got >= sizeof answer && !answer.IncursSeekPenalty;
}

struct Limits
{
    uint64_t total = 1ull << 30;                                           // of all entries
    uint64_t leaveFree = 8ull << 30;                                       // on the disk
    size_t waiting = 256u << 20;                                           // pixels handed over and not yet written
};

class Store
{
public:
    // `folder` ends with a backslash; it is made when it is missing.
    explicit Store(std::wstring folder, Limits limits = {}) : folder_(std::move(folder)), limits_(limits), thread_([this] { Work(); }) {}
    ~Store()                                                               // what still waits is not written
    {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        wake_.notify_one();
        thread_.join();
    }
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    // nullptr when there is none, or none that is whole.
    std::unique_ptr<Picture> Find(const Key& key)
    {
        {
            std::lock_guard lock(mutex_);
            if (!entries_.count(key)) return nullptr;
        }
        std::unique_ptr<Picture> picture = Picture::Open(Path(key), key);
        if (picture) Tell({ Task::Used, key }); else Discard(key);
        return picture;
    }
    void Discard(const Key& key) { Tell({ Task::Delete, key }); }

    // Takes a record unless the store is not in use, has the picture, or is behind with writing.
    bool Keep(Record record)
    {
        const size_t bytes = record.Bytes();
        if (record.levels.size() - 1 >= MaxLevels) return false;
        for (const Level& l : record.levels) if (l.size.width - 1 >= MaxSide || l.size.height - 1 >= MaxSide) return false;
        {
            std::lock_guard lock(mutex_);
            if (!ready_ || entries_.count(record.key) || waiting_ + bytes > limits_.waiting) return false;
            waiting_ += bytes;
        }
        Tell({ Task::Write, record.key, std::move(record) });
        return true;
    }

    // Whether entries are kept at all, once the folder has been looked at.
    bool Ready() const { std::lock_guard lock(mutex_); return ready_; }
    bool Idle() const { std::lock_guard lock(mutex_); return listed_ && tasks_.empty() && !busy_; }
    struct Contents { size_t pictures; uint64_t bytes, written; };
    Contents Count() const { std::lock_guard lock(mutex_); return { entries_.size(), bytes_, written_ }; }

private:
    struct Entry { uint64_t bytes, used; };                                // used: a FILETIME
    struct Task
    {
        enum Kind { Used, Delete, Write } kind;
        Key key;
        Record record = {};
    };

    static uint64_t Ticks(const FILETIME& t) { return uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime; }
    static FILETIME Now() { FILETIME t; GetSystemTimeAsFileTime(&t); return t; }

    std::wstring Path(const Key& key) const
    {
        static const wchar_t digits[] = L"0123456789abcdef";
        std::wstring name;
        for (const uint8_t b : key) { name += digits[b >> 4]; name += digits[b & 15]; }
        return folder_ + name + L".pic";
    }
    static bool ParseName(const wchar_t* name, Key& key)
    {
        if (wcslen(name) != 68 || wcscmp(name + 64, L".pic")) return false;
        const auto digit = [](wchar_t c) { return c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : -1; };
        for (size_t i = 0; i < key.size(); i++)
        {
            const int high = digit(name[i * 2]), low = digit(name[i * 2 + 1]);
            if (high < 0 || low < 0) return false;
            key[i] = static_cast<uint8_t>(high << 4 | low);
        }
        return true;
    }

    void Tell(Task task)
    {
        {
            std::lock_guard lock(mutex_);
            tasks_.push_back(std::move(task));
        }
        wake_.notify_one();
    }

    void Work()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        const bool ready = List();
        std::unique_lock lock(mutex_);
        ready_ = ready;
        listed_ = true;
        for (;;)
        {
            wake_.wait(lock, [this] { return stop_ || !tasks_.empty(); });
            if (stop_) return;
            Task task = std::move(tasks_.front());
            tasks_.pop_front();
            busy_ = true;
            lock.unlock();
            Do(task);
            const size_t written = task.record.Bytes();
            task.record.levels.clear();
            lock.lock();
            waiting_ -= written;
            busy_ = false;
        }
    }

    // The entries of earlier sessions. False: nothing is kept on this disk.
    bool List()
    {
        CreateDirectoryW(folder_.c_str(), nullptr);
        if (!OnSolidState(folder_)) return false;
        constexpr uint64_t Hour = 36000000000ull;
        WIN32_FIND_DATAW found;
        const HANDLE search = FindFirstFileW((folder_ + L"*").c_str(), &found);
        if (search == INVALID_HANDLE_VALUE) return false;
        do
        {
            Key key;
            const uint64_t used = Ticks(found.ftLastWriteTime);
            if (ParseName(found.cFileName, key))
            {
                std::lock_guard lock(mutex_);
                const uint64_t bytes = uint64_t(found.nFileSizeHigh) << 32 | found.nFileSizeLow;
                if (entries_.emplace(key, Entry{ bytes, used }).second) bytes_ += bytes;
            }
            else if (wcsstr(found.cFileName, L".part") && Ticks(Now()) - used > Hour)     // left by a game that ended while writing
                DeleteFileW((folder_ + found.cFileName).c_str());
        } while (FindNextFileW(search, &found));
        FindClose(search);
        return true;
    }

    void Do(Task& task)
    {
        switch (task.kind)
        {
        case Task::Used: MarkUsed(task.key); break;
        case Task::Delete: Delete(task.key); break;
        case Task::Write:
        {
            {
                std::lock_guard lock(mutex_);
                if (entries_.count(task.key)) return;                      // handed over twice before the first was written
            }
            const uint64_t bytes = PixelsAt + task.record.Bytes();
            if (!MakeRoom(bytes) || !Write(task.record)) return;
            std::lock_guard lock(mutex_);
            entries_[task.key] = { bytes, Ticks(Now()) };
            bytes_ += bytes;
            written_++;
        }
        }
    }

    // The time of the last use outlives the session as the file's time of writing.
    void MarkUsed(const Key& key)
    {
        const FILETIME now = Now();
        {
            std::lock_guard lock(mutex_);
            const auto at = entries_.find(key);
            if (at == entries_.end()) return;
            at->second.used = Ticks(now);
        }
        const Handle file(CreateFileW(Path(key).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
        if (file) SetFileTime(file.Get(), nullptr, nullptr, &now);
    }

    void Delete(const Key& key)
    {
        DeleteFileW(Path(key).c_str());
        std::lock_guard lock(mutex_);
        const auto at = entries_.find(key);
        if (at == entries_.end()) return;
        bytes_ -= at->second.bytes;
        entries_.erase(at);
    }

    bool MakeRoom(uint64_t bytes)
    {
        ULARGE_INTEGER available;
        if (bytes > limits_.total || !GetDiskFreeSpaceExW(folder_.c_str(), &available, nullptr, nullptr) || available.QuadPart < limits_.leaveFree + bytes) return false;
        for (;;)
        {
            Key oldest;
            {
                std::lock_guard lock(mutex_);
                if (bytes_ + bytes <= limits_.total) return true;
                oldest = std::min_element(entries_.begin(), entries_.end(), [](const auto& a, const auto& b) { return a.second.used < b.second.used; })->first;
            }
            Delete(oldest);
        }
    }

    // Under another name first, so that no reader and no later session sees half a file.
    bool Write(const Record& record) const
    {
        auto header = std::make_unique<Header>();
        memcpy(header->magic, Magic, sizeof Magic);
        header->key = record.key;
        header->real = record.real;
        header->levelCount = static_cast<uint32_t>(record.levels.size());
        for (size_t i = 0; i < record.levels.size(); i++) header->levels[i] = record.levels[i].size;
        const std::vector<Chunk> chunks = Chunks(header->levels, header->levelCount);
        if (chunks.size() > MaxChunks) return false;
        header->chunkCount = static_cast<uint32_t>(chunks.size());
        const auto pixels = [&record](const Chunk& c) { return record.levels[c.level].pixels + c.inLevel; };
        for (size_t i = 0; i < chunks.size(); i++) header->sums[i] = CheckSum(pixels(chunks[i]), chunks[i].size);
        header->ownSum = CheckSum(header.get(), offsetof(Header, ownSum));

        const std::wstring path = Path(record.key), part = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".part";
        bool good;
        {
            const Handle file(CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
            if (!file) return false;
            const auto put = [&file](const void* bytes, size_t n) {
                DWORD wrote = 0;
                return WriteFile(file.Get(), bytes, static_cast<DWORD>(n), &wrote, nullptr) && wrote == n;
            };
            std::vector<uint8_t> first(PixelsAt);
            memcpy(first.data(), header.get(), sizeof *header);
            good = put(first.data(), first.size());
            for (size_t i = 0; good && i < chunks.size(); i++) good = put(pixels(chunks[i]), chunks[i].size);
        }
        good = good && MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
        if (!good) DeleteFileW(part.c_str());
        return good;
    }

    const std::wstring folder_;
    const Limits limits_;
    mutable std::mutex mutex_;                                             // for all members below but the thread
    std::condition_variable wake_;
    std::unordered_map<Key, Entry, KeyHash> entries_;
    std::deque<Task> tasks_;
    uint64_t bytes_ = 0, written_ = 0;
    size_t waiting_ = 0;
    bool ready_ = false, listed_ = false, busy_ = false, stop_ = false;
    std::thread thread_;                                                   // last: it starts when everything else is there
};
}
