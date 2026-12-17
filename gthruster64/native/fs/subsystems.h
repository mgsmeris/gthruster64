// The five GMod subsystem objects behind slots 114-118 of the file system (docs/gmod-filesystem.md 3.2 and 3.3): the addon layer,
// the gamemode list, the game depots, the legacy addon folders and the language. The game's modules call through their vtables.
#pragma once
#include "file_system.h"

#include <string_view>

namespace g64fs {

enum class Subsystem : int { Addon, Gamemode, GameDepot, LegacyAddons, Language };

// The stock objects fill their own tables from the Steam workshop and from files; the vtables of ours are set up once, here.
void initSubsystems(FileSystem& files);
void* subsystemObject(Subsystem which);

// The list of mountable games. The table of the stock object (app ids and names of the games whose content can be mounted) is
// not recovered, so the list stays empty and a name from mount.cfg matches no entry.
class GameDepot {
public:
    void markMounted(std::string_view name);
};
GameDepot& gameDepot();

}   // namespace g64fs
