#include "name_table.h"

#include "path.h"

namespace g64fs {

NameTable::Split NameTable::split(std::string_view name) {
    std::string normalized(name);
    for (char& c : normalized)
        if (c == '/') c = '\\';
    const size_t slash = normalized.find_last_of('\\');
    if (slash == std::string::npos) return {std::string(), std::move(normalized)};
    return {normalized.substr(0, slash + 1), normalized.substr(slash + 1)};
}

uint32_t NameTable::findSymbolLocked(const std::string& text) const {
    const auto found = symbolsByKey_.find(toLowerAscii(text));
    return found == symbolsByKey_.end() ? 0 : found->second;
}

uint32_t NameTable::internLocked(const std::string& text) {
    if (const uint32_t existing = findSymbolLocked(text)) return existing;
    if (strings_.size() >= kMaxSymbols) return 0;   // a symbol must fit the 16 bits of the handle
    strings_.push_back(toLowerAscii(text));
    const uint32_t symbol = static_cast<uint32_t>(strings_.size());
    symbolsByKey_.emplace(toLowerAscii(text), symbol);
    return symbol;
}

FileNameHandle NameTable::findOrAdd(std::string_view name) {
    if (name.empty()) return kNoFileName;
    const Split parts = split(name);
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t directory = internLocked(parts.directory);
    const uint32_t file = internLocked(parts.file);
    return directory && file ? (file << 16) | directory : kNoFileName;
}

FileNameHandle NameTable::find(std::string_view name) const {
    if (name.empty()) return kNoFileName;
    const Split parts = split(name);
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t directory = findSymbolLocked(parts.directory);
    const uint32_t file = findSymbolLocked(parts.file);
    return directory && file ? (file << 16) | directory : kNoFileName;
}

bool NameTable::toString(FileNameHandle handle, std::string& out) const {
    const uint32_t directory = handle & 0xFFFFu;
    const uint32_t file = handle >> 16;
    std::lock_guard<std::mutex> lock(mutex_);
    if (directory == 0 || file == 0 || directory > strings_.size() || file > strings_.size()) return false;
    out = strings_[directory - 1] + strings_[file - 1];
    return true;
}

}   // namespace g64fs
