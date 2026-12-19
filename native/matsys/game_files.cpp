#include "game_files.h"

#include <mutex>
#include <string>

namespace g64ms {

namespace {

constexpr const char* kPathId = "GAME";
constexpr int kSeekHead = 0;

// A file kept open for ranged reads. The file system's handle has one position, so a read is a seek and a read under a lock.
class OpenFile final : public g64tex::ByteSource {
public:
    OpenFile(BaseFileSystemSlots& fileSystem, void* handle, uint64_t size) : fileSystem_(fileSystem), handle_(handle), size_(size) {}
    ~OpenFile() override { fileSystem_.Close(handle_); }

    uint64_t size() const override { return size_; }

    size_t readAt(uint64_t offset, void* destination, size_t length) const override {
        if (offset >= size_) return 0;
        length = static_cast<size_t>((std::min)(static_cast<uint64_t>(length), size_ - offset));
        std::lock_guard lock(mutex_);
        fileSystem_.Seek(handle_, static_cast<int>(offset), kSeekHead);
        const int done = fileSystem_.Read(destination, static_cast<int>(length), handle_);
        return done > 0 ? static_cast<size_t>(done) : 0;
    }

private:
    BaseFileSystemSlots& fileSystem_;
    void* handle_;
    uint64_t size_;
    mutable std::mutex mutex_;
};

}   // namespace

bool GameFiles::read(std::string_view path, std::vector<char>& bytes) {
    const std::unique_ptr<g64tex::ByteSource> file = open(path);
    if (!file) return false;
    bytes.resize(static_cast<size_t>(file->size()));
    return file->readAt(0, bytes.data(), bytes.size()) == bytes.size();
}

bool GameFiles::exists(std::string_view path) {
    const std::string name(path);
    return fileSystem_.SizeByName(name.c_str(), kPathId) > 0;
}

std::unique_ptr<g64tex::ByteSource> GameFiles::open(std::string_view name) const {
    const std::string path(name);
    void* handle = fileSystem_.Open(path.c_str(), "rb", kPathId);
    if (!handle) return nullptr;
    return std::make_unique<OpenFile>(fileSystem_, handle, fileSystem_.SizeByHandle(handle));
}

}   // namespace g64ms
