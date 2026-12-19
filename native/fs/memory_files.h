// Files that live in memory: the registry behind RegisterMemoryFile and UnregisterMemoryFile, the reader that serves
// them through Open, and the file cache that loads a list of files into the registry (CreateFileCache and friends).
//
// A registered file is a CMemoryFileBacking of the SDK (filesystem.h): other modules allocate and register their own,
// so its layout and its two virtual functions are an ABI we keep (x64: the reference count at +8, then the file system,
// the registration count, the name, the data and the length, as the stock DLL reads them).
#pragma once
#include "abi.h"
#include "file.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace g64fs {

struct MemoryFileBacking {
    void** vtable;               // +0x00: [0] deleting destructor (this, flags), [1] OnFinalRelease (this) -> bool
    volatile long references;    // +0x08
    void* fileSystem;            // +0x10
    int registrations;           // +0x18: guarded by the registry's lock
    const char* fileName;        // +0x20
    const char* data;            // +0x28
    int length;                  // +0x30: -1 is a file known not to exist
};
static_assert(offsetof(MemoryFileBacking, references) == 0x08 && offsetof(MemoryFileBacking, registrations) == 0x18 &&
              offsetof(MemoryFileBacking, fileName) == 0x20 && offsetof(MemoryFileBacking, data) == 0x28 &&
              offsetof(MemoryFileBacking, length) == 0x30, "CMemoryFileBacking layout");

void addBackingReference(MemoryFileBacking* backing);
// Drops one reference; the last one runs the object's own OnFinalRelease and destructor.
void releaseBacking(MemoryFileBacking* backing);

class MemoryFiles {
public:
    // False when a different backing is registered under the same name: `existing` then receives it, with a reference
    // the caller gives back through unregisterFile. The registry holds one reference to what it stores.
    bool registerFile(MemoryFileBacking* backing, MemoryFileBacking** existing);
    void unregisterFile(MemoryFileBacking* backing);
    bool contains(std::string_view name) const;
    // Cheap test for the open path: nothing is registered most of the time.
    bool empty() const { return count_.load(std::memory_order_relaxed) == 0; }
    // The backing registered under exactly `name` (the caller passes the fixed-up name: the stock lookup does) with a
    // reference for the caller (give it back with releaseBacking), or null.
    MemoryFileBacking* acquire(std::string_view name) const;

private:
    mutable std::mutex mutex_;
    std::atomic<size_t> count_{0};   // files_.size(), readable without the lock
    std::unordered_map<std::string, MemoryFileBacking*> files_;   // key: the name as registered
};

// The bytes of a registered file, read-only. Keeps its backing alive.
class MemoryFileReader final : public FileObject {
public:
    // Takes over the reference the caller got from MemoryFiles::acquire.
    MemoryFileReader(std::string name, MemoryFileBacking* backing) : FileObject(std::move(name)), backing_(backing) {}
    ~MemoryFileReader() override { releaseBacking(backing_); }

    int read(void* destination, int size) override;
    int write(const void*, int) override { return 0; }
    char* readLine(char* destination, int capacity) override;
    void seek(int position, SeekOrigin origin) override;
    uint32_t tell() override { return static_cast<uint32_t>(position_); }
    uint32_t size() override { return static_cast<uint32_t>(backing_->length); }
    bool atEnd() override { return position_ >= backing_->length; }
    void flush() override {}

private:
    MemoryFileBacking* backing_;
    int64_t position_ = 0;
};

class AsyncEngine;
class AsyncJob;

// A list of files read into memory in the background and registered as memory files, so a later Open of any of them
// is served from memory. Only the GAME path is searched, as in the stock DLL.
class FileCaches {
public:
    FileCaches(MemoryFiles& registry, AsyncEngine& async, void* fileSystemInterface)
        : registry_(registry), async_(async), fileSystemInterface_(fileSystemInterface) {}

    void* create();
    void addFiles(void* cache, const char** names, int count);
    // True when every file added so far has finished loading (found or not).
    bool isLoaded(void* cache) const;
    void destroy(void* cache);

private:
    struct Cache;
    struct Entry {
        std::string name;                       // lower case, backslashes
        FileCaches* caches = nullptr;
        Cache* owner = nullptr;
        AsyncJob* control = nullptr;
        MemoryFileBacking* backing = nullptr;   // holds one reference
    };
    struct Cache {
        std::vector<std::unique_ptr<Entry>> entries;
        std::atomic<int> pending{0};
    };

    static void onLoaded(const FileAsyncRequest& request, int bytesRead, AsyncStatus status);
    void finishEntry(Entry& entry, const FileAsyncRequest& request, int bytesRead, AsyncStatus status);
    Cache* find(void* handle) const;

    MemoryFiles& registry_;
    AsyncEngine& async_;
    void* fileSystemInterface_;
    mutable std::mutex mutex_;                  // guards caches_ and the entry lists
    std::vector<std::unique_ptr<Cache>> caches_;
};

// The name a file cache gives its entries and registers them under: backslashes, lower case.
std::string memoryFileKey(std::string_view name);

}   // namespace g64fs
