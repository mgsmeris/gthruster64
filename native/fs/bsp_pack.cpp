#include "bsp_pack.h"

#include "bytes.h"
#include "path.h"
#include "report.h"
#include "whitelist.h"

extern "C" {
#include "LzmaDec.h"
}

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace g64fs {
namespace {

constexpr uint32_t kBspIdent = 'P' << 24 | 'S' << 16 | 'B' << 8 | 'V';
constexpr size_t kBspHeaderSize = 0x40C;   // ident, version, 64 lumps of 16 bytes, map revision
constexpr size_t kLumpCount = 64;
constexpr size_t kFirstLumpOffset = 8;
constexpr size_t kLumpSize = 16;
constexpr size_t kPakfileLump = 40;
constexpr uint32_t kMinBspVersion = 19;
constexpr uint32_t kMaxBspVersion = 21;
constexpr uint64_t kMinPakfileLength = 0x11;
// The first lump of an L4D2 map keeps its length where other maps keep the version, and that value is large:
// the stock DLL tells the two layouts apart by it.
constexpr size_t kLayoutProbeOffset = 0x10;
constexpr int32_t kLayoutProbeThreshold = 1000;

constexpr uint32_t kEndOfCentralDirectory = 0x06054B50;
constexpr uint32_t kCentralFileHeader = 0x02014B50;
constexpr uint32_t kLocalFileHeader = 0x04034B50;
constexpr size_t kEndOfCentralDirectorySize = 22;
constexpr size_t kMaxZipComment = 0xFFFF;
constexpr size_t kCentralHeaderSize = 46;
constexpr size_t kLocalHeaderSize = 30;
constexpr uint16_t kMethodStored = 0;
constexpr uint16_t kMethodLzma = 14;
constexpr uint32_t kZip64Marker = 0xFFFFFFFF;
// A decompressed entry lives in memory while it is open; a hostile zip can claim gigabytes from a few bytes.
constexpr uint32_t kMaxDecompressedSize = 256u * 1024 * 1024;

// LZMA in a zip (appnote 5.8.8): version (2), property size (2), properties, then the raw stream.
constexpr size_t kZipLzmaHeaderSize = 4;

void* allocate(void*, size_t size) { return std::malloc(size); }
void release(void*, void* memory) { std::free(memory); }

struct LumpLocation {
    uint64_t offset;
    uint64_t length;
};

// Lump `index` of the header; the L4D2 layout orders the fields version, offset, length.
LumpLocation lumpAt(const uint8_t* header, size_t index, bool l4d2Layout) {
    const uint8_t* lump = header + kFirstLumpOffset + index * kLumpSize;
    const size_t offsetField = l4d2Layout ? 4 : 0;
    return {readLittleEndian<uint32_t>(lump + offsetField), readLittleEndian<uint32_t>(lump + offsetField + 4)};
}

}   // namespace

std::shared_ptr<BspPack> BspPack::mount(const std::string& path, std::string& error) {
    std::shared_ptr<BspPack> pack(new BspPack(path));
    if (!pack->file_.open(path.c_str())) {
        error = "cannot open the map";
        return nullptr;
    }
    uint8_t header[kBspHeaderSize];
    if (pack->file_.readAt(0, header, sizeof header) != sizeof header || readLittleEndian<uint32_t>(header) != kBspIdent) {
        error = "not a BSP file";
        return nullptr;
    }
    const uint32_t version = readLittleEndian<uint32_t>(header + 4);
    if (version < kMinBspVersion || version > kMaxBspVersion) return nullptr;

    const bool l4d2Layout = readLittleEndian<int32_t>(header + kLayoutProbeOffset) > kLayoutProbeThreshold;
    const LumpLocation lump = lumpAt(header, kPakfileLump, l4d2Layout);
    if (lump.length < kMinPakfileLength) return nullptr;
    if (lump.offset + lump.length > pack->file_.size()) {
        error = "the pak lump reaches past the end of the file";
        return nullptr;
    }
    if (!pack->parseZip(lump.offset, lump.length, error)) return nullptr;
    pack->index_.finish();
    return pack;
}

bool BspPack::parseZip(uint64_t lumpOffset, uint64_t lumpLength, std::string& error) {
    zipOffset_ = lumpOffset;
    zipLength_ = lumpLength;

    // The end-of-central-directory record is the last record, followed only by a comment.
    const size_t tailSize = static_cast<size_t>(std::min<uint64_t>(lumpLength, kEndOfCentralDirectorySize + kMaxZipComment));
    std::vector<uint8_t> tail(tailSize);
    if (file_.readAt(lumpOffset + lumpLength - tailSize, tail.data(), tailSize) != tailSize) {
        error = "cannot read the end of the zip";
        return false;
    }
    size_t recordPosition = tailSize;
    if (tailSize >= kEndOfCentralDirectorySize) {
        for (size_t position = tailSize - kEndOfCentralDirectorySize + 1; position-- > 0;) {
            if (readLittleEndian<uint32_t>(tail.data() + position) == kEndOfCentralDirectory) {
                recordPosition = position;
                break;
            }
        }
    }
    if (recordPosition == tailSize) {
        error = "no zip end record";
        return false;
    }
    ByteReader record(tail.data() + recordPosition, tailSize - recordPosition);
    record.skip(4);
    const uint16_t thisDisk = record.read<uint16_t>();
    const uint16_t directoryDisk = record.read<uint16_t>();
    record.read<uint16_t>();
    const uint16_t entryCount = record.read<uint16_t>();
    const uint32_t directorySize = record.read<uint32_t>();
    const uint32_t directoryOffset = record.read<uint32_t>();
    if (thisDisk != 0 || directoryDisk != 0) {
        error = "Incompatible pack file detected!";
        return false;
    }
    const uint64_t recordOffset = lumpLength - (tailSize - recordPosition);
    if (uint64_t{directoryOffset} + directorySize > recordOffset) {
        error = "the central directory is outside the zip";
        return false;
    }

    std::vector<uint8_t> directory(directorySize);
    if (file_.readAt(lumpOffset + directoryOffset, directory.data(), directory.size()) != directory.size()) {
        error = "cannot read the central directory";
        return false;
    }
    ByteReader reader(directory.data(), directory.size());
    std::string name;
    entries_.reserve(entryCount);
    for (uint16_t i = 0; i < entryCount; ++i) {
        if (reader.read<uint32_t>() != kCentralFileHeader) {
            error = "bad central directory record";
            return false;
        }
        reader.skip(6);   // version made by, version needed, flags
        const uint16_t method = reader.read<uint16_t>();
        reader.skip(8);   // time, date, crc
        const uint32_t compressedSize = reader.read<uint32_t>();
        const uint32_t size = reader.read<uint32_t>();
        const uint16_t nameLength = reader.read<uint16_t>();
        const uint16_t extraLength = reader.read<uint16_t>();
        const uint16_t commentLength = reader.read<uint16_t>();
        reader.skip(8);   // disk number, internal and external attributes
        const uint32_t localHeaderOffset = reader.read<uint32_t>();
        if (reader.truncated() || reader.remaining() < size_t{nameLength} + extraLength + commentLength) {
            error = "the central directory is cut short";
            return false;
        }
        if (nameLength == 0 || nameLength > PathIndex::kMaxPathLength) {
            error = "Corrupted pack file detected with invalid file name length " + std::to_string(nameLength) + "!";
            return false;
        }
        name.resize(nameLength);
        for (uint16_t c = 0; c < nameLength; ++c) name[c] = static_cast<char>(reader.read<uint8_t>());
        reader.skip(size_t{extraLength} + commentLength);

        if (compressedSize == kZip64Marker || size == kZip64Marker || (method != kMethodStored && method != kMethodLzma)) {
            error = "Incompatible pack file detected!";
            return false;
        }
        // Stock (0x203C8) names the entry with backslashes in both warnings, and skips the entry, not the pack.
        std::replace(name.begin(), name.end(), '/', '\\');
        if (!isAllowedMapPackFile(name)) {
            report("BSP embedded file failed whitelist check - '%s'\n", name.c_str());
            continue;
        }
        const bool lzma = method == kMethodLzma;
        if ((!lzma && compressedSize != size) || size > kMaxDecompressedSize || uint64_t{localHeaderOffset} + kLocalHeaderSize + compressedSize > recordOffset) {
            report("BSP embedded file '%s' has funny length\n", name.c_str());
            continue;
        }
        std::string key;
        normalizeRelativeName(name, key);
        makeLowerAscii(key);
        if (!index_.addFile(key)) {
            error = "a file name is too long";
            return false;
        }
        entries_.push_back({localHeaderOffset, compressedSize, size, lzma});
    }
    return true;
}

bool BspPack::locateData(const Entry& entry, uint64_t& position) const {
    uint8_t local[kLocalHeaderSize];
    const uint64_t headerPosition = zipOffset_ + entry.localHeaderOffset;
    if (file_.readAt(headerPosition, local, sizeof local) != sizeof local || readLittleEndian<uint32_t>(local) != kLocalFileHeader) return false;
    const uint64_t dataPosition = headerPosition + kLocalHeaderSize + readLittleEndian<uint16_t>(local + 26) + readLittleEndian<uint16_t>(local + 28);
    if (dataPosition + entry.compressedSize > zipOffset_ + zipLength_) return false;
    position = dataPosition;
    return true;
}

bool BspPack::decompress(const Entry& entry, uint64_t position, PackSource& out) const {
    std::vector<uint8_t> packed(entry.compressedSize);
    if (file_.readAt(position, packed.data(), packed.size()) != packed.size()) return false;

    if (packed.size() < kZipLzmaHeaderSize + LZMA_PROPS_SIZE || readLittleEndian<uint16_t>(packed.data() + 2) != LZMA_PROPS_SIZE) return false;
    const uint8_t* properties = packed.data() + kZipLzmaHeaderSize;
    const uint8_t* stream = properties + LZMA_PROPS_SIZE;
    const size_t streamSize = packed.size() - kZipLzmaHeaderSize - LZMA_PROPS_SIZE;

    std::shared_ptr<uint8_t[]> unpacked(new uint8_t[entry.size]);
    SizeT outputSize = entry.size;
    SizeT inputSize = streamSize;
    ELzmaStatus status;
    ISzAlloc allocator = {&allocate, &release};
    const SRes result = LzmaDecode(unpacked.get(), &outputSize, stream, &inputSize, properties, LZMA_PROPS_SIZE, LZMA_FINISH_ANY, &status, &allocator);
    if (result != SZ_OK || outputSize != entry.size) return false;
    out.preload = unpacked.get();
    out.preloadLength = entry.size;
    out.size = entry.size;
    out.keepAlive = std::move(unpacked);
    return true;
}

bool BspPack::openEntry(PackEntryId id, PackSource& out) const {
    const Entry& entry = entries_[id];
    out = PackSource{};
    uint64_t position;
    if (!locateData(entry, position)) return false;
    if (entry.lzma) return decompress(entry, position, out);
    out.size = entry.size;
    if (entry.size != 0) {
        out.file = &file_;
        out.fileOffset = position;
    }
    return true;
}

}   // namespace g64fs
