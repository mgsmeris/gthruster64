// The gamemode object (Gamemode::FileSystem, stock vtable B0038, 10 slots, object at the stock file system + 0x5D8): the list of the
// gamemodes under gamemodes/, the current one, and the content folders a gamemode and its bases bring along.
// docs/fs-rewrite.md ("Gamemode, LegacyAddons and Language") lists the stock RVA of every slot and what is left out.
#include "console.h"
#include "game_interface.h"
#include "gamemode_file.h"
#include "language.h"
#include "legacy_addons.h"
#include "path.h"
#include "subsystem_objects.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

extern "C" {
__declspec(dllimport) void Msg(const char* format, ...);
__declspec(dllimport) void Warning(const char* format, ...);
void* CreateInterface(const char* name, int* returnCode);
}

namespace g64fs {

void* gameBaseInterface();

namespace {

constexpr const char* kGamePathId = "GAME";
constexpr const char* kThirdPartyPathId = "thirdparty";
constexpr const char* kModPathId = "MOD";
constexpr const char* kMainInterfaceName = "VFileSystem022";
constexpr const char* kDefaultGamemode = "sandbox";
constexpr const char* kGamemodeVariableName = "gamemode";
constexpr const char* kGamemodeVariableHelp = "The current gamemode";

// Slot 9 of the object the game's script host slot returns: what Gamemode slot 8 forwards its arguments to.
constexpr int kScriptHostCallSlot = 9;

// The content folders of a gamemode are mounted at priority 5, the workshop copy as part of the addon layer.
constexpr int kContentType = 0xb;
constexpr int kWorkshopContentType = 0x10b;
constexpr int kContentStoreId = 0xa;

constexpr size_t kMinimumConVarNameLength = 2;
// The characters a console variable name of a gamemode may hold besides a-z and '~': bit (character - 0x21) of this mask.
constexpr uint64_t kConVarSymbolMask = 0x63ffffff01ffb401;
constexpr unsigned kConVarSymbolLast = 0x3e;

// The record of one gamemode, 0xB0 bytes in the stock layout; the list nodes carry it behind their links.
struct GamemodeInfo {
    bool exists = false;
    bool menuSystem = false;
    std::string title;      // +0x08
    std::string name;       // +0x28: the folder name, in lower case
    std::string maps;       // +0x48: a pattern of the map names the gamemode plays on
    std::string base;       // +0x68: the gamemode this one builds on
    std::string category;   // +0x88
    uint64_t workshopId = 0;   // +0xA8
};
static_assert(sizeof(GamemodeInfo) == 0xb0 && offsetof(GamemodeInfo, name) == 0x28 && offsetof(GamemodeInfo, workshopId) == 0xa8, "stock layout");

struct GamemodeNode {
    ListNode links;
    GamemodeInfo info;
};
static_assert(sizeof(GamemodeNode) == 0xc0, "stock layout");

struct GamemodeObject {
    void** vtable;
    ListContainer list;       // +0x08
    std::string current;      // +0x18
    std::string previous;     // +0x38: the gamemode to return to; empty when none was switched away from
    std::string pending;      // +0x58: the gamemode a switch asked for
};
static_assert(offsetof(GamemodeObject, current) == 0x18 && offsetof(GamemodeObject, previous) == 0x38 && offsetof(GamemodeObject, pending) == 0x58,
              "stock layout");

FileSystem* g_files = nullptr;
GamemodeObject g_object;

GamemodeNode* asNode(ListNode* link) { return reinterpret_cast<GamemodeNode*>(link); }

// Slot 119 of the file system: the engine reads it to notice that the files it cached may be stale.
void incrementGeneration() {
    void* const fileSystem = CreateInterface(kMainInterfaceName, nullptr);
    if (!fileSystem) return;
    using IncrementFunction = int (*)(void*);
    reinterpret_cast<IncrementFunction>((*static_cast<void***>(fileSystem))[slot::GenerationCounterIncrement])(fileSystem);
}

// Slot 3 (8B40): drops the list and the content folders of the gamemodes.
void clearGamemodes(GamemodeObject* self) {
    ListNode* const head = self->list.head;
    for (ListNode* link = head->next; link != head;) {
        ListNode* const next = link->next;
        delete asNode(link);
        link = next;
    }
    head->next = head->previous = head;
    self->list.size = 0;
    g_files->searchPaths().removeStoreId(kContentStoreId);
}

// Slot 5 (8BD0): the record of the gamemode with this folder name; a name that is not in the list gets a record that does not exist.
GamemodeInfo* findGamemode(GamemodeObject* self, const std::string& name) {
    ListNode* const head = self->list.head;
    for (ListNode* link = head->next; link != head; link = link->next) {
        GamemodeInfo& info = asNode(link)->info;
        if (info.name == name) return &info;
    }
    static thread_local GamemodeInfo missing;
    missing.name = name;
    return &missing;
}

// Slot 4 (7F90).
GamemodeInfo* currentGamemode(GamemodeObject* self) { return findGamemode(self, self->current); }

// Slot 6 (99E0).
void setCurrentName(GamemodeObject* self, const std::string& name) { self->current = name; }

// Slot 7 (66D0).
ListContainer* gamemodeList(GamemodeObject* self) { return &self->list; }

bool isConVarSymbol(unsigned char character) {
    const unsigned index = static_cast<uint8_t>(character - 0x21);
    return (index <= kConVarSymbolLast && ((kConVarSymbolMask >> index) & 1) != 0) || (character >= 'a' && character <= 'z') || character == '~';
}

// The console variables a gamemode asks for in its "settings" block: a block with a usable name that no variable or command
// of the console has yet becomes a variable with the block's default value and help text.
void registerSettings(const GamemodeFile& file, const std::string& gamemode) {
    Console& console = Console::instance();
    for (const GamemodeSetting& setting : file.settings) {
        if (!setting.hasName) {
            Warning("Gamemode '%s' has a convar in 'settings' block without a 'name' key!\n", gamemode.c_str());
            continue;
        }
        bool validSymbols = true;
        for (const char character : setting.name) validSymbols = validSymbols && isConVarSymbol(static_cast<unsigned char>(character));
        if (!validSymbols) {
            Warning("Not registering convar '%s' for gamemode '%s' beacuse it has invalid symbols!\n", setting.name.c_str(), gamemode.c_str());
            continue;
        }
        if (setting.name.size() < kMinimumConVarNameLength) {
            Warning("Not registering convar '%s' for gamemode '%s' beacuse its name is too short!\n", setting.name.c_str(), gamemode.c_str());
            continue;
        }
        if (console.findVariable(setting.name.c_str())) continue;
        if (console.findCommand(setting.name.c_str())) {
            Warning("Not registering convar '%s' for gamemode '%s' because there's a command with that name!\n", setting.name.c_str(), gamemode.c_str());
            continue;
        }
        console.createVariable(setting.name.c_str(), setting.defaultValue.c_str(), setting.replicate ? kGamemodeReplicatedSettingFlags : kGamemodeSettingFlags,
                               setting.help.c_str());
    }
}

// 7FA0: reads gamemodes/<name>/<name>.txt and appends the gamemode to the list.
void parseGamemode(GamemodeObject* self, std::string name) {
    if (name == "." || name == "..") return;
    makeLowerAscii(name);
    GamemodeFile file;
    const std::string resource = "gamemodes/" + name + "/" + name + ".txt";
    if (!loadGamemodeFile(gameBaseInterface(), resource.c_str(), file)) return;
    registerSettings(file, name);

    auto* node = new GamemodeNode{};
    GamemodeInfo& info = node->info;
    info.exists = true;
    info.menuSystem = file.menuSystem;
    info.title = std::move(file.title);
    info.name = std::move(name);
    info.maps = std::move(file.maps);
    info.base = std::move(file.base);
    info.category = std::move(file.category);
    info.workshopId = file.workshopId;

    ListNode* const head = self->list.head;
    node->links.next = head;
    node->links.previous = head->previous;
    head->previous->next = &node->links;
    head->previous = &node->links;
    ++self->list.size;
}

void mountContentFolder(const std::string& relativePath) {
    std::string fullPath;
    PathType type;
    if (!g_files->locateDirectory(relativePath, kModPathId) || !g_files->relativeToFullPath(relativePath, kModPathId, kFilterNone, fullPath, type)) return;
    g_files->searchPaths().add(fullPath, kGamePathId, kContentType);
    g_files->searchPaths().add(fullPath, kThirdPartyPathId, kContentType);
}

// 8D30: the content folder of the gamemode in every legacy addon, in the workshop folder and in the game, then of its base, and so on
// up the chain (the stock function calls itself for the base; a chain that comes back to a name it has seen ends here).
void mountContent(const std::string& start) {
    std::vector<std::string> mounted;
    std::string name = start;
    for (;;) {
        const GamemodeInfo info = *findGamemode(&g_object, name);
        if (!info.exists) return;
        for (const std::string& seen : mounted)
            if (seen == info.name) return;
        mounted.push_back(info.name);

        const ListContainer& addons = legacyAddonList();
        for (ListNode* link = addons.head->next; link != addons.head; link = link->next) {
            const auto& addon = *reinterpret_cast<const LegacyAddonNode*>(link);
            if (!addon.gamemodesPath.empty()) mountContentFolder(addon.gamemodesPath + "/" + info.name + "/content");
        }

        const std::string workshop = modDirectory(*g_files) + "/workshop/gamemodes/" + info.name + "/content";
        g_files->searchPaths().add(workshop, kGamePathId, kWorkshopContentType);
        g_files->searchPaths().add(workshop, kThirdPartyPathId, kWorkshopContentType);
        mountContentFolder("gamemodes/" + info.name + "/content");

        name = info.base;
    }
}

// Slot 2 (9860): lists gamemodes/*, mounts the content of the current gamemode and loads its language files again.
void scanGamemodes(GamemodeObject* self) {
    clearGamemodes(self);
    FindHandle handle = kInvalidFindHandle;
    for (const char* name = g_files->findFirst("gamemodes/*", kGamePathId, handle); name; name = g_files->findNext(handle)) parseGamemode(self, name);
    g_files->findClose(handle);

    const GamemodeInfo current = *currentGamemode(self);
    if (current.exists) mountContent(current.name);
    reapplyLanguage();
}

// 8A70: makes `name` the current gamemode when it is another one that exists.
bool switchGamemode(GamemodeObject* self, const std::string& name, bool restoring) {
    if (currentGamemode(self)->name == name) return false;
    const GamemodeInfo* const info = findGamemode(self, name);
    if (!info->exists) return false;
    Msg("%s gamemode to %s\n", restoring ? "Restoring" : "Switching", name.c_str());
    setCurrentName(self, info->name);
    scanGamemodes(self);
    return true;
}

// Slot 0 (9750): the first switch remembers the gamemode it left.
void setGamemode(GamemodeObject* self, const std::string& name) {
    self->pending = name;
    if (self->previous.empty()) self->previous = currentGamemode(self)->name;
    if (switchGamemode(self, name, false)) incrementGeneration();
}

// Slot 1 (97E0).
void restorePrevious(GamemodeObject* self) {
    self->pending.clear();
    if (!self->previous.empty() && switchGamemode(self, self->previous, true)) incrementGeneration();
    self->previous.clear();
}

// Slot 9 (9850): a switch that was asked for and not done yet is done by the next scan.
void scanIfPending(GamemodeObject* self) {
    if (!self->pending.empty()) scanGamemodes(self);
}

// Slot 8 (8CE0): the call goes through to the game's script host with the same three arguments.
int64_t callScriptHost(GamemodeObject*, uint64_t first, uint64_t second, uint64_t third) {
    void* const game = gameInterface();
    if (!game) return 0;
    void* const host = callVirtual<void*>(game, game_slot::ScriptHost);
    return callVirtual<int64_t>(host, kScriptHostCallSlot, first, second, third);
}

// A change of the "gamemode" console variable (9B00) switches to the gamemode it names; a name that is not in the list puts the old
// value back.
void onGamemodeVariableChanged(g64sdk::IConVar* variable, const char* previousValue, float) {
    // The stock handler reads the variable through a reference by name (a lookup in the console), not through the variable it is given.
    const g64sdk::ConVar* const reference = Console::instance().referenceVariable(kGamemodeVariableName);
    if (!reference) return;
    const char* const value = reference->getString();
    if (currentGamemode(&g_object)->name == value) return;
    const GamemodeInfo info = *findGamemode(&g_object, value);
    if (!info.exists) {
        Warning("Couldn't change active gamemode - '%s' not found\n", value);
        variable->SetValue(previousValue);
        return;
    }
    Msg("Changing gamemode to %s (%s)\n", info.title.c_str(), info.name.c_str());
    setCurrentName(&g_object, info.name);
    scanGamemodes(&g_object);
    incrementGeneration();
}

}   // namespace

void* createGamemodeObject(FileSystem& files, void** table) {
    g_files = &files;
    g_object.list.head = newEmptySentinel();
    g_object.list.size = 0;
    g_object.current = kDefaultGamemode;
    Console::instance().createVariable(kGamemodeVariableName, kDefaultGamemode, 0, kGamemodeVariableHelp, &onGamemodeVariableChanged);
    table[0] = reinterpret_cast<void*>(&setGamemode);
    table[1] = reinterpret_cast<void*>(&restorePrevious);
    table[2] = reinterpret_cast<void*>(&scanGamemodes);
    table[3] = reinterpret_cast<void*>(&clearGamemodes);
    table[4] = reinterpret_cast<void*>(&currentGamemode);
    table[5] = reinterpret_cast<void*>(&findGamemode);
    table[6] = reinterpret_cast<void*>(&setCurrentName);
    table[7] = reinterpret_cast<void*>(&gamemodeList);
    table[8] = reinterpret_cast<void*>(&callScriptHost);
    table[9] = reinterpret_cast<void*>(&scanIfPending);
    g_object.vtable = table;
    return &g_object;
}

}   // namespace g64fs
