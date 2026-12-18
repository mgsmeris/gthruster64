// Generators for the pack files the tests mount: GMA addons, zip archives (stored and LZMA entries) and
// BSP maps that carry a zip in lump 40. Everything is built in memory and written by the caller.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

extern "C" {
#include "LzmaEnc.h"
}

namespace fixtures {

inline void appendLittleEndian(std::string& out, uint64_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) out.push_back(static_cast<char>(value >> (8 * i)));
}

inline uint32_t crc32(const std::string& bytes) {
    uint32_t crc = 0xFFFFFFFFu;
    for (const unsigned char c : bytes) {
        crc ^= c;
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

// ---------------------------------------------------------------------------------------------
// GMA

struct GmaFile {
    std::string path;      // written as given (backslashes and capitals included)
    std::string content;
};

struct GmaOptions {
    uint8_t version = 3;
    std::vector<std::string> requiredContent = {"hl2"};
    bool terminateTable = true;
};

inline std::string buildGmaHeader(const GmaOptions& options) {
    std::string out = "GMAD";
    out.push_back(static_cast<char>(options.version));
    appendLittleEndian(out, 76561198000000000ull, 8);   // steam id
    appendLittleEndian(out, 1700000000ull, 8);          // timestamp
    if (options.version >= 2) {
        for (const std::string& content : options.requiredContent) out += content + '\0';
        out.push_back('\0');
    }
    out += std::string("Test addon") + '\0' + "{\"description\":\"fixture\"}" + '\0' + "Author" + '\0';
    appendLittleEndian(out, 1, 4);   // addon version
    return out;
}

inline std::string buildGmaTable(const std::vector<GmaFile>& files, bool terminate) {
    std::string out;
    uint32_t number = 1;
    for (const GmaFile& file : files) {
        appendLittleEndian(out, number++, 4);
        out += file.path + '\0';
        appendLittleEndian(out, file.content.size(), 8);
        appendLittleEndian(out, crc32(file.content), 4);
    }
    if (terminate) appendLittleEndian(out, 0, 4);
    return out;
}

inline std::string buildGma(const std::vector<GmaFile>& files, const GmaOptions& options = GmaOptions()) {
    std::string out = buildGmaHeader(options) + buildGmaTable(files, options.terminateTable);
    for (const GmaFile& file : files) out += file.content;
    appendLittleEndian(out, crc32(out), 4);
    return out;
}

// ---------------------------------------------------------------------------------------------
// Zip

enum class ZipMethod { Stored, LzmaZip };

struct ZipEntry {
    std::string name;
    std::string content;
    ZipMethod method = ZipMethod::Stored;
};

inline void* allocateForEncoder(void*, size_t size) { return malloc(size); }
inline void releaseForEncoder(void*, void* memory) { free(memory); }

// Raw LZMA stream plus its 5 property bytes.
inline bool lzmaEncode(const std::string& data, std::string& properties, std::string& stream) {
    CLzmaEncProps props;
    LzmaEncProps_Init(&props);
    props.level = 5;
    props.dictSize = 1 << 16;
    props.writeEndMark = 0;
    stream.assign(data.size() + data.size() / 2 + 1024, '\0');
    SizeT streamSize = stream.size();
    unsigned char encodedProperties[LZMA_PROPS_SIZE];
    SizeT propertiesSize = LZMA_PROPS_SIZE;
    ISzAlloc allocator = {&allocateForEncoder, &releaseForEncoder};
    const SRes result = LzmaEncode(reinterpret_cast<Byte*>(stream.data()), &streamSize, reinterpret_cast<const Byte*>(data.data()), data.size(), &props,
                                   encodedProperties, &propertiesSize, 0, nullptr, &allocator, &allocator);
    stream.resize(streamSize);
    properties.assign(reinterpret_cast<char*>(encodedProperties), propertiesSize);
    return result == SZ_OK;
}

// The bytes of an entry in the zip: stored as is, or LZMA as the zip format lays it out (appnote 5.8.8).
inline std::string zipPayload(const ZipEntry& entry) {
    if (entry.method == ZipMethod::Stored) return entry.content;
    std::string properties, stream;
    lzmaEncode(entry.content, properties, stream);
    std::string payload;
    appendLittleEndian(payload, 0x0914, 2);   // LZMA version 9.20
    appendLittleEndian(payload, properties.size(), 2);
    return payload + properties + stream;
}

inline std::string buildZip(const std::vector<ZipEntry>& entries) {
    std::string body, directory;
    for (const ZipEntry& entry : entries) {
        const std::string payload = zipPayload(entry);
        const uint16_t method = entry.method == ZipMethod::Stored ? 0 : 14;
        const uint32_t localOffset = static_cast<uint32_t>(body.size());
        std::string common;   // the fields the local and the central header share, from "version needed" to the file name length
        appendLittleEndian(common, 20, 2);
        appendLittleEndian(common, 0, 2);
        appendLittleEndian(common, method, 2);
        appendLittleEndian(common, 0, 4);   // time and date
        appendLittleEndian(common, crc32(entry.content), 4);
        appendLittleEndian(common, payload.size(), 4);
        appendLittleEndian(common, entry.content.size(), 4);
        appendLittleEndian(common, entry.name.size(), 2);

        appendLittleEndian(body, 0x04034B50, 4);
        body += common;
        appendLittleEndian(body, 0, 2);   // extra field length
        body += entry.name + payload;

        appendLittleEndian(directory, 0x02014B50, 4);
        appendLittleEndian(directory, 20, 2);   // version made by
        directory += common;
        appendLittleEndian(directory, 0, 2);    // extra field length
        appendLittleEndian(directory, 0, 2);    // comment length
        appendLittleEndian(directory, 0, 2);    // disk number
        appendLittleEndian(directory, 0, 2);    // internal attributes
        appendLittleEndian(directory, 0, 4);    // external attributes
        appendLittleEndian(directory, localOffset, 4);
        directory += entry.name;
    }
    std::string end;
    appendLittleEndian(end, 0x06054B50, 4);
    appendLittleEndian(end, 0, 2);
    appendLittleEndian(end, 0, 2);
    appendLittleEndian(end, entries.size(), 2);
    appendLittleEndian(end, entries.size(), 2);
    appendLittleEndian(end, directory.size(), 4);
    appendLittleEndian(end, body.size(), 4);
    appendLittleEndian(end, 0, 2);   // comment length
    return body + directory + end;
}

// ---------------------------------------------------------------------------------------------
// BSP

struct BspOptions {
    uint32_t version = 20;
    bool l4d2Layout = false;
    uint32_t entitiesLength = 1200;   // lump 0; above 1000 bytes it is what tells the two layouts apart
};

inline std::string buildBsp(const std::string& pakLump, const BspOptions& options = BspOptions()) {
    constexpr size_t kHeaderSize = 0x40C;
    const std::string entities(options.entitiesLength, 'e');
    const uint32_t pakOffset = static_cast<uint32_t>(kHeaderSize + entities.size());

    std::string out = "VBSP";
    appendLittleEndian(out, options.version, 4);
    for (int lump = 0; lump < 64; ++lump) {
        uint32_t offset = 0, length = 0;
        if (lump == 0) {
            offset = static_cast<uint32_t>(kHeaderSize);
            length = options.entitiesLength;
        } else if (lump == 40) {
            offset = pakOffset;
            length = static_cast<uint32_t>(pakLump.size());
        }
        if (options.l4d2Layout) {
            appendLittleEndian(out, 0, 4);   // version
            appendLittleEndian(out, offset, 4);
            appendLittleEndian(out, length, 4);
        } else {
            appendLittleEndian(out, offset, 4);
            appendLittleEndian(out, length, 4);
            appendLittleEndian(out, 0, 4);   // version
        }
        appendLittleEndian(out, 0, 4);       // fourCC
    }
    appendLittleEndian(out, 1, 4);           // map revision
    return out + entities + pakLump;
}

}   // namespace fixtures
