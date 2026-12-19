// The legacy addon list (legacy_addons.cpp) as the gamemode object and the game's server module read it.
#pragma once
#include "subsystem_objects.h"

#include <cstddef>
#include <string>

namespace g64fs {

// An element of the list at +8 of the legacy addon object, 0x90 bytes in the stock layout.
struct LegacyAddonNode {
    ListNode links;
    std::string name;            // +0x10: the folder name
    std::string path;            // +0x30: "addons/<name>"
    std::string luaPath;         // +0x50: "addons/<name>/lua" when the addon has a lua folder, else empty
    std::string gamemodesPath;   // +0x70: "addons/<name>/gamemodes" when the addon has a gamemodes folder, else empty
};
static_assert(sizeof(LegacyAddonNode) == 0x90 && offsetof(LegacyAddonNode, name) == 0x10 && offsetof(LegacyAddonNode, gamemodesPath) == 0x70,
              "stock layout");

// The folders found by the last scan.
const ListContainer& legacyAddonList();

// The game folder (the first MOD search path without its trailing separator): the stock objects ask the game for this directory.
std::string modDirectory(const FileSystem& files);

}   // namespace g64fs
