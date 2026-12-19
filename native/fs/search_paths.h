// The ordered list of places a relative file name is looked up: loose directories and VPK packs, each
// tagged with a path ID. Readers take an immutable snapshot, so a lookup never blocks on a writer and
// never sees a half-changed list.
#pragma once
#include "abi.h"
#include "pack.h"

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace g64fs {

struct SearchPath {
    std::string root;                  // absolute directory, or the pack file
    std::string pathId;                // lower case; empty when added without one
    std::shared_ptr<Pack> pack;        // null for a loose directory
    int priority = 1;                  // the store id of the stock node: the list is ordered by it (see AddType)
    bool addonFallback = false;        // the stock node's flag for the addon layer
    bool isPack() const { return pack != nullptr; }
    // The zip inside a map: the only pack the PATH_IS_PACKFILE filters treat as a pack (a VPK is not one for them).
    bool isMapPack() const { return pack && pack->kind() == PackKind::MapPack; }
};
using SearchPathPtr = std::shared_ptr<const SearchPath>;

struct SearchPathSet {
    std::vector<SearchPathPtr> paths;             // lookup order
    std::vector<std::string> requestOnlyPathIds;  // lower case; searched only when named
};

class SearchPaths {
public:
    SearchPaths();

    // Adds a directory, or a pack when `path` ends in ".vpk", ".gma" or ".bsp". A path already present under the same ID is ignored.
    // A map has one pack at a time, as for the stock DLL: mounting a map removes the pack of the previous one.
    // An entry already present under the same ID is removed and added again, as the stock DLL does.
    // `mounted` is the pack the caller has parsed already; without it a pack path is parsed here.
    void add(std::string_view path, std::string_view pathId, int addType, std::shared_ptr<Pack> mounted = nullptr);
    void add(std::string_view path, std::string_view pathId, AddType where, std::shared_ptr<Pack> mounted = nullptr) {
        add(path, pathId, static_cast<int>(where), std::move(mounted));
    }
    // Removes the entries whose priority is `storeId >> 1` (the argument of RemoveSearchPathsByStoreId).
    void removeStoreId(int storeId);
    // Removes the entries equal to `path` with the given ID (any ID when `pathId` is null). True if one was removed.
    bool remove(std::string_view path, const char* pathId);
    void removeAll();
    void removePathId(std::string_view pathId);
    void removeMapPacks();
    void markRequestOnly(std::string_view pathId, bool requestOnly);

    std::shared_ptr<const SearchPathSet> snapshot() const;

    // True if `entry` takes part in a lookup that names `pathId`, in any case (null: every path that is not request-only).
    static bool takesPart(const SearchPathSet& set, const SearchPath& entry, const char* pathId);

private:
    template <class Edit>
    void edit(Edit&& change);

    mutable std::mutex mutex_;
    std::shared_ptr<const SearchPathSet> current_;
};

// Absolute form of a directory or file path: backslashes, no trailing slash.
std::string makeAbsolutePath(std::string_view path);

}   // namespace g64fs
