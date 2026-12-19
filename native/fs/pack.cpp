#include "pack.h"

#include "path.h"

namespace g64fs {
namespace {

constexpr uint64_t kFnvBasis = 14695981039346656037ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

uint64_t hashPath(std::string_view path) {
    uint64_t hash = kFnvBasis;
    for (const char c : path) hash = (hash ^ static_cast<unsigned char>(c)) * kFnvPrime;
    return hash;
}

}   // namespace

size_t PathIndex::PathHash::operator()(std::string_view path) const { return static_cast<size_t>(hashPath(path)); }

PathIndex::PathIndex() {
    directories_.push_back(Directory{});
    directoryIds_.emplace(std::string(), 0);
}

uint32_t PathIndex::directoryIndex(std::string_view path) {
    const auto found = directoryIds_.find(path);
    if (found != directoryIds_.end()) return found->second;
    std::string_view parentPath, leaf;
    splitDirectoryAndName(path, parentPath, leaf);
    const uint32_t parent = directoryIndex(parentPath);
    const uint32_t index = static_cast<uint32_t>(directories_.size());
    directories_.push_back(Directory{std::string(path), {}, {}});
    directoryIds_.emplace(std::string(path), index);
    directories_[parent].subdirectories.push_back(index);
    return index;
}

bool PathIndex::addFile(std::string_view path, uint32_t directory) {
    if (path.size() > kMaxPathLength) return false;
    directories_[directory].files.push_back(static_cast<PackEntryId>(files_.size()));
    files_.push_back({static_cast<uint32_t>(names_.size()), static_cast<uint32_t>(path.size())});
    names_.append(path);
    return true;
}

bool PathIndex::addFile(std::string_view path) {
    std::string_view directory, name;
    splitDirectoryAndName(path, directory, name);
    return path.size() <= kMaxPathLength && addFile(path, directoryIndex(directory));
}

void PathIndex::finish() {
    size_t size = 16;
    while (size < files_.size() * 2) size *= 2;
    lookupTable_.assign(size, 0);
    for (uint32_t i = 0; i < files_.size(); ++i) {
        size_t slot = hashPath(filePath(i)) & (size - 1);
        while (lookupTable_[slot] != 0) slot = (slot + 1) & (size - 1);
        lookupTable_[slot] = i + 1;
    }
}

PackEntryId PathIndex::find(std::string_view path) const {
    const size_t mask = lookupTable_.size() - 1;
    for (size_t slot = hashPath(path) & mask; lookupTable_[slot] != 0; slot = (slot + 1) & mask) {
        const PackEntryId candidate = lookupTable_[slot] - 1;
        if (filePath(candidate) == path) return candidate;
    }
    return kNoPackEntry;
}

std::string_view PathIndex::leafName(std::string_view path) {
    std::string_view directory, name;
    splitDirectoryAndName(path, directory, name);
    return name;
}

}   // namespace g64fs
