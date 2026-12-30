// The file system itself, free of the binary interface: search paths, opening, listing and the
// buffer helpers. exports.cpp adapts it to the 144-slot object the game expects, async.h adds the
// asynchronous reads on top of locate() and openAt().
#pragma once
#include "abi.h"
#include "file.h"
#include "memory_files.h"
#include "name_table.h"
#include "search_paths.h"

#include <memory>
#include <optional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace g64fs {

// The last write time of a file as a FILETIME value.
inline uint64_t fileTimeOf(const WIN32_FILE_ATTRIBUTE_DATA& data) {
    return (uint64_t{data.ftLastWriteTime.dwHighDateTime} << 32) | data.ftLastWriteTime.dwLowDateTime;
}

// Where a name was found.
struct Location {
    SearchPathPtr searchPath;        // null for an absolute path
    PackEntryId packEntry = kNoPackEntry;   // set for a pack file
    bool isPackFile() const { return packEntry != kNoPackEntry; }
    std::string osPath;              // set for a loose file
    uint64_t size = 0;
    uint64_t modified = 0;           // last write, as a FILETIME; zero for a pack file (see FileSystem::fileTime)
    PathType type = kPathNormal;
};

class FileSystem {
public:
    SearchPaths& searchPaths() { return paths_; }

    // `pathId` null looks in every path that is not request-only. The name may be absolute.
    bool locateFile(std::string_view name, const char* pathId, PathFilter filter, Location& out) const;
    // `looseOsPath` receives the OS path of a directory found in a loose search path.
    bool locateDirectory(std::string_view name, const char* pathId) const;
    // The first file or folder on disk of that name, as the stock DLL's path and time queries find it, its path spelled as the name is.
    bool locateLoose(std::string_view name, const char* pathId, std::string& osPath) const;

    std::unique_ptr<FileObject> open(const char* name, const char* mode, const char* pathId) const;
    std::unique_ptr<FileObject> openAt(const Location& location, std::string name, bool text, ReadSharing sharing) const;

    // The full path of a found file, as RelativePathToFullPath returns it.
    bool relativeToFullPath(std::string_view name, const char* pathId, PathFilter filter, std::string& fullPath, PathType& type) const;
    // `relativePath` is the input when the path is not under a search path.
    bool fullToRelativePath(std::string_view fullPath, const char* pathId, std::string& relativePath) const;

    // Directory listing. The handle stays valid until findClose.
    const char* findFirst(std::string_view wildcard, const char* pathId, FindHandle& handle);
    const char* findNext(FindHandle handle);
    bool findIsDirectory(FindHandle handle);
    void findClose(FindHandle handle);

    // Opens for reading and also reports where the file was found (the full path, as RelativePathToFullPath returns it).
    std::unique_ptr<FileObject> openResolved(const char* name, const char* mode, const char* pathId, std::string& resolvedPath) const;

    // File management. A name may start with "//pathid/", which replaces `pathId`. Relative names are made under the write
    // path of the path ID and may not step out of it with "..".
    bool removeFile(std::string_view name, const char* pathId) const;
    bool renameFile(std::string_view from, std::string_view to, const char* pathId) const;
    void createDirHierarchy(std::string_view path, const char* pathId) const;
    // The OS path a write to `name` goes to; empty when the path ID has no loose search path or the name is not allowed.
    std::string writeTargetFor(std::string_view name, const char* pathId) const;
    // Seconds since 1970 of the last write of the file or directory; false when there is none.
    bool fileTime(std::string_view name, const char* pathId, int64_t& seconds) const;
    bool isFileWritable(std::string_view name, const char* pathId) const;
    bool setFileWritable(std::string_view name, bool writable, const char* pathId) const;
    // The search paths of `pathId` (null: all) joined with ';': loose directories in lower case with a trailing backslash, packs as
    // mounted; map packs only on request. Returns the length of the text.
    size_t searchPathList(const char* pathId, bool includePacks, std::string& out) const;
    // The path as the engine's own opens see it: backslashes and lower case; an absolute path under the base path keeps its base.
    std::string fixUpPath(std::string_view path) const;
    // The module a LoadModule call finds: `name` under each loose path of `pathId` ("EXECUTABLE_PATH" when null), else `name` alone.
    HMODULE loadModule(const char* name, const char* pathId) const;

    // The length of the memory file registered under `name`, when the path ID allows one (none or GAME): -1 is a file
    // known not to exist, which hides the file on disk. Empty when no memory file has the name.
    std::optional<int> memoryFileLength(std::string_view name, const char* pathId) const;

    MemoryFiles& memoryFiles() { return memoryFiles_; }
    NameTable& names() { return names_; }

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

    void collectLoose(const SearchPath& entry, std::string_view directory, std::string_view pattern, std::vector<FindEntry>& out) const;
    static void collectPacked(const Pack& pack, std::string_view directory, std::string_view pattern, bool endsInSlash, std::vector<FindEntry>& out);
    // Where the stock path query finds a file an addon also holds: the stock DLL keeps the addons in one layer it asks only after the
    // first loose search path lacks the file, so a pack ahead of that path, or that path itself, wins over the addon.
    bool locateAheadOfAddons(std::string_view name, const char* pathId, PathFilter filter, Location& out) const;

    SearchPaths paths_;
    MemoryFiles memoryFiles_;
    NameTable names_;
    std::mutex findMutex_;
    std::unordered_map<FindHandle, FindState> finds_;
    FindHandle nextFindHandle_ = 1;
};

}   // namespace g64fs
