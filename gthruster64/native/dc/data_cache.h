// VDataCache003: the sections the model cache reports through (docs/datacache-rewrite.md 3.6).
//
// The three sections the stock cache registers, ModelData, ModelMesh and AnimBlock, are served from the model
// cache's own byte accounting. Sections other modules add are kept with their limits; nothing is ever cached in
// them, because no module of the game adds one.
#pragma once
#include "gmod/imdlcache_gmod.h"

#include <map>
#include <memory>
#include <string>

namespace g64dc {

struct SectionObject {
    void** vtable;
    std::string name;
    DataCacheLimits limits;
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

private:
    SectionObject* find(const char* name);
    void add(const char* name, const DataCacheLimits& limits);

    DataCacheLimits totalLimits_ = {};
    std::map<std::string, std::unique_ptr<SectionObject>> sections_;
};

DataCache& dataCache();

}   // namespace g64dc
