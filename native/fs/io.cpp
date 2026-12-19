#include "io.h"

#include "report.h"
#include "../stream/g64stream_client.h"

#include <mutex>

namespace g64fs {

const G64Stream* streamApi() {
    static const G64Stream* const api = [] {
        const G64Stream* loaded = G64StreamLoad(reinterpret_cast<const void*>(&streamApi));
        if (!loaded) report("filesystem: g64stream.dll is not next to this DLL, no file can be read\n");
        return loaded;
    }();
    return api;
}

IoFile& IoFile::operator=(IoFile&& other) noexcept {
    if (this != &other) {
        close();
        file_ = other.file_;
        size_ = other.size_;
        other.file_ = nullptr;
    }
    return *this;
}

bool IoFile::open(const char* path) {
    close();
    const G64Stream* const api = streamApi();
    if (!api) return false;
    file_ = api->OpenFile(path);
    if (!file_) return false;
    size_ = api->FileSize(file_);
    return true;
}

void IoFile::close() {
    if (file_) streamApi()->ReleaseFile(file_);
    file_ = nullptr;
    size_ = 0;
}

size_t IoFile::readAt(uint64_t offset, void* destination, size_t length) const {
    return streamApi()->ReadAt(file_, offset, destination, length);
}

}   // namespace g64fs
