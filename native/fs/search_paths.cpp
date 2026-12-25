#include "search_paths.h"

#include "bsp_pack.h"
#include "gma.h"
#include "path.h"
#include "report.h"
#include "vpk.h"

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
    // The stock DLL takes the ID BSP for the map pack among the GAME paths (filesystem_stdio 158EA); nothing is ever added under it.
    // The engine reads the baked vertex colours of the static props (sp_N.vhv) through it.
    if (pathId && equalsNoCase(pathId, "BSP")) return entry.isMapPack() && entry.pathId == "game";
    if (pathId) return equalsNoCase(entry.pathId, pathId);
    return std::find(set.requestOnlyPathIds.begin(), set.requestOnlyPathIds.end(), entry.pathId) == set.requestOnlyPathIds.end();
}

namespace {

// Mounts the pack a path names, by its extension; null when `root` names a directory or the pack cannot be mounted.
// A map without a pack to mount (BspPack::mount returns null and no error) is not worth a report.
std::shared_ptr<Pack> mountPack(const std::string& root) {
    std::string error;
    std::shared_ptr<Pack> pack;
    if (endsWithNoCase(root, ".vpk")) pack = VpkArchive::mount(root, error);
    else if (endsWithNoCase(root, ".gma")) pack = GmaArchive::mount(root, error);
    else if (endsWithNoCase(root, ".bsp")) pack = BspPack::mount(root, error);
    else return nullptr;
    if (!pack && !error.empty()) report("filesystem: cannot mount %s: %s\n", root.c_str(), error.c_str());
    return pack;
}

bool isPackPath(const std::string& root) {
    return endsWithNoCase(root, ".vpk") || endsWithNoCase(root, ".gma") || endsWithNoCase(root, ".bsp");
}

bool samePlace(const SearchPath& entry, const SearchPath& other) {
    return entry.pathId == other.pathId && _stricmp(entry.root.c_str(), other.root.c_str()) == 0;
}

}   // namespace

void SearchPaths::add(std::string_view path, std::string_view pathId, int addType, std::shared_ptr<Pack> mounted) {
    auto entry = std::make_shared<SearchPath>();
    entry->root = makeAbsolutePath(path);
    entry->pathId = toLowerAscii(pathId);
    entry->addonFallback = (addType & kAddTypeAddonFallback) != 0;
    const int shifted = (addType & ~kAddTypeAddonFallback) >> 1;
    // Without a store id a map comes behind the game's own paths and its loose files win (measured on the stock DLL).
    entry->priority = shifted != 0 ? shifted : endsWithNoCase(entry->root, ".bsp") ? 3 : 1;
    const bool atTail = (addType & kAddTypeTail) != 0;
    if (isPackPath(entry->root)) {
        // The same pack under the same ID is not parsed a second time: the mounted pack moves to its new place.
        entry->pack = std::move(mounted);
        const std::shared_ptr<const SearchPathSet> current = snapshot();
        for (const SearchPathPtr& existing : current->paths)
            if (!entry->pack && samePlace(*existing, *entry)) entry->pack = existing->pack;
        if (!entry->pack) {
            // The stock DLL drops the pack of the current map as soon as another map is added, even when the new map has no pack to mount.
            if (endsWithNoCase(entry->root, ".bsp")) removeMapPacks();
            entry->pack = mountPack(entry->root);
            if (!entry->pack) return;
        }
    }
    edit([&](SearchPathSet& set) {
        const auto same = std::remove_if(set.paths.begin(), set.paths.end(), [&](const SearchPathPtr& existing) { return samePlace(*existing, *entry); });
        set.paths.erase(same, set.paths.end());
        const auto position = std::find_if(set.paths.begin(), set.paths.end(), [&](const SearchPathPtr& existing) {
            return atTail ? existing->priority > entry->priority : existing->priority >= entry->priority;
        });
        set.paths.insert(position, entry);
        return true;
    });
}

void SearchPaths::removeStoreId(int storeId) {
    const int priority = storeId >> 1;
    edit([&](SearchPathSet& set) {
        const auto last = std::remove_if(set.paths.begin(), set.paths.end(), [&](const SearchPathPtr& entry) { return entry->priority == priority; });
        const bool removed = last != set.paths.end();
        set.paths.erase(last, set.paths.end());
        return removed;
    });
}

void SearchPaths::removeMapPacks() {
    edit([](SearchPathSet& set) {
        const auto last = std::remove_if(set.paths.begin(), set.paths.end(), [](const SearchPathPtr& entry) { return entry->isMapPack(); });
        const bool removed = last != set.paths.end();
        set.paths.erase(last, set.paths.end());
        return removed;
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
