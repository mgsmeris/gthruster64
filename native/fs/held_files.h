// Files read ahead of the opens that want them (files_ahead.h). A few threads of this DLL open and read a list of small files side
// by side; FileSystem::open then takes the content from here instead of opening the file.
//
// An open looks its name up in the search paths as always. Only then, when the file found is the one that was read, with the same
// path, size and last write time, is its content handed out, once. So the order of the paths, the files that do not exist and the
// errors are those of an open without this. A file this DLL writes, renames or deletes is dropped, since a write can leave size
// and time as they were.
//
// The threads are neither jobs of the core nor g64stream workers: opening a file blocks, for milliseconds where a virus scanner
// looks at it, and a blocked worker would be missing for the rest of the load.
#pragma once
#include "files_ahead.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace g64fs {

class FileSystem;
struct Location;

using FileContent = std::vector<uint8_t>;

class HeldFiles {
public:
    static HeldFiles& instance();

    void begin(const FileSystem& fileSystem, const FileWant* wants, uint32_t count);
    bool end(FilesAheadStats& stats);

    // The content of the loose file `location`, which was looked up as `name` and `pathId`; null when it is not held. Waits for a
    // file that is being read at the moment.
    std::shared_ptr<const FileContent> take(std::string_view name, const char* pathId, const Location& location);

    // While it lives, the file `osPath` is being changed by this DLL: nothing read before or meanwhile is handed out.
    class Change {
    public:
        explicit Change(const std::string& osPath);
        Change(const Change&) = delete;
        Change& operator=(const Change&) = delete;
        ~Change();

    private:
        std::string path_;
    };

    // For a change that can reach more than one file.
    void dropAll();

private:
    struct Batch;
    struct Item;

    HeldFiles() = default;
    static void readBatch(const FileSystem& fileSystem, std::shared_ptr<Batch> batch);

    std::mutex mutex_;                     // guards all below, and the batch
    std::condition_variable itemRead_;
    std::shared_ptr<Batch> batch_;         // the threads that read it keep it too
    std::atomic<bool> active_{false};      // whether there is a batch, for the opens outside a load
    uint64_t changes_ = 0;                 // counted when a change begins and when it ends
    std::vector<std::string> changing_;    // comparable paths of the files being changed
};

}   // namespace g64fs
