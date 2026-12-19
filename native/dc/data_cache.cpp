#include "data_cache.h"

#include "mdl_cache.h"
#include "../fs/report.h"

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstring>

namespace g64dc {
namespace {

constexpr unsigned kDefaultMaxBytes = 64u << 20;
constexpr unsigned kNoLimit = UINT_MAX;
constexpr uint16_t kNoItem = 0xFFFF;
constexpr size_t kMaxItems = 0xFFFF;   // a handle is a 16-bit slot and a 16-bit serial, as the stock cache's

// DataCacheNotificationType_t: why an item goes. None tells the client nothing.
constexpr int kDiscardNone = 0, kDiscardAged = 1, kDiscardFlushed = 2, kDiscardRemoved = 3;
constexpr int kRemoveOk = 0, kRemoveNotFound = 1, kRemoveLocked = 2;   // DataCacheRemoveResult_t
constexpr unsigned kOptionValidate = 1u << 3;                          // DC_VALIDATE
constexpr unsigned kAddLocked = 1u << 0;                               // DCAF_LOCK

// DataCacheNotification_t as the stock section fills it (docs/gmod-datacache.md 2.5).
struct CacheNotification {
    int type;
    const char* sectionName;
    CacheClientId clientId;
    const void* itemData;
    unsigned itemSize;
};
static_assert(sizeof(CacheNotification) == 40 && offsetof(CacheNotification, itemData) == 24, "layout the game's clients read");

// True when the client has let go of the item; a client that answers false keeps it in the cache.
bool askClient(void* client, const CacheNotification& notification) {
    using Handler = bool (*)(void*, const CacheNotification*);
    return reinterpret_cast<Handler>((*static_cast<void***>(client))[cacheclient::HandleCacheNotification])(client, &notification);
}

// One thread's frame locks on one section. `held` is sorted, so an item is locked once however often it is asked for.
struct FrameLocks {
    unsigned sectionId;
    int depth;
    std::vector<CacheHandle> held;
};
thread_local std::vector<FrameLocks> t_frameLocks;

FrameLocks* frameLocksOf(const SectionObject& section) {
    for (FrameLocks& locks : t_frameLocks)
        if (locks.sectionId == section.id) return &locks;
    return nullptr;
}

uint16_t indexOf(CacheHandle handle) { return static_cast<uint16_t>(handle & 0xFFFF); }

// ---------------------------------------------------------------------------------------------
// IDataCacheSection as GMod's callers see it: 31 slots, a destructor first and then the SDK's order (2.5). The stock
// class has three more slots for its own use, which nothing outside the DLL calls.

CacheItems& items() { return dataCache().items(); }

int64_t slotUnused(void*) { return 0; }
void* slotSharedCache(SectionObject*) { return dataCacheInterface(); }
const char* slotName(SectionObject* self) { return self->name.c_str(); }
void slotSetLimits(SectionObject* self, const DataCacheLimits* limits) {
    if (limits) items().setLimits(*self, *limits);
}
void slotSetOptions(SectionObject* self, unsigned options) { self->options = options; }
void slotGetStatus(SectionObject* self, DataCacheStatus* status, DataCacheLimits* limits) { items().status(*self, status, limits); }
void slotEnsureCapacity(SectionObject* self, unsigned bytes, unsigned) { items().ensureCapacity(*self, bytes); }
bool slotAdd(SectionObject* self, CacheClientId clientId, const void* data, unsigned size, CacheHandle* handle) {
    return items().add(*self, clientId, data, size, 0, handle);
}
CacheHandle slotFind(SectionObject* self, CacheClientId clientId) { return items().find(*self, clientId); }
int slotRemove(SectionObject*, CacheHandle handle, const void** data, unsigned* size, bool notify) {
    return items().remove(handle, data, size, notify);
}
bool slotIsPresent(SectionObject*, CacheHandle handle) { return items().present(handle); }
void* slotLock(SectionObject*, CacheHandle handle) { return items().lock(handle); }
int slotUnlock(SectionObject* self, CacheHandle handle) { return items().unlock(*self, handle); }
void* slotGet(SectionObject* self, CacheHandle handle, bool frameLock) { return items().get(*self, handle, frameLock, true); }
void* slotGetNoTouch(SectionObject* self, CacheHandle handle, bool frameLock) { return items().get(*self, handle, frameLock, false); }
int slotBeginFrameLocking(SectionObject* self) { return items().beginFrameLocking(*self); }
bool slotIsFrameLocking(SectionObject* self) { return items().frameLocking(*self); }
void* slotFrameLock(SectionObject* self, CacheHandle handle) { return items().frameLock(*self, handle); }
int slotEndFrameLocking(SectionObject* self) { return items().endFrameLocking(*self); }
int* slotFrameUnlockCounter(SectionObject* self) { return &self->frameUnlockCounter; }
int slotLockCount(SectionObject*, CacheHandle handle) { return items().lockCount(handle); }
int slotBreakLock(SectionObject*, CacheHandle handle) { return items().breakLock(handle); }
bool slotTouch(SectionObject*, CacheHandle handle) {
    items().touch(handle, true);
    return true;
}
bool slotAge(SectionObject*, CacheHandle handle) {
    items().touch(handle, false);
    return true;
}
unsigned slotFlush(SectionObject* self, bool unlockedOnly, bool notify) { return items().flush(*self, unlockedOnly, notify); }
unsigned slotPurge(SectionObject* self, unsigned bytes) { return items().purge(*self, bytes); }
void slotOutputReport(SectionObject* self, int) {
    DataCacheStatus status;
    items().status(*self, &status, nullptr);
    g64fs::report("datacache %s: %u items, %u bytes; %u items, %u bytes locked\n", self->name.c_str(), status.items, status.bytes,
                  status.itemsLocked, status.bytesLocked);
}
void slotUpdateSize(SectionObject*, CacheHandle handle, unsigned size) { items().updateSize(handle, size); }
void slotLockMutex(SectionObject*) { items().mutex().lock(); }
void slotUnlockMutex(SectionObject*) { items().mutex().unlock(); }
bool slotAddEx(SectionObject* self, CacheClientId clientId, const void* data, unsigned size, unsigned flags, CacheHandle* handle) {
    return items().add(*self, clientId, data, size, flags, handle);
}

void* g_sectionVtable[cachesection::SlotCount];

template <class Function>
void setSlot(int slot, Function function) { g_sectionVtable[slot] = reinterpret_cast<void*>(function); }

void buildSectionVtable() {
    for (void*& slot : g_sectionVtable) slot = reinterpret_cast<void*>(&slotUnused);
    setSlot(cachesection::GetSharedCache, &slotSharedCache);
    setSlot(cachesection::GetName, &slotName);
    setSlot(cachesection::SetLimits, &slotSetLimits);
    setSlot(cachesection::SetOptions, &slotSetOptions);
    setSlot(cachesection::GetStatus, &slotGetStatus);
    setSlot(cachesection::EnsureCapacity, &slotEnsureCapacity);
    setSlot(cachesection::Add, &slotAdd);
    setSlot(cachesection::Find, &slotFind);
    setSlot(cachesection::Remove, &slotRemove);
    setSlot(cachesection::IsPresent, &slotIsPresent);
    setSlot(cachesection::Lock, &slotLock);
    setSlot(cachesection::Unlock, &slotUnlock);
    setSlot(cachesection::Get, &slotGet);
    setSlot(cachesection::GetNoTouch, &slotGetNoTouch);
    setSlot(cachesection::BeginFrameLocking, &slotBeginFrameLocking);
    setSlot(cachesection::IsFrameLocking, &slotIsFrameLocking);
    setSlot(cachesection::FrameLock, &slotFrameLock);
    setSlot(cachesection::EndFrameLocking, &slotEndFrameLocking);
    setSlot(cachesection::GetFrameUnlockCounterPtr, &slotFrameUnlockCounter);
    setSlot(cachesection::GetLockCount, &slotLockCount);
    setSlot(cachesection::BreakLock, &slotBreakLock);
    setSlot(cachesection::Touch, &slotTouch);
    setSlot(cachesection::Age, &slotAge);
    setSlot(cachesection::Flush, &slotFlush);
    setSlot(cachesection::Purge, &slotPurge);
    setSlot(cachesection::OutputReport, &slotOutputReport);
    setSlot(cachesection::UpdateSize, &slotUpdateSize);
    setSlot(cachesection::LockMutex, &slotLockMutex);
    setSlot(cachesection::UnlockMutex, &slotUnlockMutex);
    setSlot(cachesection::AddEx, &slotAddEx);
}

}   // namespace

// ---------------------------------------------------------------------------------------------
// CacheItems

CacheItems::Item* CacheItems::resolve(CacheHandle handle) {
    const uint16_t index = indexOf(handle);
    if (!handle || (handle >> 32) || index >= items_.size()) return nullptr;
    Item& item = items_[index];
    return item.section && item.serial == static_cast<uint16_t>(handle >> 16) ? &item : nullptr;
}

CacheHandle CacheItems::handleOf(uint16_t index) const { return (static_cast<CacheHandle>(items_[index].serial) << 16) | index; }

void CacheItems::linkNewest(uint16_t index) {
    Item& item = items_[index];
    if (item.listed) return;
    item.listed = true;
    item.older = newest_;
    item.newer = kNoItem;
    (newest_ == kNoItem ? oldest_ : items_[newest_].newer) = index;
    newest_ = index;
}

void CacheItems::linkOldest(uint16_t index) {
    Item& item = items_[index];
    if (item.listed) return;
    item.listed = true;
    item.newer = oldest_;
    item.older = kNoItem;
    (oldest_ == kNoItem ? newest_ : items_[oldest_].older) = index;
    oldest_ = index;
}

void CacheItems::unlink(uint16_t index) {
    Item& item = items_[index];
    if (!item.listed) return;
    item.listed = false;
    (item.older == kNoItem ? oldest_ : items_[item.older].newer) = item.newer;
    (item.newer == kNoItem ? newest_ : items_[item.newer].older) = item.older;
    item.older = item.newer = kNoItem;
}

// The stock rule: the section's client is asked first (not for a silent removal), and an item it does not release
// stays where it is. While the whole cache is flushed, an aged item is reported as flushed.
bool CacheItems::discard(uint16_t index, int type) {
    const uint16_t serial = items_[index].serial;
    SectionObject& section = *items_[index].section;
    if (type != kDiscardNone && section.client) {
        if (type == kDiscardAged && flushing_) type = kDiscardFlushed;
        const CacheNotification notification = {type, section.name.c_str(), items_[index].clientId, items_[index].data, items_[index].size};
        if (!askClient(section.client, notification)) return false;
        // The client may have called back into the cache: the table may have grown, the item may already be gone.
        if (!items_[index].section || items_[index].serial != serial) return true;
    }
    Item& item = items_[index];
    section.status.bytes -= item.size;
    --section.status.items;
    totalBytes_ -= item.size;
    if (item.locks > 0) {
        section.status.bytesLocked -= item.size;
        --section.status.itemsLocked;
        ++section.frameUnlockCounter;
    }
    unlink(index);
    const CacheHandle handle = handleOf(index);
    const auto range = section.byClient.equal_range(item.clientId);
    for (auto entry = range.first; entry != range.second; ++entry) {
        if (entry->second != handle) continue;
        section.byClient.erase(entry);
        break;
    }
    item = Item{.serial = static_cast<uint16_t>(serial == 0xFFFF ? 1 : serial + 1)};
    free_.push_back(index);
    return true;
}

// Discards unlocked items from the least recently used on, of one section or of all, while `more(bytes freed, items
// freed)` asks for more. Returns the bytes freed.
template <class More>
unsigned CacheItems::discardOldest(const SectionObject* only, int type, More more) {
    unsigned freedBytes = 0, freedItems = 0;
    for (uint16_t index = oldest_; index != kNoItem && more(freedBytes, freedItems);) {
        const uint16_t next = items_[index].newer;
        if (!only || items_[index].section == only) {
            const unsigned size = items_[index].size;
            if (discard(index, type)) {
                freedBytes += size;
                ++freedItems;
            }
        }
        if (next != kNoItem && !items_[next].listed) break;   // a client's answer changed the list; the next call goes on
        index = next;
    }
    return freedBytes;
}

void CacheItems::makeRoom(unsigned bytes) {
    discardOldest(nullptr, kDiscardAged, [&](unsigned, unsigned) { return totalBytes_ + bytes > maxBytes_; });
}

bool CacheItems::add(SectionObject& section, CacheClientId clientId, const void* data, unsigned size, unsigned flags, CacheHandle* handle) {
    std::scoped_lock lock(mutex_);
    if ((section.options & kOptionValidate) && section.byClient.contains(clientId)) g64fs::report("Duplicate add to data cache\n");
    ensureCapacity(section, size);
    uint16_t index = kNoItem;
    if (!free_.empty()) {
        index = free_.back();
        free_.pop_back();
    } else if (items_.size() < kMaxItems) {
        index = static_cast<uint16_t>(items_.size());
        items_.emplace_back();
    } else {
        if (handle) *handle = 0;
        return false;
    }
    Item& item = items_[index];
    item.data = data;
    item.clientId = clientId;
    item.section = &section;
    item.size = size;
    linkNewest(index);
    section.status.bytes += size;
    ++section.status.items;
    totalBytes_ += size;
    const CacheHandle added = handleOf(index);
    section.byClient.emplace(clientId, added);
    if (handle) *handle = added;
    if (flags & kAddLocked) this->lock(added);
    frameLock(section, added);   // a thread that is frame locking holds what it adds, as in the stock AddEx
    return true;
}

CacheHandle CacheItems::find(SectionObject& section, CacheClientId clientId) {
    std::scoped_lock lock(mutex_);
    ++section.status.findRequests;
    const auto found = section.byClient.find(clientId);
    if (found == section.byClient.end()) return 0;
    ++section.status.findHits;
    return found->second;
}

int CacheItems::remove(CacheHandle handle, const void** data, unsigned* size, bool notify) {
    std::scoped_lock lock(mutex_);
    Item* item = resolve(handle);
    if (!item) return kRemoveNotFound;
    if (item->locks > 0) return kRemoveLocked;
    if (data) *data = item->data;
    if (size) *size = item->size;
    discard(indexOf(handle), notify ? kDiscardRemoved : kDiscardNone);
    return kRemoveOk;
}

bool CacheItems::present(CacheHandle handle) {
    std::scoped_lock lock(mutex_);
    return resolve(handle) != nullptr;
}

void* CacheItems::lock(CacheHandle handle) {
    std::scoped_lock lock(mutex_);
    Item* item = resolve(handle);
    if (!item) return nullptr;
    if (item->locks++ == 0) {
        unlink(indexOf(handle));
        item->section->status.bytesLocked += item->size;
        ++item->section->status.itemsLocked;
    }
    return const_cast<void*>(item->data);
}

int CacheItems::unlock(SectionObject& section, CacheHandle handle) {
    if (!handle) return 0;
    std::scoped_lock lock(mutex_);
    Item* item = resolve(handle);
    if (!item) {
        g64fs::report("%s: Attempted to unlock nonexistent cache entry @ 0x%llx\n", section.name.c_str(), static_cast<unsigned long long>(handle));
        return 0;
    }
    if (item->locks == 0) return 0;
    if (--item->locks > 0) return item->locks;
    SectionObject& owner = *item->section;
    owner.status.bytesLocked -= item->size;
    --owner.status.itemsLocked;
    ++owner.frameUnlockCounter;
    linkNewest(indexOf(handle));
    ensureCapacity(owner, 0);
    return 0;
}

int CacheItems::lockCount(CacheHandle handle) {
    std::scoped_lock lock(mutex_);
    const Item* item = resolve(handle);
    return item ? item->locks : 0;
}

int CacheItems::breakLock(CacheHandle handle) {
    std::scoped_lock lock(mutex_);
    Item* item = resolve(handle);
    if (!item || item->locks == 0) return 0;
    const int held = item->locks;
    item->locks = 0;
    item->section->status.bytesLocked -= item->size;
    --item->section->status.itemsLocked;
    ++item->section->frameUnlockCounter;
    linkNewest(indexOf(handle));
    return held;
}

void* CacheItems::get(SectionObject& section, CacheHandle handle, bool frameLock, bool touch) {
    if (!handle) return nullptr;
    if (frameLock && frameLocking(section)) return this->frameLock(section, handle);
    std::scoped_lock lock(mutex_);
    Item* item = resolve(handle);
    if (!item) return nullptr;
    if (touch && item->listed) {
        unlink(indexOf(handle));
        linkNewest(indexOf(handle));
    }
    return const_cast<void*>(item->data);
}

void CacheItems::touch(CacheHandle handle, bool mostRecent) {
    std::scoped_lock lock(mutex_);
    const Item* item = resolve(handle);
    if (!item || !item->listed) return;
    unlink(indexOf(handle));
    if (mostRecent) linkNewest(indexOf(handle));
    else linkOldest(indexOf(handle));
}

int CacheItems::beginFrameLocking(SectionObject& section) {
    if (FrameLocks* locks = frameLocksOf(section)) return ++locks->depth;
    t_frameLocks.push_back({section.id, 1, {}});
    return 1;
}

bool CacheItems::frameLocking(const SectionObject& section) { return frameLocksOf(section) != nullptr; }

void* CacheItems::frameLock(SectionObject& section, CacheHandle handle) {
    FrameLocks* locks = frameLocksOf(section);
    if (!locks) return nullptr;
    std::scoped_lock lock(mutex_);
    Item* item = resolve(handle);
    if (!item) return nullptr;
    const auto place = std::lower_bound(locks->held.begin(), locks->held.end(), handle);
    if (place == locks->held.end() || *place != handle) {
        locks->held.insert(place, handle);
        this->lock(handle);
    }
    return const_cast<void*>(item->data);
}

int CacheItems::endFrameLocking(SectionObject& section) {
    FrameLocks* locks = frameLocksOf(section);
    if (!locks) return 0;
    if (locks->depth > 1) return --locks->depth;
    const std::vector<CacheHandle> held = std::move(locks->held);
    t_frameLocks.erase(t_frameLocks.begin() + (locks - t_frameLocks.data()));
    std::scoped_lock lock(mutex_);
    for (CacheHandle handle : held)
        if (resolve(handle)) unlock(section, handle);   // an item flushed or removed with its locks broken is simply gone
    return 0;
}

// The section's own limits first, then the whole cache's (stock EnsureCapacity, 2.5). The stock section reports what
// it discards for its own limits as flushed, and what the whole cache discards as aged.
void CacheItems::ensureCapacity(SectionObject& section, unsigned bytes) {
    std::scoped_lock lock(mutex_);
    const DataCacheLimits limits = section.limits;
    if (limits.maxBytes != kNoLimit || limits.maxItems != kNoLimit) {
        const uint64_t wanted = static_cast<uint64_t>(section.status.bytes) + bytes;
        if (wanted > limits.maxBytes) purge(section, static_cast<unsigned>((std::min<uint64_t>)(wanted - limits.maxBytes, UINT_MAX)));
        if (section.status.items >= limits.maxItems) {
            const unsigned excess = section.status.items - limits.maxItems + 1;
            discardOldest(&section, kDiscardFlushed, [&](unsigned, unsigned freedItems) { return freedItems < excess; });
        }
    }
    makeRoom(bytes);
}

unsigned CacheItems::purge(SectionObject& section, unsigned bytes) {
    std::scoped_lock lock(mutex_);
    return discardOldest(&section, kDiscardFlushed, [&](unsigned freedBytes, unsigned) { return freedBytes < bytes; });
}

unsigned CacheItems::flush(SectionObject& section, bool unlockedOnly, bool notify) {
    std::scoped_lock lock(mutex_);
    unsigned freed = 0;
    for (size_t index = 0; index < items_.size(); ++index) {
        if (items_[index].section != &section || (unlockedOnly && items_[index].locks > 0)) continue;
        const unsigned size = items_[index].size;
        if (discard(static_cast<uint16_t>(index), notify ? kDiscardFlushed : kDiscardNone)) freed += size;
    }
    return freed;
}

void CacheItems::updateSize(CacheHandle handle, unsigned size) {
    std::scoped_lock lock(mutex_);
    Item* item = resolve(handle);
    if (!item || item->size == size) return;
    const uint16_t index = indexOf(handle);
    // Out of the purge's reach while room is made for a grown item, then the most recently used one (the stock cache
    // locks and unlocks the item around the change, which leaves it there too).
    const bool unlocked = item->listed;
    unlink(index);
    if (size > item->size) makeRoom(size - item->size);
    Item& current = items_[index];
    SectionObject& owner = *current.section;
    owner.status.bytes += size - current.size;
    totalBytes_ += static_cast<uint64_t>(size) - current.size;
    if (current.locks > 0) owner.status.bytesLocked += size - current.size;
    current.size = size;
    if (unlocked) linkNewest(index);
}

void CacheItems::setLimits(SectionObject& section, const DataCacheLimits& limits) {
    std::scoped_lock lock(mutex_);
    section.limits = limits;
}

void CacheItems::status(const SectionObject& section, DataCacheStatus* status, DataCacheLimits* limits) {
    std::scoped_lock lock(mutex_);
    if (status) *status = section.status;
    if (limits) *limits = section.limits;
}

void CacheItems::setMaxBytes(unsigned bytes) {
    std::scoped_lock lock(mutex_);
    maxBytes_ = bytes;
}

unsigned CacheItems::purgeOldest(unsigned bytes) {
    std::scoped_lock lock(mutex_);
    return discardOldest(nullptr, kDiscardAged, [&](unsigned freedBytes, unsigned) { return freedBytes < bytes; });
}

unsigned CacheItems::flushAll(bool unlockedOnly) {
    std::scoped_lock lock(mutex_);
    if (flushing_) return 0;
    flushing_ = true;
    unsigned freed = 0;
    for (size_t index = 0; index < items_.size(); ++index) {
        if (!items_[index].section || (unlockedOnly && items_[index].locks > 0)) continue;
        const unsigned size = items_[index].size;
        if (discard(static_cast<uint16_t>(index), kDiscardFlushed)) freed += size;
    }
    flushing_ = false;
    return freed;
}

void CacheItems::addTotals(DataCacheStatus& status) {
    std::scoped_lock lock(mutex_);
    status.bytes += static_cast<unsigned>((std::min<uint64_t>)(totalBytes_, UINT_MAX));
    for (const Item& item : items_) {
        if (!item.section) continue;
        ++status.items;
        if (item.locks == 0) continue;
        ++status.itemsLocked;
        status.bytesLocked += item.size;
    }
}

void CacheItems::clear() {
    std::scoped_lock lock(mutex_);
    items_.clear();
    free_.clear();
    oldest_ = newest_ = kNoItem;
    totalBytes_ = 0;
}

// ---------------------------------------------------------------------------------------------
// DataCache

DataCache& dataCache() {
    static DataCache cache;
    return cache;
}

SectionObject* DataCache::find(const char* name) {
    const auto found = name ? sections_.find(name) : sections_.end();
    return found == sections_.end() ? nullptr : found->second.get();
}

SectionObject* DataCache::add(const char* name, const DataCacheLimits& limits, void* client) {
    auto section = std::make_unique<SectionObject>();
    section->vtable = g_sectionVtable;
    section->name = name;
    section->limits = limits;
    section->client = client;
    section->id = nextSectionId_++;
    SectionObject* added = section.get();
    sections_[name] = std::move(section);
    return added;
}

void DataCache::init() {
    std::scoped_lock lock(items_.mutex());
    buildSectionVtable();
    totalLimits_ = {kDefaultMaxBytes, kNoLimit, 0, 0};
    items_.setMaxBytes(totalLimits_.maxBytes);
    const DataCacheLimits unlimited = {kNoLimit, kNoLimit, 0, 0};
    for (const char* name : {"ModelData", "ModelMesh", "AnimBlock"}) add(name, unlimited, nullptr);
}

void DataCache::shutdown() {
    std::scoped_lock lock(items_.mutex());
    items_.clear();
    sections_.clear();
}

void DataCache::setSize(int bytes) {
    totalLimits_.maxBytes = bytes > 0 ? static_cast<unsigned>(bytes) : 0u;
    items_.setMaxBytes(totalLimits_.maxBytes);
}

void DataCache::setSectionLimits(const char* name, const DataCacheLimits* limits) {
    std::scoped_lock lock(items_.mutex());
    SectionObject* section = find(name);
    if (!section) {
        g64fs::report("Cannot find requested cache section \"%s\"\n", name ? name : "");
        return;
    }
    if (limits) section->limits = *limits;
}

void DataCache::getStatus(DataCacheStatus* status, DataCacheLimits* limits) {
    if (limits) *limits = totalLimits_;
    if (!status) return;
    const MdlCache& models = modelCache();
    *status = {};
    status->bytes = static_cast<unsigned>(models.bytesInUse(DataType::StudioHdr) + models.bytesInUse(DataType::StudioHwData) + models.bytesInUse(DataType::AnimBlock));
    items_.addTotals(*status);
}

void* DataCache::addSection(void* client, const char* name, const DataCacheLimits* limits, bool) {
    if (!name) return nullptr;
    std::scoped_lock lock(items_.mutex());
    if (SectionObject* existing = find(name)) return existing;
    return add(name, limits ? *limits : DataCacheLimits{kNoLimit, kNoLimit, 0, 0}, client);
}

// What the section still holds goes first, locked or not, and its client is told (as the stock cache flushes a
// section it removes).
void DataCache::removeSection(const char* name, bool) {
    std::scoped_lock lock(items_.mutex());
    SectionObject* section = find(name);
    if (!section) return;
    items_.flush(*section, false, true);
    items_.flush(*section, false, false);   // what a client would not release cannot outlive its section
    sections_.erase(name);
}

void* DataCache::findSection(const char* name) {
    std::scoped_lock lock(items_.mutex());
    return find(name);
}

// Model data is evicted by the model cache's own rules (docs 3.6), not on request: only the added sections give way.
unsigned DataCache::purge(unsigned bytes) { return items_.purgeOldest(bytes); }
unsigned DataCache::flush(bool unlockedOnly, bool) { return items_.flushAll(unlockedOnly); }

void DataCache::outputReport(int, const char* section) {
    const MdlCache& models = modelCache();
    g64fs::report("datacache %s: ModelData %zu bytes, ModelMesh %zu bytes, AnimBlock %zu bytes\n", section ? section : "all",
                  models.bytesInUse(DataType::StudioHdr), models.bytesInUse(DataType::StudioHwData), models.bytesInUse(DataType::AnimBlock));
    std::scoped_lock lock(items_.mutex());
    for (const auto& [name, object] : sections_) {
        if ((section && name != section) || !object->client) continue;
        g64fs::report("datacache %s: %u items, %u bytes; %u items, %u bytes locked\n", name.c_str(), object->status.items, object->status.bytes,
                      object->status.itemsLocked, object->status.bytesLocked);
    }
}

}   // namespace g64dc
