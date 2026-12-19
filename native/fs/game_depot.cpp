// GameDepot::System (stock vtable AFA08, 7 slots): the list of other Source games whose content can be mounted, the choice of which
// are mounted (cfg/mountdepots.txt) and the mounting itself. The RVAs in the comments are those of the stock filesystem_stdio.dll.
#include "game_depot_table.h"
#include "game_interface.h"
#include "key_values.h"
#include "steam.h"
#include "subsystem_objects.h"
#include "subsystems.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <list>
#include <string>
#include <string_view>
#include <vector>

void DevMsg(const char* format, ...);

namespace g64fs {

void* gameBaseInterface();

namespace {

constexpr const char* kDepotFile = "cfg/mountdepots.txt";
constexpr const char* kDepotPathId = "DEFAULT_WRITE_PATH";
constexpr const char* kDepotRoot = "gamedepotsystem";
constexpr const char* kGamePathId = "GAME";
constexpr std::string_view kPackSuffix = "_000.vpk";
constexpr std::string_view kSourceEngineFolder = "sourceengine";
constexpr std::string_view kBaseGameFolder = "hl2";

// The AddSearchPath types of the stock mounting: odd is the tail, the upper bits are the priority.
constexpr int kFallbackHead = 0xe;    // priority 7
constexpr int kFallbackTail = 0xf;
constexpr int kMountedHead = 0x14;    // priority 10
constexpr int kMountedTail = 0x15;

// An entry of the list the callers walk through slot 5. The stock node is two links and a 0x60-byte payload.
struct Depot {
    uint32_t appId;
    std::string title;
    std::string folder;
    bool mounted;
    bool hasPak01;
    bool subscribed;
    bool installed;
    bool mayBeFallback;
    std::list<std::string> extraFolders;
};
struct DepotNode : ListNode {
    Depot depot;
};
static_assert(offsetof(DepotNode, depot) == 0x10 && offsetof(Depot, title) == 8 && offsetof(Depot, folder) == 0x28 && offsetof(Depot, mounted) == 0x48 &&
              offsetof(Depot, mayBeFallback) == 0x4c && offsetof(Depot, extraFolders) == 0x50 && sizeof(DepotNode) == 0x70,
              "the node layout the stock callers read");

struct GameDepotObject {
    void** vtable;
    ListNode* head;     // +8: the sentinel of the node list
    size_t count;       // +0x10
    int changeCount;    // +0x18
    std::string baseDirectory;
    bool listBuilt;
};
static_assert(offsetof(GameDepotObject, head) == 8 && offsetof(GameDepotObject, changeCount) == 0x18, "the layout the stock callers read");

FileSystem* g_files = nullptr;
GameDepotObject g_depot;

template <class Visit>
void forEachDepot(GameDepotObject* self, Visit&& visit) {
    for (ListNode* node = self->head->next; node != self->head; node = node->next) visit(static_cast<DepotNode*>(node)->depot);
}

void buildList(GameDepotObject* self) {
    for (const DepotRecord& record : depotRecords()) {
        DepotNode* const node = new DepotNode{{nullptr, nullptr}, {record.appId, std::string(record.title), std::string(record.folder), record.mounted,
                                                                   record.hasPak01, false, false, record.mayBeFallback, {}}};
        for (const std::string_view extra : record.extraFolders) node->depot.extraFolders.emplace_back(extra);
        node->previous = self->head->previous;
        node->next = self->head;
        self->head->previous->next = node;
        self->head->previous = node;
        ++self->count;
    }
}

void addPath(const std::string& path, const std::string& pathId, int type) { g_files->searchPaths().add(path, pathId, type); }
void addPack(const std::string& pack, const std::string& pathId, int type) { g_files->searchPaths().add(pack + ".vpk", pathId, type); }
void markRequestOnly(const std::string& pathId) { g_files->searchPaths().markRequestOnly(pathId, true); }

bool endsWith(std::string_view text, std::string_view suffix) { return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix; }

// 4A60: every "<name>_000.vpk" of the folder, then the folder itself, each under GAME and under the game's own path ID.
void mountFolder(const Depot& depot, const std::string& path, bool fallback) {
    const int type = fallback ? kFallbackTail : kMountedTail;
    const std::string pattern = path + "\\*.vpk";
    DevMsg("MountableGame looking in '%s'...\n", pattern.c_str());

    WIN32_FIND_DATAA found;
    const HANDLE search = FindFirstFileA(pattern.c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            const std::string_view name = found.cFileName;
            if (name[0] == '.' || !endsWith(name, kPackSuffix)) continue;
            std::string pack = path + '\\' + std::string(name);
            DevMsg("MountableGame adding '%s'\n", pack.c_str());
            for (size_t at = pack.find(kPackSuffix); at != std::string::npos; at = pack.find(kPackSuffix, at)) pack.erase(at, kPackSuffix.size());
            addPack(pack, kGamePathId, type);
            addPack(pack, depot.folder, type);
        } while (FindNextFileA(search, &found));
        FindClose(search);
    }

    DevMsg("MountableGame adding path '%s'\n", depot.folder.c_str());
    if (fallback) {
        addPath(path, depot.folder, kFallbackTail);
        addPath(path, kGamePathId, kFallbackTail);
    } else {
        addPath(path, kGamePathId, kMountedTail);
        addPath(path, depot.folder, kMountedTail);
    }
    markRequestOnly(depot.folder);
}

// 6C00: the content folders of an installed game, the extra ones first. False when Steam has no install folder for it.
bool mountInstalledContent(const Depot& depot, bool fallback) {
    const std::string installDirectory = SteamApps::instance().installDirectory(depot.appId);
    if (installDirectory.empty()) return false;
    const std::string base = installDirectory + '\\';
    for (const std::string& extra : depot.extraFolders) mountFolder(depot, base + extra, fallback);
    mountFolder(depot, base + depot.folder, fallback);
    return true;
}

// 6760: mounts a game from its Steam install folder. Without one, every game but the base game (hl2) adds its folder relative to
// the working directory.
bool mountGame(const Depot& depot, bool fallback) {
    DevMsg("Mounting game '%s' (%s, %i)...\n", depot.title.c_str(), depot.folder.c_str(), static_cast<int>(depot.appId));
    if (mountInstalledContent(depot, fallback)) return true;
    if (depot.folder == kBaseGameFolder) return false;

    addPath(depot.folder, kGamePathId, fallback ? kFallbackTail : kMountedTail);
    addPath(depot.folder, depot.folder, fallback ? kFallbackHead : kMountedHead);
    markRequestOnly(depot.folder);
    if (depot.hasPak01) addPack("pak01", depot.folder, kMountedTail);
    return true;
}

// The folder that holds sourceengine\content_<game>.vpk: the game says where it is; without a game interface it is the install folder
// BuildSearchPaths was given.
std::string contentBaseDirectory(const GameDepotObject* self) {
    if (void* const game = gameInterface()) return callVirtual<const char*>(game, game_slot::ContentDirectory);
    return self->baseDirectory;
}

// 68F0: mounts the game from the content pack that ships with the engine, when the game itself is not available.
void mountFromEnginePack(GameDepotObject* self, const Depot& depot) {
    DevMsg("Mounting game '%s' as fallback (%s, %i)...\n", depot.title.c_str(), depot.folder.c_str(), static_cast<int>(depot.appId));
    std::string pack = contentBaseDirectory(self) + '\\' + std::string(kSourceEngineFolder) + "\\content_" + depot.folder + ".vpk";
    g_files->searchPaths().add(pack, kGamePathId, kMountedTail);
    g_files->searchPaths().add(pack, depot.folder, kMountedTail);
    markRequestOnly(depot.folder);
}

// ---------------------------------------------------------------------------------------------
// Slots

// Slot 2 (7120): writes the mounted games to cfg/mountdepots.txt.
void saveSelection(GameDepotObject* self) {
    std::vector<FlagEntry> entries;
    forEachDepot(self, [&](const Depot& depot) {
        if (depot.mounted) entries.push_back({depot.folder, 1});
    });
    saveFlagEntries(gameBaseInterface(), kDepotRoot, kDepotFile, kDepotPathId, entries);
}

// Slot 1 (4A20, 7220): builds the list once, asks Steam which games are owned and installed, takes the mounted flags from
// cfg/mountdepots.txt (written from the defaults when it is missing), then drops the search paths of an earlier mount.
void refresh(GameDepotObject* self) {
    if (!self->listBuilt) {
        self->listBuilt = true;
        buildList(self);
        SteamApps& steam = SteamApps::instance();
        forEachDepot(self, [&](Depot& depot) {
            depot.subscribed = steam.isSubscribedApp(depot.appId);
            depot.installed = depot.subscribed && steam.isAppInstalled(depot.appId) && !steam.installDirectory(depot.appId).empty();
        });

        Location existing;
        if (!g_files->locateFile(kDepotFile, kDepotPathId, kFilterNone, existing)) {
            saveSelection(self);
        } else {
            std::vector<FlagEntry> entries;
            if (loadFlagEntries(gameBaseInterface(), kDepotRoot, kDepotFile, kDepotPathId, entries)) {
                forEachDepot(self, [](Depot& depot) { depot.mounted = false; });
                for (const FlagEntry& entry : entries)
                    forEachDepot(self, [&](Depot& depot) {
                        if (depot.folder == entry.name && entry.value != 0) depot.mounted = true;
                    });
            }
        }
    }
    g_files->searchPaths().removeStoreId(kFallbackHead);
    g_files->searchPaths().removeStoreId(kMountedHead);
}

// Slot 0 (70B0): refreshes, then mounts every game that is owned, installed and selected; a game that may fall back mounts
// from the engine's content pack when it is not mounted that way.
void mountAll(GameDepotObject* self) {
    refresh(self);
    forEachDepot(self, [&](const Depot& depot) {
        if (depot.subscribed && depot.installed && depot.mounted) mountGame(depot, false);
        else if (depot.mayBeFallback) mountFromEnginePack(self, depot);
    });
}

// Slot 3 (71F0): selects or deselects the depots of an app id and counts the changes.
void setMounted(GameDepotObject* self, uint32_t appId, bool mounted) {
    forEachDepot(self, [&](Depot& depot) {
        if (depot.appId != appId) return;
        if (depot.mounted != mounted) ++self->changeCount;
        depot.mounted = mounted;
    });
}

// Slot 4 (66F0): the names mount.cfg lists are depots that are mounted.
void markMountedByName(GameDepotObject* self, const std::string& name) {
    forEachDepot(self, [&](Depot& depot) {
        if (depot.folder == name) depot.mounted = true;
    });
}

void* depotList(GameDepotObject* self) { return &self->head; }
int depotChangeCount(GameDepotObject* self) { return self->changeCount; }

}   // namespace

void GameDepot::markMounted(std::string_view name) {
    markMountedByName(&g_depot, std::string(name));
}

void GameDepot::setBaseDirectory(std::string_view directory) { g_depot.baseDirectory = directory; }

GameDepot& gameDepot() {
    static GameDepot instance;
    return instance;
}

void* createGameDepotObject(FileSystem& files, void** table) {
    g_files = &files;
    table[0] = reinterpret_cast<void*>(&mountAll);
    table[1] = reinterpret_cast<void*>(&refresh);
    table[2] = reinterpret_cast<void*>(&saveSelection);
    table[3] = reinterpret_cast<void*>(&setMounted);
    table[4] = reinterpret_cast<void*>(&markMountedByName);
    table[5] = reinterpret_cast<void*>(&depotList);
    table[6] = reinterpret_cast<void*>(&depotChangeCount);
    g_depot.vtable = table;
    g_depot.head = newEmptySentinel();
    g_depot.count = 0;
    g_depot.changeCount = 0;
    g_depot.listBuilt = false;
    return &g_depot;
}

}   // namespace g64fs
