#include "build_search_paths.h"

#include "key_values.h"
#include "subsystems.h"

#include <cstring>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

extern "C" {
__declspec(dllimport) void* CommandLine_Tier0();
__declspec(dllimport) void Msg(const char* format, ...);
__declspec(dllimport) void DevMsg(const char* format, ...);
__declspec(dllimport) void Warning(const char* format, ...);
}

namespace g64fs {
namespace {

// The addType values the stock body passes (see AddType in abi.h): bit 0 the tail, bit 8 the addon layer, the rest the priority * 2.
// Entries of a lower priority are searched first.
constexpr int kGameBinType = 3;           // priority 1
constexpr int kWorkshopType = 0x10d;      // priority 6, addon layer
constexpr int kGameType = 0xd;            // priority 6
constexpr int kSourceEngineType = 0x11;   // priority 8
constexpr int kMountConfigType = 0x17;    // priority 11
constexpr int kDownloadType = 0x19;       // priority 12
constexpr int kFallbackType = 0x1b;       // priority 13

constexpr size_t kMaxPathLength = 259;

// The slot of ICommandLine::ParmValue(const char*, const char*): MSVC places the three overloads at slots 6 to 8, the string one last.
constexpr size_t kCommandLineParmValueSlot = 8;

// The check the stock body applies to the -mountcfgfile value: a relative file name without separators tricks or control characters.
bool isValidMountConfigName(const char* name) {
    if (!name || name[0] == '\0' || name[0] == '\\' || name[0] == '/') return false;
    for (const char* forbidden : {"\\\\", ":", "..", "\n", "\r", "\t", "?", "|", ">", "<", "\""})
        if (std::strstr(name, forbidden)) return false;
    return true;
}

bool isDirectory(const std::string& path) {
    const DWORD attributes = GetFileAttributesA(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool endsWith(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

class Builder {
public:
    Builder(FileSystem& files, void* baseFileSystem, GameDepot& gameDepot, std::string install, std::string game)
        : files_(files), baseFileSystem_(baseFileSystem), gameDepot_(gameDepot), install_(std::move(install)), game_(std::move(game)) {}

    void run();

private:
    void addPath(const std::string& path, const char* pathId, int addType) { files_.searchPaths().add(path, pathId, addType); }
    // AddVPKFile takes the pack name with or without its extension.
    void addPack(std::string path, const char* pathId, int addType) {
        if (!endsWith(path, ".vpk")) path += ".vpk";
        files_.searchPaths().add(path, pathId, addType);
    }
    void addGameDirectoryPaths();
    void addSourceEnginePaths();
    void addMountConfigPaths();
    void mountConfigPath(const std::string& configuredPath);
    std::string underGame(const char* name) const { return game_ + '\\' + name; }

    FileSystem& files_;
    void* baseFileSystem_;
    GameDepot& gameDepot_;
    const std::string install_;
    const std::string game_;
};

void Builder::run() {
    const bool vpkBuild = files_.locateDirectory("vpk_build", "BASE_PATH");

    addPath(game_ + "\\bin\\win64", "GAMEBIN", kGameBinType);
    const std::string workshop = underGame("workshop");
    addPath(workshop, "GAME", kWorkshopType);
    addPath(workshop, "workshop", kWorkshopType);
    addPath(workshop, "thirdparty", kWorkshopType);

    const std::string gamePack = underGame("garrysmod.vpk");
    addPack(gamePack, "MOD", kGameType);
    addPack(gamePack, "GAME", kGameType);
    addPack(gamePack, "garrysmod", kGameType);

    if (vpkBuild) {
        const std::string overrides = underGame("overrides");
        addPath(overrides, "MOD", kGameType);
        addPath(overrides, "GAME", kGameType);
        addPath(overrides, "garrysmod", kGameType);
    }

    addGameDirectoryPaths();
    SearchPaths& paths = files_.searchPaths();
    paths.markRequestOnly("workshop", true);
    paths.markRequestOnly("thirdparty", true);
    paths.markRequestOnly("garrysmod", true);

    addSourceEnginePaths();
    addMountConfigPaths();

    const std::string download = underGame("download");
    addPath(download, "GAME", kDownloadType);
    addPath(download, "DOWNLOAD", kDownloadType);

    const std::string fallbackPack = underGame("fallbacks.vpk");
    addPack(fallbackPack, "GAME", kFallbackType);
    addPack(fallbackPack, "MOD", kFallbackType);
    if (vpkBuild) {
        const std::string fallbacks = underGame("fallbacks");
        addPath(fallbacks, "GAME", kFallbackType);
        addPath(fallbacks, "MOD", kFallbackType);
    }
}

void Builder::addGameDirectoryPaths() {
    for (const char* pathId : {"MOD", "MOD_WRITE", "DEFAULT_WRITE_PATH", "GAME", "GAME_WRITE", "garrysmod"})
        addPath(game_, pathId, kGameType);
}

void Builder::addSourceEnginePaths() {
    const std::string sourceEngine = install_ + "\\sourceengine";
    for (const char* pack : {"hl2_misc.vpk", "hl2_sound_misc.vpk", "hl2_sound_vo_english.vpk", "hl2_textures.vpk"})
        addPack(sourceEngine + '\\' + pack, "GAME", kSourceEngineType);
    addPath(sourceEngine, "GAME", kSourceEngineType);

    const std::string platform = install_ + "\\platform";
    addPack(platform + "\\platform_misc.vpk", "GAME", kSourceEngineType);
    addPath(platform, "GAME", kSourceEngineType);
}

void Builder::addMountConfigPaths() {
    const void* const commandLine = CommandLine_Tier0();
    void* const* const table = *static_cast<void* const* const*>(commandLine);
    using ParmValueFn = const char* (*)(const void*, const char*, const char*);
    const char* const configName = reinterpret_cast<ParmValueFn>(table[kCommandLineParmValueSlot])(commandLine, "-mountcfgfile", "mount.cfg");

    std::string configPath = "cfg/mount.cfg";
    if (isValidMountConfigName(configName)) configPath = std::string("cfg/") + configName;
    else Warning("Invalid -mountcfgfile path '%s', ignoring...\n", configName);

    std::vector<PathEntry> entries;
    if (!loadPathEntries(baseFileSystem_, configPath.c_str(), entries)) return;
    for (const PathEntry& entry : entries) {
        mountConfigPath(entry.value);
        gameDepot_.markMounted(entry.name);
    }
}

// Mounts every pack "<name>_000.vpk" of a directory, then the directory itself. The key-value file names such a directory for each
// game whose content is mounted (Counter-Strike: Source, Half-Life 2 and so on).
void Builder::mountConfigPath(const std::string& configuredPath) {
    if (!isDirectory(configuredPath)) return;

    std::string directory = configuredPath.substr(0, kMaxPathLength);
    for (char& character : directory)
        if (character == '/') character = '\\';

    constexpr std::string_view kChunkSuffix = "_000.vpk";
    const std::string pattern = directory + "\\*.vpk";
    DevMsg("mount.cfg looking in '%s'...\n", pattern.c_str());
    WIN32_FIND_DATAA found;
    const HANDLE search = FindFirstFileA(pattern.c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            const std::string_view name = found.cFileName;
            if (name[0] == '.' || !endsWith(name, kChunkSuffix)) continue;
            std::string pack = directory + '\\' + std::string(name);
            DevMsg("mount.cfg adding '%s'\n", pack.c_str());
            for (size_t at = pack.find(kChunkSuffix); at != std::string::npos; at = pack.find(kChunkSuffix, at))
                pack.erase(at, kChunkSuffix.size());
            addPack(std::move(pack), "GAME", kMountConfigType);
        } while (FindNextFileA(search, &found));
        FindClose(search);
    }
    Msg("Adding mount.cfg path: '%s'\n", directory.c_str());
    addPath(directory, "GAME", kMountConfigType);
}

}   // namespace

void buildSearchPaths(FileSystem& files, void* baseFileSystem, GameDepot& gameDepot, std::string_view installDirectory, std::string_view gameDirectory) {
    gameDepot.setBaseDirectory(installDirectory);
    Builder(files, baseFileSystem, gameDepot, std::string(installDirectory), std::string(gameDirectory)).run();
}

}   // namespace g64fs
