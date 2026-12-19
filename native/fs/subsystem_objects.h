// What the subsystem files share: the table size, the shape of an object and the entry points subsystems.cpp calls.
#pragma once
#include "file_system.h"

#include <cstddef>

namespace g64fs {

constexpr int kMaxSlots = 34;

// An MSVC std::list container as the stock objects embed it: the head node pointer and the element count. The empty list has
// only the sentinel node, which points to itself both ways. The callers walk these lists with the stock layout of the nodes.
struct ListNode {
    ListNode* next;
    ListNode* previous;
};
struct ListContainer {
    ListNode* head;
    size_t size;
};
ListNode* newEmptySentinel();

// Each subsystem fills the slots it implements in `table` (which holds reporting stubs for all slots when it comes in) and
// returns its static object, whose first member is the pointer to `table`.
void* createAddonObject(FileSystem& files, void** table);
void* createGamemodeObject(FileSystem& files, void** table);
void* createGameDepotObject(FileSystem& files, void** table);
void* createLegacyAddonsObject(FileSystem& files, void** table);
void* createLanguageObject(FileSystem& files, void** table);

}   // namespace g64fs
