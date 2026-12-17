// Valve pack files (version 1 and 2): the directory is parsed once when the pack is mounted and
// answered from hash maps afterwards. The chunk files holding the data are opened on first use.
//
// Format: <pack>_dir.vpk holds a header and a tree of extension / directory / file names. Each file has a
// 18-byte record (crc, preload size, archive index, offset, length, 0xFFFF) followed by its preload
// bytes. The data lives in <pack>_NNN.vpk (archive index NNN), or behind the tree in the directory file
// itself when the index is 0x7FFF.
#pragma once
#include "io.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace g64fs {

struct VpkEntry {
    uint32_t crc;
    uint32_t length;          // bytes in the chunk file, after the preload bytes
    uint32_t offset;          // position in the chunk file, or after the tree when archiveIndex is kInDirectoryFile
    uint32_t preloadOffset;   // position of the preload bytes in the tree buffer
    uint32_t pathOffset;      // lower-case "dir/name.ext" in the name arena
    uint32_t pathLength;
    uint32_t directory;       // index into the directory table
    uint16_t preloadBytes;
    uint16_t archiveIndex;
};

class VpkArchive {
public:
    static constexpr uint16_t kInDirectoryFile = 0x7FFF;

    // Parses `directoryPath` (a "_dir.vpk" or a single-file ".vpk"). On failure returns null and sets `error`.
    static std::shared_ptr<VpkArchive> mount(const std::string& directoryPath, std::string& error);

    VpkArchive(const VpkArchive&) = delete;
    VpkArchive& operator=(const VpkArchive&) = delete;

    const std::string& path() const { return path_; }
    size_t fileCount() const { return entries_.size(); }

    // `path` is lower case with forward slashes.
    const VpkEntry* find(std::string_view path) const;
    bool isDirectory(std::string_view path) const;

    // Calls visit(name, isDirectory) for the files, then the direct subdirectories of `directory`.
    template <class Visitor>
    void forEachInDirectory(std::string_view directory, Visitor&& visit) const {
        const auto found = directoryIds_.find(directory);
        if (found == directoryIds_.end()) return;
        const Directory& node = directories_[found->second];
        for (const uint32_t file : node.files) visit(leafName(entryPath(entries_[file])), false);
        for (const uint32_t child : node.subdirectories) visit(leafName(directories_[child].path), true);
    }

    std::string_view entryPath(const VpkEntry& entry) const { return std::string_view(names_).substr(entry.pathOffset, entry.pathLength); }
    const uint8_t* preloadBytes(const VpkEntry& entry) const { return tree_.data() + entry.preloadOffset; }
    uint64_t entrySize(const VpkEntry& entry) const { return uint64_t{entry.preloadBytes} + entry.length; }

    // The chunk file holding the entry's data, opened on first use; null when it cannot be opened.
    const IoFile* dataFile(const VpkEntry& entry) const;
    // Absolute position of the entry's non-preload bytes in dataFile().
    uint64_t dataOffset(const VpkEntry& entry) const;

private:
    struct Directory {
        std::string path;
        std::vector<uint32_t> subdirectories;
        std::vector<uint32_t> files;
    };
    struct Chunk {
        std::once_flag opened;
        IoFile file;
    };
    // Lets directoryIds_ be searched with a string_view, without building a std::string per lookup.
    struct PathHash {
        using is_transparent = void;
        size_t operator()(std::string_view path) const;
    };

    VpkArchive() = default;
    bool parse(std::string& error);
    uint32_t directoryIndex(std::string_view path);
    void buildLookupTable();
    static std::string_view leafName(std::string_view path);

    std::string path_;
    std::string chunkPrefix_;                 // "<pack>" of "<pack>_dir.vpk"; empty for a single-file pack
    IoFile directoryFile_;
    uint64_t treeEnd_ = 0;                    // file position after the tree: where in-directory data starts
    std::vector<uint8_t> tree_;
    std::string names_;
    std::vector<VpkEntry> entries_;
    std::vector<Directory> directories_;      // [0] is the root
    std::unordered_map<std::string, uint32_t, PathHash, std::equal_to<>> directoryIds_;
    std::vector<uint32_t> lookupTable_;       // entry index + 1, 0 for an empty slot
    mutable std::unique_ptr<Chunk[]> chunks_;
    uint32_t chunkCount_ = 0;
};

}   // namespace g64fs
