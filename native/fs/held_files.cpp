#include "held_files.h"

#include "file_system.h"
#include "path.h"

#include <algorithm>
#include <chrono>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

namespace g64fs {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kThreads = 8;                       // opens at once; more only queue up behind a virus scanner
constexpr uint64_t kMaxFileBytes = 4u << 20;
constexpr uint64_t kMaxHeldBytes = 64u << 20;

double msSince(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }

std::string requestKey(std::string_view name, const char* pathId) {
    std::string key(pathId ? pathId : "");
    key.push_back('\0');
    key.append(name);
    return key;
}

// One spelling per file, whatever slashes, case and ".." the caller used.
std::string comparablePath(const std::string& osPath) {
    char full[MAX_PATH];
    const DWORD length = GetFullPathNameA(osPath.c_str(), MAX_PATH, full, nullptr);
    return toLowerAscii(length && length < MAX_PATH ? std::string_view(full, length) : std::string_view(osPath));
}

class FileHandle {
public:
    explicit FileHandle(const std::string& osPath)
        : handle_(CreateFileA(osPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)) {}
    FileHandle(const FileHandle&) = delete;
    FileHandle& operator=(const FileHandle&) = delete;
    ~FileHandle() {
        if (isOpen()) CloseHandle(handle_);
    }
    bool isOpen() const { return handle_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const { return handle_; }

private:
    HANDLE handle_;
};

bool sizeAndTimeOf(HANDLE file, uint64_t& size, uint64_t& modified) {
    BY_HANDLE_FILE_INFORMATION information;
    if (!GetFileInformationByHandle(file, &information)) return false;
    size = (uint64_t{information.nFileSizeHigh} << 32) | information.nFileSizeLow;
    modified = (uint64_t{information.ftLastWriteTime.dwHighDateTime} << 32) | information.ftLastWriteTime.dwLowDateTime;
    return true;
}

// Reads the whole file `location` names; false when it is not the file that was looked up or changes meanwhile.
bool readWhole(const Location& location, FileContent& content) {
    if (location.size > kMaxFileBytes) return false;
    const FileHandle file(location.osPath);
    uint64_t size, modified;
    if (!file.isOpen() || !sizeAndTimeOf(file.get(), size, modified) || size != location.size || modified != location.modified) return false;
    content.resize(static_cast<size_t>(size));
    DWORD got = 0;
    if (!content.empty() && (!ReadFile(file.get(), content.data(), static_cast<DWORD>(content.size()), &got, nullptr) || got != content.size())) return false;
    return sizeAndTimeOf(file.get(), size, modified) && size == location.size && modified == location.modified;
}

}   // namespace

struct HeldFiles::Item {
    enum class State : uint8_t { Waiting, Reading, Held, Done };

    std::string name, pathId, elseName, elsePathId;
    State state = State::Waiting;
    std::string osPath, comparable;
    uint64_t size = 0, modified = 0;
    double readMs = 0;
    std::shared_ptr<FileContent> content;

    void drop() {
        content.reset();
        state = State::Done;
    }
};

struct HeldFiles::Batch {
    std::vector<Item> items;
    std::unordered_map<std::string, size_t> byRequest;   // both names of an item lead to it
    size_t next = 0;                                     // the first item no thread has looked at
    uint32_t heldCount = 0;
    uint64_t heldBytes = 0;
    bool ended = false;
    Clock::time_point start = Clock::now();
    FilesAheadStats stats{};

    void release(Item& item) {
        --heldCount;
        heldBytes -= item.size;
        item.drop();
    }
    void releaseAll() {
        if (heldCount == 0) return;
        for (Item& item : items)
            if (item.state == Item::State::Held) release(item);
    }
};

HeldFiles& HeldFiles::instance() {
    static HeldFiles* const held = new HeldFiles();   // lives until the process ends, like the threads that may still read a file
    return *held;
}

void HeldFiles::begin(const FileSystem& fileSystem, const FileWant* wants, uint32_t count) {
    FilesAheadStats previous;
    end(previous);

    auto batch = std::make_shared<Batch>();
    batch->items.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const FileWant& want = wants[i];
        // Two entries of one file: it is handed out once, so it is read once.
        if (!batch->byRequest.emplace(requestKey(want.name, want.pathId), batch->items.size()).second) continue;
        Item item;
        item.name = want.name;
        item.pathId = want.pathId;
        if (want.elseName) {
            item.elseName = want.elseName;
            item.elsePathId = want.elsePathId;
            batch->byRequest.emplace(requestKey(want.elseName, want.elsePathId), batch->items.size());
        }
        batch->items.push_back(std::move(item));
    }
    batch->stats.wanted = static_cast<uint32_t>(batch->items.size());
    if (batch->items.empty()) return;

    // The threads are not waited for when a batch ends, so their code has to stay.
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&HeldFiles::readBatch), &self);

    std::lock_guard<std::mutex> lock(mutex_);
    batch_ = batch;
    active_.store(true, std::memory_order_release);
    const uint32_t threads = std::min(kThreads, batch->stats.wanted);
    try {
        for (; batch->stats.threads < threads; ++batch->stats.threads) std::thread(&HeldFiles::readBatch, std::cref(fileSystem), batch).detach();
    } catch (const std::system_error&) {
        // Fewer threads than wanted, or none: what they do not read is opened by the game as usual.
    }
}

bool HeldFiles::end(FilesAheadStats& stats) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!batch_) return false;
    batch_->ended = true;
    batch_->releaseAll();
    stats = batch_->stats;
    batch_.reset();
    active_.store(false, std::memory_order_release);
    return true;
}

void HeldFiles::readBatch(const FileSystem& fileSystem, std::shared_ptr<Batch> batch) {
    SetThreadDescription(GetCurrentThread(), L"files ahead");
    HeldFiles& held = instance();
    std::unique_lock<std::mutex> lock(held.mutex_);
    while (!batch->ended && batch->next < batch->items.size()) {
        Item& item = batch->items[batch->next++];
        if (item.state != Item::State::Waiting) continue;
        item.state = Item::State::Reading;
        const uint64_t changesBefore = held.changes_;
        lock.unlock();

        // Only this thread touches the item's names until its state changes.
        const Clock::time_point start = Clock::now();
        Location location;
        const bool found = fileSystem.locateFile(item.name, item.pathId.c_str(), kFilterNone, location) ||
                           (!item.elseName.empty() && fileSystem.locateFile(item.elseName, item.elsePathId.c_str(), kFilterNone, location));
        const bool loose = found && !location.isPackFile();   // a pack is open already and its files are read in place
        auto content = std::make_shared<FileContent>();
        const bool read = loose && readWhole(location, *content);
        std::string comparable = read ? comparablePath(location.osPath) : std::string();
        const double readMs = msSince(start);

        lock.lock();
        FilesAheadStats& stats = batch->stats;
        stats.missing += !loose;
        const bool changing = std::find(held.changing_.begin(), held.changing_.end(), comparable) != held.changing_.end();
        if (read && !batch->ended && !changing && held.changes_ == changesBefore && batch->heldBytes + location.size <= kMaxHeldBytes) {
            item.osPath = std::move(location.osPath);
            item.comparable = std::move(comparable);
            item.size = location.size;
            item.modified = location.modified;
            item.readMs = readMs;
            item.content = std::move(content);
            item.state = Item::State::Held;
            ++batch->heldCount;
            batch->heldBytes += item.size;
            ++stats.read;
            stats.bytes += item.size;
            stats.spanMs = msSince(batch->start);
        } else {
            item.state = Item::State::Done;
        }
        held.itemRead_.notify_all();
    }
}

std::shared_ptr<const FileContent> HeldFiles::take(std::string_view name, const char* pathId, const Location& location) {
    if (!active_.load(std::memory_order_acquire)) return nullptr;
    const std::string key = requestKey(name, pathId);
    std::unique_lock<std::mutex> lock(mutex_);
    const std::shared_ptr<Batch> batch = batch_;
    if (!batch) return nullptr;
    const auto request = batch->byRequest.find(key);
    if (request == batch->byRequest.end()) return nullptr;

    Item& item = batch->items[request->second];
    if (item.state == Item::State::Waiting) {
        ++batch->stats.askedFirst;
        item.state = Item::State::Done;
        return nullptr;
    }
    if (item.state == Item::State::Reading) {
        const Clock::time_point start = Clock::now();
        itemRead_.wait(lock, [&] { return item.state != Item::State::Reading; });
        batch->stats.waitedMs += msSince(start);
    }
    if (item.state != Item::State::Held) return nullptr;
    std::shared_ptr<const FileContent> content;
    if (item.osPath == location.osPath && item.size == location.size && item.modified == location.modified) {
        content = std::move(item.content);
        ++batch->stats.used;
        batch->stats.usedMs += item.readMs;
    } else {
        ++batch->stats.changed;
    }
    batch->release(item);
    return content;
}

HeldFiles::Change::Change(const std::string& osPath) : path_(comparablePath(osPath)) {
    HeldFiles& held = instance();
    std::lock_guard<std::mutex> lock(held.mutex_);
    ++held.changes_;
    held.changing_.push_back(path_);
    if (!held.batch_ || held.batch_->heldCount == 0) return;
    for (Item& item : held.batch_->items)
        if (item.state == Item::State::Held && item.comparable == path_) held.batch_->release(item);
}

HeldFiles::Change::~Change() {
    HeldFiles& held = instance();
    std::lock_guard<std::mutex> lock(held.mutex_);
    ++held.changes_;
    held.changing_.erase(std::find(held.changing_.begin(), held.changing_.end(), path_));
}

void HeldFiles::dropAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++changes_;
    if (batch_) batch_->releaseAll();
}

}   // namespace g64fs
