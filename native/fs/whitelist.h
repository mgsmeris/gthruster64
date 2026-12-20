// The lists of files a Garry's Mod addon and the pack embedded in a map may contain, and the checks the stock DLL applies to every
// file name of an addon when it reads the file table and of a map's pack when it mounts it. The patterns were read from the stock table (docs/fs-rewrite.md, "Milestone 6").
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace g64fs {

// The stock reason a file of an addon is refused, or an empty string when it may stay. `name` is the lower-case name as stored in
// the pack, before backslashes become slashes. `creationTime` is the time the addon's owner gave the mount (zero when unknown).
std::string checkAddonFileName(std::string_view name, uint64_t creationTime);

// True when the pack embedded in a map may serve a file of this name (the stock check every entry of the pack passes before it is
// mounted). `name` is the entry's name as stored, in any case and with either slash.
bool isAllowedMapPackFile(std::string_view name);

// Stock 52C70: a font an addon serves that the mount copies to disk (resource/fonts/*.ttf, gamemodes/*/content/resource/fonts/*.ttf),
// never a name that holds "..". `name` is the pack's normalised name.
bool isAddonFontFile(std::string_view name);

}   // namespace g64fs
