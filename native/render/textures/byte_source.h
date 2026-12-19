// Where a file's bytes come from. The texture code reads through this so that it neither knows
// nor cares whether a file is loose on disk, inside a pack, or in memory (tests).
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

namespace g64tex {

class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual uint64_t size() const = 0;
    // Positional read, safe from several threads at once. Returns the bytes read, fewer than
    // `length` only at the end of the file or on an I/O error.
    virtual size_t readAt(uint64_t offset, void* destination, size_t length) const = 0;
};

class MemorySource final : public ByteSource {
public:
    explicit MemorySource(std::vector<uint8_t> bytes) : bytes_(std::move(bytes)) {}
    uint64_t size() const override { return bytes_.size(); }
    size_t readAt(uint64_t offset, void* destination, size_t length) const override {
        if (offset >= bytes_.size()) return 0;
        const size_t count = static_cast<size_t>(std::min<uint64_t>(length, bytes_.size() - offset));
        std::memcpy(destination, bytes_.data() + offset, count);
        return count;
    }

private:
    std::vector<uint8_t> bytes_;
};

// Finds a file by its game-relative name ("materials/foo.vtf"); null when it does not exist.
class FileOpener {
public:
    virtual ~FileOpener() = default;
    virtual std::unique_ptr<ByteSource> open(std::string_view name) const = 0;
};

}   // namespace g64tex
