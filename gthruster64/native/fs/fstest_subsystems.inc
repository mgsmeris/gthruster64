// Included into fstest.cpp's anonymous namespace after the helpers. Each subsystem has its own file with a compare function that runs
// on the real game folder after BuildSearchPaths, with the stock DLL loaded in the same process.
struct SubsystemContext {
    const Module& stock;
    const Module& ours;
    const Api& stockApi;
    const Api& oursApi;
    fs::path install;        // the game folder (the parent of bin\win64's parent)
    std::string binDirectory;
};

#include "fstest_addon.inc"
#include "fstest_addon_steam.inc"
#include "fstest_depot.inc"
#include "fstest_gamemode.inc"
#include "fstest_language.inc"
#include "fstest_console.inc"
#include "fstest_addon_index.inc"

void compareSubsystems(const SubsystemContext& context) {
    compareAddon(context);
    compareGameDepot(context);
    compareGamemodeAndLegacy(context);
    compareLanguage(context);
    compareConsole(context);
    compareAddonIndex(context);
    compareAddonSteam(context);   // last: it replaces the Steam exports and changes the lists of both Addon objects
}
