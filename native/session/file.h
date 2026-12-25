// Writes one session file (session/format.h) and keeps the folder within its size. The recorder's worker only.
#pragma once
#include <windows.h>
#include <compressapi.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include "format.h"
#pragma comment(lib, "cabinet.lib")

namespace session
{
// A payload being put together.
class Payload
{
public:
    template <typename T> Payload& Add(const T& value)
    {
        static_assert(std::is_trivially_copyable_v<T>);
        const auto* p = reinterpret_cast<const uint8_t*>(&value);
        bytes_.insert(bytes_.end(), p, p + sizeof value);
        return *this;
    }
    Payload& Text(std::string_view text)
    {
        const size_t length = (std::min)(text.size(), size_t(UINT16_MAX));
        Add(uint16_t(length));
        bytes_.insert(bytes_.end(), text.begin(), text.begin() + ptrdiff_t(length));
        return *this;
    }
    Payload& Raw(std::string_view bytes)
    {
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
        return *this;
    }
    bool Empty() const { return bytes_.empty(); }
    size_t Size() const { return bytes_.size(); }
    const uint8_t* Data() const { return bytes_.data(); }
    void Clear() { bytes_.clear(); }

private:
    std::vector<uint8_t> bytes_;
};

// The rows of one table that are not in the file yet.
class RowBuffer
{
public:
    explicit RowBuffer(size_t columns) : columns_(columns) {}
    // The next row, all zero; valid until the call after.
    uint32_t* Next()
    {
        cells_.resize(cells_.size() + columns_);
        return cells_.data() + cells_.size() - columns_;
    }
    size_t Rows() const { return cells_.size() / columns_; }
    void Clear() { cells_.clear(); }

    void WriteTo(Payload& out, Table table) const
    {
        const size_t rows = Rows();
        out.Add(uint8_t(table)).Add(uint32_t(rows));
        for (size_t c = 0; c < columns_; c++)
            for (unsigned shift = 0; shift < 32; shift += 8)
                for (size_t r = 0; r < rows; r++) out.Add(uint8_t(cells_[r * columns_ + c] >> shift));
    }

private:
    const size_t columns_;
    std::vector<uint32_t> cells_;
};

class SessionFile
{
public:
    SessionFile() = default;
    SessionFile(const SessionFile&) = delete;
    SessionFile& operator=(const SessionFile&) = delete;
    ~SessionFile() { Close(); }

    bool Open(const std::wstring& path)
    {
        Close();
        file_ = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) return false;
        failed_ = false;
        written_ = 0;
        FileHeader header;
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        header.startedUtc = int64_t(uint64_t(now.dwHighDateTime) << 32 | now.dwLowDateTime);
        Put(&header, sizeof header);
        return !failed_;
    }
    bool IsOpen() const { return file_ != INVALID_HANDLE_VALUE; }
    bool Failed() const { return failed_; }         // the disk is full or gone: nothing more is written
    uint64_t Written() const { return written_; }

    // compress: false at process exit, where as little as possible is called.
    void Write(BlockType type, const Payload& payload, bool compress = true)
    {
        if (!IsOpen() || failed_) return;
        constexpr size_t WorthPacking = 256;
        BlockHeader header;
        header.type = uint16_t(type);
        header.length = uint32_t(payload.Size());
        const uint8_t* stored = payload.Data();
        size_t size = payload.Size();
        if (compress && size >= WorthPacking && compressor_)
        {
            packed_.resize(size);       // a result that is no smaller is not wanted
            SIZE_T packed = 0;
            if (Compress(COMPRESSOR_HANDLE(compressor_.get()), payload.Data(), size, packed_.data(), packed_.size(), &packed) && packed < size)
            {
                stored = packed_.data();
                size = packed;
                header.flags = FlagCompressed;
            }
        }
        header.stored = uint32_t(size);
        header.checksum = Checksum(stored, size);
        Put(&header, sizeof header);
        if (size) Put(stored, size);
    }
    // To the disk itself, for a crash of the whole computer; what WriteFile took survives a crash of the game without it.
    void Flush() { if (IsOpen()) FlushFileBuffers(file_); }
    void Close()
    {
        if (IsOpen()) CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
    }

private:
    void Put(const void* data, size_t size)
    {
        DWORD written = 0;
        if (failed_ || !WriteFile(file_, data, DWORD(size), &written, nullptr) || written != size) failed_ = true;
        written_ += written;
    }
    static void* MakeCompressor()
    {
        COMPRESSOR_HANDLE made = nullptr;
        return CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF | COMPRESS_RAW, nullptr, &made) ? made : nullptr;
    }
    struct CloseIt { void operator()(void* c) const { CloseCompressor(COMPRESSOR_HANDLE(c)); } };

    HANDLE file_ = INVALID_HANDLE_VALUE;
    bool failed_ = false;
    uint64_t written_ = 0;
    std::unique_ptr<void, CloseIt> compressor_{ MakeCompressor() };
    std::vector<uint8_t> packed_;
};

// Removes the oldest sessions, each with its reports, until the folder is within `limit` bytes. Files with other names than
// sessions have are left alone and do not count.
inline void LimitFolder(const std::wstring& folder, uint64_t limit)
{
    struct Session { std::wstring name; uint64_t bytes; };
    std::vector<Session> sessions;
    WIN32_FIND_DATAW found;
    const HANDLE find = FindFirstFileW((folder + L"*" + FileExtension).c_str(), &found);
    if (find == INVALID_HANDLE_VALUE) return;
    const wchar_t* const reports[] = { L".html", L".txt" };
    uint64_t all = 0;
    do
    {
        Session s{ found.cFileName, uint64_t(found.nFileSizeHigh) << 32 | found.nFileSizeLow };
        s.name.resize(s.name.size() - wcslen(FileExtension));
        for (const wchar_t* ending : reports)
        {
            WIN32_FILE_ATTRIBUTE_DATA a;
            if (GetFileAttributesExW((folder + s.name + ending).c_str(), GetFileExInfoStandard, &a)) s.bytes += uint64_t(a.nFileSizeHigh) << 32 | a.nFileSizeLow;
        }
        all += s.bytes;
        sessions.push_back(std::move(s));
    } while (FindNextFileW(find, &found));
    FindClose(find);
    std::sort(sessions.begin(), sessions.end(), [](const Session& a, const Session& b) { return a.name < b.name; });   // names begin with the date
    for (size_t i = 0; i < sessions.size() && all > limit; i++)
    {
        const std::wstring base = folder + sessions[i].name;
        if (!DeleteFileW((base + FileExtension).c_str())) continue;
        for (const wchar_t* ending : reports) DeleteFileW((base + ending).c_str());
        all -= sessions[i].bytes;
    }
}
}
