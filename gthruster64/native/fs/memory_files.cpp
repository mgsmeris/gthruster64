#include "memory_files.h"

#include "async.h"
#include "path.h"

#include <algorithm>
#include <cstring>

namespace g64fs {
namespace {

// A backing the file cache creates. It owns its name and its data, and has the two virtual functions the SDK's
// CMemoryFileBacking has, so any module can release it.
struct OwnedBacking : MemoryFileBacking {
    std::string nameStorage;
};

void ownedBackingDestroy(void* self, unsigned /*flags*/) {
    auto* backing = static_cast<OwnedBacking*>(static_cast<MemoryFileBacking*>(self));
    if (backing->data) freeReadBuffer(const_cast<char*>(backing->data));
    delete backing;
}

bool ownedBackingFinalRelease(void* /*self*/) { return true; }

void* g_ownedBackingVtable[] = {reinterpret_cast<void*>(&ownedBackingDestroy), reinterpret_cast<void*>(&ownedBackingFinalRelease)};

}   // namespace

std::string memoryFileKey(std::string_view name) {
    std::string key(name);
    for (char& c : key) {
        if (c == '/') c = '\\';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return key;
}

void addBackingReference(MemoryFileBacking* backing) { InterlockedIncrement(&backing->references); }

void releaseBacking(MemoryFileBacking* backing) {
    if (InterlockedDecrement(&backing->references) != 0) return;
    using FinalRelease = bool (*)(void*);
    using Destroy = void (*)(void*, unsigned);
    if (reinterpret_cast<FinalRelease>(backing->vtable[1])(backing)) reinterpret_cast<Destroy>(backing->vtable[0])(backing, 1);
}

// ---------------------------------------------------------------------------------------------
// The registry

bool MemoryFiles::registerFile(MemoryFileBacking* backing, MemoryFileBacking** existing) {
    std::lock_guard<std::mutex> lock(mutex_);
    MemoryFileBacking* const stored = files_.try_emplace(backing->fileName, backing).first->second;
    count_.store(files_.size(), std::memory_order_relaxed);
    ++stored->registrations;
    addBackingReference(stored);
    *existing = stored == backing ? nullptr : stored;
    return stored == backing;
}

void MemoryFiles::unregisterFile(MemoryFileBacking* backing) {
    bool removed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (--backing->registrations == 0) {
            files_.erase(backing->fileName);
            count_.store(files_.size(), std::memory_order_relaxed);
            removed = true;
        }
    }
    if (removed) releaseBacking(backing);   // the registry's reference
}

bool MemoryFiles::contains(std::string_view name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return files_.find(memoryFileKey(name)) != files_.end();
}

MemoryFileBacking* MemoryFiles::acquire(std::string_view name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = files_.find(std::string(name));
    if (found == files_.end()) return nullptr;
    addBackingReference(found->second);
    return found->second;
}

// ---------------------------------------------------------------------------------------------
// Reading a memory file

int MemoryFileReader::read(void* destination, int size) {
    if (size <= 0 || position_ >= backing_->length) return 0;
    const int count = static_cast<int>(std::min<int64_t>(size, backing_->length - position_));
    std::memcpy(destination, backing_->data + position_, static_cast<size_t>(count));
    position_ += count;
    return count;
}

char* MemoryFileReader::readLine(char* destination, int capacity) {
    if (capacity <= 0 || position_ >= backing_->length) return nullptr;
    int written = 0;
    while (written < capacity - 1 && position_ < backing_->length) {
        const char c = backing_->data[position_++];
        destination[written++] = c;
        if (c == '\n') break;
    }
    destination[written] = '\0';
    return destination;
}

void MemoryFileReader::seek(int position, SeekOrigin origin) {
    int64_t target = position;
    if (origin == SeekOrigin::Current) target += position_;
    else if (origin == SeekOrigin::Tail) target += backing_->length;
    position_ = std::max<int64_t>(target, 0);
}

// ---------------------------------------------------------------------------------------------
// The file cache

void* FileCaches::create() {
    std::lock_guard<std::mutex> lock(mutex_);
    caches_.push_back(std::make_unique<Cache>());
    return caches_.back().get();
}

FileCaches::Cache* FileCaches::find(void* handle) const {
    for (const std::unique_ptr<Cache>& cache : caches_)
        if (cache.get() == handle) return cache.get();
    return nullptr;
}

void FileCaches::addFiles(void* handle, const char** names, int count) {
    if (count <= 0 || !names) return;
    std::vector<Entry*> added;
    Cache* cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cache = find(handle);
        if (!cache) return;
        for (int i = 0; i < count; ++i) {
            if (!names[i]) continue;
            cache->entries.push_back(std::make_unique<Entry>());
            Entry& entry = *cache->entries.back();
            entry.name = memoryFileKey(names[i]);
            entry.owner = cache;
            entry.caches = this;
            added.push_back(&entry);
        }
    }
    cache->pending.fetch_add(static_cast<int>(added.size()));
    for (Entry* entry : added) {
        FileAsyncRequest request = {};
        request.fileName = entry->name.c_str();
        request.callback = &FileCaches::onLoaded;
        request.context = entry;
        request.flags = kAsyncAllocNoFree;
        request.pathId = "GAME";
        request.specificFile = reinterpret_cast<void*>(0xFFFF);
        if (async_.submit(request, &entry->control) != AsyncStatus::Ok) cache->pending.fetch_sub(1);
    }
}

void FileCaches::onLoaded(const FileAsyncRequest& request, int bytesRead, AsyncStatus status) {
    auto* entry = static_cast<Entry*>(request.context);
    entry->caches->finishEntry(*entry, request, bytesRead, status);
}

void FileCaches::finishEntry(Entry& entry, const FileAsyncRequest& request, int bytesRead, AsyncStatus status) {
    auto* backing = new OwnedBacking();
    backing->vtable = g_ownedBackingVtable;
    backing->references = 1;
    backing->fileSystem = fileSystemInterface_;
    backing->registrations = 0;
    backing->nameStorage = entry.name;
    backing->fileName = backing->nameStorage.c_str();
    backing->data = nullptr;
    // A file that could not be read is remembered as missing (-1), an empty one as length 0.
    backing->length = status != AsyncStatus::Ok ? -1 : (bytesRead == 0 ? 0 : -1);
    if (request.data) {
        if (status == AsyncStatus::Ok && bytesRead > 0) {
            backing->data = static_cast<const char*>(request.data);
            backing->length = bytesRead;
        } else {
            freeReadBuffer(request.data);
        }
    }

    MemoryFileBacking* existing = nullptr;
    if (!registry_.registerFile(backing, &existing)) {
        releaseBacking(backing);
        backing = static_cast<OwnedBacking*>(existing);
    }
    entry.backing = backing;
    entry.owner->pending.fetch_sub(1);
}

bool FileCaches::isLoaded(void* handle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const Cache* cache = find(handle);
    return cache && cache->pending.load() == 0;
}

void FileCaches::destroy(void* handle) {
    std::unique_ptr<Cache> doomed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = std::find_if(caches_.begin(), caches_.end(), [&](const std::unique_ptr<Cache>& cache) { return cache.get() == handle; });
        if (found == caches_.end()) return;
        doomed = std::move(*found);
        caches_.erase(found);
    }
    for (const std::unique_ptr<Entry>& entry : doomed->entries) {
        if (entry->control) {
            AsyncEngine::abort(entry->control);
            AsyncEngine::finish(entry->control, true);   // the callback has finished when this returns
            entry->control->release();
        }
        if (entry->backing) {
            registry_.unregisterFile(entry->backing);
            releaseBacking(entry->backing);
        }
    }
}

}   // namespace g64fs
