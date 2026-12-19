// The file name table behind FindOrAddFileName, FindFileName, String and GetPathIndex. A name is split into its
// directory and its file part, each interned once without regard to case; the handle holds both indices, so callers
// can keep a 4-byte token for a path.
#pragma once
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace g64fs {

// Same layout as the stock handle: the directory symbol in the low 16 bits, the file symbol in the high 16.
// Zero is not a valid handle, so zero means "not found".
using FileNameHandle = uint32_t;
constexpr FileNameHandle kNoFileName = 0;

class NameTable {
public:
    FileNameHandle findOrAdd(std::string_view name);
    FileNameHandle find(std::string_view name) const;
    // The name as stored: backslashes, the case it was first added with. False if the handle is unknown.
    bool toString(FileNameHandle handle, std::string& out) const;
    static int pathIndexOf(FileNameHandle handle) { return static_cast<int>(handle & 0xFFFFu); }

private:
    static constexpr size_t kMaxSymbols = 0xFFFF;

    struct Split {
        std::string directory;   // with a trailing backslash
        std::string file;
    };
    static Split split(std::string_view name);
    // Symbols are numbered from 1 in the order the strings were first seen.
    uint32_t internLocked(const std::string& text);
    uint32_t findSymbolLocked(const std::string& text) const;

    mutable std::mutex mutex_;
    std::vector<std::string> strings_;                        // symbol - 1 -> text as first added
    std::unordered_map<std::string, uint32_t> symbolsByKey_;  // lower-case text -> symbol
};

}   // namespace g64fs
