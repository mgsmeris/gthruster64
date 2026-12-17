// Garry's Mod addon packs (.gma). The header and the file table are parsed once when the pack is mounted;
// the data of every file follows the table, one file after the other, and is read from the pack file itself.
//
// Format (version 1 to 3, little endian), checked against the stock DLL's parser (docs/fs-rewrite.md):
//   "GMAD", version (1 byte), steam id (8), timestamp (8),
//   version >= 2: required content, zero-terminated strings ended by an empty one,
//   title, description, author (zero-terminated), addon version (4),
//   file table: file number (4, 0 ends the table), path (zero-terminated), size (8), crc (4),
//   the file data, and a crc of the whole pack (4).
#pragma once
#include "pack.h"

#include <memory>
#include <string>
#include <vector>

namespace g64fs {

class GmaArchive final : public Pack {
public:
    // Parses the header and the file table of `path`. On failure returns null and sets `error`.
    static std::shared_ptr<GmaArchive> mount(const std::string& path, std::string& error);

    uint64_t entrySize(PackEntryId id) const override { return entries_[id].size; }
    bool openEntry(PackEntryId id, PackSource& out) const override;

private:
    struct Entry {
        uint32_t offset;   // in the pack file; offset + size is at most 4 GiB, as the stock DLL requires
        uint32_t size;
    };

    explicit GmaArchive(std::string path) : Pack(PackKind::Gma, std::move(path)) {}

    IoFile file_;
    std::vector<Entry> entries_;   // by PackEntryId
};

}   // namespace g64fs
