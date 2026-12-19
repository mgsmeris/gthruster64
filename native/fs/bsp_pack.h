// The pack file embedded in a map: lump 40 of a BSP (version 19 to 21) is a zip archive. Entries are
// stored or LZMA compressed (zip method 14); the stock DLL fails to extract Valve's own LZMA container, so it is not supported here either. Only the end of the archive and its central directory are
// read when the map is mounted; the local header and the data of an entry are read when it is opened.
//
// The BSP header and the L4D2 lump layout follow AddMapPackFile of the stock DLL (docs/fs-rewrite.md).
#pragma once
#include "pack.h"

#include <memory>
#include <string>
#include <vector>

namespace g64fs {

class BspPack final : public Pack {
public:
    // Mounts the zip lump of `path`. Returns null with an empty `error` when the map has no pack to mount
    // (an unsupported BSP version, or a lump too short to hold a zip), and null with a message when the file
    // or its zip is malformed.
    static std::shared_ptr<BspPack> mount(const std::string& path, std::string& error);

    uint64_t entrySize(PackEntryId id) const override { return entries_[id].size; }
    bool openEntry(PackEntryId id, PackSource& out) const override;

private:
    struct Entry {
        uint32_t localHeaderOffset;   // in the zip
        uint32_t compressedSize;
        uint32_t size;
        bool lzma;
    };

    explicit BspPack(std::string path) : Pack(PackKind::MapPack, std::move(path)) {}
    bool parseZip(uint64_t lumpOffset, uint64_t lumpLength, std::string& error);
    // The position in the pack file of the entry's data, after validating its local header.
    bool locateData(const Entry& entry, uint64_t& position) const;
    bool decompress(const Entry& entry, uint64_t position, PackSource& out) const;

    IoFile file_;
    uint64_t zipOffset_ = 0;   // lump 40 in the BSP file
    uint64_t zipLength_ = 0;
    std::vector<Entry> entries_;   // by PackEntryId
};

}   // namespace g64fs
