// Reads the parts of an addon file that a mount asks for first, before the mount, on whatever thread calls it.
//
// The first open of an addon file in a long while takes 4 to 8 ms, the next one a tenth of a millisecond: something in Windows (a
// virus scanner looks at the file) does its work once. After that a mount reads the file table and the .mdl and .phy files of models
// that were missing before.
//
// Nothing read here is kept or handed to the game. The game opens, checks and reads the file itself, when and how it always did;
// Windows has the file looked at and in its cache by then. So nothing here can be out of date, and a file that cannot be read or
// understood is only left as it is.
//
// The file is open for some milliseconds, for reading, and others may read, write, rename and delete it meanwhile.
#pragma once
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace addonahead
{
constexpr size_t FirstWindow = 256 * 1024;       // most file tables fit
constexpr size_t LargestTable = 16 << 20;
constexpr uint64_t MostModelBytes = 48 << 20;    // of one addon
constexpr size_t ReadSize = 256 * 1024;

struct Range
{
    uint64_t offset, size;
};

struct Totals
{
    uint64_t files = 0, bytes = 0;
};

// Goes through the text and numbers at the start of a .gma file. After the first read past the end nothing is read any more.
class TableReader
{
public:
    TableReader(const char* bytes, size_t size) : at_(bytes), end_(bytes + size) {}

    bool PastEnd() const { return pastEnd_; }
    size_t Left() const { return static_cast<size_t>(end_ - at_); }

    template <class T> T Number()
    {
        T value{};
        if (Left() < sizeof value) return Fail(), value;
        memcpy(&value, at_, sizeof value);
        at_ += sizeof value;
        return value;
    }

    std::string_view Text()
    {
        const void* const zero = Left() ? memchr(at_, 0, Left()) : nullptr;
        if (!zero) return Fail(), std::string_view();
        const std::string_view text(at_, static_cast<size_t>(static_cast<const char*>(zero) - at_));
        at_ += text.size() + 1;
        return text;
    }

private:
    void Fail()
    {
        at_ = end_;
        pastEnd_ = true;
    }

    const char* at_;
    const char* end_;
    bool pastEnd_ = false;
};

inline bool IsModelFile(std::string_view name)
{
    if (name.size() < 4) return false;
    char ending[4];
    std::transform(name.end() - 4, name.end(), ending, [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
    return !memcmp(ending, ".mdl", 4) || !memcmp(ending, ".phy", 4);
}

// Where the model files lie in an addon file that starts with these bytes. Nothing when the table goes on behind them.
// The layout is that of fs/gma.cpp.
inline std::optional<std::vector<Range>> ModelRanges(const char* bytes, size_t size)
{
    TableReader table(bytes, size);
    if (table.Number<uint32_t>() != 0x44414D47) return std::vector<Range>();   // "GMAD"
    const uint8_t version = table.Number<uint8_t>();
    table.Number<uint64_t>();   // who made it
    table.Number<uint64_t>();   // when
    if (version > 1)
        while (!table.Text().empty()) {}   // addons it needs
    for (int text = 0; text < 3; text++) table.Text();   // title, description, author
    table.Number<uint32_t>();   // version of the addon

    std::vector<Range> models;
    uint64_t offset = 0;
    while (table.Number<uint32_t>())   // the number of the file, 0 behind the last one
    {
        const std::string_view name = table.Text();
        const uint64_t fileSize = table.Number<uint64_t>();
        table.Number<uint32_t>();   // checksum
        if (table.PastEnd() || fileSize > UINT32_MAX) break;   // no addon file is larger
        if (IsModelFile(name)) models.push_back({ offset, fileSize });
        offset += fileSize;
    }
    if (table.PastEnd()) return std::nullopt;
    const uint64_t contentStart = size - table.Left();
    for (Range& range : models) range.offset += contentStart;
    return models;
}

class SharedFile
{
public:
    explicit SharedFile(const std::wstring& path)
        : handle_(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr))
    {
    }
    SharedFile(const SharedFile&) = delete;
    SharedFile& operator=(const SharedFile&) = delete;
    ~SharedFile() { if (IsOpen()) CloseHandle(handle_); }

    bool IsOpen() const { return handle_ != INVALID_HANDLE_VALUE; }

    size_t Read(uint64_t offset, char* to, size_t size) const   // how much was read
    {
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(offset);
        at.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD got = 0;
        return ReadFile(handle_, to, static_cast<DWORD>(size), &got, &at) ? got : 0;
    }

private:
    HANDLE handle_;
};

// `stop` ends the reading early.
inline Totals ReadModels(const std::wstring& path, const std::atomic<bool>& stop)
{
    Totals totals;
    const SharedFile file(path);
    if (!file.IsOpen()) return totals;
    totals.files = 1;
    std::vector<char> buffer(FirstWindow);
    size_t got = file.Read(0, buffer.data(), buffer.size());
    std::optional<std::vector<Range>> models = ModelRanges(buffer.data(), got);
    while (!models && got == buffer.size() && buffer.size() < LargestTable && !stop)
    {
        buffer.resize(buffer.size() * 4);
        got = file.Read(0, buffer.data(), buffer.size());
        models = ModelRanges(buffer.data(), got);
    }
    totals.bytes = got;
    if (!models) return totals;

    uint64_t left = MostModelBytes;
    for (const Range& model : *models)
        for (uint64_t done = 0; done < model.size; done += ReadSize)
        {
            const size_t part = static_cast<size_t>((std::min<uint64_t>)(model.size - done, ReadSize));
            if (stop || left < part) return totals;
            left -= part;
            totals.bytes += file.Read(model.offset + done, buffer.data(), part);
        }
    return totals;
}

// The addon files in the folder of a Workshop item.
inline Totals ReadFolder(const std::wstring& folder, const std::atomic<bool>& stop)
{
    Totals totals;
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileW((folder + L"\\*.gma").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return totals;
    do
    {
        const Totals file = ReadModels(folder + L"\\" + found.cFileName, stop);
        totals.files += file.files;
        totals.bytes += file.bytes;
    } while (!stop && FindNextFileW(search, &found));
    FindClose(search);
    return totals;
}
}
