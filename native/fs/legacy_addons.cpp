// The legacy addon object (LegacyAddons::FileSystem, stock vtable B07E0, 2 slots, object at the stock file system + 0x670): the
// folders of <game>\addons are mounted as search paths and kept in a list for the gamemode object and the game's server module.
// docs/fs-rewrite.md ("Gamemode, LegacyAddons and Language") lists the stock RVA of every slot.
#include "legacy_addons.h"

#include "game_interface.h"

#include <array>
#include <string>
#include <string_view>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

extern "C" {
__declspec(dllimport) void Msg(const char* format, ...);
__declspec(dllimport) void Warning(const char* format, ...);
}

namespace g64fs {
namespace {

constexpr const char* kGamePathId = "GAME";
constexpr const char* kThirdPartyPathId = "thirdparty";
constexpr const char* kModPathId = "MOD";

// The AddSearchPath types of an addon folder: priority 4, or 9 for a folder that carries files of the game itself, always at the
// tail of its priority. The store ids are the ones RemoveSearchPathsByStoreId takes.
constexpr int kNormalType = 8;
constexpr int kLoweredType = 0x12;
constexpr int kNormalStoreId = 8;
constexpr int kLoweredStoreId = 0x12;

// A folder that holds every file of one of these sets replaces part of the game: it is mounted below the game's own files.
struct GameFileSet {
    std::array<std::string_view, 3> files;
    const char* warning;
};
constexpr GameFileSet kGameFileSets[] = {
    {{"/scripts/game_sounds_manifest.txt", "/scripts/game_sounds_physics.txt", "/scripts/propdata.txt"}, "\tAddon contain game scripts?! Lowering mount priority.\n"},
    {{"/scripts/kb_act.lst", "/scripts/kb_def.lst", "/scripts/soundmixers.txt"}, "\tAddon contain game scripts?! Lowering mount priority. (2)\n"},
    {{"/resource/loadingdialog.res", "/resource/clientscheme.res", "/resource/gamemenu.res"}, "\tAddon contains game resources?! Lowering mount priority.\n"},
};

struct LegacyAddonsObject {
    void** vtable;
    ListContainer list;   // +8, +0x10
};

FileSystem* g_files = nullptr;
LegacyAddonsObject g_object;

LegacyAddonNode* asNode(ListNode* link) { return reinterpret_cast<LegacyAddonNode*>(link); }

void clearList() {
    ListNode* const head = g_object.list.head;
    for (ListNode* link = head->next; link != head;) {
        ListNode* const next = link->next;
        delete asNode(link);
        link = next;
    }
    head->next = head->previous = head;
    g_object.list.size = 0;
}

void appendNode(LegacyAddonNode* node) {
    ListNode* const head = g_object.list.head;
    node->links.next = head;
    node->links.previous = head->previous;
    head->previous->next = &node->links;
    head->previous = &node->links;
    ++g_object.list.size;
}

bool fileExists(const std::string& path) {
    Location location;
    return g_files->locateFile(path, nullptr, kFilterNone, location);
}

bool hasAll(const std::string& folder, const GameFileSet& set) {
    for (const std::string_view name : set.files)
        if (!fileExists(folder + std::string(name))) return false;
    return true;
}

// Mounts one folder under GAME and thirdparty; returns the node that records it.
LegacyAddonNode* mountFolder(const std::string& name, const std::string& relativePath, const std::string& fullPath) {
    int type = kNormalType;
    for (const GameFileSet& set : kGameFileSets) {
        if (!hasAll(fullPath, set)) continue;
        Warning("%s", set.warning);
        type = kLoweredType;
    }
    g_files->searchPaths().add(fullPath, kGamePathId, type | kAddTypeTail);
    g_files->searchPaths().add(fullPath, kThirdPartyPathId, type | kAddTypeTail);

    auto* node = new LegacyAddonNode{};
    node->name = name;
    node->path = relativePath;
    if (g_files->locateDirectory(fullPath + "/lua", nullptr)) node->luaPath = relativePath + "/lua";
    if (g_files->locateDirectory(fullPath + "/gamemodes", nullptr)) node->gamemodesPath = relativePath + "/gamemodes";
    return node;
}

// Slot 0 (DA90): forgets the folders and mounts those of <game>\addons again.
void scanAddons(LegacyAddonsObject*) {
    clearList();
    g_files->searchPaths().removeStoreId(kNormalStoreId);
    g_files->searchPaths().removeStoreId(kLoweredStoreId);

    FindHandle handle = kInvalidFindHandle;
    for (const char* found = g_files->findFirst(modDirectory(*g_files) + "\\addons\\*", nullptr, handle); found; found = g_files->findNext(handle)) {
        if (!g_files->findIsDirectory(handle)) continue;
        const std::string name = found;
        if (name.front() == '.') continue;
        const std::string relativePath = "addons/" + name;
        std::string fullPath;
        PathType pathType;
        if (!g_files->relativeToFullPath(relativePath, kModPathId, kFilterNone, fullPath, pathType) || fullPath.empty()) continue;

        Msg("Adding Filesystem Addon '%s'\n", relativePath.c_str());
        appendNode(mountFolder(name, relativePath, fullPath));
    }
    g_files->findClose(handle);
}

// Slot 1 (66D0).
ListContainer* addonList(LegacyAddonsObject* self) { return &self->list; }

}   // namespace

const ListContainer& legacyAddonList() { return g_object.list; }

std::string modDirectory(const FileSystem& files) {
    if (void* const game = gameInterface()) return callVirtual<const char*>(game, game_slot::GameDirectory);
    std::string paths;
    files.searchPathList(kModPathId, false, paths);
    std::string path = paths.substr(0, paths.find(';'));
    while (!path.empty() && (path.back() == '\\' || path.back() == '/')) path.pop_back();
    return path;
}

void* createLegacyAddonsObject(FileSystem& files, void** table) {
    g_files = &files;
    g_object.list.head = newEmptySentinel();
    g_object.list.size = 0;
    table[0] = reinterpret_cast<void*>(&scanAddons);
    table[1] = reinterpret_cast<void*>(&addonList);
    g_object.vtable = table;
    return &g_object;
}

}   // namespace g64fs
