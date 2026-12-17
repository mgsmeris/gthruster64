// The addon layer (Addon::FileSystem, stock vtable B5318, 34 slots). The stock object keeps the files of every mounted GMA in its own
// index and drives the Steam workshop from worker jobs; this one mounts a GMA as a pack search path (search_paths.h) and keeps the
// records the callers read: the subscribed addons, the list of mounted ones, the "do not mount" set of cfg/addonnomount.txt.
// docs/fs-rewrite.md ("Addon subsystem") lists the stock RVA of every slot and what is left out.
#include "subsystem_objects.h"

#include "key_values.h"
#include "path.h"
#include "report.h"

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

extern "C" {
__declspec(dllimport) void Msg(const char* format, ...);
__declspec(dllimport) void Warning(const char* format, ...);
}
__declspec(dllimport) void DevMsg(const char* format, ...);

namespace g64fs {

void* gameBaseInterface();

namespace {

constexpr const char* kAddonPathId = "GAME";
constexpr const char* kNoMountFile = "cfg/addonnomount.txt";
constexpr const char* kNoMountRoot = "addonnomount";
constexpr const char* kNoMountPathId = "DEFAULT_WRITE_PATH";
constexpr std::string_view kWorkshopContentFolder = "content/4000/";
constexpr std::string_view kCachePrefix = "cache/";
constexpr std::string_view kModWorkshopFolder = "\\workshop\\";

// The value of `mode` for which Mount returns early on an addon that is already mounted.
constexpr int kMountModeIgnoreMounted = 1;

// A record of the subscribed list (slot 6), 0xd0 bytes with the list links. Slot 14 copies a 0xc0 byte record into one; the
// workshop code fills the first three strings with the addon's file, its cache path and its title, the fourth with an error text.
struct SubscribedAddon {
    ListNode links;
    std::string name;                 // +0x10
    std::string cachePath;            // +0x30
    std::string title;                // +0x50
    std::string error;                // +0x70: an addon with an error is not mounted
    uint32_t size;                    // +0x90
    uint32_t reserved94;
    uint64_t workshopId;              // +0x98
    uint64_t reservedA0;
    uint64_t reservedA8;
    uint32_t reservedB0;
    uint64_t reservedB8;
    uint32_t reservedC0;
    uint8_t flagC4, flagC5, flagC6, flagC7, flagC8;   // +0xc4..: flagC7 marks an addon that may be deleted when it is bad
    uint8_t padding[7];
};
static_assert(sizeof(SubscribedAddon) == 0xd0, "the node size of the stock list");
static_assert(offsetof(SubscribedAddon, name) == 0x10 && offsetof(SubscribedAddon, cachePath) == 0x30 && offsetof(SubscribedAddon, title) == 0x50 &&
                  offsetof(SubscribedAddon, error) == 0x70 && offsetof(SubscribedAddon, workshopId) == 0x98 && offsetof(SubscribedAddon, flagC4) == 0xc4,
              "the layout the stock callers read");

// The record slot 14, 31 and 32 take: the same fields at the offsets of the stock source (the id at +0x88, the flags at +0xb4).
struct SubscriptionRecord {
    std::string name;                 // +0
    std::string cachePath;            // +0x20
    std::string title;                // +0x40
    std::string error;                // +0x60
    uint32_t size;                    // +0x80
    uint32_t size2;                   // +0x84
    uint64_t workshopId;              // +0x88
    uint64_t field90;
    uint64_t field98;
    uint32_t fieldA0;
    uint64_t fieldA8;
    uint32_t fieldB0;
    uint8_t flagB4, flagB5, flagB6, flagB7, flagB8;
};
static_assert(offsetof(SubscriptionRecord, workshopId) == 0x88 && offsetof(SubscriptionRecord, flagB4) == 0xb4, "the layout of the stock record");

// An MSVC std::string crosses the ABI by reference; this DLL is built with the same standard library layout as the stock one.
static_assert(sizeof(std::string) == 32, "the Addon object takes the MSVC x64 std::string by reference");

// What the engine's Lua side reads of an addon file after a mount: the paths of its files, one string per entry.
using MountResult = std::vector<std::string>;

struct MountedAddon {
    std::string path;            // as the search path names it
    std::string key;             // lower case, forward slashes: how a second mount of it is recognised
    uint64_t workshopId = 0;
    bool serverDownloaded = false;
};

struct AddonState {
    FileSystem* files = nullptr;
    std::vector<MountedAddon> mounted;
    std::map<uint64_t, bool> shouldMount;   // addons with a false entry are not mounted (cfg/addonnomount.txt)
    bool noMountListLoaded = false;
    std::string modPath;
    std::vector<void*> jobs;
};

// The stock object is 0xc8 bytes. Only the lists at +0x48, +0x58 and +0x68, the value at +0x78 and the idle test at +0xb0 are read
// from outside; everything else lives in AddonState.
struct AddonObject {
    void** vtable;
    AddonState* state;               // +0x08: the stock object has its file index here
    char reserved0[0x48 - 0x10];
    ListContainer subscribed;        // +0x48, slot 6
    ListContainer details;           // +0x58, slot 23
    ListContainer mountedIds;        // +0x68, slot 7
    void* slot11Value;               // +0x78
    char reserved1[0xb0 - 0x80];
    uint64_t pendingJobs;            // +0xb0: slot 20 reports whether there are none
    char reserved2[0xc0 - 0xb8];
    uint8_t mountAvailablePending;   // +0xc0, slots 29 and 30
    char reserved3[0xc8 - 0xc1];
};
static_assert(offsetof(AddonObject, subscribed) == 0x48 && offsetof(AddonObject, details) == 0x58 && offsetof(AddonObject, mountedIds) == 0x68 &&
                  offsetof(AddonObject, slot11Value) == 0x78 && offsetof(AddonObject, pendingJobs) == 0xb0 && offsetof(AddonObject, mountAvailablePending) == 0xc0 &&
                  sizeof(AddonObject) == 0xc8,
              "the layout the stock callers read");

AddonObject g_addon;
AddonState g_state;
void** g_table = nullptr;

// ---------------------------------------------------------------------------------------------
// Helpers

std::string lowerWithForwardSlashes(std::string_view path) {
    std::string result = toLowerAscii(path);
    for (char& character : result)
        if (character == '\\') character = '/';
    return result;
}

// The workshop id of a path through the workshop content folder ("<steam>/workshop/content/4000/<id>/<file>"), 0 for any other path.
uint64_t workshopIdOfPath(const std::string& key) {
    const size_t folder = key.find(kWorkshopContentFolder);
    if (folder == std::string::npos) return 0;
    const size_t begin = folder + kWorkshopContentFolder.size();
    const size_t end = key.find('/', begin);
    if (end == std::string::npos || end == begin) return 0;
    uint64_t id = 0;
    for (size_t at = begin; at < end; ++at) {
        if (key[at] < '0' || key[at] > '9') return 0;
        id = id * 10 + static_cast<uint64_t>(key[at] - '0');
    }
    return id;
}

bool startsWith(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool isElement(const ListNode* node, const ListContainer& list) { return node != list.head; }

template <class Node>
Node* asNode(ListNode* link) { return reinterpret_cast<Node*>(link); }

template <class Visitor>
void forEachSubscribed(AddonObject& self, Visitor&& visit) {
    ListNode* next = nullptr;
    for (ListNode* link = self.subscribed.head->next; isElement(link, self.subscribed); link = next) {
        next = link->next;
        visit(*asNode<SubscribedAddon>(link));
    }
}

void unlinkSubscribed(AddonObject& self, SubscribedAddon& node) {
    node.links.previous->next = node.links.next;
    node.links.next->previous = node.links.previous;
    --self.subscribed.size;
    delete &node;
}

// ---------------------------------------------------------------------------------------------
// cfg/addonnomount.txt

void loadNoMountList(AddonObject& self, AddonState& state);

// Slot 3 (4F0F0): an addon is mounted unless the file or SetMountable says otherwise.
bool addonShouldMount(AddonObject* self, uint64_t id) {
    loadNoMountList(*self, *self->state);
    if (id == 0) return true;
    const auto found = self->state->shouldMount.find(id);
    return found == self->state->shouldMount.end() ? true : found->second;
}

// Slot 4 (4F0C0).
void addonSetShouldMount(AddonObject* self, uint64_t id, bool mount) { self->state->shouldMount[id] = mount; }

// Slot 12 (4B980): an id of the subscribed list or of the mounted-id list.
bool addonIsKnown(AddonObject* self, uint64_t id) {
    for (ListNode* link = self->subscribed.head->next; isElement(link, self->subscribed); link = link->next)
        if (asNode<SubscribedAddon>(link)->workshopId == id) return true;
    // Nodes of the second list keep the id 0x48 bytes after their links' payload start; the list is only filled by the workshop jobs.
    for (ListNode* link = self->mountedIds.head->next; isElement(link, self->mountedIds); link = link->next)
        if (*reinterpret_cast<uint64_t*>(reinterpret_cast<char*>(link) + 0x58) == id) return true;
    return false;
}

// Slot 33 (4B9D0): read once per process. Each value of the file is the id of an addon that is not mounted; an id that no
// subscription knows yet is kept when there are no subscriptions at all, as the stock code does.
void loadNoMountList(AddonObject& self, AddonState& state) {
    if (state.noMountListLoaded) return;
    state.noMountListLoaded = true;
    std::vector<std::string> values;
    if (!loadKeyValueList(gameBaseInterface(), kNoMountRoot, kNoMountFile, kNoMountPathId, values)) return;
    for (const std::string& value : values) {
        const uint64_t id = std::strtoull(value.c_str(), nullptr, 10);
        if (self.subscribed.size > 0 && id != 0 && !addonIsKnown(&self, id)) continue;
        addonSetShouldMount(&self, id, false);
    }
}

void addonLoadNoMountList(AddonObject* self) { loadNoMountList(*self, *self->state); }

// Slot 5 (4ECE0): writes the ids that are switched off.
void addonSaveNoMountList(AddonObject* self) {
    std::vector<std::string> values;
    for (const auto& [id, mount] : self->state->shouldMount)
        if (!mount) values.push_back(std::to_string(id));
    saveKeyValueList(gameBaseInterface(), kNoMountRoot, kNoMountFile, kNoMountPathId, values);
}

// ---------------------------------------------------------------------------------------------
// Mounting

std::string absoluteKey(const std::string& path) { return lowerWithForwardSlashes(makeAbsolutePath(path)); }

void unmountPack(AddonState& state, const MountedAddon& addon) { state.files->searchPaths().remove(addon.path, kAddonPathId); }

// Slot 2 (4CC30). `result` receives the file names of the mounted addon when it is given; `workshopId` is 0 when the caller does
// not know it, then it comes from the path. `mode` 1 returns at once for an addon that is mounted already.
bool addonMount(AddonObject* self, const std::string& path, MountResult* result, uint64_t workshopId, void* /*context*/, int mode) {
    if (path.empty()) return false;
    AddonState& state = *self->state;
    const std::string key = absoluteKey(path);
    if (workshopId == 0) workshopId = workshopIdOfPath(key);

    bool replacing = false;
    for (const MountedAddon& mounted : state.mounted) {
        if (mounted.key != key) continue;
        if (mode == kMountModeIgnoreMounted) {
            Msg("Addon '%s' is already mounted, ignoring...\n", path.c_str());
            return true;
        }
        replacing = true;
        break;
    }

    WIN32_FILE_ATTRIBUTE_DATA attributes;
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &attributes) || (attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        Warning("Couldn't mount file [%s]\n", path.c_str());
        return false;
    }
    if (replacing) {
        for (auto at = state.mounted.begin(); at != state.mounted.end(); ++at)
            if (at->key == key) {
                unmountPack(state, *at);
                state.mounted.erase(at);
                break;
            }
    }

    state.files->searchPaths().add(path, kAddonPathId, AddType::ToHead);
    std::shared_ptr<const Pack> pack;
    for (const SearchPathPtr& entry : state.files->searchPaths().snapshot()->paths)
        if (entry->isPack() && absoluteKey(entry->root) == key) {
            pack = entry->pack;
            break;
        }
    if (!pack) {
        Warning("Couldn't mount file [%s] (invalid pack file)\n", path.c_str());
        return false;
    }

    state.mounted.push_back({path, key, workshopId, mode == 1 || mode == 2});
    if (result)
        for (PackEntryId id = 0; id < pack->index().fileCount(); ++id) result->emplace_back(pack->entryPath(id));
    return true;
}

// Slot 17 (4F3F0): unmounts the addon of a workshop id; `label` only names the caller in the message.
void addonUnmount(AddonObject* self, uint64_t workshopId, const char* label) {
    if (workshopId == 0) return;
    AddonState& state = *self->state;
    for (auto at = state.mounted.begin(); at != state.mounted.end(); ++at) {
        if (at->workshopId != workshopId) continue;
        Msg("Unmounting (%s) '%s'\n", label, at->path.c_str());
        unmountPack(state, *at);
        state.mounted.erase(at);
        return;
    }
}

// Slot 0 (490D0) and slot 21 (4F170): forgets every mounted addon.
bool addonClear(AddonObject* self) {
    AddonState& state = *self->state;
    for (const MountedAddon& mounted : state.mounted) unmountPack(state, mounted);
    state.mounted.clear();
    return true;
}

void addonClearAgain(AddonObject* self) { addonClear(self); }

// Slot 1 (4E9B0, with 4F8B0 for the path): the mod path of the workshop files, then a pass over the subscriptions.
void updateModPath(AddonState& state) {
    std::string modPaths;
    state.files->searchPathList("MOD", false, modPaths);
    const size_t end = modPaths.find(';');
    std::string path = modPaths.substr(0, end);
    while (!path.empty() && (path.back() == '\\' || path.back() == '/')) path.pop_back();
    path += kModWorkshopFolder;
    for (char& character : path)
        if (character == '/') character = '\\';
    state.modPath = toLowerAscii(path);
    DevMsg("Addon[UpdateModPath]: ModPath [%s]\n", state.modPath.c_str());
}

// A subscription whose file is there and that carries no error is usable.
bool isUsable(const AddonState& state, const SubscribedAddon& addon) {
    if (!addon.error.empty() || addon.name.empty()) return false;
    Location location;
    return state.files->locateFile(addon.name, "MOD", kFilterNone, location);
}

void addonUpdateModPath(AddonObject* self) {
    AddonState& state = *self->state;
    updateModPath(state);
    int enabled = 0;
    forEachSubscribed(*self, [&](SubscribedAddon& addon) {
        if (!addon.error.empty()) return;
        if (!isUsable(state, addon)) {
            if (addon.flagC7 && startsWith(addon.cachePath, kCachePrefix)) {
                Warning("Removing bad addon %s\n\n", addon.cachePath.c_str());
                state.files->removeFile(addon.cachePath, "MOD");
            }
            return;
        }
        if (addonShouldMount(self, addon.workshopId)) ++enabled;
    });
    Msg("Mounted %i of %i workshop addons!\n", enabled, static_cast<int>(self->subscribed.size));
    self->mountAvailablePending = 0;
}

// Slot 18 (4F7E0): unmounts the addons a server made the client download, then refreshes when a mount is pending.
void addonUnmountServerDownloads(AddonObject* self) {
    AddonState& state = *self->state;
    for (auto at = state.mounted.begin(); at != state.mounted.end();) {
        if (!at->serverDownloaded) {
            ++at;
            continue;
        }
        Msg("Unmounting server downloaded addon '%s'\n", at->path.c_str());
        unmountPack(state, *at);
        at = state.mounted.erase(at);
    }
    if (self->mountAvailablePending) addonUpdateModPath(self);
}

// ---------------------------------------------------------------------------------------------
// The subscribed list

SubscribedAddon* newSubscribedNode(const SubscriptionRecord& record) {
    auto* node = new SubscribedAddon{};
    node->name = record.name;
    node->cachePath = record.cachePath;
    node->title = record.title;
    node->error = record.error;
    node->size = record.size;
    node->reserved94 = record.size2;
    node->workshopId = record.workshopId;
    node->reservedA0 = record.field90;
    node->reservedA8 = record.field98;
    node->reservedB0 = record.fieldA0;
    node->reservedB8 = record.fieldA8;
    node->reservedC0 = record.fieldB0;
    node->flagC4 = record.flagB4;
    node->flagC5 = record.flagB5;
    node->flagC6 = record.flagB6;
    node->flagC7 = record.flagB7;
    node->flagC8 = record.flagB8;
    return node;
}

// Slot 14 (47900): adds a subscription at the end of the list; an addon with the same id is replaced in its place.
void addonAddSubscription(AddonObject* self, const SubscriptionRecord* record) {
    ListNode* position = self->subscribed.head;
    if (record->workshopId != 0)
        forEachSubscribed(*self, [&](SubscribedAddon& existing) {
            if (existing.workshopId != record->workshopId) return;
            Warning("Replacing existing addon '%llu'!\n", static_cast<unsigned long long>(record->workshopId));
            position = existing.links.next;
            unlinkSubscribed(*self, existing);
        });
    SubscribedAddon* const node = newSubscribedNode(*record);
    node->links.next = position;
    node->links.previous = position->previous;
    position->previous->next = &node->links;
    position->previous = &node->links;
    ++self->subscribed.size;
}

SubscribedAddon* findSubscribed(AddonObject& self, uint64_t id) {
    for (ListNode* link = self.subscribed.head->next; isElement(link, self.subscribed); link = link->next)
        if (asNode<SubscribedAddon>(link)->workshopId == id) return asNode<SubscribedAddon>(link);
    return nullptr;
}

// Slot 28 (49430): the placeholder text for an addon Steam has no information about is dropped.
void addonClearMissingInfoTitles(AddonObject* self) {
    constexpr std::string_view kNoInfo = "No info about this addon from Steam";
    forEachSubscribed(*self, [](SubscribedAddon& addon) {
        if (addon.error == kNoInfo) addon.error.clear();
    });
}

// Slots 31 (4E520) and 32 (4E4D0): the details of a workshop item update the flags of the subscription with its id.
void addonDetailsToFlagsDownloaded(AddonObject* self, const SubscriptionRecord* details) {
    if (SubscribedAddon* const addon = findSubscribed(*self, details->workshopId)) {
        addon->flagC7 = details->flagB7;
        addon->flagC4 = 0;
        addon->flagC5 = 1;
    }
}
void addonDetailsToFlagsPending(AddonObject* self, const SubscriptionRecord* details) {
    if (SubscribedAddon* const addon = findSubscribed(*self, details->workshopId)) {
        addon->flagC7 = details->flagB7;
        addon->flagC4 = 0;
        addon->flagC5 = 0;
        addon->flagC6 = 1;
    }
}

// Slot 31 (4E520) marks a mount as pending (slot 30) before it updates the flags.
void addonSetMountAvailablePending(AddonObject* self);
void addonRefreshAndFlag(AddonObject* self, const SubscriptionRecord* details) {
    addonSetMountAvailablePending(self);
    addonDetailsToFlagsDownloaded(self, details);
}

// Slot 24 (4DC30): every "*.gma" the GAME path holds is a floating addon, subscribed under its file name.
void addonScanFloatingAddons(AddonObject* self) {
    AddonState& state = *self->state;
    FindHandle handle = kInvalidFindHandle;
    for (const char* name = state.files->findFirst("*.gma", kAddonPathId, handle); name; name = state.files->findNext(handle)) {
        std::string fullPath;
        PathType type;
        if (!state.files->relativeToFullPath(name, kAddonPathId, kFilterNone, fullPath, type)) continue;
        std::string relative;
        if (!state.files->fullToRelativePath(fullPath, kAddonPathId, relative)) continue;
        Msg("Mounting Floating Addon '%s'\n", fullPath.c_str());
        WIN32_FILE_ATTRIBUTE_DATA attributes{};
        GetFileAttributesExA(fullPath.c_str(), GetFileExInfoStandard, &attributes);
        SubscriptionRecord record{};
        record.name = name;
        record.cachePath = fullPath;
        record.size = attributes.nFileSizeLow;
        record.flagB5 = 1;
        record.flagB7 = 1;
        addonAddSubscription(self, &record);
    }
    if (handle != kInvalidFindHandle) state.files->findClose(handle);
}

// ---------------------------------------------------------------------------------------------
// The simple slots

void* addonSubscribedList(AddonObject* self) { return &self->subscribed; }
void* addonDetailsList(AddonObject* self) { return &self->details; }
void* addonMountedIdList(AddonObject* self) { return &self->mountedIds; }
void addonSetSlot11Value(AddonObject* self, void* value) { self->slot11Value = value; }
void* addonSlot11Value(AddonObject* self) { return self->slot11Value; }
bool addonIsIdle(AddonObject* self) { return self->pendingJobs == 0; }
bool addonMountAvailablePending(AddonObject* self) { return self->mountAvailablePending != 0; }
void addonSetMountAvailablePending(AddonObject* self) { self->mountAvailablePending = 1; }

// Slot 22 (485E0): a worker job is told which object it works for, then kept until the object lets go of it.
void addonAddJob(AddonObject* self, void* job) {
    using Attach = void (*)(void*, AddonObject*);
    (*static_cast<Attach**>(job))[4](job, self);
    self->state->jobs.push_back(job);
}

// Slot 26 (4E590): a details block of 0x2638 bytes, kept in the list at +0x58 as the stock list keeps it.
constexpr size_t kDetailsSize = 0x2638;
void addonAddDetails(AddonObject* self, const void* details) {
    char* const node = new char[0x10 + kDetailsSize];
    std::memcpy(node + 0x10, details, kDetailsSize);
    ListNode* const link = reinterpret_cast<ListNode*>(node);
    ListNode* const head = self->details.head;
    link->next = head;
    link->previous = head->previous;
    head->previous->next = link;
    head->previous = link;
    ++self->details.size;
}

}   // namespace

void* createAddonObject(FileSystem& files, void** table) {
    g_state.files = &files;
    g_table = table;
    table[0] = reinterpret_cast<void*>(&addonClear);
    table[1] = reinterpret_cast<void*>(&addonUpdateModPath);
    table[2] = reinterpret_cast<void*>(&addonMount);
    table[3] = reinterpret_cast<void*>(&addonShouldMount);
    table[4] = reinterpret_cast<void*>(&addonSetShouldMount);
    table[5] = reinterpret_cast<void*>(&addonSaveNoMountList);
    table[6] = reinterpret_cast<void*>(&addonSubscribedList);
    table[7] = reinterpret_cast<void*>(&addonMountedIdList);
    table[10] = reinterpret_cast<void*>(&addonSetSlot11Value);
    table[11] = reinterpret_cast<void*>(&addonSlot11Value);
    table[12] = reinterpret_cast<void*>(&addonIsKnown);
    table[14] = reinterpret_cast<void*>(&addonAddSubscription);
    table[17] = reinterpret_cast<void*>(&addonUnmount);
    table[18] = reinterpret_cast<void*>(&addonUnmountServerDownloads);
    table[20] = reinterpret_cast<void*>(&addonIsIdle);
    table[21] = reinterpret_cast<void*>(&addonClearAgain);
    table[22] = reinterpret_cast<void*>(&addonAddJob);
    table[23] = reinterpret_cast<void*>(&addonDetailsList);
    table[24] = reinterpret_cast<void*>(&addonScanFloatingAddons);
    table[26] = reinterpret_cast<void*>(&addonAddDetails);
    table[28] = reinterpret_cast<void*>(&addonClearMissingInfoTitles);
    table[29] = reinterpret_cast<void*>(&addonMountAvailablePending);
    table[30] = reinterpret_cast<void*>(&addonSetMountAvailablePending);
    table[31] = reinterpret_cast<void*>(&addonRefreshAndFlag);
    table[32] = reinterpret_cast<void*>(&addonDetailsToFlagsPending);
    table[33] = reinterpret_cast<void*>(&addonLoadNoMountList);

    g_addon = {};
    g_addon.vtable = table;
    g_addon.state = &g_state;
    g_addon.subscribed = {newEmptySentinel(), 0};
    g_addon.details = {newEmptySentinel(), 0};
    g_addon.mountedIds = {newEmptySentinel(), 0};
    return &g_addon;
}

}   // namespace g64fs
