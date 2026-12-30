// Which names are missing from the loose search paths, without asking Windows for each one.
//
// A lookup asks every loose search path in turn whether it has the name, and most of them do not: the file is in a pack or
// in a later path. Each of those answers costs a walk of the whole path by Windows (GetFileAttributesEx). This cache gives
// the answer "not there" from memory after one query on an open handle. It never says that a name is there: for a name it
// knows, and whenever it is not sure, the caller asks Windows as before, so size, time and kind always come from Windows.
//
// What is kept. For a folder that exists: an open handle, the names in it (long and short, in lower case) and the folder's
// last-write and change stamps as they were when the names were read. For a folder that does not exist: the deepest folder
// on its path that does exist (the witness), and the name the witness lacks.
//
// The answer must be the one Windows would give at that moment, also when another program created, deleted or renamed
// something an instant ago. "Not there" is given only when all of this holds:
//
//  1. The handle is the folder the path leads to. It is opened without sharing for deletion, so nobody can delete or rename
//     the folder while it is open, and Windows refuses to rename a folder that has an open file or folder anywhere under it
//     (the rule of FILE_RENAME_INFORMATION), so no folder above it can move either. None above it can be deleted or made a
//     junction, as they are not empty. A path that leads through a link, a junction, a mounted volume, a substituted drive
//     or a short name is not answered for: the handle's real path must be the path that was opened. The open folder itself
//     can be made a junction or the mount point of a volume while it is empty; the path then leads elsewhere and the handle
//     does not. The folder's attributes are read with its stamps at every lookup, and one with a reparse point is not
//     answered for.
//
//  2. The names are those the folder has now. NTFS writes the folder's last-write and change time whenever a name is added
//     to it, taken from it or renamed, in the same operation and under the folder's lock, which a query of the stamps takes
//     too. The stamps are queried on the handle at every lookup; when they are the ones kept, no name has changed.
//     Two cases where a change would leave the stamps as they are, and what is done about them:
//       - A second change in the same tick of the clock as the one the stamps show. Names are trusted only when, on a
//         clock read before the stamps were, the stamps were at least kQuietTime old. A later change then gets a later
//         stamp. The clock read is the coarse one (GetSystemTimeAsFileTime), which is never ahead of the one NTFS stamps
//         with. A folder that changed more recently is left to Windows and read again later.
//       - A system clock that was set back. The stamps are compared only while the system clock has kept up with the
//         tick count since the names were read, to within kClockSlack, which is less than kQuietTime: a clock set back
//         by less cannot bring a stamp down to the kept one, and one set back by more drops the names.
//     What remains outside this argument: a clock set back and then forward again between two lookups by amounts that
//     make a change in between carry the very same 100 ns stamp, and a file system driver that does not stamp as NTFS does.
//
//  3. The name asked for can only match a name of the folder letter by letter. Only names of printable ASCII are answered
//     for, compared without case, as NTFS does for those characters. Left to Windows: a name with other characters, with
//     a trailing dot or space, with a colon or a wildcard, a "." or ".." part, a DOS device name, a path of MAX_PATH or
//     more, and any folder that holds a name with a character outside ASCII (how the volume folds such a character, which
//     may fold onto an ASCII letter, is not reproduced here). Short names are in the list, so a name asked by its short
//     form is found.
//
//  4. Only folders on a fixed drive whose file system is NTFS. FAT, exFAT and network shares stamp folders coarsely, late
//     or not at all: nothing is kept for them.
//
//  5. Not a loose addon: a search path directly inside a folder named addons is left to Windows, so that its folders can
//     be renamed, moved and deleted while the game runs (a checkout that removes a folder, a deploy script).
//
// A folder that does not exist is answered for through its witness: while the witness is the folder its path leads to (1)
// and has the names kept (2), it lacks the next part of the path, so nothing below can exist. No folder above a search
// path is opened, so a search path whose own folder does not exist has no witness and is left to Windows.
//
// The cost to other programs: a folder the game has looked into, and every folder above it, cannot be deleted or renamed by
// another program while the game runs, as with the current folder of a running program; files in them can be created,
// written, renamed and deleted as always. The file system's own RemoveFile and RenameFile close the folders when Windows
// refuses for that reason and try once more (runWithFoldersClosed), so the game's own calls give what they give without
// the cache.
//
// Threads: lookups take the lock shared and only read; reading a folder and adding a path take it alone.
#pragma once
#include "lookup_cache.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace g64fs {

class DirCache {
public:
    static DirCache& instance();

    // True when Windows would find neither a file nor a folder at `root`\`key` at this moment. False says nothing: the
    // caller asks Windows. `root` is the absolute path of a loose search path, `key` a normalized relative name in lower
    // case with forward slashes.
    bool knownAbsent(const std::string& root, const std::string& key);

    void setEnabled(bool enabled);
    void stats(LookupCacheStats& out) const;

    // Closes every folder and runs `operation` before a lookup opens one again. False, with `operation` not run, when
    // no folder was open.
    template <class Operation>
    bool runWithFoldersClosed(Operation&& operation) {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        if (openFolders_ == 0) return false;
        clear();
        return operation();
    }

private:
    struct TextHash {
        using is_transparent = void;
        size_t operator()(std::string_view text) const { return std::hash<std::string_view>{}(text); }
    };
    using NameSet = std::unordered_set<std::string, TextHash, std::equal_to<>>;

    struct Entry {
        enum class Kind {
            Ask,       // nothing is known: Windows answers, and the path is looked at again after retryTicks
            Folder,    // exists and is open
            Missing    // does not exist: `witness` lacks `missingName`
        };
        Entry() = default;
        Entry(const Entry&) = delete;
        Entry& operator=(const Entry&) = delete;
        ~Entry() { close(); }
        void close() {
            if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }

        Kind kind = Kind::Ask;
        uint64_t retryTicks = 0;         // for Ask, and for a folder whose names are not trusted

        HANDLE handle = INVALID_HANDLE_VALUE;
        bool trusted = false;            // `names` are the folder's names for as long as its stamps are the ones below
        int64_t lastWrite = 0, change = 0;
        uint64_t readClock = 0;          // system time and tick count read just before the stamps were
        uint64_t readTicks = 0;
        NameSet names;

        const Entry* witness = nullptr;
        std::string missingName;
    };

    enum class Answer { Absent, Ask, Stale };

    // Stamps younger than this, when the names are read, may still get a second change in the same tick of the clock.
    static constexpr uint64_t kQuietTime = 2 * 10'000'000ull;     // in 100 ns
    static constexpr uint64_t kClockSlack = 1 * 10'000'000ull;
    static constexpr uint64_t kRetryMs = 2'000;                   // a folder that changed too recently
    static constexpr uint64_t kLongRetryMs = 60'000;              // a path that cannot be answered for
    static constexpr size_t kMaxPaths = 16'384;
    static constexpr size_t kMaxFolders = 4'096;                  // handles kept open
    static constexpr size_t kMaxNames = 8'192;                    // in one folder; listing more would hold up a frame
    static constexpr size_t kListBytes = 64 * 1024;

    DirCache() : listBuffer_(kListBytes / sizeof(uint64_t)) {}

    Answer answerFrom(const Entry& entry, std::string_view name, uint64_t ticks) const;
    static bool unchanged(const Entry& folder);
    Entry* resolve(const std::string& folder, size_t rootLength, uint64_t ticks);
    Entry& entryFor(std::string_view path);
    void freshen(Entry& entry, std::string_view path, uint64_t ticks);
    void open(Entry& entry, const std::string& path, uint64_t ticks);
    void read(Entry& folder, uint64_t ticks);
    bool readNames(HANDLE folder, NameSet& names);
    void clear();

    std::atomic<bool> enabled_{true};
    mutable std::shared_mutex mutex_;   // guards everything below but the counters
    std::unordered_map<std::string, std::unique_ptr<Entry>, TextHash, std::equal_to<>> entries_;
    size_t openFolders_ = 0;
    std::vector<uint64_t> listBuffer_;   // aligned for the directory records
    std::atomic<uint64_t> answered_{0}, asked_{0}, folderReads_{0};
};

}   // namespace g64fs
