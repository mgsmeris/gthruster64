#include "data_cache.h"

#include "mdl_cache.h"
#include "../fs/report.h"

#include <climits>
#include <cstring>

namespace g64dc {
namespace {

constexpr int kSectionSlotCount = 34;   // CDataCacheSection (docs/gmod-datacache.md 2.1)
constexpr int kFrameUnlockCounterSlot = 19;
constexpr unsigned kDefaultMaxBytes = 64u << 20;
constexpr unsigned kNoLimit = UINT_MAX;

int g_sectionFrameCounter;
void* g_sectionVtable[kSectionSlotCount];

int64_t sectionStub(void*) { return 0; }
int* sectionFrameCounter(void*) { return &g_sectionFrameCounter; }

void buildSectionVtable() {
    for (void*& slot : g_sectionVtable) slot = reinterpret_cast<void*>(&sectionStub);
    g_sectionVtable[kFrameUnlockCounterSlot] = reinterpret_cast<void*>(&sectionFrameCounter);
}

}   // namespace

DataCache& dataCache() {
    static DataCache cache;
    return cache;
}

SectionObject* DataCache::find(const char* name) {
    const auto found = name ? sections_.find(name) : sections_.end();
    return found == sections_.end() ? nullptr : found->second.get();
}

void DataCache::add(const char* name, const DataCacheLimits& limits) {
    auto section = std::make_unique<SectionObject>();
    section->vtable = g_sectionVtable;
    section->name = name;
    section->limits = limits;
    sections_[name] = std::move(section);
}

void DataCache::init() {
    buildSectionVtable();
    totalLimits_ = {kDefaultMaxBytes, kNoLimit, 0, 0};
    const DataCacheLimits unlimited = {kNoLimit, kNoLimit, 0, 0};
    for (const char* name : {"ModelData", "ModelMesh", "AnimBlock"}) add(name, unlimited);
}

void DataCache::shutdown() { sections_.clear(); }

void DataCache::setSize(int bytes) { totalLimits_.maxBytes = bytes > 0 ? static_cast<unsigned>(bytes) : 0u; }

void DataCache::setSectionLimits(const char* name, const DataCacheLimits* limits) {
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
}

void* DataCache::addSection(void*, const char* name, const DataCacheLimits* limits, bool) {
    if (!name) return nullptr;
    if (SectionObject* existing = find(name)) return existing;
    add(name, limits ? *limits : DataCacheLimits{kNoLimit, kNoLimit, 0, 0});
    return find(name);
}

void DataCache::removeSection(const char* name, bool) {
    if (name) sections_.erase(name);
}

void* DataCache::findSection(const char* name) { return find(name); }

// Model data is evicted by the model cache's own rules (docs 3.6), not on request: nothing is freed here.
unsigned DataCache::purge(unsigned) { return 0; }
unsigned DataCache::flush(bool, bool) { return 0; }

void DataCache::outputReport(int, const char* section) {
    const MdlCache& models = modelCache();
    g64fs::report("datacache %s: ModelData %zu bytes, ModelMesh %zu bytes, AnimBlock %zu bytes\n", section ? section : "all",
                  models.bytesInUse(DataType::StudioHdr), models.bytesInUse(DataType::StudioHwData), models.bytesInUse(DataType::AnimBlock));
}

}   // namespace g64dc
