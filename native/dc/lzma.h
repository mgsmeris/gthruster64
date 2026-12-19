// LZMA decoding for the container the Source engine uses (public/tier1/lzmaDecoder.h): a 17 byte header
// {'LZMA', actualSize, lzmaSize, properties[5]} followed by the raw LZMA stream. Models, vertex files, hardware
// meshes and animation blocks may be stored in it. Pure function: it runs on a worker.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace g64dc {

constexpr uint32_t kLzmaId = 0x414D5A4C;   // 'LZMA'
constexpr size_t kLzmaHeaderSize = 17;

enum class LzmaResult {
    Ok,
    NotCompressed,   // no container header: the caller uses the bytes as they are
    BadHeader,       // sizes that do not fit the input or exceed the output cap
    BadStream,       // the stream is corrupt or ends early
};

// True when the bytes start with the container header.
bool isLzmaContainer(const uint8_t* data, size_t size);

// Decodes the container into `out`. `maxOutput` bounds the size the header may claim.
LzmaResult lzmaDecompress(const uint8_t* data, size_t size, size_t maxOutput, std::vector<uint8_t>& out);

}   // namespace g64dc
