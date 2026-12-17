#include "gamemode_file.h"

#include "KeyValues.h"
#include "filesystem.h"

#include <cstdio>
#include <utility>

namespace g64fs {
namespace {

constexpr const char* kRootName = "Info";
constexpr const char* kPathId = "GAME";
constexpr const char* kMissingTitle = "Missing Title";

}   // namespace

bool loadGamemodeFile(void* baseFileSystem, const char* resourceName, GamemodeFile& out) {
    KeyValues* const root = new KeyValues(kRootName);
    if (!root->LoadFromFile(static_cast<IBaseFileSystem*>(baseFileSystem), resourceName, kPathId)) {
        root->deleteThis();
        return false;
    }

    if (KeyValues* const settings = root->FindKey("settings")) {
        for (KeyValues* setting = settings->GetFirstSubKey(); setting; setting = setting->GetNextKey()) {
            if (setting->GetBool("dontcreate")) continue;
            GamemodeSetting entry;
            if (const char* const name = setting->GetString("name", nullptr)) {
                entry.hasName = true;
                entry.name = name;
                entry.defaultValue = setting->GetString("default", "");
                entry.help = setting->GetString("help", "");
                entry.replicate = setting->GetBool("replicate", true);
            }
            out.settings.push_back(std::move(entry));
        }
    }

    out.title = root->GetString("title", kMissingTitle);
    out.maps = root->GetString("maps", "");
    out.base = root->GetString("base", "");
    out.category = root->GetString("category", "");
    out.menuSystem = root->GetBool("menusystem");
    unsigned long long workshopId = 0;
    std::sscanf(root->GetString("workshopid", ""), "%llu", &workshopId);
    out.workshopId = workshopId;

    root->deleteThis();
    return true;
}

}   // namespace g64fs
