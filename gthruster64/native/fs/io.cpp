#include "io.h"

#include <algorithm>

namespace g64fs {
namespace {

constexpr DWORD kMaxSingleRead = 1u << 30;   // one ReadFile never asks for more than 1 GiB

class ThreadEvent {
public:
    ThreadEvent() : event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ThreadEvent(const ThreadEvent&) = delete;
    ThreadEvent& operator=(const ThreadEvent&) = delete;
    ~ThreadEvent() { CloseHandle(event_); }
    HANDLE get() const { return event_; }

private:
    HANDLE event_;
};

// The low bit of OVERLAPPED::hEvent keeps the completion off the port: a blocking read on a handle
// that is attached to the port must not wake an async worker.
HANDLE eventForBlockingRead() {
    thread_local const ThreadEvent event;
    return reinterpret_cast<HANDLE>(reinterpret_cast<uintptr_t>(event.get()) | 1);
}

}   // namespace

HANDLE completionPort() {
    static const HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
    return port;
}

IoFile& IoFile::operator=(IoFile&& other) noexcept {
    if (this != &other) {
        close();
        handle_ = other.handle_;
        size_ = other.size_;
        other.handle_ = INVALID_HANDLE_VALUE;
    }
    return *this;
}

bool IoFile::open(const char* path) {
    close();
    const HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    // A null port would make CreateIoCompletionPort create a new one for this file, whose completions no worker sees.
    const HANDLE port = completionPort();
    LARGE_INTEGER fileSize;
    if (!port || !GetFileSizeEx(file, &fileSize) || CreateIoCompletionPort(file, port, 0, 0) != port) {
        CloseHandle(file);
        return false;
    }
    handle_ = file;
    size_ = static_cast<uint64_t>(fileSize.QuadPart);
    return true;
}

void IoFile::close() {
    if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    handle_ = INVALID_HANDLE_VALUE;
    size_ = 0;
}

size_t IoFile::readAt(uint64_t offset, void* destination, size_t length) const {
    auto* bytes = static_cast<unsigned char*>(destination);
    size_t done = 0;
    while (done < length) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(length - done, kMaxSingleRead));
        OVERLAPPED overlapped = {};
        const uint64_t position = offset + done;
        overlapped.Offset = static_cast<DWORD>(position);
        overlapped.OffsetHigh = static_cast<DWORD>(position >> 32);
        overlapped.hEvent = eventForBlockingRead();
        DWORD transferred = 0;
        const bool started = ReadFile(handle_, bytes + done, chunk, nullptr, &overlapped) != FALSE;
        if (!started && GetLastError() != ERROR_IO_PENDING) break;
        if (!GetOverlappedResult(handle_, &overlapped, &transferred, TRUE)) break;
        if (transferred == 0) break;
        done += transferred;
    }
    return done;
}

}   // namespace g64fs
