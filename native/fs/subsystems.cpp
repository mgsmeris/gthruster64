#include "subsystems.h"

#include "report.h"
#include "subsystem_objects.h"

#include <atomic>
#include <iterator>
#include <new>
#include <utility>

namespace g64fs {
namespace {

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

template <int... Which>
void fillAll(std::integer_sequence<int, Which...>);

void* g_vtables[std::size(kShapes)][kMaxSlots];
void* g_objects[std::size(kShapes)];

template <int... Which>
void fillAll(std::integer_sequence<int, Which...>) {
    (fillUnimplemented<Which>(g_vtables[Which], std::make_integer_sequence<int, kMaxSlots>()), ...);
}

constexpr int indexOf(Subsystem which) { return static_cast<int>(which); }

}   // namespace

ListNode* newEmptySentinel() {
    ListNode* const sentinel = new ListNode;
    sentinel->next = sentinel->previous = sentinel;
    return sentinel;
}

void initSubsystems(FileSystem& files) {
    fillAll(std::make_integer_sequence<int, static_cast<int>(std::size(kShapes))>());
    g_objects[indexOf(Subsystem::Addon)] = createAddonObject(files, g_vtables[indexOf(Subsystem::Addon)]);
    g_objects[indexOf(Subsystem::Gamemode)] = createGamemodeObject(files, g_vtables[indexOf(Subsystem::Gamemode)]);
    g_objects[indexOf(Subsystem::GameDepot)] = createGameDepotObject(files, g_vtables[indexOf(Subsystem::GameDepot)]);
    g_objects[indexOf(Subsystem::LegacyAddons)] = createLegacyAddonsObject(files, g_vtables[indexOf(Subsystem::LegacyAddons)]);
    g_objects[indexOf(Subsystem::Language)] = createLanguageObject(files, g_vtables[indexOf(Subsystem::Language)]);
}

void* subsystemObject(Subsystem which) { return g_objects[indexOf(which)]; }

}   // namespace g64fs
