#include "gma.h"

#include "bytes.h"
#include "path.h"

#include <algorithm>
#include <cstring>

namespace g64fs {
namespace {

constexpr char kMagic[4] = {'G', 'M', 'A', 'D'};
constexpr uint64_t kMinimumFileSize = 0x25;            // the stock DLL refuses anything up to 0x24 bytes
constexpr uint64_t kMaxPackSize = UINT32_MAX;          // "file size too large (above 4GB)"
constexpr uint64_t kMaxFileSize = 2000000000;          // the stock DLL refuses a file entry above this
constexpr uint8_t kFirstVersionWithRequiredContent = 2;
constexpr size_t kFirstWindow = 64 * 1024;             // bytes of the pack parsed first; the table is read again in a larger window if it is longer

struct TableFile {
    std::string path;
    uint64_t size;
};

enum class TableResult { Ok, Truncated, Invalid };

// Parses the header and the file table out of the first bytes of the pack. `Truncated` means the bytes ran
// out in the middle of a record, so a longer window may succeed; `Invalid` is final.
TableResult parseTable(const uint8_t* bytes, size_t size, std::vector<TableFile>& files, uint64_t& dataStart, std::string& error) {
    ByteReader reader(bytes, size);
    char magic[4] = {};
    for (char& c : magic) c = static_cast<char>(reader.read<uint8_t>());
    if (reader.truncated() || std::memcmp(magic, kMagic, sizeof kMagic) != 0) {
        error = "addon header invalid";
        return TableResult::Invalid;
    }
    const uint8_t version = reader.read<uint8_t>();
    reader.read<uint64_t>();   // steam id
    reader.read<uint64_t>();   // timestamp
    if (version >= kFirstVersionWithRequiredContent) {
        while (!reader.readCString().empty() && !reader.truncated()) {}
    }
    reader.readCString();      // title
    reader.readCString();      // description
    reader.readCString();      // author
    reader.read<uint32_t>();   // addon version
    if (reader.truncated()) return TableResult::Truncated;

    std::string name;
    for (;;) {
        const uint32_t fileNumber = reader.read<uint32_t>();
        if (reader.truncated()) return TableResult::Truncated;
        if (fileNumber == 0) break;
        const std::string_view rawName = reader.readCString();
        const uint64_t fileSize = reader.read<uint64_t>();
        reader.read<uint32_t>();   // crc
        if (reader.truncated()) return TableResult::Truncated;

        normalizeRelativeName(rawName, name);
        makeLowerAscii(name);
        if (name.empty() || name.size() > PathIndex::kMaxPathLength) {
            error = "a file name is empty or too long";
            return TableResult::Invalid;
        }
        if (fileSize > kMaxFileSize) {
            error = "a file is too large";
            return TableResult::Invalid;
        }
        files.push_back({name, fileSize});
    }
    dataStart = reader.position();
    return TableResult::Ok;
}

}   // namespace

std::shared_ptr<GmaArchive> GmaArchive::mount(const std::string& path, std::string& error) {
    std::shared_ptr<GmaArchive> archive(new GmaArchive(path));
    IoFile& file = archive->file_;
    if (!file.open(path.c_str())) {
        error = "file doesn't exist";
        return nullptr;
    }
    const uint64_t fileSize = file.size();
    if (fileSize == 0) {
        error = "file is empty";
        return nullptr;
    }
    if (fileSize < kMinimumFileSize) {
        error = "file too small";
        return nullptr;
    }
    if (fileSize > kMaxPackSize) {
        error = "file size too large (above 4GB)";
        return nullptr;
    }

    std::vector<TableFile> files;
    uint64_t dataStart = 0;
    std::vector<uint8_t> window;
    for (uint64_t windowSize = kFirstWindow;; windowSize *= 4) {
        windowSize = std::min(windowSize, fileSize);
        window.resize(static_cast<size_t>(windowSize));
        if (file.readAt(0, window.data(), window.size()) != window.size()) {
            error = "cannot read the file";
            return nullptr;
        }
        files.clear();
        const TableResult result = parseTable(window.data(), window.size(), files, dataStart, error);
        if (result == TableResult::Ok) break;
        if (result == TableResult::Invalid) return nullptr;
        if (windowSize == fileSize) {
            error = "failed to parse the file list";
            return nullptr;
        }
    }

    uint64_t offset = dataStart;
    archive->entries_.reserve(files.size());
    for (const TableFile& entry : files) {
        const uint64_t end = offset + entry.size;
        if (end > fileSize) {
            error = "Malformed .gma file";
            return nullptr;
        }
        archive->entries_.push_back({static_cast<uint32_t>(offset), static_cast<uint32_t>(entry.size)});
        if (!archive->index_.addFile(entry.path)) {
            error = "a file name is too long";
            return nullptr;
        }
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
