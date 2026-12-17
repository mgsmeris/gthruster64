#include "vpk.h"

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
constexpr uint64_t kFnvBasis = 14695981039346656037ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;
// The engine asks for names through MAX_PATH buffers, so a longer path could never be looked up. The limit
// also bounds what a hostile tree costs: every file repeats its directory in the name arena, and
// directoryIndex recurses once per directory level.
constexpr size_t kMaxPathLength = MAX_PATH - 1;

uint64_t hashPath(std::string_view path) {
    uint64_t hash = kFnvBasis;
    for (const char c : path) hash = (hash ^ static_cast<unsigned char>(c)) * kFnvPrime;
    return hash;
}

template <class T>
T readLittleEndian(const uint8_t* bytes) {
    T value;
    std::memcpy(&value, bytes, sizeof value);   // x64 is little endian, like the format
    return value;
}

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
    std::shared_ptr<VpkArchive> archive(new VpkArchive());
    archive->path_ = directoryPath;
    constexpr std::string_view kDirSuffix = "_dir.vpk";
    if (endsWithNoCase(directoryPath, kDirSuffix))
        archive->chunkPrefix_ = directoryPath.substr(0, directoryPath.size() - kDirSuffix.size());
    if (!archive->parse(error)) return nullptr;
    return archive;
}

bool VpkArchive::parse(std::string& error) {
    if (!directoryFile_.open(path_.c_str())) {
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

    directories_.push_back(Directory{});
    directoryIds_.emplace(std::string(), 0);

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
            if (directory.size() > kMaxPathLength) { error = "a directory name is too long"; return false; }
            const std::string directoryPath = isPlaceholder(directory) ? std::string() : toLowerAscii(directory);
            if (directoryPath != currentDirectoryPath || currentDirectory == 0) {
                currentDirectoryPath = directoryPath;
                currentDirectory = directoryIndex(directoryPath);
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
                if (path.size() > kMaxPathLength) { error = "a file path is too long"; return false; }
                entry.pathOffset = static_cast<uint32_t>(names_.size());
                entry.pathLength = static_cast<uint32_t>(path.size());
                entry.directory = currentDirectory;
                names_.append(path);
                if (entry.archiveIndex != kInDirectoryFile && entry.length != 0) {
                    anyChunkEntry = true;
                    highestArchive = std::max<uint32_t>(highestArchive, entry.archiveIndex);
                }
                directories_[currentDirectory].files.push_back(static_cast<uint32_t>(entries_.size()));
                entries_.push_back(entry);
            }
        }
    }
    chunkCount_ = anyChunkEntry ? highestArchive + 1 : 0;
    chunks_ = std::make_unique<Chunk[]>(chunkCount_);
    buildLookupTable();
    return true;
}

// Creates the directory and its missing ancestors; every directory knows its direct subdirectories.
uint32_t VpkArchive::directoryIndex(std::string_view path) {
    const auto found = directoryIds_.find(path);
    if (found != directoryIds_.end()) return found->second;
    std::string_view parentPath, leaf;
    splitDirectoryAndName(path, parentPath, leaf);
    const uint32_t parent = directoryIndex(parentPath);
    const uint32_t index = static_cast<uint32_t>(directories_.size());
    directories_.push_back(Directory{std::string(path), {}, {}});
    directoryIds_.emplace(std::string(path), index);
    directories_[parent].subdirectories.push_back(index);
    return index;
}

void VpkArchive::buildLookupTable() {
    size_t size = 16;
    while (size < entries_.size() * 2) size *= 2;
    lookupTable_.assign(size, 0);
    for (uint32_t i = 0; i < entries_.size(); ++i) {
        size_t slot = hashPath(entryPath(entries_[i])) & (size - 1);
        while (lookupTable_[slot] != 0) slot = (slot + 1) & (size - 1);
        lookupTable_[slot] = i + 1;
    }
}

size_t VpkArchive::PathHash::operator()(std::string_view path) const { return static_cast<size_t>(hashPath(path)); }

const VpkEntry* VpkArchive::find(std::string_view path) const {
    const size_t mask = lookupTable_.size() - 1;
    for (size_t slot = hashPath(path) & mask; lookupTable_[slot] != 0; slot = (slot + 1) & mask) {
        const VpkEntry& candidate = entries_[lookupTable_[slot] - 1];
        if (entryPath(candidate) == path) return &candidate;
    }
    return nullptr;
}

bool VpkArchive::isDirectory(std::string_view path) const {
    return directoryIds_.find(path) != directoryIds_.end();
}

std::string_view VpkArchive::leafName(std::string_view path) {
    std::string_view directory, name;
    splitDirectoryAndName(path, directory, name);
    return name;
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

uint64_t VpkArchive::dataOffset(const VpkEntry& entry) const {
    return entry.archiveIndex == kInDirectoryFile ? treeEnd_ + entry.offset : entry.offset;
}

}   // namespace g64fs
