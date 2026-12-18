#include "vpk.h"

#include "bytes.h"
#include "path.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace g64fs {
namespace {

constexpr uint32_t kSignature = 0x55AA1234;
constexpr size_t kHeaderSizeV1 = 12;
constexpr size_t kHeaderSizeV2 = 28;
constexpr size_t kEntryRecordSize = 18;
constexpr uint16_t kEntryTerminator = 0xFFFF;

// A bounds-checked cursor over the tree.
class TreeReader {
public:
    explicit TreeReader(const std::vector<uint8_t>& tree) : tree_(tree) {}

    bool atEnd() const { return position_ >= tree_.size(); }
    size_t position() const { return position_; }

    // Reads a zero-terminated string; false when the tree ends before the terminator.
    bool readString(std::string_view& out) {
        if (atEnd()) return false;
        const void* terminator = std::memchr(tree_.data() + position_, 0, tree_.size() - position_);
        if (!terminator) return false;
        const size_t length = static_cast<const uint8_t*>(terminator) - (tree_.data() + position_);
        out = std::string_view(reinterpret_cast<const char*>(tree_.data() + position_), length);
        position_ += length + 1;
        return true;
    }
    bool take(size_t count, const uint8_t*& out) {
        if (tree_.size() - position_ < count) return false;
        out = tree_.data() + position_;
        position_ += count;
        return true;
    }

private:
    const std::vector<uint8_t>& tree_;
    size_t position_ = 0;
};

bool isPlaceholder(std::string_view name) { return name == " "; }

}   // namespace

std::shared_ptr<VpkArchive> VpkArchive::mount(const std::string& directoryPath, std::string& error) {
    std::shared_ptr<VpkArchive> archive(new VpkArchive(directoryPath));
    constexpr std::string_view kDirSuffix = "_dir.vpk";
    archive->directoryFilePath_ = directoryPath;
    if (!endsWithNoCase(directoryPath, kDirSuffix)) {
        // A pack named without "_dir" is the pack of that name when its directory file exists, as the stock reader resolves it.
        const std::string stem = directoryPath.substr(0, directoryPath.size() - 4);
        const std::string candidate = stem + std::string(kDirSuffix);
        if (GetFileAttributesA(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) archive->directoryFilePath_ = candidate;
    }
    if (endsWithNoCase(archive->directoryFilePath_, kDirSuffix))
        archive->chunkPrefix_ = archive->directoryFilePath_.substr(0, archive->directoryFilePath_.size() - kDirSuffix.size());
    if (!archive->parse(error)) return nullptr;
    return archive;
}

bool VpkArchive::parse(std::string& error) {
    if (!directoryFile_.open(directoryFilePath_.c_str())) {
        error = "cannot open the file";
        return false;
    }
    uint8_t header[kHeaderSizeV2] = {};
    if (directoryFile_.readAt(0, header, kHeaderSizeV1) != kHeaderSizeV1 || readLittleEndian<uint32_t>(header) != kSignature) {
        error = "not a VPK file";
        return false;
    }
    const uint32_t version = readLittleEndian<uint32_t>(header + 4);
    if (version != 1 && version != 2) {
        error = "unknown version " + std::to_string(version);
        return false;
    }
    const size_t headerSize = version == 1 ? kHeaderSizeV1 : kHeaderSizeV2;
    if (version == 2 && directoryFile_.readAt(kHeaderSizeV1, header + kHeaderSizeV1, kHeaderSizeV2 - kHeaderSizeV1) != kHeaderSizeV2 - kHeaderSizeV1) {
        error = "truncated header";
        return false;
    }
    const uint32_t treeSize = readLittleEndian<uint32_t>(header + 8);
    if (headerSize + uint64_t{treeSize} > directoryFile_.size()) {
        error = "the tree is longer than the file";
        return false;
    }
    tree_.resize(treeSize);
    if (directoryFile_.readAt(headerSize, tree_.data(), treeSize) != treeSize) {
        error = "truncated tree";
        return false;
    }
    treeEnd_ = headerSize + treeSize;

    TreeReader reader(tree_);
    std::string path;
    std::string_view extension, directory, name;
    uint32_t currentDirectory = 0;
    std::string currentDirectoryPath;
    uint32_t highestArchive = 0;
    bool anyChunkEntry = false;
    for (;;) {
        if (!reader.readString(extension)) break;
        if (extension.empty()) break;
        for (;;) {
            if (!reader.readString(directory)) { error = "truncated tree"; return false; }
            if (directory.empty()) break;
            if (directory.size() > PathIndex::kMaxPathLength) { error = "a directory name is too long"; return false; }
            const std::string directoryPath = isPlaceholder(directory) ? std::string() : toLowerAscii(directory);
            if (directoryPath != currentDirectoryPath || currentDirectory == 0) {
                currentDirectoryPath = directoryPath;
                currentDirectory = index_.directoryIndex(directoryPath);
            }
            for (;;) {
                if (!reader.readString(name)) { error = "truncated tree"; return false; }
                if (name.empty()) break;
                const uint8_t* record;
                if (!reader.take(kEntryRecordSize, record) || readLittleEndian<uint16_t>(record + 16) != kEntryTerminator) {
                    error = "bad file record";
                    return false;
                }
                VpkEntry entry = {};
                entry.crc = readLittleEndian<uint32_t>(record);
                entry.preloadBytes = readLittleEndian<uint16_t>(record + 4);
                entry.archiveIndex = readLittleEndian<uint16_t>(record + 6);
                entry.offset = readLittleEndian<uint32_t>(record + 8);
                entry.length = readLittleEndian<uint32_t>(record + 12);
                entry.preloadOffset = static_cast<uint32_t>(reader.position());
                const uint8_t* preload;
                if (!reader.take(entry.preloadBytes, preload)) { error = "truncated preload data"; return false; }

                path = currentDirectoryPath;
                if (!path.empty()) path.push_back('/');
                if (!isPlaceholder(name)) path.append(name);
                if (!isPlaceholder(extension)) {
                    path.push_back('.');
                    path.append(extension);
                }
                makeLowerAscii(path);
                if (!index_.addFile(path, currentDirectory)) { error = "a file path is too long"; return false; }
                if (entry.archiveIndex != kInDirectoryFile && entry.length != 0) {
                    anyChunkEntry = true;
                    highestArchive = std::max<uint32_t>(highestArchive, entry.archiveIndex);
                }
                entries_.push_back(entry);
            }
        }
    }
    chunkCount_ = anyChunkEntry ? highestArchive + 1 : 0;
    chunks_ = std::make_unique<Chunk[]>(chunkCount_);
    index_.finish();
    return true;
}

const IoFile* VpkArchive::dataFile(const VpkEntry& entry) const {
    if (entry.archiveIndex == kInDirectoryFile) return &directoryFile_;
    if (entry.archiveIndex >= chunkCount_ || chunkPrefix_.empty()) return nullptr;
    Chunk& chunk = chunks_[entry.archiveIndex];
    std::call_once(chunk.opened, [&] {
        char name[16];
        snprintf(name, sizeof name, "_%03u.vpk", static_cast<unsigned>(entry.archiveIndex));
        chunk.file.open((chunkPrefix_ + name).c_str());
    });
    return chunk.file.isOpen() ? &chunk.file : nullptr;
}

bool VpkArchive::openEntry(PackEntryId id, PackSource& out) const {
    const VpkEntry& entry = entries_[id];
    out = PackSource{};
    if (entry.length != 0) {
        out.file = dataFile(entry);
        if (!out.file) return false;
        out.fileOffset = entry.archiveIndex == kInDirectoryFile ? treeEnd_ + entry.offset : entry.offset;
    }
    out.preload = tree_.data() + entry.preloadOffset;
    out.preloadLength = entry.preloadBytes;
    out.size = entrySize(id);
    return true;
}

}   // namespace g64fs
