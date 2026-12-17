#include "subsystems.h"

#include "report.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <new>
#include <string>
#include <utility>

namespace g64fs {
namespace {

FileSystem* g_files = nullptr;

constexpr int kMaxSlots = 34;

struct Shape {
    const char* name;
    int slotCount;
};
constexpr Shape kShapes[] = {{"Addon", 34}, {"Gamemode", 10}, {"GameDepot", 7}, {"LegacyAddons", 2}, {"Language", 5}};

std::atomic<bool> g_reported[std::size(kShapes)][kMaxSlots];

// A slot with no body here reports once and returns 0, as the unimplemented slots of the file system itself do.
template <int Which, int Slot>
int64_t unimplementedSlot() {
    if (!g_reported[Which][Slot].exchange(true))
        report("filesystem: slot %d of the %s object is not implemented in this build\n", Slot, kShapes[Which].name);
    return 0;
}

template <int Which, int... Slots>
void fillUnimplemented(void** table, std::integer_sequence<int, Slots...>) {
    ((table[Slots] = reinterpret_cast<void*>(&unimplementedSlot<Which, Slots>)), ...);
}

// The head of an empty MSVC std::list: the container is the head node pointer and the size, the empty list has only the
// sentinel node, which points to itself both ways. The callers walk these lists with the stock layout of the nodes.
struct ListNode {
    ListNode* next;
    ListNode* previous;
};
struct ListContainer {
    ListNode* head;
    size_t size;
};
ListNode* newEmptySentinel() {
    ListNode* const sentinel = new ListNode;
    sentinel->next = sentinel->previous = sentinel;
    return sentinel;
}

// ---------------------------------------------------------------------------------------------
// Addon (34 slots). The stock object indexes the files of the mounted GMAs and talks to the workshop; this one mounts a GMA as a
// pack search path and has no subscriptions, so the two lists it hands out are empty.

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

// The id is searched in both lists, which are empty.
bool addonIsKnown(AddonObject*, uint64_t) { return false; }

// Mounts the GMA at `path` as a search path. The stock slot also fills a 48-byte result block and consults the Steam
// workshop; this one reports success once the pack is mounted and leaves the block as the caller zeroed it.
bool addonMount(AddonObject*, const std::string& path, void* /*result*/, int /*flags*/, void* /*context*/, int /*mode*/) {
    if (path.empty()) return false;
    g_files->searchPaths().add(path.c_str(), kAddonPathId, AddType::ToHead);
    return true;
}

AddonObject g_addon;
void* g_addonVtable[kMaxSlots];

// ---------------------------------------------------------------------------------------------
// The other four: the object shape only. Gamemode, LegacyAddons and Language read files and console variables of the engine;
// GameDepot is a list.

struct GameDepotObject {
    void** vtable;
    ListContainer depots;        // +8, slot 5
    int changeCount;             // +0x18, slot 6
};
static_assert(offsetof(GameDepotObject, depots) == 8 && offsetof(GameDepotObject, changeCount) == 0x18, "the layout the stock callers read");

void* depotList(GameDepotObject* self) { return &self->depots; }
int depotChangeCount(GameDepotObject* self) { return self->changeCount; }

GameDepotObject g_gameDepot;
void* g_gameDepotVtable[kMaxSlots];

struct PlainObject {
    void** vtable;
};
PlainObject g_gamemode, g_legacyAddons, g_language;
void* g_vtables[std::size(kShapes)][kMaxSlots];

template <int... Which>
void fillAll(std::integer_sequence<int, Which...>) {
    (fillUnimplemented<Which>(g_vtables[Which], std::make_integer_sequence<int, kMaxSlots>()), ...);
}

}   // namespace

void GameDepot::markMounted(std::string_view) {}

GameDepot& gameDepot() {
    static GameDepot instance;
    return instance;
}

void initSubsystems(FileSystem& files) {
    g_files = &files;
    fillAll(std::make_integer_sequence<int, static_cast<int>(std::size(kShapes))>());

    void** const addon = g_vtables[static_cast<int>(Subsystem::Addon)];
    addon[2] = reinterpret_cast<void*>(&addonMount);
    addon[6] = reinterpret_cast<void*>(&addonSubscribedList);
    addon[7] = reinterpret_cast<void*>(&addonMountedList);
    addon[11] = reinterpret_cast<void*>(&addonSlot11);
    addon[12] = reinterpret_cast<void*>(&addonIsKnown);

    void** const depot = g_vtables[static_cast<int>(Subsystem::GameDepot)];
    depot[5] = reinterpret_cast<void*>(&depotList);
    depot[6] = reinterpret_cast<void*>(&depotChangeCount);

    g_addon.vtable = addon;
    g_addon.subscribed = {newEmptySentinel(), 0};
    g_addon.mounted = {newEmptySentinel(), 0};
    g_addon.slot11Value = nullptr;
    g_gameDepot.vtable = depot;
    g_gameDepot.depots = {newEmptySentinel(), 0};
    g_gameDepot.changeCount = 0;
    g_gamemode.vtable = g_vtables[static_cast<int>(Subsystem::Gamemode)];
    g_legacyAddons.vtable = g_vtables[static_cast<int>(Subsystem::LegacyAddons)];
    g_language.vtable = g_vtables[static_cast<int>(Subsystem::Language)];
}

void* subsystemObject(Subsystem which) {
    switch (which) {
        case Subsystem::Addon: return &g_addon;
        case Subsystem::Gamemode: return &g_gamemode;
        case Subsystem::GameDepot: return &g_gameDepot;
        case Subsystem::LegacyAddons: return &g_legacyAddons;
        case Subsystem::Language: return &g_language;
    }
    return nullptr;
}

}   // namespace g64fs
