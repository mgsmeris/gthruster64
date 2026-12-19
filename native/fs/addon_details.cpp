// Slot 25 of the Addon object (stock 479C0): a workshop item as Steam describes it becomes a subscription of the list at +0x48, or an
// entry of the list of items that are not addons (saves, dupes, demos) at +0x68. The details block is SteamUGCDetails_t.
#include "addon_state.h"

#include "steam_ugc.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <utility>
#include <string>

extern "C" {
__declspec(dllimport) void Msg(const char* format, ...);
__declspec(dllimport) void Warning(const char* format, ...);
}

namespace g64fs {
namespace {

// The fields of SteamUGCDetails_t that the details block layout in addon_records.h folds into `rest`.
constexpr size_t kTagsOffset = 0x1ffb;
constexpr size_t kTagsLength = 1025;
constexpr size_t kFileHandleOffset = 0x2400;
constexpr size_t kPreviewHandleOffset = 0x2408;
constexpr size_t kFileSizeOffset = 0x2514;

constexpr const char* kCacheFileFormat = "cache/workshop/%llu.gma";
constexpr const char* kModPathId = "MOD";
constexpr uint32_t kGmaTimestampOffset = 13;   // behind "GMAD", the version byte and the steam id: the low half of the packing time
constexpr uint32_t kInstallFolderCapacity = 0x104;
constexpr uint32_t kItemStateLegacy = ugc_item_state::LegacyItem;
constexpr uint32_t kItemStateInstalled = ugc_item_state::Installed;
constexpr uint32_t kItemStateNeedsUpdate = ugc_item_state::NeedsUpdate;
constexpr uint32_t kStateMaskOfInstallAndUpdate = kItemStateInstalled | kItemStateNeedsUpdate;
constexpr uint32_t kStateMaskOfInstallAndLegacy = kItemStateInstalled | kItemStateLegacy;

// What the item's tags say it is. The numbers are the stock ones; the non-addon kinds are the node ranks of the id list.
enum class ItemKind : uint8_t { Unknown = 0, Addon = 1, Dupe = 2, Save = 3, Demo = 4, ServerContent = 5 };

template <class Value>
Value fieldAt(const UgcDetails* details, size_t offset) {
    Value value;
    std::memcpy(&value, reinterpret_cast<const char*>(details) + offset, sizeof value);
    return value;
}

const char* tagsOf(const UgcDetails* details) { return reinterpret_cast<const char*>(details) + kTagsOffset; }

// A tag is in the list when the list holds it in front of a comma or behind one, and the stock code accepts the kinds that name a
// non-addon item (dupe, save, demo) as the whole list as well. Case does not matter.
bool hasTag(const char* tags, const char* tag, bool alone) {
    std::string lowered = tags;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string name = tag;
    if (lowered.find(name + ",") != std::string::npos || lowered.find("," + name) != std::string::npos) return true;
    return alone && lowered == name;
}

ItemKind classify(const UgcDetails* details) {
    const char* const tags = tagsOf(details);
    if (hasTag(tags, "dupe", true)) return ItemKind::Dupe;
    if (hasTag(tags, "save", true)) return ItemKind::Save;
    if (hasTag(tags, "demo", true)) return ItemKind::Demo;
    if (hasTag(tags, "addon", false)) return ItemKind::Addon;
    if (hasTag(tags, "servercontent", false)) return ItemKind::ServerContent;
    return ItemKind::Unknown;
}

template <class Value>
void unlinkAndDelete(ListContainer& list, ListNode* link, Value* node) {
    link->previous->next = link->next;
    link->next->previous = link->previous;
    --list.size;
    delete node;
}

void appendNode(ListContainer& list, ListNode* link) {
    ListNode* const head = list.head;
    link->next = head;
    link->previous = head->previous;
    head->previous->next = link;
    head->previous = link;
    ++list.size;
}

// 486C0: an item that is no addon. An earlier entry of the same id that carries the mark is replaced.
void addNonAddonItem(AddonObject* self, const UgcDetails* details, ItemKind kind) {
    ListContainer& list = self->nonAddonItems;
    for (ListNode* link = list.head->next; link != list.head; link = link->next) {
        auto* const node = reinterpret_cast<NonAddonItemNode*>(link);
        if (node->workshopId != details->publishedFileId || !node->flag69) continue;
        unlinkAndDelete(list, link, node);
        break;
    }
    auto* const node = new NonAddonItemNode{};
    node->title = details->title;
    node->type = tagsOf(details);
    node->reserved50 = details->timeAddedToUserList;
    node->workshopId = details->publishedFileId;
    node->reserved60 = details->ownerSteamId;
    node->rank = static_cast<uint8_t>(kind);
    appendNode(list, &node->links);
}

void removeLineBreaks(std::string& text) {
    text.erase(std::remove_if(text.begin(), text.end(), [](char c) { return c == '\n' || c == '\r'; }), text.end());
}

// For a legacy item: its file is opened and the packing time in its header compared with the time Steam reports.
// True when the cached file was found; a missing file leaves the mount state alone, as in the stock code.
bool checkLegacyFile(AddonObject* self, SubscriptionRecord& record, uint32_t steamTime) {
    FileSystem& files = *self->state->files;
    std::unique_ptr<FileObject> file = files.open(record.cachePath.c_str(), "rb", kModPathId);
    if (!file) file = files.open(record.cachePath.c_str(), "rb", nullptr);
    if (!file) return false;
    record.flagB5 = 1;
    uint32_t packedAt = 0;
    file->seek(kGmaTimestampOffset, SeekOrigin::Head);
    file->read(&packedAt, sizeof packedAt);
    if (packedAt != steamTime) {
        Msg("Legacy addon update available! [%s] (US: %u != THEM: %u)\n[%s]\n", record.name.c_str(), packedAt, steamTime, record.cachePath.c_str());
        record.flagB4 = 1;
    }
    return true;
}

}   // namespace

void addonAddFromDetails(AddonObject* self, const UgcDetails* details) {
    const uint64_t id = details->publishedFileId;
    const auto printedId = static_cast<unsigned long long>(id);

    for (ListNode* link = self->subscribed.head->next; link != self->subscribed.head; link = link->next) {
        auto* const node = reinterpret_cast<SubscribedAddon*>(link);
        if (node->workshopId != id || !node->flagC8) continue;
        unlinkAndDelete(self->subscribed, link, node);
        break;
    }

    const ItemKind kind = classify(details);
    if (kind == ItemKind::Dupe || kind == ItemKind::Save || kind == ItemKind::Demo) {
        addNonAddonItem(self, details, kind);
        return;
    }
    if (kind == ItemKind::Unknown) Warning("'%s' is missing Addon, ServerContent, Dupe, Demo or Save tag!\n", details->title);

    // The slot is a member function that returns a string and takes the details by value; the object, the string to fill and the
    // address of the copy are its three arguments.
    using CheckDetails = std::string* (*)(AddonObject*, std::string* result, const UgcDetails* copy);
    alignas(std::string) unsigned char errorStorage[sizeof(std::string)];
    auto* const result = reinterpret_cast<std::string*>(errorStorage);
    reinterpret_cast<CheckDetails>(self->vtable[addon_call::CheckDetails])(self, result, details);
    const std::string error = std::move(*result);
    std::destroy_at(result);
    if (!error.empty()) Warning("Error! Refusing to load addon '%s' (%llu)! %s!\n", details->title, printedId, error.c_str());

    uint32_t state = SteamUgc::instance().itemState(id);
    if ((state & kStateMaskOfInstallAndUpdate) == kItemStateInstalled) {
        char folder[kInstallFolderCapacity] = {};
        uint64_t sizeOnDisk = 0;
        uint32_t installedAt = 0;
        if (SteamUgc::instance().itemInstallInfo(id, sizeOnDisk, folder, kInstallFolderCapacity, installedAt) && installedAt != details->timeUpdated) state |= kItemStateNeedsUpdate;
    }

    char cachePath[64];
    std::snprintf(cachePath, sizeof cachePath, kCacheFileFormat, printedId);
    const bool legacy = (state & kItemStateLegacy) != 0;
    const std::string cacheFile = legacy ? cachePath : std::string();

    for (ListNode* link = self->subscribed.head->next; link != self->subscribed.head; link = link->next) {
        const auto* const node = reinterpret_cast<const SubscribedAddon*>(link);
        if (!node->flagC7 || node->cachePath != cacheFile || node->flagC8) continue;
        Warning("Tried to add duplicate file from '%s' (%llu) which is already mounted from '%s' (%llu)\n", details->title, printedId, node->name.c_str(),
                static_cast<unsigned long long>(node->workshopId));
        return;
    }

    SubscriptionRecord record{};
    record.name = details->title;
    record.cachePath = cacheFile;
    record.title = tagsOf(details);
    record.error = error;
    record.size = details->timeUpdated;
    record.workshopId = id;
    record.field90 = details->ownerSteamId;
    record.field98 = fieldAt<uint64_t>(details, kFileHandleOffset);
    record.fieldA0 = fieldAt<uint32_t>(details, kFileSizeOffset);
    record.fieldA8 = fieldAt<uint64_t>(details, kPreviewHandleOffset);
    record.fieldB0 = details->timeAddedToUserList;
    record.flagB4 = (state & kItemStateNeedsUpdate) != 0;
    record.flagB5 = (state & kStateMaskOfInstallAndLegacy) == kItemStateInstalled;
    record.flagB7 = legacy;

    if (record.name.empty()) record.name = "Hidden addon #" + std::to_string(id);
    removeLineBreaks(record.name);

    if (legacy && record.error.empty()) {
        if (checkLegacyFile(self, record, details->timeUpdated)) reinterpret_cast<void (*)(AddonObject*)>(self->vtable[addon_call::SetMountPending])(self);
    }
    reinterpret_cast<void (*)(AddonObject*, const SubscriptionRecord*)>(self->vtable[addon_call::AddSubscription])(self, &record);
}

}   // namespace g64fs
