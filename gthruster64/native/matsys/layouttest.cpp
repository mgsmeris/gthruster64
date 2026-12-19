// Offline check of the game folder and shader DLL lookup (game_layout.h) for the two install layouts: modules beside the stock
// ones in bin\win64, and redirected modules in gthruster64\bin\win64 with the stock shader DLLs in the game's bin\win64.
#include "game_layout.h"

#include <cstdio>
#include <fstream>
#include <set>
#include <string>

namespace fs = std::filesystem;
using namespace g64ms;

namespace {

int failures = 0;

void expect(bool condition, const char* what) {
    if (!condition) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

bool sameFolder(const fs::path& a, const fs::path& b) { return a.lexically_normal() == b.lexically_normal(); }

}   // namespace

int main() {
    const fs::path game = fs::temp_directory_path() / "g64_layout_test" / "GarrysMod";
    const fs::path gameBin = game / "bin" / "win64";
    const fs::path redirectedBin = game / "gthruster64" / "bin" / "win64";
    fs::remove_all(game.parent_path());
    fs::create_directories(gameBin);
    fs::create_directories(redirectedBin);
    std::ofstream(gameBin / "stdshader_dx9.dll").put('x');
    const auto exists = [](const fs::path& file) { return fs::exists(file); };

    // Drop-in: this module is in the game's bin\win64 and so is engine.dll.
    GameLayoutInputs dropIn{gameBin, gameBin, gameBin};
    expect(sameFolder(gameRoot(dropIn), game), "drop-in game root");
    expect(sameFolder(findShaderDirectory(dropIn, "stdshader_dx9.dll", exists), gameBin), "drop-in shader folder");

    // Redirected: this module is in gthruster64\bin\win64; the engine and the process are in the game's bin\win64.
    GameLayoutInputs redirected{redirectedBin, gameBin, gameBin};
    expect(sameFolder(gameRoot(redirected), game), "redirected game root");
    expect(sameFolder(findShaderDirectory(redirected, "stdshader_dx9.dll", exists), gameBin), "redirected shader folder falls back to engine.dll's");
    expect(shaderDirectories(redirected).size() == 4, "the engine and process folders are one candidate, then the mod's two bin folders");

    // The game's own shader DLL is in the mod's bin\win64, as stock finds it on GAMEBIN, in both layouts.
    const fs::path modBin = game / "garrysmod" / "bin" / "win64";
    fs::create_directories(modBin);
    std::ofstream(modBin / "game_shader_generic_garrysmod.dll").put('x');
    expect(sameFolder(findShaderDirectory(dropIn, "game_shader_generic_garrysmod.dll", exists), modBin), "drop-in game shader folder");
    expect(sameFolder(findShaderDirectory(redirected, "game_shader_generic_garrysmod.dll", exists), modBin), "redirected game shader folder");

    // Redirected, engine.dll not seen yet: the process folder is the game's bin\win64.
    GameLayoutInputs processOnly{redirectedBin, {}, gameBin};
    expect(sameFolder(gameRoot(processOnly), game), "game root from the process folder");
    expect(sameFolder(findShaderDirectory(processOnly, "stdshader_dx9.dll", exists), gameBin), "shader folder from the process folder");

    // Our own folder holds a shader DLL: it wins.
    std::ofstream(redirectedBin / "stdshader_dx9.dll").put('x');
    expect(sameFolder(findShaderDirectory(redirected, "stdshader_dx9.dll", exists), redirectedBin), "a shader DLL beside the module is preferred");

    // Offline tests: nothing is loaded from a game folder, the module's folder answers as before.
    GameLayoutInputs offline{game / "obj", {}, game / "obj"};
    expect(sameFolder(gameRoot(offline), game.parent_path()), "offline game root is the module's grandparent");
    expect(sameFolder(findShaderDirectory(offline, "stdshader_dx9.dll", exists), offline.moduleDirectory), "no shader DLL anywhere: the module's folder");

    fs::remove_all(game.parent_path());
    std::printf(failures ? "layouttest: %d failures\n" : "layouttest: all passed\n", failures);
    return failures ? 1 : 0;
}
