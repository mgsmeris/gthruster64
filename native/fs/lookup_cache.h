// Ours: the switch and the counters of the lookup cache of this file system (dir_cache.h). CreateInterface and QueryInterface
// hand the table out under kLookupCacheName.
#pragma once
#include <cstdint>

namespace g64fs {

constexpr const char* kLookupCacheName = "G64LookupCache001";

// One lookup of a name asks every loose search path in turn; the counts are per search path asked.
struct LookupCacheStats {
    uint64_t answered;      // "not there", from memory after one query of the folder's stamps
    uint64_t asked;         // left to Windows: the name is in the folder, or the folder cannot be answered for
    uint64_t folderReads;   // times the names of a folder were read
    uint32_t folders;       // folders kept open now
    uint32_t paths;         // folder paths known now, those that do not exist included
};

struct LookupCache {
    uint32_t size;   // sizeof(LookupCache) of the DLL that filled it
    // The cache is on when the DLL is loaded. Turning it off closes every folder; lookups then ask Windows for each search path.
    void (*setEnabled)(bool enabled);
    void (*stats)(LookupCacheStats* stats);
};

}   // namespace g64fs
