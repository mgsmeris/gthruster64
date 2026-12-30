#include "io.h"

#include "report.h"
#include "../core/g64core.h"
#include "../stream/g64stream_client.h"

#include <atomic>
#include <mutex>

namespace g64fs {

namespace {

// The shared core, or null while it is not loaded (offline tests, the first moments of the game) or older than its read counters.
const G64Core* loadedCore() {
    static std::atomic<const G64Core*> found{nullptr};
    if (const G64Core* core = found.load(std::memory_order_acquire)) return core;
    const HMODULE module = GetModuleHandleW(L"gthruster64_core.dll");
    const auto get = module ? reinterpret_cast<G64CoreGetFn>(GetProcAddress(module, "G64CoreGet")) : nullptr;
    const G64Core* const core = get ? get() : nullptr;
    if (!core || core->size < offsetof(G64Core, GameReads) + sizeof(core->GameReads)) return nullptr;
    found.store(core, std::memory_order_release);
    return core;
}

// Counts what the game thread waits for a file, for the session recorder. Other threads' reads hold nobody up.
class GameReadTimer {
public:
    GameReadTimer() : core_(loadedCore()) {
        if (core_ && !core_->OnGameThread()) core_ = nullptr;
        if (core_) QueryPerformanceCounter(&start_);
    }
    void done(uint64_t bytes) const {
        if (!core_) return;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        core_->CountGameRead(bytes, static_cast<uint64_t>(now.QuadPart - start_.QuadPart));
    }

private:
    const G64Core* core_;
    LARGE_INTEGER start_{};
};

}   // namespace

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

bool IoFile::open(const char* path, uint32_t shareMode) {
    close();
    const G64Stream* const api = streamApi();
    if (!api) return false;
    const bool sharingNamed = api->size >= offsetof(G64Stream, OpenFileShared) + sizeof api->OpenFileShared;
    const GameReadTimer timer;
    file_ = sharingNamed ? api->OpenFileShared(path, shareMode) : api->OpenFile(path);
    timer.done(0);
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
    const GameReadTimer timer;
    const size_t read = streamApi()->ReadAt(file_, offset, destination, length);
    timer.done(read);
    return read;
}

}   // namespace g64fs
