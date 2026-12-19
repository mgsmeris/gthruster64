// Valve pack files (version 1 and 2): the directory is parsed once when the pack is mounted and
// answered from the shared path index afterwards. The chunk files holding the data are opened on first use.
//
// Format: <pack>_dir.vpk holds a header and a tree of extension / directory / file names. Each file has a
// 18-byte record (crc, preload size, archive index, offset, length, 0xFFFF) followed by its preload
// bytes. The data lives in <pack>_NNN.vpk (archive index NNN), or behind the tree in the directory file
// itself when the index is 0x7FFF.
#pragma once
#include "pack.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace g64fs {

struct VpkEntry {
    uint32_t crc;
    uint32_t length;          // bytes in the chunk file, after the preload bytes
    uint32_t offset;          // position in the chunk file, or after the tree when archiveIndex is kInDirectoryFile
    uint32_t preloadOffset;   // position of the preload bytes in the tree buffer
    uint16_t preloadBytes;
    uint16_t archiveIndex;
};

class VpkArchive final : public Pack {
public:
    static constexpr uint16_t kInDirectoryFile = 0x7FFF;

    // Parses `directoryPath` (a "_dir.vpk", a name whose "_dir.vpk" exists, or a single-file ".vpk"). On failure returns null and sets `error`.
    static std::shared_ptr<VpkArchive> mount(const std::string& directoryPath, std::string& error);

    uint64_t entrySize(PackEntryId id) const override { return uint64_t{entries_[id].preloadBytes} + entries_[id].length; }
    bool openEntry(PackEntryId id, PackSource& out) const override;

private:
    struct Chunk {
        std::once_flag opened;
        IoFile file;
    };

    explicit VpkArchive(std::string path) : Pack(PackKind::Vpk, std::move(path)) {}
    bool parse(std::string& error);
    // The chunk file holding the entry's data, opened on first use; null when it cannot be opened.
    const IoFile* dataFile(const VpkEntry& entry) const;

    std::string directoryFilePath_;           // the file holding the tree: the pack's own path, or its "_dir" sibling
    std::string chunkPrefix_;                 // "<pack>" of "<pack>_dir.vpk"; empty for a single-file pack
    IoFile directoryFile_;
    uint64_t treeEnd_ = 0;                    // file position after the tree: where in-directory data starts
    std::vector<uint8_t> tree_;
    std::vector<VpkEntry> entries_;           // by PackEntryId
    mutable std::unique_ptr<Chunk[]> chunks_;
    uint32_t chunkCount_ = 0;
};

}   // namespace g64fs
