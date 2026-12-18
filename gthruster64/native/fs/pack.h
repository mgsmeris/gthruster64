// What every kind of pack has in common: a lookup from a lower-case relative path to an entry, the
// directory tree above the entries, and a way to get at the bytes of one entry. VPK, GMA and the zip
// inside a BSP are the implementations; everything above them (search paths, file reads, async reads)
// sees only this interface.
#pragma once
#include "io.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace g64fs {

enum class PackKind { Vpk, Gma, MapPack };

using PackEntryId = uint32_t;
constexpr PackEntryId kNoPackEntry = UINT32_MAX;

// Where the bytes of one entry are: first `preloadLength` bytes in memory, the remaining `size - preloadLength`
// in `file` from `fileOffset`. An entry that is fully in memory (a decompressed one) has no file.
struct PackSource {
    const IoFile* file = nullptr;
    uint64_t fileOffset = 0;
    const uint8_t* preload = nullptr;
    uint32_t preloadLength = 0;
    uint64_t size = 0;
    std::shared_ptr<const void> keepAlive;   // owns `preload` when it is not part of the pack itself
};

// The path index shared by all packs. Built while a pack is parsed, read-only afterwards.
class PathIndex {
public:
    // The engine asks for names through MAX_PATH buffers, so a longer path could never be looked up. The limit
    // also bounds what a hostile pack costs: every file repeats its directory in the name arena, and
    // directoryIndex recurses once per directory level.
    static constexpr size_t kMaxPathLength = 259;

    PathIndex();

    // Creates the directory and its missing ancestors. `path` is lower case with forward slashes, empty for the root.
    uint32_t directoryIndex(std::string_view path);
    // Adds a file; false when the path is too long. Entry ids are given out in the order of the calls.
    bool addFile(std::string_view path, uint32_t directory);
    bool addFile(std::string_view path);
    // Must be called once, after the last addFile.
    void finish();

    size_t fileCount() const { return files_.size(); }
    PackEntryId find(std::string_view path) const;
    bool isDirectory(std::string_view path) const { return directoryIds_.find(path) != directoryIds_.end(); }
    std::string_view filePath(PackEntryId id) const { return std::string_view(names_).substr(files_[id].pathOffset, files_[id].pathLength); }

    // Calls visit(name, isDirectory) for the files, then the direct subdirectories of `directory`.
    template <class Visitor>
    void forEachInDirectory(std::string_view directory, Visitor&& visit) const {
        const auto found = directoryIds_.find(directory);
        if (found == directoryIds_.end()) return;
        const Directory& node = directories_[found->second];
        for (const PackEntryId file : node.files) visit(leafName(filePath(file)), false);
        for (const uint32_t child : node.subdirectories) visit(leafName(directories_[child].path), true);
    }

private:
    struct File {
        uint32_t pathOffset;
        uint32_t pathLength;
    };
    struct Directory {
        std::string path;
        std::vector<uint32_t> subdirectories;
        std::vector<PackEntryId> files;
    };
    // Lets directoryIds_ be searched with a string_view, without building a std::string per lookup.
    struct PathHash {
        using is_transparent = void;
        size_t operator()(std::string_view path) const;
    };

    static std::string_view leafName(std::string_view path);

    std::string names_;
    std::vector<File> files_;
    std::vector<Directory> directories_;   // [0] is the root
    std::unordered_map<std::string, uint32_t, PathHash, std::equal_to<>> directoryIds_;
    std::vector<uint32_t> lookupTable_;    // file id + 1, 0 for an empty slot
};

class Pack {
public:
    virtual ~Pack() = default;
    Pack(const Pack&) = delete;
    Pack& operator=(const Pack&) = delete;

    PackKind kind() const { return kind_; }
    // The file the pack was mounted from, as the search path names it.
    const std::string& path() const { return path_; }
    const PathIndex& index() const { return index_; }

    PackEntryId find(std::string_view path) const { return index_.find(path); }
    bool isDirectory(std::string_view path) const { return index_.isDirectory(path); }
    std::string_view entryPath(PackEntryId id) const { return index_.filePath(id); }
    template <class Visitor>
    void forEachInDirectory(std::string_view directory, Visitor&& visit) const { index_.forEachInDirectory(directory, visit); }

    virtual uint64_t entrySize(PackEntryId id) const = 0;
    // Locates the bytes of an entry; false when they cannot be reached (a missing chunk file, bad compressed data).
    virtual bool openEntry(PackEntryId id, PackSource& out) const = 0;

protected:
    Pack(PackKind kind, std::string path) : kind_(kind), path_(std::move(path)) {}

    PathIndex index_;

private:
    PackKind kind_;
    std::string path_;
};

// Copies the whole of entry `id` to `destination`, which holds pack.entrySize(id) bytes (tools and tests that want a file in memory).
inline bool readEntry(const Pack& pack, PackEntryId id, uint8_t* destination) {
    PackSource source;
    if (!pack.openEntry(id, source)) return false;
    if (source.preloadLength) std::memcpy(destination, source.preload, source.preloadLength);
    const size_t rest = static_cast<size_t>(source.size - source.preloadLength);
    return !rest || (source.file && source.file->readAt(source.fileOffset, destination + source.preloadLength, rest) == rest);
}

}   // namespace g64fs
