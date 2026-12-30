#include "dir_cache.h"

#include <algorithm>
#include <cstring>
#include <cwchar>

namespace g64fs {
namespace {

constexpr uint64_t kClockUnitsPerMs = 10'000;   // FILETIME counts 100 ns

uint64_t systemClock() {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return (uint64_t{now.dwHighDateTime} << 32) | now.dwLowDateTime;
}

char lowerAscii(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }

// The names Windows reads as a device wherever they stand, with or without an extension.
bool isDeviceName(std::string_view part) {
    std::string_view stem = part.substr(0, part.find('.'));
    while (!stem.empty() && stem.back() == ' ') stem.remove_suffix(1);
    char lowered[8] = {};
    if (stem.size() >= sizeof lowered) return false;
    for (size_t i = 0; i < stem.size(); ++i) lowered[i] = lowerAscii(stem[i]);
    const std::string_view name(lowered, stem.size());
    if (name == "con" || name == "prn" || name == "aux" || name == "nul" || name == "conin$" || name == "conout$") return true;
    return name.size() == 4 && (name.substr(0, 3) == "com" || name.substr(0, 3) == "lpt") && name[3] >= '0' && name[3] <= '9';
}

// A part of a path that Windows can only match letter by letter (dir_cache.h, 3).
bool isPlainPart(std::string_view part) {
    if (part.empty() || part.size() > 255 || part.back() == '.' || part.back() == ' ') return false;
    for (const char c : part)
        if (c < 0x20 || c > 0x7E || std::strchr("\"*/:<>?\\|", c)) return false;
    return !isDeviceName(part);
}

// Whether a search path with this folder above it is a loose addon (dir_cache.h, 5).
bool isLooseAddonParent(std::string_view part) {
    static constexpr std::string_view kAddons = "addons";
    return part.size() == kAddons.size() && std::equal(part.begin(), part.end(), kAddons.begin(), [](char a, char b) { return lowerAscii(a) == b; });
}

// `root`\`key` as the folder, with backslashes, and the last name. The folder is spelled as the caller spells it for
// Windows, so that the same folder is opened where a folder on the way tells capitals from small letters. False when a part
// of it is not plain, the root is not a folder on a drive letter or is a loose addon, or the key is not in lower case as the names kept are.
bool splitLookup(const std::string& root, const std::string& key, std::string& folder, size_t& rootLength, std::string_view& name) {
    const bool onDrive = root.size() >= 4 && lowerAscii(root[0]) >= 'a' && lowerAscii(root[0]) <= 'z' && root[1] == ':' && root[2] == '\\';
    if (!onDrive || key.empty() || root.size() + 1 + key.size() >= MAX_PATH) return false;
    if (std::any_of(key.begin(), key.end(), [](char c) { return c >= 'A' && c <= 'Z'; })) return false;
    // Backslashes at the end of the root name the same folder.
    std::string_view rootFolder(root);
    while (rootFolder.size() > 4 && rootFolder.back() == '\\') rootFolder.remove_suffix(1);
    std::string_view parent;
    std::string_view last;
    for (size_t start = 3; start <= rootFolder.size();) {
        const size_t end = std::min(rootFolder.find('\\', start), rootFolder.size());
        parent = last;
        last = rootFolder.substr(start, end - start);
        if (!isPlainPart(last)) return false;
        start = end + 1;
    }
    if (isLooseAddonParent(parent)) return false;
    folder.assign(rootFolder);
    rootLength = rootFolder.size();
    for (size_t start = 0;;) {
        const size_t end = key.find('/', start);
        const std::string_view part = std::string_view(key).substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!isPlainPart(part)) return false;
        if (end == std::string::npos) {
            name = part;
            return true;
        }
        folder.push_back('\\');
        folder.append(part);
        start = end + 1;
    }
}

// Adds a name in lower case. False for a name with a character outside printable ASCII.
template <class Names>
bool addName(Names& names, const wchar_t* text, size_t length) {
    if (length == 0) return true;
    std::string name(length, '\0');
    for (size_t i = 0; i < length; ++i) {
        const wchar_t c = text[i];
        if (c < 0x20 || c > 0x7E) return false;
        name[i] = lowerAscii(static_cast<char>(c));
    }
    names.insert(std::move(name));
    return true;
}

// Whether `real` is `path` letter for letter, but for the case of the ASCII letters. The real path is compared as Windows
// names it: turned into the code page first, a character outside ASCII could come out as the letter it resembles.
bool isSamePath(const wchar_t* real, std::string_view path) {
    for (const char c : path) {
        const wchar_t r = *real++;
        if (r > 0x7E || lowerAscii(static_cast<char>(r)) != lowerAscii(c)) return false;
    }
    return *real == L'\0';
}

// Whether the folder behind the handle is on a fixed NTFS drive and is reached by `path` without a link, a junction, a
// mounted volume, a substituted drive or a short name on the way: only then does holding the handle hold the path
// (dir_cache.h, 1).
bool isHeldByPath(HANDLE handle, const std::string& path) {
    wchar_t fileSystem[MAX_PATH + 1];
    if (!GetVolumeInformationByHandleW(handle, nullptr, 0, nullptr, nullptr, nullptr, fileSystem, MAX_PATH + 1) || std::wcscmp(fileSystem, L"NTFS") != 0)
        return false;
    const char drive[] = {path[0], ':', '\\', '\0'};
    if (GetDriveTypeA(drive) != DRIVE_FIXED) return false;
    // Without the volume a volume that is mounted on a folder shows, with the drive a junction to the same path on another drive.
    constexpr DWORD kCapacity = MAX_PATH + 8;
    wchar_t real[kCapacity];
    DWORD length = GetFinalPathNameByHandleW(handle, real, kCapacity, FILE_NAME_NORMALIZED | VOLUME_NAME_NONE);
    if (length == 0 || length >= kCapacity || !isSamePath(real, std::string_view(path).substr(2))) return false;
    length = GetFinalPathNameByHandleW(handle, real, kCapacity, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    return length > 4 && length < kCapacity && std::wcsncmp(real, L"\\\\?\\", 4) == 0 && isSamePath(real + 4, path);
}

}   // namespace

DirCache& DirCache::instance() {
    static DirCache* const cache = new DirCache();   // lives until the process ends, like the file system that asks it
    return *cache;
}

void DirCache::setEnabled(bool enabled) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    enabled_.store(enabled);
    if (!enabled) clear();
}

void DirCache::stats(LookupCacheStats& out) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    out.answered = answered_.load();
    out.asked = asked_.load();
    out.folderReads = folderReads_.load();
    out.folders = static_cast<uint32_t>(openFolders_);
    out.paths = static_cast<uint32_t>(entries_.size());
}

void DirCache::clear() {
    entries_.clear();
    openFolders_ = 0;
}

bool DirCache::knownAbsent(const std::string& root, const std::string& key) {
    if (!enabled_.load(std::memory_order_relaxed)) return false;
    thread_local std::string folder;
    size_t rootLength = 0;
    std::string_view name;
    Answer answer = Answer::Ask;
    if (splitLookup(root, key, folder, rootLength, name)) {
        const uint64_t ticks = GetTickCount64();
        answer = Answer::Stale;
        {
            std::shared_lock<std::shared_mutex> lock(mutex_);
            const auto found = entries_.find(std::string_view(folder));
            if (found != entries_.end()) answer = answerFrom(*found->second, name, ticks);
        }
        if (answer == Answer::Stale) {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            // Turned off since the test above: nothing may be opened again.
            const Entry* const entry = enabled_.load() ? resolve(folder, rootLength, ticks) : nullptr;
            answer = entry ? answerFrom(*entry, name, ticks) : Answer::Ask;
        }
    }
    (answer == Answer::Absent ? answered_ : asked_).fetch_add(1, std::memory_order_relaxed);
    return answer == Answer::Absent;
}

// Stale: what is kept does not answer, the path has to be looked at again.
DirCache::Answer DirCache::answerFrom(const Entry& entry, std::string_view name, uint64_t ticks) const {
    if (entry.kind == Entry::Kind::Ask) return ticks < entry.retryTicks ? Answer::Ask : Answer::Stale;
    const bool missing = entry.kind == Entry::Kind::Missing;
    const Entry& folder = missing ? *entry.witness : entry;
    if (!folder.trusted) return ticks < folder.retryTicks ? Answer::Ask : Answer::Stale;
    if (!unchanged(folder)) return Answer::Stale;
    if (!folder.names.contains(missing ? std::string_view(entry.missingName) : name)) return Answer::Absent;
    // The name is in the folder: Windows says what it is. A folder thought missing has appeared.
    return missing ? Answer::Stale : Answer::Ask;
}

// Whether the folder still has the names that were read (dir_cache.h, 2).
bool DirCache::unchanged(const Entry& folder) {
    FILE_BASIC_INFO now;
    if (!GetFileInformationByHandleEx(folder.handle, FileBasicInfo, &now, sizeof now)) return false;
    if (now.LastWriteTime.QuadPart != folder.lastWrite || now.ChangeTime.QuadPart != folder.change) return false;
    if (now.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return false;   // became a junction: read() says why that ends it
    const uint64_t expectedClock = folder.readClock + (GetTickCount64() - folder.readTicks) * kClockUnitsPerMs;
    return systemClock() + kClockSlack >= expectedClock;
}

// The entry that answers for `folder`, with what is kept on the way to it brought up to date. Called with the lock held alone.
DirCache::Entry* DirCache::resolve(const std::string& folder, size_t rootLength, uint64_t ticks) {
    const auto known = entries_.find(std::string_view(folder));
    if (known != entries_.end() && known->second->kind == Entry::Kind::Folder) {
        // An open folder holds its own path: nothing above it needs to be looked at.
        freshen(*known->second, folder, ticks);
        return known->second.get();
    }
    // Starting over costs less than keeping track of which paths are still asked for.
    if (entries_.size() >= kMaxPaths || openFolders_ >= kMaxFolders) clear();

    Entry& target = entryFor(folder);
    for (size_t end = rootLength;;) {
        const std::string_view path = std::string_view(folder).substr(0, end);
        Entry& current = end == folder.size() ? target : entryFor(path);
        freshen(current, path, ticks);
        if (end == folder.size()) return &target;
        if (current.kind != Entry::Kind::Folder || !current.trusted) {
            target.kind = Entry::Kind::Ask;
            target.retryTicks = current.retryTicks;
            return &target;
        }
        const size_t next = std::min(folder.find('\\', end + 1), folder.size());
        const std::string_view part = std::string_view(folder).substr(end + 1, next - end - 1);
        if (!current.names.contains(part)) {
            target.kind = Entry::Kind::Missing;
            target.witness = &current;
            target.missingName = std::string(part);
            return &target;
        }
        end = next;
    }
}

DirCache::Entry& DirCache::entryFor(std::string_view path) {
    const auto found = entries_.find(path);
    if (found != entries_.end()) return *found->second;
    return *entries_.emplace(std::string(path), std::make_unique<Entry>()).first->second;
}

// Brings an entry on the way up to date: a folder whose stamps changed is read again, a path that was not a folder is opened
// again when its time has come or when the folder above now has its name.
void DirCache::freshen(Entry& entry, std::string_view path, uint64_t ticks) {
    if (entry.kind == Entry::Kind::Folder) {
        if (entry.trusted ? !unchanged(entry) : ticks >= entry.retryTicks) read(entry, ticks);
    } else if (entry.kind == Entry::Kind::Missing || ticks >= entry.retryTicks) {
        open(entry, std::string(path), ticks);
    }
}

void DirCache::open(Entry& entry, const std::string& path, uint64_t ticks) {
    entry.kind = Entry::Kind::Ask;
    entry.retryTicks = ticks + kLongRetryMs;
    // Not shared for deletion: see dir_cache.h, 1. The backslash at the end lets Windows open a folder only: a file of that
    // name is never opened, not even for the moment it would take to see that it is one.
    const HANDLE handle = CreateFileA((path + '\\').c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        // A file stays a file for long. Anything else: the folder above listed the name a moment ago, so it is being deleted
        // or was just deleted.
        if (GetLastError() != ERROR_DIRECTORY) entry.retryTicks = ticks + kRetryMs;
        return;
    }
    if (!isHeldByPath(handle, path)) {
        CloseHandle(handle);
        return;
    }
    entry.handle = handle;
    entry.kind = Entry::Kind::Folder;
    ++openFolders_;
    read(entry, ticks);
}

// Reads the names of an open folder and trusts them when no change can have slipped in (dir_cache.h, 2).
void DirCache::read(Entry& folder, uint64_t ticks) {
    folderReads_.fetch_add(1, std::memory_order_relaxed);
    folder.trusted = false;
    folder.names.clear();
    folder.retryTicks = ticks + kLongRetryMs;
    const uint64_t clock = systemClock();
    FILE_BASIC_INFO before = {}, after = {};
    if (!GetFileInformationByHandleEx(folder.handle, FileBasicInfo, &before, sizeof before)) return;
    // An empty folder can be made a junction or the mount point of a volume while it is open. The path then leads to the
    // folder that one names, and the handle still lists the empty folder: its names say nothing about the path any more.
    if (before.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return;
    const int64_t newest = std::max(before.LastWriteTime.QuadPart, before.ChangeTime.QuadPart);
    if (newest < 0 || static_cast<uint64_t>(newest) + kQuietTime > clock) {
        // Changed too recently: worth reading soon, and not worth listing while files still go in and out.
        folder.retryTicks = ticks + kRetryMs;
        return;
    }
    if (!readNames(folder.handle, folder.names)) {
        folder.names.clear();
        return;
    }
    const bool same = GetFileInformationByHandleEx(folder.handle, FileBasicInfo, &after, sizeof after) &&
                      before.LastWriteTime.QuadPart == after.LastWriteTime.QuadPart && before.ChangeTime.QuadPart == after.ChangeTime.QuadPart &&
                      !(after.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
    if (!same) {
        folder.names.clear();
        folder.retryTicks = ticks + kRetryMs;
        return;
    }
    folder.lastWrite = before.LastWriteTime.QuadPart;
    folder.change = before.ChangeTime.QuadPart;
    folder.readClock = clock;
    folder.readTicks = ticks;
    folder.trusted = true;
}

// False when the folder cannot be listed or holds a name that is not answered for (dir_cache.h, 3).
bool DirCache::readNames(HANDLE folder, NameSet& names) {
    FILE_INFO_BY_HANDLE_CLASS infoClass = FileIdBothDirectoryRestartInfo;
    for (;;) {
        if (!GetFileInformationByHandleEx(folder, infoClass, listBuffer_.data(), static_cast<DWORD>(kListBytes))) return GetLastError() == ERROR_NO_MORE_FILES;
        infoClass = FileIdBothDirectoryInfo;
        for (const auto* info = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(listBuffer_.data());;) {
            if (!addName(names, info->FileName, info->FileNameLength / sizeof(wchar_t)) ||
                !addName(names, info->ShortName, static_cast<size_t>(info->ShortNameLength) / sizeof(wchar_t)) || names.size() > kMaxNames)
                return false;
            if (info->NextEntryOffset == 0) break;
            info = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(reinterpret_cast<const uint8_t*>(info) + info->NextEntryOffset);
        }
    }
}

}   // namespace g64fs
