// Ours: the service of this file system that reads named files ahead for a loader that will ask for them soon. CreateInterface
// and QueryInterface hand it out under kFilesAheadName.
#pragma once
#include <cstdint>

namespace g64fs {

constexpr const char* kFilesAheadName = "G64FilesAhead001";

// One file a loader will open for reading, by the name and path ID it will use. When that file does not exist the second name is
// read ahead instead; it is null when there is none. The strings are copied.
struct FileWant {
    const char* name;
    const char* pathId;
    const char* elseName;
    const char* elsePathId;
};

struct FilesAheadStats {
    uint32_t wanted;       // names given, each counted once
    uint32_t read;         // files read into memory
    uint32_t used;         // of these, handed to an open
    uint32_t changed;      // held, but no longer the file on disk when it was asked for
    uint32_t missing;      // no loose file of either name
    uint32_t askedFirst;   // opened by the game before a thread got to it
    uint32_t threads;
    uint64_t bytes;        // read into memory
    double usedMs;         // time the used files took to open and read, added up
    double waitedMs;       // time opens waited for a file that was just being read
    double spanMs;         // from the start to the last file read
};

struct FilesAhead {
    uint32_t size;   // sizeof(FilesAhead) of the DLL that filled it
    // Starts reading `count` files in their order and returns at once. A batch that still runs is ended first.
    void (*begin)(const FileWant* wants, uint32_t count);
    // Drops what was not used and stops reading. False when no batch was begun.
    bool (*end)(FilesAheadStats* stats);
};

}   // namespace g64fs
