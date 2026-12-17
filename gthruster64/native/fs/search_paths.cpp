#include "search_paths.h"

#include "path.h"
#include "report.h"

#include <algorithm>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace g64fs {

std::string makeAbsolutePath(std::string_view path) {
    const std::string source(path);
    char full[MAX_PATH * 2];
    const DWORD length = GetFullPathNameA(source.c_str(), sizeof full, full, nullptr);
    return toOsSeparators(length != 0 && length < sizeof full ? std::string_view(full, length) : std::string_view(source));
}

SearchPaths::SearchPaths() : current_(std::make_shared<const SearchPathSet>()) {}

std::shared_ptr<const SearchPathSet> SearchPaths::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

template <class Edit>
void SearchPaths::edit(Edit&& change) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto next = std::make_shared<SearchPathSet>(*current_);
    if (change(*next)) current_ = std::move(next);
}

bool SearchPaths::takesPart(const SearchPathSet& set, const SearchPath& entry, const char* pathId) {
    if (pathId) return equalsNoCase(entry.pathId, pathId);
    return std::find(set.requestOnlyPathIds.begin(), set.requestOnlyPathIds.end(), entry.pathId) == set.requestOnlyPathIds.end();
}

void SearchPaths::add(std::string_view path, std::string_view pathId, AddType where) {
    auto entry = std::make_shared<SearchPath>();
    entry->root = makeAbsolutePath(path);
    entry->pathId = toLowerAscii(pathId);
    if (endsWithNoCase(entry->root, ".vpk")) {
        std::string error;
        entry->pack = VpkArchive::mount(entry->root, error);
        if (!entry->pack) {
            report("filesystem: cannot mount %s: %s\n", entry->root.c_str(), error.c_str());
            return;
        }
    }
    edit([&](SearchPathSet& set) {
        for (const SearchPathPtr& existing : set.paths)
            if (existing->pathId == entry->pathId && _stricmp(existing->root.c_str(), entry->root.c_str()) == 0) return false;
        if (where == AddType::ToHead) set.paths.insert(set.paths.begin(), entry);
        else set.paths.push_back(entry);
        return true;
    });
}

bool SearchPaths::remove(std::string_view path, const char* pathId) {
    const std::string root = makeAbsolutePath(path);
    const std::string id = pathId ? toLowerAscii(pathId) : std::string();
    bool removed = false;
    edit([&](SearchPathSet& set) {
        const auto matches = [&](const SearchPathPtr& entry) {
            return _stricmp(entry->root.c_str(), root.c_str()) == 0 && (!pathId || entry->pathId == id);
        };
        const auto last = std::remove_if(set.paths.begin(), set.paths.end(), matches);
        removed = last != set.paths.end();
        set.paths.erase(last, set.paths.end());
        return removed;
    });
    return removed;
}

void SearchPaths::removeAll() {
    edit([](SearchPathSet& set) {
        set.paths.clear();
        return true;
    });
}

void SearchPaths::removePathId(std::string_view pathId) {
    const std::string id = toLowerAscii(pathId);
    edit([&](SearchPathSet& set) {
        const auto last = std::remove_if(set.paths.begin(), set.paths.end(), [&](const SearchPathPtr& entry) { return entry->pathId == id; });
        const bool removed = last != set.paths.end();
        set.paths.erase(last, set.paths.end());
        return removed;
    });
}

void SearchPaths::markRequestOnly(std::string_view pathId, bool requestOnly) {
    const std::string id = toLowerAscii(pathId);
    edit([&](SearchPathSet& set) {
        const auto found = std::find(set.requestOnlyPathIds.begin(), set.requestOnlyPathIds.end(), id);
        if (requestOnly == (found != set.requestOnlyPathIds.end())) return false;
        if (requestOnly) set.requestOnlyPathIds.push_back(id);
        else set.requestOnlyPathIds.erase(found);
        return true;
    });
}

}   // namespace g64fs
