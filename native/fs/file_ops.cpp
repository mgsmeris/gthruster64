// File management on top of the search paths: remove, rename, directory creation, times, write attributes,
// the search path list, path fix-up and module loading.
#include "file_system.h"

#include "dir_cache.h"
#include "path.h"

#include <algorithm>
#include <cctype>

namespace g64fs {
namespace {

constexpr const char* kBasePathId = "BASE_PATH";
constexpr const char* kExecutablePathId = "EXECUTABLE_PATH";
constexpr int64_t kSecondsBetween1601And1970 = 11644473600;

int64_t unixSecondsOf(uint64_t fileTime) {
    return static_cast<int64_t>(fileTime / 10000000ULL) - kSecondsBetween1601And1970;
}

bool attributesOf(const std::string& osPath, DWORD& attributes) {
    attributes = GetFileAttributesA(osPath.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES;
}

// Creates every directory of `osPath`, which names the last one too. Existing directories are not an error.
void makeDirectories(const std::string& osPath) {
    std::string partial;
    for (size_t i = 0; i < osPath.size(); ++i) {
        partial.push_back(osPath[i]);
        const bool endOfComponent = i + 1 == osPath.size() || osPath[i + 1] == '\\';
        const bool driveRoot = partial.size() == 2 && partial[1] == ':';
        if (endOfComponent && !driveRoot && osPath[i] != '\\') CreateDirectoryA(partial.c_str(), nullptr);
    }
}

// The lookup cache keeps folders open, and Windows refuses to remove or rename a folder that is open or has an open folder
// under it. When `call` fails the way that refusal shows, the folders are closed and it is made once more, so that it gives
// what it gives without the cache.
template <class Call>
bool withoutOpenFolders(Call&& call) {
    if (call()) return true;
    const DWORD error = GetLastError();
    if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) return false;
    return DirCache::instance().runWithFoldersClosed(call);
}

// A VPK is listed by the name of its set: the stock list drops the "_dir" of the directory file.
std::string packPathForListing(const SearchPath& entry) {
    constexpr std::string_view kDirectorySuffix = "_dir.vpk";
    std::string path = entry.root;
    if (entry.pack->kind() == PackKind::Vpk && path.size() >= kDirectorySuffix.size() &&
        equalsNoCase(std::string_view(path).substr(path.size() - kDirectorySuffix.size()), kDirectorySuffix))
        path.erase(path.size() - kDirectorySuffix.size(), 4);
    return path;
}

}   // namespace

bool FileSystem::removeFile(std::string_view name, const char* pathId) const {
    const PathIdChoice choice = choosePathId(name, pathId);
    const std::string target = writeTargetFor(choice.name, choice.pathId());
    DWORD attributes;
    if (target.empty() || !attributesOf(target, attributes)) return false;
    const HeldFiles::Change change(target);
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) return DeleteFileA(target.c_str()) != FALSE;
    return withoutOpenFolders([&target] { return RemoveDirectoryA(target.c_str()) != FALSE; });
}

bool FileSystem::renameFile(std::string_view from, std::string_view to, const char* pathId) const {
    const PathIdChoice source = choosePathId(from, pathId);
    const PathIdChoice destination = choosePathId(to, pathId);
    std::string sourcePath;
    PathType type;
    if (isAbsolutePath(source.name)) sourcePath = toOsSeparators(source.name);
    else if (escapesDirectory(source.name) || !relativeToFullPath(source.name, source.pathId(), kFilterNone, sourcePath, type)) return false;
    const std::string target = writeTargetFor(destination.name, destination.pathId());
    if (target.empty()) return false;
    const size_t lastSeparator = target.find_last_of('\\');
    if (lastSeparator != std::string::npos) makeDirectories(target.substr(0, lastSeparator));
    const bool moved = withoutOpenFolders([&] { return MoveFileA(sourcePath.c_str(), target.c_str()) != FALSE; });
    HeldFiles::instance().dropAll();   // a folder may have moved, with all that is in it
    return moved;
}

void FileSystem::createDirHierarchy(std::string_view path, const char* pathId) const {
    const PathIdChoice choice = choosePathId(path, pathId);
    const std::string target = writeTargetFor(fixUpPath(choice.name), choice.pathId());
    if (!target.empty()) makeDirectories(target);
}

bool FileSystem::fileTime(std::string_view name, const char* pathId, int64_t& seconds) const {
    Location location;
    if (locateFile(name, pathId, kFilterNone, location)) {
        uint64_t modified = location.modified;
        if (location.isPackFile()) {
            // The stock DLL asks a VPK for the name as it is written here.
            const Pack& pack = *location.searchPath->pack;
            if (pack.kind() == PackKind::Vpk && choosePathId(name, pathId).name != pack.entryPath(location.packEntry)) return false;
            WIN32_FILE_ATTRIBUTE_DATA packAttributes;
            if (!GetFileAttributesExA(location.searchPath->root.c_str(), GetFileExInfoStandard, &packAttributes)) return false;
            modified = fileTimeOf(packAttributes);
        }
        seconds = unixSecondsOf(modified);
        return true;
    }
    std::string found;
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    if (!locateLoose(name, pathId, found) || !GetFileAttributesExA(found.c_str(), GetFileExInfoStandard, &attributes)) return false;
    seconds = unixSecondsOf(fileTimeOf(attributes));
    return true;
}

bool FileSystem::isFileWritable(std::string_view name, const char* pathId) const {
    const PathIdChoice choice = choosePathId(name, pathId);
    Location location;
    if (!locateFile(choice.name, choice.pathId(), kFilterNone, location) || location.osPath.empty()) return false;
    DWORD attributes;
    return attributesOf(location.osPath, attributes) && !(attributes & FILE_ATTRIBUTE_READONLY);
}

bool FileSystem::setFileWritable(std::string_view name, bool writable, const char* pathId) const {
    const PathIdChoice choice = choosePathId(name, pathId);
    Location location;
    DWORD attributes;
    if (!locateFile(choice.name, choice.pathId(), kFilterNone, location) || location.osPath.empty() || !attributesOf(location.osPath, attributes)) return false;
    attributes = writable ? (attributes & ~FILE_ATTRIBUTE_READONLY) : (attributes | FILE_ATTRIBUTE_READONLY);
    return SetFileAttributesA(location.osPath.c_str(), attributes) != FALSE;
}

size_t FileSystem::searchPathList(const char* pathId, bool includePacks, std::string& out) const {
    out.clear();
    const std::shared_ptr<const SearchPathSet> set = paths_.snapshot();
    for (const SearchPathPtr& entry : set->paths) {
        if (!SearchPaths::takesPart(*set, *entry, pathId) || (entry->isMapPack() && !includePacks)) continue;
        if (!out.empty()) out.push_back(';');
        if (entry->isPack()) {
            out += packPathForListing(*entry);
            continue;
        }
        out += toLowerAscii(entry->root);
        if (out.back() != '\\') out.push_back('\\');
    }
    return out.size();
}

std::string FileSystem::fixUpPath(std::string_view path) const {
    std::string fixed(path);
    std::replace(fixed.begin(), fixed.end(), '/', '\\');
    // Repeated separators collapse, except the two that start a network path.
    const size_t keep = fixed.rfind("\\\\", 0) == 0 ? 1 : 0;
    for (size_t i = keep + 1; i < fixed.size();) {
        if (fixed[i] == '\\' && fixed[i - 1] == '\\') fixed.erase(i, 1);
        else ++i;
    }
    if (!isAbsolutePath(fixed)) {
        makeLowerAscii(fixed);
        return fixed;
    }
    // An absolute path keeps the case of its base path (the install directory) and lowers what follows it.
    std::string base;
    searchPathList(kBasePathId, false, base);
    const size_t semicolon = base.find(';');
    if (semicolon != std::string::npos) base.resize(semicolon);
    if (!base.empty() && base.size() + 1 < fixed.size() && equalsNoCase(std::string_view(fixed).substr(0, base.size()), base)) {
        for (size_t i = base.size() - 1; i < fixed.size(); ++i) fixed[i] = static_cast<char>(tolower(static_cast<unsigned char>(fixed[i])));
    }
    return fixed;
}

HMODULE FileSystem::loadModule(const char* name, const char* pathId) const {
    const auto load = [](const std::string& file) -> HMODULE {
        const size_t dot = file.find_last_of('.');
        const size_t separator = file.find_last_of("\\/");
        const bool hasExtension = dot != std::string::npos && (separator == std::string::npos || dot > separator);
        const std::string withExtension = hasExtension ? file : file + ".dll";
        return LoadLibraryExA(withExtension.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    };
    const PathIdChoice choice = choosePathId(name, pathId ? pathId : kExecutablePathId);
    const std::shared_ptr<const SearchPathSet> set = paths_.snapshot();
    for (const SearchPathPtr& entry : set->paths) {
        if (entry->isPack() || !SearchPaths::takesPart(*set, *entry, choice.pathId())) continue;
        if (const HMODULE module = load(entry->root + '\\' + std::string(choice.name))) return module;
    }
    // Then as the stock Sys_LoadModule (filesystem_stdio 661F0): a relative name from the current directory's bin\win64 (the
    // game's root, where html_chromium.dll and the other engine DLLs sit; the engine asks for them with "GAMEBIN", which lists
    // only garrysmod\bin\win64), or from the current directory itself when the name or the directory already says "bin".
    const std::string moduleName(choice.name);
    if (!isAbsolutePath(moduleName)) {
        char current[MAX_PATH];
        const DWORD length = GetCurrentDirectoryA(MAX_PATH, current);
        if (length && length < MAX_PATH) {
            std::string directory(current, length);
            if (!directory.empty() && (directory.back() == '\\' || directory.back() == '/')) directory.pop_back();
            const bool endsInBin = directory.size() >= 3 && equalsNoCase(std::string_view(directory).substr(directory.size() - 3), "bin");
            const bool namesBin = moduleName.find("bin/") != std::string::npos;
            if (const HMODULE module = load(directory + (namesBin || endsInBin ? "\\" : "\\bin\\win64\\") + moduleName)) return module;
        }
    }
    return load(moduleName);
}

}   // namespace g64fs
