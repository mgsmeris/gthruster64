// BuildSearchPaths (slot 122): the search path set of a Garry's Mod start, called by the engine once with the install
// directory and the game directory name. Recovered from the stock DLL's body at 17C60.
#pragma once
#include "file_system.h"

#include <string>
#include <string_view>

namespace g64fs {

class GameDepot;

// `baseFileSystem` is the IBaseFileSystem interface pointer of this DLL's object, through which mount.cfg is read.
// `gameDepot` learns the names of the games that mount.cfg mounted.
void buildSearchPaths(FileSystem& files, void* baseFileSystem, GameDepot& gameDepot, std::string_view installDirectory, std::string_view gameDirectory);

}   // namespace g64fs
