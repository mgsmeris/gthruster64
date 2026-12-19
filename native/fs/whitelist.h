// The list of files a Garry's Mod addon may contain, and the check the stock DLL applies to every file name of an addon when it
// reads the file table. The patterns were read from the stock table (docs/fs-rewrite.md, "Milestone 6").
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace g64fs {

// The stock reason a file of an addon is refused, or an empty string when it may stay. `name` is the lower-case name as stored in
// the pack, before backslashes become slashes. `creationTime` is the time the addon's owner gave the mount (zero when unknown).
std::string checkAddonFileName(std::string_view name, uint64_t creationTime);

}   // namespace g64fs
