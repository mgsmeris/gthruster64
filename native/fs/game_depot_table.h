// The games whose content the GameDepot object can mount. The table is the static data of the stock constructor (read back from the
// stock DLL's own list, 31 entries, in its order).
#pragma once
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace g64fs {

struct DepotRecord {
    uint32_t appId;
    std::string_view title;
    std::string_view folder;          // the game's folder under its install directory, also the key in cfg/mountdepots.txt
    bool mounted;                     // the default, used until cfg/mountdepots.txt is read
    bool hasPak01;
    bool mayBeFallback;               // content may be mounted from content_<folder>.vpk when the game is not installed
    std::vector<std::string_view> extraFolders;   // mounted before the folder itself
};

std::span<const DepotRecord> depotRecords();

}   // namespace g64fs
