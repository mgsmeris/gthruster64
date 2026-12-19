// Where the game's own files are, seen from g64render.dll. The module sits in the game's bin\win64 (a drop-in install) or in
// gthruster64\bin\win64 of the game folder (redirected modules), so its own folder says nothing sure about the game root or about
// where the stock shader DLLs are. engine.dll and the process always sit in the game's bin\win64.
#pragma once
#include <filesystem>
#include <functional>
#include <vector>

namespace g64ms {

struct GameLayoutInputs {
    std::filesystem::path moduleDirectory;    // the folder of g64render.dll
    std::filesystem::path engineDirectory;    // the folder of the loaded engine.dll; empty when it is not loaded (offline tests)
    std::filesystem::path processDirectory;   // the folder of the process's executable
};

// Reads the inputs from the running process.
GameLayoutInputs currentGameLayoutInputs();

// The game folder (the parent of bin\win64): the folder of engine.dll, else of the process when it is a bin\win64 one, else of this module.
std::filesystem::path gameRoot(const GameLayoutInputs& inputs);

// The folders that may hold the stock shader DLLs, in the order they are tried: this module's, engine.dll's, the process's,
// then the mod's garrysmod\bin\win64 and garrysmod\bin (game_shader_generic_garrysmod.dll, which stock finds on GAMEBIN).
std::vector<std::filesystem::path> shaderDirectories(const GameLayoutInputs& inputs);

// The first of shaderDirectories() for which `exists(directory / fileName)` holds; the module's folder when none does.
std::filesystem::path findShaderDirectory(const GameLayoutInputs& inputs, const char* fileName,
                                          const std::function<bool(const std::filesystem::path&)>& exists);

}   // namespace g64ms
