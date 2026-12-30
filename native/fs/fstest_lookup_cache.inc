// The lookup cache (dir_cache.h) against changes made behind the file system's back. Files and folders are created, deleted
// and renamed with plain Windows calls, as Steam or the user would do it, and after every change each name is asked for
// through the file system and from Windows directly: the answers must be the same at once, not a moment later.

constexpr DWORD kLookupRestMs = 2500;   // the cache trusts the names of a folder once its stamps are two seconds old

bool putFileOutside(const std::string& path, const std::string& content) {
    const HANDLE file = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    WriteFile(file, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(file);
    return true;
}

// Makes the empty folder `folder` a junction to `target`, the way a tool does that sets the reparse point of a folder which
// is there already.
bool makeJunctionOutside(const std::string& folder, const std::string& target) {
    constexpr DWORD kSetReparsePoint = 0x000900A4;   // FSCTL_SET_REPARSE_POINT
    constexpr DWORD kMountPoint = 0xA0000003;        // IO_REPARSE_TAG_MOUNT_POINT
    struct Header {
        DWORD tag;
        WORD dataLength, reserved;   // the length counts what follows `reserved`
        WORD substituteOffset, substituteLength, printOffset, printLength;
    };
    const std::wstring print = fs::path(target).wstring();
    const std::wstring substitute = L"\\??\\" + print;
    const size_t substituteBytes = substitute.size() * sizeof(wchar_t), printBytes = print.size() * sizeof(wchar_t);
    // The two names follow the header, each with a zero after it; the record starts out as zeros.
    std::vector<unsigned char> record(sizeof(Header) + substituteBytes + printBytes + 2 * sizeof(wchar_t));
    const Header header = {kMountPoint, static_cast<WORD>(record.size() - 8), 0, 0, static_cast<WORD>(substituteBytes),
                           static_cast<WORD>(substituteBytes + sizeof(wchar_t)), static_cast<WORD>(printBytes)};
    std::memcpy(record.data(), &header, sizeof header);
    std::memcpy(record.data() + sizeof header, substitute.data(), substituteBytes);
    std::memcpy(record.data() + sizeof header + substituteBytes + sizeof(wchar_t), print.data(), printBytes);
    const HANDLE handle = CreateFileA(folder.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    DWORD returned = 0;
    const bool made = DeviceIoControl(handle, kSetReparsePoint, record.data(), static_cast<DWORD>(record.size()), nullptr, 0, &returned, nullptr) != FALSE;
    CloseHandle(handle);
    return made;
}

std::string lookupAnswer(bool file, bool folder, unsigned size) {
    return std::string(file ? "a file of " + std::to_string(size) + " bytes" : "no file") + (folder ? ", a folder" : ", no folder");
}

// What Windows says about `name` under the roots at this moment, read the way a lookup reads the search paths: the first
// root that has it as a file gives the size, and any root that has it as a folder makes it a folder.
std::string lookupAnswerOfWindows(const std::vector<std::string>& roots, const std::string& name) {
    std::string relative = name;
    std::replace(relative.begin(), relative.end(), '/', '\\');
    bool file = false, folder = false;
    unsigned size = 0;
    for (const std::string& root : roots) {
        WIN32_FILE_ATTRIBUTE_DATA data;
        if (!GetFileAttributesExA((root + "\\" + relative).c_str(), GetFileExInfoStandard, &data)) continue;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            folder = true;
        } else if (!file) {
            file = true;
            size = data.nFileSizeLow;
        }
    }
    return lookupAnswer(file, folder, size);
}

void testLookupCache(const Api& api, const Tree& tree) {
    section("lookup cache against changes made outside the file system");
    const auto* cache = static_cast<const LookupCache*>(api.callMain<void*>(slot::QueryInterface, kLookupCacheName));
    expect(cache && cache->size >= sizeof(LookupCache), "the table of the lookup cache is served");
    if (!cache) return;

    const std::string first = tree.root + "\\lc_first", second = tree.root + "\\lc_second";
    const std::vector<std::string> roots = {first, second};
    for (const std::string& root : roots) {
        fs::create_directories(root + "\\deep\\er");
        putFileOutside(root + "\\deep\\kept.txt", root == first ? "kept" : "kept in the second");
        api.addSearchPath(root, "LC");
    }
    std::vector<std::string> names = {"a.txt", "b.txt", "moved.txt", "deep", "deep/a.txt", "deep/kept.txt", "deep/moved.txt", "deep/flicker.txt", "deep/er",
                                      "deep/er/a.txt", "deep/er/kept.txt", "new", "new/a.txt", "new/sub", "new/sub/a.txt", "renamed", "renamed/sub",
                                      "renamed/sub/a.txt", "later", "later/below", "later/below/a.txt"};
    // A file with a short name beside its long one, where the volume makes short names: both must be found.
    const std::string longName = "a name too long for the short form.txt";
    putFileOutside(second + "\\" + longName, "long");
    names.push_back(longName);
    char shortPath[MAX_PATH] = {};
    const DWORD shortLength = GetShortPathNameA((second + "\\" + longName).c_str(), shortPath, MAX_PATH);
    if (shortLength != 0 && shortLength < MAX_PATH) {
        const std::string shortName = fs::path(shortPath).filename().string();
        if (_stricmp(shortName.c_str(), longName.c_str()) != 0) names.push_back(shortName);
    }

    const auto check = [&](const std::string& after) {
        std::string different;
        for (const std::string& name : names) {
            const bool file = api.exists(name.c_str(), "LC");
            const std::string got = lookupAnswer(file, api.isDirectory(name.c_str(), "LC"), file ? api.sizeOf(name.c_str(), "LC") : 0);
            const std::string wanted = lookupAnswerOfWindows(roots, name);
            if (got != wanted && different.empty()) different = name + ": Windows says " + wanted + ", the file system " + got;
        }
        expect(different.empty(), "after " + after + ", every name is answered as Windows answers");
        if (!different.empty()) printf("    %s\n", different.c_str());
    };
    const auto counters = [&] {
        LookupCacheStats stats = {};
        cache->stats(&stats);
        return stats;
    };

    check("mounting folders that were just made");
    // Folders at rest: stamps two seconds old that stay as they are. A step of the system clock takes that away for one
    // pass, and the counters are those of the whole DLL, where another thread may read a folder of its own: the measurement
    // gets three passes, and only the answers have to be right in each.
    bool kept = false, fromMemory = false;
    for (int pass = 0; pass < 3 && !fromMemory; ++pass) {
        Sleep(kLookupRestMs);
        check("the folders came to rest");
        const LookupCacheStats rested = counters();
        check("nothing changed");
        const LookupCacheStats again = counters();
        kept = again.folders != 0;
        if (!kept) break;
        fromMemory = again.answered > rested.answered && again.folderReads == rested.folderReads;
    }
    // Where nothing is kept for the temporary folder, every step below still has to give the right answer.
    if (kept)
        expect(fromMemory, "missing names in folders at rest are answered from memory, and no folder is read again");
    else
        printf("  SKIPPED: the cache keeps nothing for the temporary folder (no fixed NTFS drive, or a path it does not answer for); "
               "Windows answers every lookup of this part\n");

    // Each change comes right after lookups that the cache answered, and is asked for right away.
    putFileOutside(second + "\\a.txt", "second");
    check("a file was created in the second root");
    putFileOutside(first + "\\a.txt", "1");
    check("a file of the same name was created in the first root");
    DeleteFileA((first + "\\a.txt").c_str());
    check("the file in the first root was deleted");
    MoveFileA((second + "\\a.txt").c_str(), (second + "\\moved.txt").c_str());
    check("the file was renamed");
    MoveFileA((second + "\\moved.txt").c_str(), (second + "\\deep\\moved.txt").c_str());
    check("the file was moved into a folder");
    CreateDirectoryA((first + "\\new").c_str(), nullptr);
    check("a folder was created");
    CreateDirectoryA((first + "\\new\\sub").c_str(), nullptr);
    putFileOutside(first + "\\new\\sub\\a.txt", "below");
    check("a folder with a file was created in it");
    CreateDirectoryA((second + "\\later").c_str(), nullptr);
    CreateDirectoryA((second + "\\later\\below").c_str(), nullptr);
    check("a folder was created in a folder that was known to be missing");
    putFileOutside(second + "\\later\\below\\a.txt", "late");
    check("a file was created there");

    Sleep(kLookupRestMs);
    check("the folders came to rest again");
    DeleteFileA((first + "\\new\\sub\\a.txt").c_str());
    check("a file was deleted from a folder at rest");
    putFileOutside(first + "\\new\\sub\\a.txt", "again");
    check("it was created again at once");
    DeleteFileA((second + "\\" + longName).c_str());
    check("the file with the long name was deleted");

    // A tool makes an empty folder a junction while the cache has it open. The path then leads into the folder the junction
    // names, and the open handle still lists the empty one. At once the folder's stamps tell; once they are two seconds
    // old, only its attributes do.
    if (makeJunctionOutside(first + "\\deep\\er", second + "\\deep")) {
        check("an empty folder was made a junction");
        Sleep(kLookupRestMs);
        check("the junction came to rest");
    } else {
        printf("  SKIPPED: no junction could be made in the temporary folder\n");
    }

    // The cost dir_cache.h names: a folder the cache has open cannot be removed or renamed by a call from outside. The file
    // system's own RemoveFile closes the folders and removes it, and right after that nothing is held.
    if (kept) {
        expect(!RemoveDirectoryA((first + "\\deep\\er").c_str()) && GetLastError() == ERROR_SHARING_VIOLATION,
               "a folder the cache has open is not removed by a call from outside");
        expect(!MoveFileA((first + "\\new").c_str(), (first + "\\renamed").c_str()), "nor is a folder renamed that it has open");
        check("the two refused calls");
    }
    expect(api.callMain<bool>(slot::RemoveFile, "deep/er", "LC"), "RemoveFile of the file system removes the folder");
    expect(MoveFileA((first + "\\new").c_str(), (first + "\\renamed").c_str()) != FALSE, "and a folder is renamed from outside while none is open");
    check("a folder was removed and another renamed");

    // A second thread creates and deletes one file while this one asks for it. Whenever the file was there for the whole
    // of a lookup it is found, and whenever it was gone for the whole of one it is not.
    const std::string flicker = second + "\\deep\\flicker.txt";
    constexpr uint32_t kThere = 1, kGone = 2, kDone = UINT32_MAX;   // state: round * 4 + one of these, or round * 4 while it changes
    std::atomic<uint32_t> state{0};
    std::thread changer([&] {
        for (uint32_t round = 1; round <= 300; ++round) {
            state.store(round * 4);
            // A virus scanner may hold the file for a moment after it was written.
            while (!putFileOutside(flicker, "x")) Sleep(0);
            state.store(round * 4 + kThere);
            Sleep(1);
            state.store(round * 4);
            while (!DeleteFileA(flicker.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) Sleep(0);
            state.store(round * 4 + kGone);
            Sleep(1);
        }
        state.store(kDone);
    });
    int compared = 0, wrong = 0;
    for (;;) {
        const uint32_t before = state.load();
        if (before == kDone) break;
        const bool found = api.exists("deep/flicker.txt", "LC");
        if (state.load() != before || before % 4 == 0) continue;
        ++compared;
        if (found != (before % 4 == kThere)) ++wrong;
    }
    changer.join();
    expect(compared > 0 && wrong == 0, "a file that another thread creates and deletes is found exactly while it is there");
    if (wrong != 0) printf("    %d of %d lookups were wrong\n", wrong, compared);

    cache->setEnabled(false);
    check("the cache was turned off");
    expectEqual(counters().folders, 0u, "turned off, the cache keeps no folder open");
    cache->setEnabled(true);
    check("the cache was turned on again");
    api.callMain<void>(slot::RemoveSearchPaths, "LC");
}
