// A bounds-checked cursor over bytes read from an untrusted file. Every read that would pass the end
// fails, sets `truncated()` and returns zero values, so a parser can check once at the end of a record.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace g64fs {

template <class T>
T readLittleEndian(const uint8_t* bytes) {
    T value;
    std::memcpy(&value, bytes, sizeof value);   // x64 is little endian, like the formats
    return value;
}

class ByteReader {
public:
    ByteReader(const uint8_t* bytes, size_t size) : bytes_(bytes), size_(size) {}

    size_t position() const { return position_; }
    size_t remaining() const { return size_ - position_; }
    bool truncated() const { return truncated_; }

    template <class T>
    T read() {
        if (!has(sizeof(T))) return T{};
        const T value = readLittleEndian<T>(bytes_ + position_);
        position_ += sizeof(T);
        return value;
    }

    bool skip(size_t count) {
        if (!has(count)) return false;
        position_ += count;
        return true;
    }

    // Reads up to the next zero byte, which is consumed. Fails (and truncates) when the data ends first.
    std::string_view readCString() {
        const void* end = std::memchr(bytes_ + position_, 0, size_ - position_);
        if (!end) {
            truncated_ = true;
            return {};
        }
        const size_t length = static_cast<const uint8_t*>(end) - (bytes_ + position_);
        const std::string_view text(reinterpret_cast<const char*>(bytes_ + position_), length);
        position_ += length + 1;
        return text;
    }

private:
    bool has(size_t count) {
        if (size_ - position_ >= count) return true;
        truncated_ = true;
        return false;
    }

    const uint8_t* bytes_;
    size_t size_;
    size_t position_ = 0;
    bool truncated_ = false;
};

}   // namespace g64fs
