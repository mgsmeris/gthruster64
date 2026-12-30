// Read-only files for the packs and the file objects. They are g64stream files: the file system's blocking reads
// and its asynchronous ones go through the same handle, and g64stream.dll owns the I/O (docs/g64stream.md).
#pragma once
#include "../stream/g64stream.h"

#include <cstddef>
#include <cstdint>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace g64fs {

// The table of g64stream.dll, loaded on first use; null (reported once) when the DLL is not next to this one.
const G64Stream* streamApi();

class IoFile {
public:
    static constexpr uint32_t kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

    IoFile() = default;
    IoFile(const IoFile&) = delete;
    IoFile& operator=(const IoFile&) = delete;
    IoFile(IoFile&& other) noexcept : file_(other.file_), size_(other.size_) { other.file_ = nullptr; }
    IoFile& operator=(IoFile&& other) noexcept;
    ~IoFile() { close(); }

    // Opens `path` for reading; others may read, write, rename and delete the file meanwhile. Returns false when the file
    // does not exist, is a directory, or the stream DLL is missing.
    bool open(const char* path) { return open(path, kShareAll); }
    // The same, where `shareMode` (FILE_SHARE_* bits) says what others may do meanwhile; false also when somebody has the
    // file open in a way those bits do not allow. A g64stream.dll older than OpenFileShared opens with kShareAll.
    bool open(const char* path, uint32_t shareMode);
    void close();

    bool isOpen() const { return file_ != nullptr; }
    G64StreamFile* stream() const { return file_; }
    uint64_t size() const { return size_; }

    // Blocking positional read; safe from several threads at once. Returns the bytes read, which is
    // less than `length` only at the end of the file or on an I/O error.
    size_t readAt(uint64_t offset, void* destination, size_t length) const;

private:
    G64StreamFile* file_ = nullptr;
    uint64_t size_ = 0;
};

}   // namespace g64fs
