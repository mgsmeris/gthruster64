#include "gma.h"

#include "bytes.h"
#include "path.h"
#include "whitelist.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace g64fs {
namespace {

constexpr char kMagic[4] = {'G', 'M', 'A', 'D'};
constexpr uint64_t kMinimumFileSize = 0x25;            // the stock DLL refuses anything up to 0x24 bytes
constexpr uint64_t kMaxPackSize = UINT32_MAX;          // "file size too large (above 4GB)"
constexpr uint64_t kMaxFileSize = 2000000000;          // the stock DLL refuses a file entry above this
constexpr uint8_t kFirstVersionWithRequiredContent = 2;
constexpr size_t kFirstWindow = 64 * 1024;             // bytes of the pack parsed first; the table is read again in a larger window if it is longer
constexpr size_t kMinimumBytesAfterRecordStart = 4;    // the stock reader wants more than this many bytes behind the start of a table record

// The part of the file the parser was in when the bytes ran out, which decides the line the stock DLL logs.
enum class Stage { Header, RequiredContent, Texts, FileTable };

struct TableFile {
    std::string path;
    uint64_t size;
};

struct ParsedTable {
    std::string title;
    std::vector<TableFile> files;
    uint64_t dataStart = 0;
};

enum class TableResult { Ok, Truncated, Invalid };

// The size the way the stock DLL writes it in its "too large" line: the largest unit that is at least 1, with one decimal place.
std::string describeSize(uint64_t size) {
    const float kilobytes = static_cast<float>(size) * (1.0f / 1024.0f);
    const float megabytes = kilobytes * (1.0f / 1024.0f);
    const float gigabytes = megabytes * (1.0f / 1024.0f);
    char text[48];
    if (static_cast<double>(gigabytes) >= 1.0) std::snprintf(text, sizeof text, "%.1f GB", static_cast<double>(gigabytes));
    else if (static_cast<double>(megabytes) >= 1.0) std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(megabytes));
    else if (static_cast<double>(kilobytes) >= 1.0) std::snprintf(text, sizeof text, "%.1f KB", static_cast<double>(kilobytes));
    else std::snprintf(text, sizeof text, "%llu B", static_cast<unsigned long long>(size));
    return text;
}

std::string refusal(const std::string& title, const std::string& reason) { return "Not loading addon '" + title + "' - " + reason; }

// Parses the header and the file table out of the first bytes of the pack. `Truncated` means the bytes ran
// out in the middle of a record, so a longer window may succeed (`stage` then says where); `Invalid` is final.
TableResult parseTable(const uint8_t* bytes, size_t size, const std::string& path, const GmaMountOptions* options, ParsedTable& table,
                       Stage& stage, std::string& error) {
    ByteReader reader(bytes, size);
    stage = Stage::Header;
    char magic[4] = {};
    for (char& c : magic) c = static_cast<char>(reader.read<uint8_t>());
    if (reader.truncated() || std::memcmp(magic, kMagic, sizeof kMagic) != 0) {
        error = refusal(path, "addon header invalid");
        return TableResult::Invalid;
    }
    const uint8_t version = reader.read<uint8_t>();
    reader.read<uint64_t>();   // steam id
    reader.read<uint64_t>();   // timestamp
    if (reader.truncated()) return TableResult::Truncated;
    if (version >= kFirstVersionWithRequiredContent) {
        stage = Stage::RequiredContent;
        while (!reader.readCString().empty() && !reader.truncated()) {}
        if (reader.truncated()) return TableResult::Truncated;
    }
    stage = Stage::Texts;
    table.title = std::string(reader.readCString());
    reader.readCString();      // description
    reader.readCString();      // author
    reader.read<uint32_t>();   // addon version
    if (reader.truncated()) return TableResult::Truncated;

    stage = Stage::FileTable;
    std::string name;
    for (;;) {
        if (reader.remaining() <= kMinimumBytesAfterRecordStart) return TableResult::Truncated;
        const uint32_t fileNumber = reader.read<uint32_t>();
        if (fileNumber == 0) break;
        const std::string_view rawName = reader.readCString();
        if (reader.truncated() || reader.remaining() <= 0xc) return TableResult::Truncated;
        const uint64_t fileSize = reader.read<uint64_t>();
        reader.read<uint32_t>();   // crc

        std::string lowered(rawName);
        makeLowerAscii(lowered);
        if (options && options->applyWhitelist) {
            const std::string reason = checkAddonFileName(lowered, options->creationTime);
            if (!reason.empty()) {
                error = refusal(table.title, reason);
                return TableResult::Invalid;
            }
        }
        std::replace(lowered.begin(), lowered.end(), '\\', '/');
        if (fileSize > kMaxFileSize) {
            error = refusal(table.title, lowered + " is too large! (" + describeSize(fileSize) + ")");
            return TableResult::Invalid;
        }
        normalizeRelativeName(lowered, name);
        const bool servable = !name.empty() && name.size() <= PathIndex::kMaxPathLength;
        if (!servable && !options) {
            error = "a file name is empty or too long";
            return TableResult::Invalid;
        }
        // The addon layer accepts such a name, which nothing could ever request: its bytes stay in the file, the entry is not served.
        table.files.push_back({servable ? name : std::string(), fileSize});
    }
    table.dataStart = reader.position();
    return TableResult::Ok;
}

}   // namespace

std::shared_ptr<GmaArchive> GmaArchive::mount(const std::string& path, std::string& error, const GmaMountOptions& options) {
    std::shared_ptr<GmaArchive> archive(new GmaArchive(path));
    IoFile& file = archive->file_;
    if (!file.open(path.c_str())) {
        error = refusal(path, "file doesn't exist");
        return nullptr;
    }
    const uint64_t fileSize = file.size();
    if (fileSize == 0) {
        error = refusal(path, "file is empty?");
        return nullptr;
    }
    if (fileSize < kMinimumFileSize) {
        error = refusal(path, "file is too small?");
        return nullptr;
    }
    if (fileSize > kMaxPackSize) {
        error = refusal(path, "file size too large (above 4GB)");
        return nullptr;
    }

    ParsedTable table;
    std::vector<uint8_t> window;
    const GmaMountOptions* const checks = options.applyWhitelist ? &options : nullptr;
    for (uint64_t windowSize = kFirstWindow;; windowSize *= 4) {
        windowSize = std::min(windowSize, fileSize);
        window.resize(static_cast<size_t>(windowSize));
        if (file.readAt(0, window.data(), window.size()) != window.size()) {
            error.clear();
            return nullptr;
        }
        table = ParsedTable{};
        Stage stage = Stage::Header;
        const TableResult result = parseTable(window.data(), window.size(), path, checks, table, stage, error);
        if (result == TableResult::Ok) break;
        if (result == TableResult::Invalid) return nullptr;
        if (windowSize == fileSize) {
            if (stage == Stage::RequiredContent) error = refusal(path, "couldn't read required addons!");
            else if (stage == Stage::FileTable) error = "Not loading addon '" + table.title + "', failed to parse addon file list!";
            else error.clear();
            return nullptr;
        }
    }

    archive->title_ = table.title;
    uint64_t offset = table.dataStart;
    archive->entries_.reserve(table.files.size());
    for (const TableFile& entry : table.files) {
        const uint64_t end = offset + entry.size;
        if (end > fileSize) {
            error = refusal(table.title, "Malformed .gma file");
            return nullptr;
        }
        if (!entry.path.empty() && archive->index_.addFile(entry.path))
            archive->entries_.push_back({static_cast<uint32_t>(offset), static_cast<uint32_t>(entry.size)});
        offset = end;
    }
    archive->index_.finish();
    return archive;
}

bool GmaArchive::openEntry(PackEntryId id, PackSource& out) const {
    out = PackSource{};
    out.size = entries_[id].size;
    if (out.size != 0) {
        out.file = &file_;
        out.fileOffset = entries_[id].offset;
    }
    return true;
}

}   // namespace g64fs
