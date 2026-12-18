// The addon layer (Addon::FileSystem, stock vtable B5318, 34 slots). The stock object keeps the files of every mounted GMA in its own
// index and drives the Steam workshop from worker jobs; this one mounts a GMA as a pack search path (search_paths.h) and keeps the
// records the callers read: the subscribed addons, the list of mounted ones, the "do not mount" set of cfg/addonnomount.txt.
// docs/fs-rewrite.md ("Addon subsystem") lists the stock RVA of every slot and what is left out.
#include "addon_state.h"
#include "addon_workshop.h"
#include "game_interface.h"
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
constexpr std::string_view kCachePrefix = "cache/";
constexpr std::string_view kModWorkshopFolder = "\\workshop\\";

// An MSVC std::string crosses the ABI by reference; this DLL is built with the same standard library layout as the stock one.
static_assert(sizeof(std::string) == 32, "the Addon object takes the MSVC x64 std::string by reference");

AddonObject g_addon;
AddonState g_state;
void** g_table = nullptr;

// ---------------------------------------------------------------------------------------------
// Helpers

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

void unmountPack(AddonState& state, const MountedAddon& addon) {
    state.files->searchPaths().remove(addon.diskPath, kAddonPathId);
    forgetAddonFiles(state, addon.key);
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
    // The stock code takes the game folder from the game interface; the first MOD path stands in until the engine has handed it over.
    std::string path;
    if (void* const game = gameInterface()) {
        if (const char* const folder = callVirtual<const char*>(game, game_slot::GameDirectory)) path = folder;
    } else {
        std::string modPaths;
        state.files->searchPathList("MOD", false, modPaths);
        path = modPaths.substr(0, modPaths.find(';'));
    }
    while (!path.empty() && (path.back() == '\\' || path.back() == '/')) path.pop_back();
    path += kModWorkshopFolder;
    for (char& character : path)
        if (character == '/') character = '\\';
    state.modPath = toLowerAscii(path);
    DevMsg("Addon[UpdateModPath]: ModPath [%s]\n", state.modPath.c_str());
}

void addonUpdateModPath(AddonObject* self) {
    AddonState& state = *self->state;
    updateModPath(state);
    int enabled = 0;
    forEachSubscribed(*self, [&](SubscribedAddon& addon) {
        if (!addon.error.empty()) return;
        if (!mountSubscription(self, addon)) {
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
    table[2] = reinterpret_cast<void*>(&mountAddonFile);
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
    table[23] = reinterpret_cast<void*>(&addonDetailsList);
    table[24] = reinterpret_cast<void*>(&addonScanFloatingAddons);
    table[25] = reinterpret_cast<void*>(&addonAddFromDetails);
    table[26] = reinterpret_cast<void*>(&addonAddDetails);
    table[28] = reinterpret_cast<void*>(&addonClearMissingInfoTitles);
    table[29] = reinterpret_cast<void*>(&addonMountAvailablePending);
    table[30] = reinterpret_cast<void*>(&addonSetMountAvailablePending);
    table[31] = reinterpret_cast<void*>(&addonRefreshAndFlag);
    table[32] = reinterpret_cast<void*>(&addonDetailsToFlagsPending);
    table[33] = reinterpret_cast<void*>(&addonLoadNoMountList);

    g_addon = {};
    registerWorkshopSlots(files, table, &g_addon.pendingJobs);
    g_addon.vtable = table;
    g_addon.state = &g_state;
    g_addon.subscribed = {newEmptySentinel(), 0};
    g_addon.details = {newEmptySentinel(), 0};
    g_addon.mountedIds = {newEmptySentinel(), 0};
    return &g_addon;
}

}   // namespace g64fs
