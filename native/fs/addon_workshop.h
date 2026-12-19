// The workshop side of the Addon object (Addon::FileSystem, stock vtable B5318): the queue of tasks that the engine drives through
// slot 9, the tasks themselves (stock classes Addon::Task::*), and the slots that read Steam's workshop state. The stock object keeps
// the queue in a deque at +0x90; the engine only sees the number of queued tasks at +0xb0 (slot 20).
#pragma once
#include "file_system.h"

#include <cstdint>

namespace g64fs {

// The slots of the Addon object that the tasks call on it, as the stock tasks do.
namespace addon_slot {
constexpr int Clear = 0, UpdateModPath = 1, SetShouldMount = 4, ListSubscribed = 6, ListNonAddonItems = 7, Unmount = 17, AddJob = 22;
constexpr int ListDetails = 23, ScanFloatingAddons = 24, AddToIndex = 25;
constexpr int AddSubscription = 14, AddDetails = 26, FromSteamState = 27, ClearMissingInfoTitles = 28, IsMountPending = 29;
constexpr int SetMountPending = 30, DetailsDownloaded = 31, DetailsPending = 32, Think = 9, Notifier = 11, IsKnown = 12;
}   // namespace addon_slot

// A unit of work of the queue. The vtable order (destructor, start, update, isDone, attach) is the stock one: the engine's other
// modules may hand tasks of their own to slot 22.
class Job {
public:
    virtual ~Job() = default;
    virtual void start() = 0;
    virtual void update() = 0;
    virtual bool isDone() = 0;
    virtual void attach(void* addon) { addon_ = addon; }

protected:
    void* addon_ = nullptr;
};

// Registers the slots below in the Addon vtable. `pendingJobs` is the field at +0xb0 of the object, which slot 20 reads; it always
// holds the number of queued tasks.
void registerWorkshopSlots(FileSystem& files, void** table, uint64_t* pendingJobs);

}   // namespace g64fs
