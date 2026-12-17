#include "subsystem_objects.h"

#include <cstdint>
#include <string>

namespace g64fs {
namespace {

FileSystem* g_files = nullptr;

// The stock object indexes the files of the mounted GMAs and talks to the workshop; this one mounts a GMA as a pack search path
// and has no subscriptions, so the two lists it hands out are empty.
struct AddonObject {
    void** vtable;
    alignas(8) char reserved0[0x48 - sizeof(void**)];
    ListContainer subscribed;    // +0x48, slot 6
    char reserved1[0x68 - 0x58];
    ListContainer mounted;       // +0x68, slot 7
    void* slot11Value;           // +0x78
};
static_assert(offsetof(AddonObject, subscribed) == 0x48 && offsetof(AddonObject, mounted) == 0x68 && offsetof(AddonObject, slot11Value) == 0x78,
              "the layout the stock callers read");

// An MSVC std::string crosses the ABI by reference; this DLL is built with the same standard library layout as the stock one.
static_assert(sizeof(std::string) == 32, "the Addon object takes the MSVC x64 std::string by reference");

constexpr const char* kAddonPathId = "GAME";

void* addonSubscribedList(AddonObject* self) { return &self->subscribed; }
void* addonMountedList(AddonObject* self) { return &self->mounted; }
void* addonSlot11(AddonObject* self) { return self->slot11Value; }
bool addonIsKnown(AddonObject*, uint64_t) { return false; }

bool addonMount(AddonObject*, const std::string& path, void* /*result*/, int /*flags*/, void* /*context*/, int /*mode*/) {
    if (path.empty()) return false;
    g_files->searchPaths().add(path.c_str(), kAddonPathId, AddType::ToHead);
    return true;
}

AddonObject g_addon;

}   // namespace

void* createAddonObject(FileSystem& files, void** table) {
    g_files = &files;
    table[2] = reinterpret_cast<void*>(&addonMount);
    table[6] = reinterpret_cast<void*>(&addonSubscribedList);
    table[7] = reinterpret_cast<void*>(&addonMountedList);
    table[11] = reinterpret_cast<void*>(&addonSlot11);
    table[12] = reinterpret_cast<void*>(&addonIsKnown);
    g_addon.vtable = table;
    g_addon.subscribed = {newEmptySentinel(), 0};
    g_addon.mounted = {newEmptySentinel(), 0};
    g_addon.slot11Value = nullptr;
    return &g_addon;
}

}   // namespace g64fs
