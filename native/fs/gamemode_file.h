// The info file of a gamemode (gamemodes/<name>/<name>.txt, root key "Info"), read with the SDK's KeyValues class. Built with the SDK
// flags like key_values.cpp, so that the rest of the gamemode code does not need the SDK headers.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace g64fs {

// A block of the "settings" key: the console variable the gamemode asks for. Blocks marked "dontcreate" are left out.
struct GamemodeSetting {
    bool hasName = false;
    std::string name;
    std::string defaultValue;    // "default", empty when the block has none
    std::string help;            // "help", empty when the block has none
    bool replicate = true;       // "replicate": a console variable is sent to the clients unless the block says otherwise
};

struct GamemodeFile {
    std::string title;
    std::string maps;
    std::string base;
    std::string category;
    bool menuSystem = false;
    uint64_t workshopId = 0;
    std::vector<GamemodeSetting> settings;
};

// `baseFileSystem` is the IBaseFileSystem interface pointer of this DLL's object. False when the file cannot be read from GAME.
bool loadGamemodeFile(void* baseFileSystem, const char* resourceName, GamemodeFile& out);

}   // namespace g64fs
