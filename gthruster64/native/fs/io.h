// Read-only files opened for overlapped I/O, and the completion port every one of them reports to.
//
// Why overlapped I/O with a completion port and not IoRing: IoRing needs Windows 11 build 22000, and the
// game supports Windows 10. Its advantage is batched submission; the loads we replace issue many small
// requests from one thread, which the worker pool of async.cpp already spreads over several outstanding
// reads. Overlapped reads work on every supported system and are the same API the stock DLL uses.
#pragma once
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

// The process-wide completion port. Created on first use; serviced by the async engine.
HANDLE completionPort();

class IoFile {
public:
    IoFile() = default;
    IoFile(const IoFile&) = delete;
    IoFile& operator=(const IoFile&) = delete;
    IoFile(IoFile&& other) noexcept : handle_(other.handle_), size_(other.size_) { other.handle_ = INVALID_HANDLE_VALUE; }
    IoFile& operator=(IoFile&& other) noexcept;
    ~IoFile() { close(); }

    // Opens `path` for reading, shared with other readers and writers, and attaches it to the completion port.
    // Returns false when the file does not exist or is a directory.
    bool open(const char* path);
    void close();

    bool isOpen() const { return handle_ != INVALID_HANDLE_VALUE; }
    HANDLE native() const { return handle_; }
    uint64_t size() const { return size_; }

    // Blocking positional read; safe from several threads at once. Returns the bytes read, which is
    // less than `length` only at the end of the file or on an I/O error.
    size_t readAt(uint64_t offset, void* destination, size_t length) const;

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    uint64_t size_ = 0;
};

}   // namespace g64fs
