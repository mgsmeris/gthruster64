#include "whitelist.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <string>

namespace g64fs {
namespace {

// The patterns are literals, so each one's data() ends with a NUL.

// The files an addon may contain, in the order the stock DLL tests them. A name has to match one of them.
constexpr std::string_view kAllowedFiles[] = {
    "lua/*.lua",
    "scenes/*.vcd",
    "particles/*.pcf",
    "resource/fonts/*.ttf",
    "scripts/vehicles/*.txt",
    "resource/localization/*/*.properties",
    "maps/*.bsp",
    "maps/*.lmp",
    "maps/*.nav",
    "maps/*.ain",
    "maps/*.png",
    "sound/*.wav",
    "sound/*.mp3",
    "sound/*.ogg",
    "materials/*.vmt",
    "materials/*.vtf",
    "materials/*.png",
    "materials/*.jpg",
    "materials/*.jpeg",
    "materials/colorcorrection/*.raw",
    "models/*.mdl",
    "models/*.vtx",
    "models/*.phy",
    "models/*.ani",
    "models/*.vvd",
    "gamemodes/*/*.txt",
    "gamemodes/*/*.fgd",
    "gamemodes/*/content/maps/*_ttt.txt",
    "gamemodes/*/content/data/*.txt",
    "gamemodes/*/logo.png",
    "gamemodes/*/icon24.png",
    "gamemodes/*/gamemode/*.lua",
    "gamemodes/*/entities/effects/*.lua",
    "gamemodes/*/entities/weapons/*.lua",
    "gamemodes/*/entities/entities/*.lua",
    "gamemodes/*/backgrounds/*.png",
    "gamemodes/*/backgrounds/*.jpg",
    "gamemodes/*/backgrounds/*.jpeg",
    "gamemodes/*/content/models/*.mdl",
    "gamemodes/*/content/models/*.vtx",
    "gamemodes/*/content/models/*.phy",
    "gamemodes/*/content/models/*.ani",
    "gamemodes/*/content/models/*.vvd",
    "gamemodes/*/content/materials/*.vmt",
    "gamemodes/*/content/materials/*.vtf",
    "gamemodes/*/content/materials/*.png",
    "gamemodes/*/content/materials/*.jpg",
    "gamemodes/*/content/materials/*.jpeg",
    "gamemodes/*/content/materials/colorcorrection/*.raw",
    "gamemodes/*/content/scenes/*.vcd",
    "gamemodes/*/content/particles/*.pcf",
    "gamemodes/*/content/resource/fonts/*.ttf",
    "gamemodes/*/content/scripts/vehicles/*.txt",
    "gamemodes/*/content/resource/localization/*/*.properties",
    "gamemodes/*/content/maps/*.bsp",
    "gamemodes/*/content/maps/*.nav",
    "gamemodes/*/content/maps/*.ain",
    "gamemodes/*/content/maps/thumb/*.png",
    "gamemodes/*/content/sound/*.wav",
    "gamemodes/*/content/sound/*.mp3",
    "gamemodes/*/content/sound/*.ogg",
    "data_static/*.txt",
    "data_static/*.dat",
    "data_static/*.json",
    "data_static/*.xml",
    "data_static/*.csv",
    "shaders/fxc/*.vcs",
};

// The files the pack embedded in a map may contain, in the order the stock DLL tests them (the table of 26 strings at 0xD7160, made
// by the initializer at 0x10B0). A map's pack may not carry Lua, fonts or particle manifests, unlike an addon.
constexpr std::string_view kAllowedMapPackFiles[] = {
    "models/*.mdl",
    "models/*.vtx",
    "models/*.phy",
    "models/*.ani",
    "models/*.vvd",
    "particles/*.pcf",
    "materials/*.vmt",
    "materials/*.vtf",
    "materials/*.raw",
    "maps/graphs/*.ain",
    "maps/*.txt",
    "maps/*.nav",
    "maps/*.lmp",
    "sound/*.ogg",
    "sound/*.wav",
    "sound/*.mp3",
    "scripts/soundscapes_*.txt",
    "scripts/vehicles/*.txt",
    "resource/overviews/*.txt",
    "scripts/vscripts/*.nut",
    "data_static/*.txt",
    "data_static/*.dat",
    "data_static/*.json",
    "data_static/*.xml",
    "data_static/*.csv",
    "shaders/fxc/*.vcs",
};
// Two kinds of file a map's pack may also hold, in its root only (no slash in the name): the vertex lighting and the per-prop
// lighting files the map compiler writes.
constexpr std::string_view kRootMapPackExtensions[] = {".vhv", ".ppl"};

constexpr std::string_view kForbiddenCharacters = ":?\"<>|";

// The bytes an addon's file name may not hold: these and the control characters. The stock check widens every byte as a signed value,
// so bytes of 0x80 and above are no control characters.
constexpr std::array<bool, 256> kRefusedBytes = [] {
    std::array<bool, 256> refused{};
    std::fill_n(refused.begin(), 0x20, true);
    for (const char character : kForbiddenCharacters) refused[static_cast<unsigned char>(character)] = true;
    return refused;
}();

// The two patterns that match one directory level only, and the two that only addons made before the cut-off may use.
constexpr std::string_view kGamemodeTextFile = "gamemodes/*/*.txt";
constexpr std::string_view kGamemodeMapFile = "gamemodes/*/*.fgd";
constexpr std::string_view kLegacyDataFile = "gamemodes/*/content/data/*.txt";
constexpr std::string_view kLegacyTttMapFile = "gamemodes/*/content/maps/*_ttt.txt";
constexpr size_t kMostSlashesInShallowFile = 2;
constexpr uint64_t kLegacyCutOff = 0x65b9715f;   // 2024-01-30: later addons (and addons without a time) may not use the two legacy patterns

// '*' matches any run of characters, '?' any single one, everything else itself. Both sides are compared byte by byte.
bool wildcardMatches(const char* pattern, const char* text) {
    const char* backtrackPattern = nullptr;
    const char* backtrackText = nullptr;
    while (*text) {
        if (*pattern == '*') {
            ++pattern;
            if (!*pattern) return true;
            backtrackPattern = pattern;
            backtrackText = text + 1;
        } else if (*pattern == *text || *pattern == '?') {
            ++pattern;
            ++text;
        } else if (backtrackPattern) {
            pattern = backtrackPattern;
            text = backtrackText++;
        } else {
            return false;
        }
    }
    while (*pattern == '*') ++pattern;
    return *pattern == '\0';
}

// wildcardMatches for a pattern of the tables above, all of which have a '*', and a name that ends with a NUL and has none inside.
// What stands before the first '*' and after the last has to be there as it is: that turns nearly every pattern down at once.
bool patternMatches(std::string_view pattern, std::string_view name) {
    if (!name.starts_with(pattern.substr(0, pattern.find('*'))) || !name.ends_with(pattern.substr(pattern.rfind('*') + 1))) return false;
    return wildcardMatches(pattern.data(), name.data());
}

bool allowedByPattern(std::string_view pattern, const std::string& name, uint64_t creationTime) {
    if (!patternMatches(pattern, name)) return false;
    if (pattern == kGamemodeTextFile || pattern == kGamemodeMapFile) {
        const auto slashes = static_cast<size_t>(std::count(name.begin(), name.end(), '/'));
        if (slashes > kMostSlashesInShallowFile) return false;
    }
    if ((pattern == kLegacyDataFile || pattern == kLegacyTttMapFile) && creationTime - 1 > kLegacyCutOff) return false;
    return true;
}

}   // namespace

std::string checkAddonFileName(std::string_view name, uint64_t creationTime) {
    for (const char character : name) {
        const auto byte = static_cast<unsigned char>(character);
        if (kRefusedBytes[byte]) return "Invalid filename: '" + std::string(name) + "': Code point " + std::to_string(byte);
    }
    const std::string text(name);
    for (const std::string_view pattern : kAllowedFiles)
        if (allowedByPattern(pattern, text, creationTime)) return {};
    return "File not on whitelist: " + text;
}

// Stock 0x17930: the name lower-cased with slashes for backslashes, refused when it holds a forbidden character, then matched.
bool isAllowedMapPackFile(std::string_view name) {
    std::string text(name);
    for (char& character : text) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        if (character == '\\') character = '/';
    }
    if (text.find_first_of(kForbiddenCharacters) != std::string::npos) return false;
    const std::string_view untilNul = text.c_str();   // the match has always ended at a NUL inside the name
    for (const std::string_view pattern : kAllowedMapPackFiles)
        if (patternMatches(pattern, untilNul)) return true;
    if (text.find('/') != std::string::npos) return false;
    for (const std::string_view extension : kRootMapPackExtensions)
        if (text.ends_with(extension)) return true;
    return false;
}

bool isAddonFontFile(std::string_view name) {
    if (name.find("..") != std::string_view::npos) return false;
    const std::string text(name);
    return wildcardMatches("resource/fonts/*.ttf", text.c_str()) || wildcardMatches("gamemodes/*/content/resource/fonts/*.ttf", text.c_str());
}

}   // namespace g64fs
