// The five GMod subsystem objects behind slots 114-118 of the file system (docs/gmod-filesystem.md 3.2 and 3.3): the addon layer,
// the gamemode list, the game depots, the legacy addon folders and the language. The game's modules call through their vtables.
#pragma once
#include "file_system.h"

#include <string_view>

namespace g64fs {

enum class Subsystem : int { Addon, Gamemode, GameDepot, LegacyAddons, Language };

// Fills the vtables once; the stock objects fill their own tables from files, the Steam apps interface and the workshop.
void initSubsystems(FileSystem& files);
void* subsystemObject(Subsystem which);

// The list of mountable games, owned by the GameDepot object (game_depot.cpp).
class GameDepot {
public:
    // Marks the depot whose folder name is `name` as mounted, as the stock slot 4 does for each name of mount.cfg.
    // Only the entries of the list count: it is empty until the object's Refresh slot has built it, as for the stock object.
    void markMounted(std::string_view name);
    // The install directory that holds the engine's content packs (sourceengine\content_<game>.vpk).
    void setBaseDirectory(std::string_view directory);
};
GameDepot& gameDepot();

}   // namespace g64fs
