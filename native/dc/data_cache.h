// VDataCache003: the sections the model cache reports through (docs/datacache-rewrite.md 3.6), and the sections other
// modules add.
//
// The three sections the stock cache registers, ModelData, ModelMesh and AnimBlock, are served from the model
// cache's own byte accounting. A section another module adds is a real cache: the engine keeps every loaded sound in
// one ("WaveData"), so an item added there has to come back from Lock and Get until it is removed or discarded
// (docs/gmod-datacache.md 2.5).
#pragma once
#include "gmod/imdlcache_gmod.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace g64dc {

using CacheHandle = uintptr_t;     // DataCacheHandle_t: a slot and its serial in the low 32 bits; 0 is no item
using CacheClientId = uintptr_t;   // DataCacheClientID_t: 64 bits in this build, the engine passes object addresses

struct SectionObject {
    void** vtable;
    std::string name;
    DataCacheLimits limits;
    void* client = nullptr;   // IDataCacheClient: asked before an item is discarded
    unsigned options = 0;
    unsigned id = 0;          // never reused, so a thread's frame locks of a removed section match no later one
    DataCacheStatus status = {};
    int frameUnlockCounter = 0;
    std::unordered_multimap<CacheClientId, CacheHandle> byClient;
};

// The items of every added section: one table, one list of the unlocked items from the least to the most recently
// used and one lock, shared by all sections as in the stock cache. An item is discarded from the old end of the list
// when a section or the whole cache is over its limit, after its section's client has agreed.
class CacheItems {
public:
    bool add(SectionObject& section, CacheClientId clientId, const void* data, unsigned size, unsigned flags, CacheHandle* handle);
    CacheHandle find(SectionObject& section, CacheClientId clientId);
    // DataCacheRemoveResult_t. A locked item stays; `data` and `size` receive what the item held.
    int remove(CacheHandle handle, const void** data, unsigned* size, bool notify);
    bool present(CacheHandle handle);

    void* lock(CacheHandle handle);
    // The locks left. An item nobody holds any more is the most recently used one, and the cache is brought back
    // within its limits.
    int unlock(SectionObject& section, CacheHandle handle);
    int lockCount(CacheHandle handle);
    int breakLock(CacheHandle handle);
    void* get(SectionObject& section, CacheHandle handle, bool frameLock, bool touch);
    void touch(CacheHandle handle, bool mostRecent);

    // Frame locks belong to the calling thread: every item it frame-locks stays locked until its outermost
    // EndFrameLocking.
    int beginFrameLocking(SectionObject& section);
    bool frameLocking(const SectionObject& section);
    void* frameLock(SectionObject& section, CacheHandle handle);
    int endFrameLocking(SectionObject& section);

    void ensureCapacity(SectionObject& section, unsigned bytes);
    unsigned purge(SectionObject& section, unsigned bytes);
    unsigned flush(SectionObject& section, bool unlockedOnly, bool notify);
    void updateSize(CacheHandle handle, unsigned size);
    void setLimits(SectionObject& section, const DataCacheLimits& limits);
    void status(const SectionObject& section, DataCacheStatus* status, DataCacheLimits* limits);

    // The whole cache (VDataCache003).
    void setMaxBytes(unsigned bytes);
    unsigned purgeOldest(unsigned bytes);
    unsigned flushAll(bool unlockedOnly);
    void addTotals(DataCacheStatus& status);
    void clear();   // at Shutdown: no client is told, the modules that own the items are going away

    std::recursive_mutex& mutex() { return mutex_; }

private:
    struct Item {
        const void* data = nullptr;
        CacheClientId clientId = 0;
        SectionObject* section = nullptr;   // null while the slot is free
        unsigned size = 0;
        int locks = 0;
        uint16_t serial = 1;   // never 0, so no handle is 0
        uint16_t older = 0xFFFF, newer = 0xFFFF;
        bool listed = false;   // in the list of unlocked items
    };

    Item* resolve(CacheHandle handle);
    CacheHandle handleOf(uint16_t index) const;
    void linkNewest(uint16_t index);
    void linkOldest(uint16_t index);
    void unlink(uint16_t index);
    bool discard(uint16_t index, int type);
    template <class More>
    unsigned discardOldest(const SectionObject* only, int type, More more);
    void makeRoom(unsigned bytes);

    std::recursive_mutex mutex_;   // recursive: LockMutex is a slot of the section, and a client's notification may call back
    std::vector<Item> items_;
    std::vector<uint16_t> free_;
    uint16_t oldest_ = 0xFFFF, newest_ = 0xFFFF;
    uint64_t totalBytes_ = 0;
    unsigned maxBytes_ = 0;
    bool flushing_ = false;
};

class DataCache {
public:
    void init();
    void shutdown();

    void setSize(int bytes);
    // The size the model cache keeps its evictable data within (VDataCache003::SetSize, the datacachesize console variable).
    unsigned maxBytes() const { return totalLimits_.maxBytes; }
    void setOptions(unsigned) {}
    void setSectionLimits(const char* name, const DataCacheLimits* limits);
    void getStatus(DataCacheStatus* status, DataCacheLimits* limits);
    void* addSection(void* client, const char* name, const DataCacheLimits* limits, bool);
    void removeSection(const char* name, bool);
    void* findSection(const char* name);
    unsigned purge(unsigned bytes);
    unsigned flush(bool unlockedOnly, bool notify);
    void outputReport(int detail, const char* section);

    CacheItems& items() { return items_; }

private:
    SectionObject* find(const char* name);
    SectionObject* add(const char* name, const DataCacheLimits& limits, void* client);

    DataCacheLimits totalLimits_ = {};
    std::map<std::string, std::unique_ptr<SectionObject>> sections_;
    CacheItems items_;
    unsigned nextSectionId_ = 1;
};

DataCache& dataCache();
// The VDataCache003 object, which a section names as its shared cache (dc_main.cpp).
void* dataCacheInterface();

}   // namespace g64dc
