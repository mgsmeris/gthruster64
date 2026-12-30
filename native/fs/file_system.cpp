#include "file_system.h"

#include "dir_cache.h"
#include "path.h"
#include "report.h"

#include <algorithm>
#include <cstring>
#include <unordered_set>

namespace g64fs {
namespace {

constexpr const char* kDefaultWritePathId = "default_write_path";
constexpr const char* kGamePathId = "GAME";

struct OpenMode {
    bool valid = false;
    bool write = false;
    bool append = false;
    bool text = true;   // the CRT's default when the mode names neither 't' nor 'b'
    ReadSharing sharing = ReadSharing::Writers;
};

// Accepts the modes the engine uses: r, rb, rt, w, wb, wt, a, ab, at. Update modes ('+') are not supported.
OpenMode parseOpenMode(const char* mode) {
    OpenMode parsed;
    if (!mode) return parsed;
    switch (mode[0]) {
    case 'r': break;
    case 'w': parsed.write = true; break;
    case 'a': parsed.write = parsed.append = true; break;
    default: return parsed;
    }
    for (const char* c = mode + 1; *c; ++c) {
        if (*c == 'b') parsed.text = false;
        else if (*c == 't') parsed.text = true;
        else return parsed;
    }
    parsed.valid = true;
    // The stock DLL compares the whole mode with "rb" (28CD7): "rbb" or "rtb" read the same bytes but open through fopen.
    if (std::strcmp(mode, "rb") == 0) parsed.sharing = ReadSharing::ReadersFirst;
    return parsed;
}

bool queryAttributes(const std::string& osPath, WIN32_FILE_ATTRIBUTE_DATA& data) {
    return GetFileAttributesExA(osPath.c_str(), GetFileExInfoStandard, &data) != FALSE;
}

uint64_t fileSizeOf(const WIN32_FILE_ATTRIBUTE_DATA& data) {
    return (uint64_t{data.nFileSizeHigh} << 32) | data.nFileSizeLow;
}

// The lookup key of a relative name: normalized and lower case. Loose paths use it too: the file system
// ignores case, and the stock DLL returns the full path of a relative name in lower case anyway.
std::string lookupKey(std::string_view name) {
    std::string key;
    normalizeRelativeName(name, key);
    makeLowerAscii(key);
    return key;
}

// `root` + '\' + `key` with backslashes, into a buffer that is reused across the search paths of one lookup.
void composeLoosePath(const std::string& root, const std::string& key, std::string& out) {
    out.assign(root);
    out.push_back('\\');
    const size_t start = out.size();
    out.append(key);
    std::replace(out.begin() + static_cast<ptrdiff_t>(start), out.end(), '/', '\\');
}

// Makes room for `bytes` more at the put position, growing through the buffer's own overflow function.
bool reserveForPut(UtlBuffer& buffer, int bytes) {
    if (buffer.capacityFromPut() >= bytes) return true;
    return buffer.putOverflow(&buffer, bytes) && buffer.capacityFromPut() >= bytes;
}

// CUtlBuffer::AddNullTerminator (stock 64A00): keeps a zero after the data for text buffers.
void addNullTerminator(UtlBuffer& buffer) {
    if (buffer.put <= buffer.maxPut) return;
    const bool writable = (buffer.flags & UtlBuffer::kReadOnly) == 0 && (buffer.error & UtlBuffer::kPutOverflow) == 0;
    if (writable) {
        const int needed = buffer.put - buffer.offset + 1;
        const bool fits = buffer.put >= buffer.offset && buffer.allocationCount >= needed;
        if (needed < 0 || (!fits && !buffer.putOverflow(&buffer, 1)))
            buffer.error |= UtlBuffer::kPutOverflow;
        else if (buffer.put >= buffer.offset)
            buffer.memory[buffer.put - buffer.offset] = 0;
    }
    buffer.maxPut = buffer.put;
}

// CUtlBuffer::SeekPut(SEEK_HEAD, newPut) (stock 65AB0): tells the buffer first, so a buffer that
// streams its contents elsewhere sees the position change.
void seekPutTo(UtlBuffer& buffer, int newPut) {
    buffer.putOverflow(&buffer, -newPut - 1);
    buffer.put = newPut;
    addNullTerminator(buffer);
}

// CUtlBuffer::SetExternalBuffer (stock 65B40) for memory the file system's caller allocated.
void attachExternalMemory(UtlBuffer& buffer, void* memory, int size, unsigned char flags) {
    buffer.memory = static_cast<unsigned char*>(memory);
    buffer.allocationCount = size;
    buffer.growSize = -1;
    buffer.get = 0;
    buffer.tabCount = 0;
    buffer.error = 0;
    buffer.offset = 0;
    buffer.flags = flags;
    buffer.put = 0;
    buffer.maxPut = -1;
    addNullTerminator(buffer);
}

}   // namespace

bool FileSystem::locateFile(std::string_view name, const char* pathId, PathFilter filter, Location& out) const {
    const PathIdChoice choice = choosePathId(name, pathId);
    name = choice.name;
    pathId = choice.pathId();
    if (!name.empty() && isSlash(name.back())) return false;   // names a folder
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    if (isRootedPath(name)) {
        std::string osPath = toOsSeparators(name);
        if (!queryAttributes(osPath, attributes) || (attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
        out = Location{};
        out.osPath = std::move(osPath);
        out.size = fileSizeOf(attributes);
        out.modified = fileTimeOf(attributes);
        return true;
    }

    // The stock DLL does not count a VPK as a pack here: it is not culled by FILTER_CULLPACK and its
    // files are PATH_IS_NORMAL. FILTER_CULLNONPACK skips it too. Only the zip of a map counts as a pack.
    const std::string key = lookupKey(name);
    if (key.empty()) return false;
    const bool dotted = hasDotComponent(name);
    std::string osPath;
    const std::shared_ptr<const SearchPathSet> set = paths_.snapshot();
    for (const SearchPathPtr& entry : set->paths) {
        if (!SearchPaths::takesPart(*set, *entry, pathId)) continue;
        if ((filter == kFilterCullPack && entry->isMapPack()) || (filter == kFilterCullNonPack && !entry->isMapPack())) continue;
        if (entry->isPack()) {
            if (dotted && entry->pack->kind() == PackKind::Vpk) continue;
            const PackEntryId found = entry->pack->find(key);
            if (found != kNoPackEntry) {
                out = Location{};
                out.searchPath = entry;
                out.packEntry = found;
                out.size = entry->pack->entrySize(found);
                out.type = entry->isMapPack() ? kPathMapPackFile : kPathNormal;
                return true;
            }
        } else if (key.back() != '.' && key.back() != ' ' &&   // Windows would drop these; the stock DLL finds no such file
                   !DirCache::instance().knownAbsent(entry->root, key)) {
            composeLoosePath(entry->root, key, osPath);
            if (queryAttributes(osPath, attributes) && !(attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                out = Location{};
                out.searchPath = entry;
                out.osPath = std::move(osPath);
                out.size = fileSizeOf(attributes);
                out.modified = fileTimeOf(attributes);
                return true;
            }
        }
    }
    return false;
}

bool FileSystem::locateAheadOfAddons(std::string_view name, const char* pathId, PathFilter filter, Location& out) const {
    const PathIdChoice choice = choosePathId(name, pathId);
    pathId = choice.pathId();
    const std::string key = lookupKey(choice.name);
    if (key.empty()) return false;
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    std::string osPath;
    const std::shared_ptr<const SearchPathSet> set = paths_.snapshot();
    for (const SearchPathPtr& entry : set->paths) {
        if (!SearchPaths::takesPart(*set, *entry, pathId)) continue;
        if ((filter == kFilterCullPack && entry->isMapPack()) || (filter == kFilterCullNonPack && !entry->isMapPack())) continue;
        if (entry->isPack()) {
            if (entry->pack->kind() == PackKind::Gma) continue;
            const PackEntryId found = entry->pack->find(key);
            if (found == kNoPackEntry) continue;
            out = Location{};
            out.searchPath = entry;
            out.packEntry = found;
            out.size = entry->pack->entrySize(found);
            out.type = entry->isMapPack() ? kPathMapPackFile : kPathNormal;
            return true;
        }
        if (DirCache::instance().knownAbsent(entry->root, key)) return false;
        composeLoosePath(entry->root, key, osPath);
        if (!queryAttributes(osPath, attributes) || (attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
        out = Location{};
        out.searchPath = entry;
        out.osPath = std::move(osPath);
        out.size = fileSizeOf(attributes);
        out.modified = fileTimeOf(attributes);
        return true;
    }
    return false;
}

bool FileSystem::locateDirectory(std::string_view name, const char* pathId) const {
    const PathIdChoice choice = choosePathId(name, pathId);
    name = choice.name;
    pathId = choice.pathId();
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    if (isRootedPath(name)) {
        std::string osPath = toOsSeparators(name);
        return queryAttributes(osPath, attributes) && (attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    }

    const std::string key = lookupKey(name);
    const bool dotted = hasDotComponent(name);
    std::string osPath;
    const std::shared_ptr<const SearchPathSet> set = paths_.snapshot();
    for (const SearchPathPtr& entry : set->paths) {
        if (!SearchPaths::takesPart(*set, *entry, pathId)) continue;
        if (entry->isPack()) {
            // The stock DLL does not know the directories of a map pack.
            if (entry->pack->kind() == PackKind::MapPack || (dotted && entry->pack->kind() == PackKind::Vpk)) continue;
            // The empty name is the root of the search path itself.
            if (key.empty() || entry->pack->isDirectory(key)) return true;
        } else if (key.empty()) {
            return true;
        } else if (!DirCache::instance().knownAbsent(entry->root, key)) {
            composeLoosePath(entry->root, key, osPath);
            if (queryAttributes(osPath, attributes) && (attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return true;
        }
    }
    return false;
}

bool FileSystem::locateLoose(std::string_view name, const char* pathId, std::string& osPath) const {
    const PathIdChoice choice = choosePathId(name, pathId);
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    if (isRootedPath(choice.name)) {
        osPath = toOsSeparators(choice.name);
        return queryAttributes(osPath, attributes);
    }
    const std::shared_ptr<const SearchPathSet> set = paths_.snapshot();
    for (const SearchPathPtr& entry : set->paths) {
        if (entry->isPack() || !SearchPaths::takesPart(*set, *entry, choice.pathId())) continue;
        osPath = entry->root + '\\' + osSpelling(choice.name);
        if (queryAttributes(osPath, attributes)) return true;
    }
    return false;
}

std::string FileSystem::writeTargetFor(std::string_view name, const char* pathId) const {
    if (isAbsolutePath(name)) return toOsSeparators(name);
    std::string relative;
    normalizeRelativeName(name, relative);
    if (relative.empty() || escapesDirectory(relative)) return std::string();
    const std::string requestedId = toLowerAscii(pathId ? pathId : kDefaultWritePathId);
    const std::shared_ptr<const SearchPathSet> set = paths_.snapshot();
    const SearchPath* firstLoose = nullptr;
    for (const SearchPathPtr& entry : set->paths) {
        if (entry->isPack()) continue;
        if (entry->pathId == requestedId) return entry->root + '\\' + toOsSeparators(relative);
        if (!firstLoose) firstLoose = entry.get();
    }
    // Without a path ID the first directory is the write path, as it is for the SDK's file system.
    if (!pathId && firstLoose) return firstLoose->root + '\\' + toOsSeparators(relative);
    return std::string();
}

std::unique_ptr<FileObject> FileSystem::openAt(const Location& location, std::string name, bool text, ReadSharing sharing) const {
    if (location.isPackFile()) return FileReader::openPackEntry(location.searchPath->pack, location.packEntry, std::move(name), text);
    return FileReader::openLoose(location.osPath, std::move(name), text, sharing);
}

std::optional<int> FileSystem::memoryFileLength(std::string_view name, const char* pathId) const {
    if (memoryFiles_.empty() || (pathId && !equalsNoCase(pathId, kGamePathId))) return std::nullopt;
    MemoryFileBacking* const backing = memoryFiles_.acquire(fixUpPath(name));
    if (!backing) return std::nullopt;
    const int length = backing->length;
    releaseBacking(backing);
    return length;
}

std::unique_ptr<FileObject> FileSystem::open(const char* name, const char* mode, const char* pathId) const {
    const OpenMode parsed = parseOpenMode(mode);
    if (!name || !parsed.valid) return nullptr;
    const PathIdChoice choice = choosePathId(name, pathId);
    const std::string_view bare = choice.name;
    pathId = choice.pathId();

    if (parsed.write) {
        const std::string osPath = writeTargetFor(bare, pathId);
        if (osPath.empty()) return nullptr;
        return FileWriter::open(osPath, std::string(bare), parsed.append ? WriteMode::Append : WriteMode::Truncate, parsed.text);
    }
    if (!memoryFiles_.empty() && (!pathId || equalsNoCase(pathId, kGamePathId))) {
        if (MemoryFileBacking* const backing = memoryFiles_.acquire(fixUpPath(bare))) {
            if (backing->length >= 0) return std::make_unique<MemoryFileReader>(std::string(bare), backing);
            releaseBacking(backing);   // a file known not to exist: no search
            return nullptr;
        }
    }
    Location location;
    if (!locateFile(bare, pathId, kFilterNone, location)) return nullptr;
    if (!location.isPackFile())
        if (std::shared_ptr<const FileContent> content = HeldFiles::instance().take(bare, pathId, location))
            return FileReader::openHeld(std::move(content), std::string(bare), parsed.text);
    return openAt(location, std::string(bare), parsed.text, parsed.sharing);
}

std::unique_ptr<FileObject> FileSystem::openResolved(const char* name, const char* mode, const char* pathId, std::string& resolvedPath) const {
    resolvedPath.clear();
    const OpenMode parsed = parseOpenMode(mode);
    if (!name || !parsed.valid) return nullptr;
    if (parsed.write) return open(name, mode, pathId);
    Location location;
    PathType type;
    if (!locateFile(name, pathId, kFilterNone, location) || !relativeToFullPath(name, pathId, kFilterNone, resolvedPath, type)) return nullptr;
    return openAt(location, name, parsed.text, parsed.sharing);
}

namespace {

// The path of a pack as the stock DLL shows it in a full path: "x_dir.vpk" is "x.vpk".
std::string packDisplayPath(const std::string& root) {
    constexpr std::string_view kDirSuffix = "_dir.vpk";
    if (root.size() >= kDirSuffix.size() && endsWithNoCase(root, kDirSuffix)) return root.substr(0, root.size() - kDirSuffix.size()) + ".vpk";
    return root;
}

}   // namespace

bool FileSystem::relativeToFullPath(std::string_view name, const char* pathId, PathFilter filter, std::string& fullPath, PathType& type) const {
    type = kPathNormal;
    Location location;
    if (locateFile(name, pathId, filter, location)) {
        // Stock RelativePathToFullPath (21B80) asks its addon layer (4EB30) only after the loose search of a path fails: a font or
        // other file an addon shadows resolves to the copy on disk, which AddFontResourceEx and the other path users can open.
        if (location.isPackFile() && location.searchPath->pack->kind() == PackKind::Gma) {
            Location ahead;
            if (locateAheadOfAddons(name, pathId, filter, ahead)) location = std::move(ahead);
        }
        type = location.type;
        if (location.isPackFile()) {
            const SearchPath& source = *location.searchPath;
            const std::string packPath = source.pack->kind() == PackKind::Vpk ? packDisplayPath(source.root) : source.root;
            // A file of a VPK or an addon is named as the pack has it, any other as it was asked for.
            fullPath = packPath + '\\' + (source.isMapPack() ? osSpelling(choosePathId(name, pathId).name) : toOsSeparators(source.pack->entryPath(location.packEntry)));
            // A map pack file has its whole path in lower case, like a loose file.
            if (source.isMapPack()) fullPath = toLowerAscii(fullPath);
            return true;
        }
        fullPath = location.searchPath ? location.searchPath->root + '\\' + osSpelling(choosePathId(name, pathId).name) : std::move(location.osPath);
    } else if (filter == kFilterCullNonPack || !locateLoose(name, pathId, fullPath)) {
        return false;
    }
    // The stock DLL returns the path of a loose file or directory in lower case.
    if (!isAbsolutePath(name)) fullPath = toLowerAscii(fullPath);
    return true;
}

bool FileSystem::fullToRelativePath(std::string_view fullPath, const char* pathId, std::string& relativePath) const {
    // On failure the stock DLL leaves the path it was given in the output.
    relativePath.assign(fullPath);
    if (!isAbsolutePath(fullPath)) return false;
    std::string full(fullPath);
    for (char& c : full)
        if (c == '/') c = '\\';
    const std::shared_ptr<const SearchPathSet> set = paths_.snapshot();
    for (const SearchPathPtr& entry : set->paths) {
        if (entry->isPack() || !SearchPaths::takesPart(*set, *entry, pathId)) continue;
        const std::string& root = entry->root;
        if (full.size() > root.size() && full[root.size()] == '\\' && _strnicmp(full.c_str(), root.c_str(), root.size()) == 0) {
            relativePath = toLowerAscii(std::string_view(full).substr(root.size() + 1));
            return true;
        }
    }
    return false;
}

void FileSystem::collectLoose(const SearchPath& entry, std::string_view directory, std::string_view pattern, std::vector<FindEntry>& out) const {
    std::string search = entry.root;
    if (!directory.empty()) search += '\\' + toOsSeparators(directory);
    search += '\\';
    search.append(pattern);
    WIN32_FIND_DATAA data;
    const HANDLE find = FindFirstFileExA(search.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        out.push_back({data.cFileName, (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
    } while (FindNextFileA(find, &data));
    FindClose(find);
}

// Each kind of pack matches as the stock DLL does (compared call by call, except for addons, which it does not mount outside the game).
void FileSystem::collectPacked(const Pack& pack, std::string_view directory, std::string_view pattern, bool endsInSlash, std::vector<FindEntry>& out) {
    const auto matches = [&, kind = pack.kind()](std::string_view name, bool isDirectory) {
        if (kind == PackKind::Vpk) return endsInSlash || vpkWildcardMatch(pattern, name, isDirectory);
        if (kind == PackKind::MapPack) return !endsInSlash && wildcardMatch(pattern, isDirectory ? std::string(name) + '/' : std::string(name));
        return pattern == "*.*" || wildcardMatch(pattern, name);
    };
    const size_t first = out.size();
    bool hasFiles = false;
    pack.forEachInDirectory(directory, [&](std::string_view name, bool isDirectory) {
        hasFiles |= !isDirectory;
        if (matches(name, isDirectory)) out.push_back({std::string(name), isDirectory});
    });
    if (pack.kind() != PackKind::Vpk) return;
    // The stock DLL lists a VPK's files, then its folders, each by name; one with files at its root has the folder "/" there.
    if (directory.empty() && hasFiles && matches("/", true)) out.push_back({"/", true});
    std::sort(out.begin() + static_cast<ptrdiff_t>(first), out.end(),
              [](const FindEntry& a, const FindEntry& b) { return a.directory != b.directory ? b.directory : a.name < b.name; });
}

const char* FileSystem::findFirst(std::string_view wildcard, const char* pathId, FindHandle& handle) {
    handle = kInvalidFindHandle;
    std::string normalized;
    normalizeRelativeName(isAbsolutePath(wildcard) ? wildcard.substr(2) : wildcard, normalized);
    std::string_view directory, pattern;
    splitDirectoryAndName(normalized, directory, pattern);
    // Without a pattern, or with a slash at its end, the stock DLL finds nothing, except in a VPK, where it lists all of the folder
    // above. A "." at the end is the folder itself, and in a VPK all that is in it.
    const bool noPattern = pattern.empty();
    const bool endsInSlash = !wildcard.empty() && isSlash(wildcard.back());
    const bool endsInDot = !wildcard.empty() && wildcard.back() == '.' && (wildcard.size() == 1 || isSlash(wildcard[wildcard.size() - 2]));
    const bool dotted = hasDotComponent(wildcard.substr(0, wildcard.size() - endsInDot));

    FindState state;
    std::vector<FindEntry> found;
    if (isRootedPath(wildcard) && !noPattern) {
        SearchPath drive;
        if (isAbsolutePath(wildcard)) drive.root = std::string(wildcard.substr(0, 2));
        collectLoose(drive, directory, pattern, found);
    } else if (!isAbsolutePath(wildcard)) {
        const std::string packDirectory = toLowerAscii(directory);
        const std::string dotDirectory = endsInDot ? toLowerAscii(normalized) : std::string();
        const std::shared_ptr<const SearchPathSet> set = paths_.snapshot();
        for (const SearchPathPtr& entry : set->paths) {
            if (!SearchPaths::takesPart(*set, *entry, pathId)) continue;
            if (entry->isPack()) {
                const bool isVpk = entry->pack->kind() == PackKind::Vpk;
                if (isVpk ? dotted : noPattern) continue;
                collectPacked(*entry->pack, isVpk && endsInDot ? dotDirectory : packDirectory, pattern, endsInSlash || noPattern || endsInDot, found);
            } else if (!endsInSlash && (!noPattern || endsInDot)) {
                collectLoose(*entry, directory, noPattern ? "." : pattern, found);
            }
        }
    }

    // The first path that has a name wins, the others only repeat it.
    std::unordered_set<std::string> seen;
    for (FindEntry& candidate : found) {
        if (seen.insert(toLowerAscii(candidate.name)).second) state.entries.push_back(std::move(candidate));
    }
    if (state.entries.empty()) return nullptr;

    std::lock_guard<std::mutex> lock(findMutex_);
    handle = nextFindHandle_++;
    FindState& stored = finds_.emplace(handle, std::move(state)).first->second;
    stored.next = 1;
    return stored.entries.front().name.c_str();
}

const char* FileSystem::findNext(FindHandle handle) {
    std::lock_guard<std::mutex> lock(findMutex_);
    const auto found = finds_.find(handle);
    if (found == finds_.end() || found->second.next >= found->second.entries.size()) return nullptr;
    return found->second.entries[found->second.next++].name.c_str();
}

// The entry the last findFirst or findNext returned.
bool FileSystem::findIsDirectory(FindHandle handle) {
    std::lock_guard<std::mutex> lock(findMutex_);
    const auto found = finds_.find(handle);
    return found != finds_.end() && found->second.next > 0 && found->second.entries[found->second.next - 1].directory;
}

void FileSystem::findClose(FindHandle handle) {
    std::lock_guard<std::mutex> lock(findMutex_);
    finds_.erase(handle);
}

bool FileSystem::readIntoBuffer(FileObject& file, UtlBuffer& buffer, int maxBytes, AllocFunc alloc) const {
    const uint32_t fileSize = file.size();
    if (fileSize == 0) return true;
    const uint32_t startPosition = file.tell();
    const uint32_t remaining = startPosition < fileSize ? fileSize - startPosition : 0;
    const int toRead = static_cast<int>(maxBytes > 0 ? std::min(remaining, static_cast<uint32_t>(maxBytes)) : remaining);

    if (alloc) {
        void* memory = alloc(file.name().c_str(), static_cast<unsigned>(toRead));
        if (!memory) return false;
        attachExternalMemory(buffer, memory, toRead, static_cast<unsigned char>(buffer.flags & ~UtlBuffer::kExternalGrowable));
    } else if (!reserveForPut(buffer, toRead)) {
        return false;
    }

    const int bytesRead = file.read(buffer.memory + (buffer.put - buffer.offset), std::min(toRead, buffer.capacityFromPut()));
    seekPutTo(buffer, buffer.put + bytesRead);
    file.seek(static_cast<int>(startPosition) + bytesRead, SeekOrigin::Head);
    return bytesRead != 0;
}

bool FileSystem::readFileToBuffer(const char* name, const char* pathId, UtlBuffer& buffer, int maxBytes, int startingByte, AllocFunc alloc) const {
    const std::unique_ptr<FileObject> file = open(name, buffer.translatesLineEnds() ? "rt" : "rb", pathId);
    if (!file) return false;
    if (startingByte != 0) file->seek(startingByte, SeekOrigin::Head);
    return readIntoBuffer(*file, buffer, maxBytes, alloc);
}

bool FileSystem::writeBufferToFile(const char* name, const char* pathId, const UtlBuffer& buffer) const {
    const std::unique_ptr<FileObject> file = open(name, buffer.translatesLineEnds() ? "wt" : "wb", pathId);
    if (!file) return false;
    return file->write(buffer.memory, buffer.put) == buffer.put;
}

}   // namespace g64fs
