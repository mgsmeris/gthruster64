// The file system itself, free of the binary interface: search paths, opening, listing and the
// buffer helpers. exports.cpp adapts it to the 144-slot object the game expects, async.h adds the
// asynchronous reads on top of locate() and openAt().
#pragma once
#include "abi.h"
#include "file.h"
#include "search_paths.h"

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace g64fs {

// Where a name was found.
struct Location {
    SearchPathPtr searchPath;        // null for an absolute path
    PackEntryId packEntry = kNoPackEntry;   // set for a pack file
    bool isPackFile() const { return packEntry != kNoPackEntry; }
    std::string osPath;              // set for a loose file
    uint64_t size = 0;
    PathType type = kPathNormal;
};

class FileSystem {
public:
    SearchPaths& searchPaths() { return paths_; }

    // `pathId` null looks in every path that is not request-only. The name may be absolute.
    bool locateFile(std::string_view name, const char* pathId, PathFilter filter, Location& out) const;
    // `looseOsPath` receives the OS path of a directory found in a loose search path.
    bool locateDirectory(std::string_view name, const char* pathId, std::string* looseOsPath = nullptr) const;

    std::unique_ptr<FileObject> open(const char* name, const char* mode, const char* pathId) const;
    std::unique_ptr<FileObject> openAt(const Location& location, std::string name, bool text) const;

    // The full path of a found file, as RelativePathToFullPath returns it.
    bool relativeToFullPath(std::string_view name, const char* pathId, PathFilter filter, std::string& fullPath, PathType& type) const;
    // `relativePath` is the input when the path is not under a search path.
    bool fullToRelativePath(std::string_view fullPath, const char* pathId, std::string& relativePath) const;

    // Directory listing. The handle stays valid until findClose.
    const char* findFirst(std::string_view wildcard, const char* pathId, FindHandle& handle);
    const char* findNext(FindHandle handle);
    bool findIsDirectory(FindHandle handle);
    void findClose(FindHandle handle);

    // CUtlBuffer transfer, see abi.h.
    bool readIntoBuffer(FileObject& file, UtlBuffer& buffer, int maxBytes, AllocFunc alloc) const;
    bool readFileToBuffer(const char* name, const char* pathId, UtlBuffer& buffer, int maxBytes, int startingByte, AllocFunc alloc) const;
    bool writeBufferToFile(const char* name, const char* pathId, const UtlBuffer& buffer) const;

private:
    struct FindEntry {
        std::string name;
        bool directory;
    };
    struct FindState {
        std::vector<FindEntry> entries;
        size_t next = 0;   // index of the entry the following findNext returns
    };

    std::string writePathFor(std::string_view name, const char* pathId) const;
    void collectLoose(const SearchPath& entry, std::string_view directory, std::string_view pattern, std::vector<FindEntry>& out) const;

    SearchPaths paths_;
    std::mutex findMutex_;
    std::unordered_map<FindHandle, FindState> finds_;
    FindHandle nextFindHandle_ = 1;
};

}   // namespace g64fs
