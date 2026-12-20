// The state behind the Addon object (addon.cpp) that the mount code (addon_mount.cpp) and the workshop details code
// (addon_details.cpp) share: the mounted addons, the index of the files they serve, and the object the game's modules read.
#pragma once
#include "addon_records.h"
#include "file_system.h"
#include "pack.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace g64fs {

// What the engine's Lua side reads of an addon file after a mount: the paths of its files, one string per entry.
using MountResult = std::vector<std::string>;

struct MountedAddon {
    std::string path;            // as the caller named it
    std::string diskPath;        // where the file is on disk, which is also how the search path names it
    std::string key;             // lower case path: how a second mount of it is recognised
    uint64_t workshopId = 0;
    bool serverDownloaded = false;
    std::shared_ptr<Pack> pack;   // the files it serves, and so the only names forgetting it has to look up
    std::string title;           // the title engine.GetAddons reports: the pack is also served under it as a path ID, which the
                                 // spawn menu's addon browser searches (file.Find("models/*", addon.title))
};

// Who serves a file name. Stock keeps one entry per name; a later addon takes the name over, and a Lua file served by two
// different workshop addons is reported.
struct IndexedFile {
    uint64_t workshopId = 0;
    std::string owner;           // MountedAddon::key of the addon that serves it
};

struct AddonState {
    FileSystem* files = nullptr;
    std::vector<MountedAddon> mounted;
    std::unordered_map<std::string, IndexedFile> fileIndex;
    std::map<uint64_t, bool> shouldMount;   // addons with a false entry are not mounted (cfg/addonnomount.txt)
    bool noMountListLoaded = false;
    std::string modPath;
};

// The stock object is 0xc8 bytes. Only the lists at +0x48, +0x58 and +0x68, the value at +0x78 and the idle test at +0xb0 are read
// from outside; everything else lives in AddonState.
struct AddonObject {
    void** vtable;
    AddonState* state;               // +0x08: the stock object has its file index here
    char reserved0[0x48 - 0x10];
    ListContainer subscribed;        // +0x48, slot 6
    ListContainer details;           // +0x58, slot 23
    ListContainer nonAddonItems;     // +0x68, slot 7: NonAddonItemNode
    void* slot11Value;               // +0x78
    char reserved1[0xb0 - 0x80];
    uint64_t pendingJobs;            // +0xb0: slot 20 reports whether there are none
    char reserved2[0xc0 - 0xb8];
    uint8_t mountAvailablePending;   // +0xc0, slots 29 and 30
    char reserved3[0xc8 - 0xc1];
};
static_assert(offsetof(AddonObject, subscribed) == 0x48 && offsetof(AddonObject, details) == 0x58 && offsetof(AddonObject, nonAddonItems) == 0x68 &&
                  offsetof(AddonObject, slot11Value) == 0x78 && offsetof(AddonObject, pendingJobs) == 0xb0 && offsetof(AddonObject, mountAvailablePending) == 0xc0 &&
                  sizeof(AddonObject) == 0xc8,
              "the layout the stock callers read");

// The slots of the Addon object that the mount code calls through the table, as the stock code does.
namespace addon_call {
constexpr int ShouldMount = 3;
constexpr int Slot11Value = 11;
constexpr int AddSubscription = 14;
constexpr int ResolveWorkshopFile = 16;
constexpr int CheckDetails = 19;
constexpr int SetMountPending = 30;
}   // namespace addon_call

// The IDs a mounted addon's files are served under. The stock addon layer answers for the game's workshop folder
// (Addon[UpdateModPath], 4F8B0: "<game>\workshop\"), and that folder is the search path of GAME, workshop and thirdparty
// (build_search_paths.cpp). The client's font scan depends on it: client 689F0 lists resource/fonts/*.ttf under "workshop" and
// loads only the GAME fonts that list does not hold, so a font inside an addon is loaded from its extracted copy alone.
inline constexpr const char* kAddonPathIds[] = {"GAME", "workshop", "thirdparty"};

// Serves a mounted addon's pack ahead of everything else under each of kAddonPathIds, and takes it away again.
void servePack(AddonState& state, const MountedAddon& addon);
void unservePack(AddonState& state, const MountedAddon& addon);

// 51630, after every successful mount: an addon's fonts (resource/fonts/*.ttf, gamemodes/*/content/resource/fonts/*.ttf, 52C70)
// are copied to cache/workshop/<path> of MOD, as Windows can only load a font from a file of its own. A copy of the same size is
// left alone.
void extractAddonFonts(AddonState& state, const MountedAddon& addon);

// Slot 2 (4CC30). `creationTime` is the time of the addon's last change, which the whitelist needs (see checkAddonFileName).
bool mountAddonFile(AddonObject* self, const std::string& path, MountResult* result, uint64_t workshopId, uint64_t creationTime, int mode);

// 4BBB0: mounts the file of one subscription. False when the subscription has an error or the file cannot be mounted; true also when
// there is nothing to mount.
bool mountSubscription(AddonObject* self, SubscribedAddon& addon);

// Takes the names of a mounted addon's files out of the index (the pack itself is removed by the caller). A name a later
// addon took over stays with that addon.
void forgetAddonFiles(AddonState& state, const MountedAddon& addon);

// Slot 25 (479C0): a subscribed workshop item from Steam's details.
void addonAddFromDetails(AddonObject* self, const UgcDetails* details);

}   // namespace g64fs
