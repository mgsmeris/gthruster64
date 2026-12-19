// What the workshop tasks share: the file system they work on, the engine-side objects they report to, and the factories of the
// task classes. Internal to the addon_*.cpp files.
#pragma once
#include "addon_workshop.h"
#include "game_interface.h"

#include <cstdint>
#include <memory>
#include <string>

namespace g64fs {
struct SubscriptionRecord;
namespace workshop {

FileSystem& files();

// Calls slot `slot` of the Addon object `addon`.
template <class Result, class... Arguments>
Result callAddon(void* addon, int slot, Arguments... arguments) {
    return callVirtual<Result>(addon, slot, arguments...);
}

// The object the engine sets with slot 10 (the user interface that shows the workshop progress). Every call is skipped when none is set.
class Notifier {
public:
    explicit Notifier(void* addon) : object_(callAddon<void*>(addon, addon_slot::Notifier)) {}
    explicit operator bool() const { return object_ != nullptr; }

    void started() { call<void>(0); }
    void itemDownloadStarted(uint64_t id, uint64_t size, const char* name, int flags) { call<void>(1, id, size, name, flags); }
    void itemDownloaded(uint64_t id) { call<void>(2, id); }
    void finished() { call<void>(3); }
    void transferProgress(uint64_t id, uint64_t size, const char* name, int bytes, int total) { call<void>(4, id, size, name, bytes, total); }
    void extractionProgress(uint64_t id, uint64_t size, const char* name, int percent) { call<void>(5, id, size, name, percent); }
    void totals(int remaining, int total) { call<void>(6, remaining, total); }
    void subscriptionProgress(int received, int total) { call<void>(7, received, total); }
    void message(const char* text) { call<void>(8, text); }
    void detailsReady() { call<void>(9); }

private:
    template <class Result, class... Arguments>
    Result call(int slot, Arguments... arguments) {
        if (object_) return callVirtual<Result>(object_, slot, arguments...);
        return Result();
    }

    void* object_;
};

// The game's script host: Run(hook, flag, text) raises a menu hook. Does nothing when the engine has not handed over its interface.
void raiseHook(const char* hook, int flag, const char* text);

// Text of an EResult the way the workshop messages print it.
std::string resultText(int result);

// The path of the addon cache file of a workshop id ("cache/workshop/<id>.gma").
std::string cachePathOf(uint64_t id);

// The tasks, in the order the queue creates them.
std::unique_ptr<Job> makeAddFloatingAddons();
std::unique_ptr<Job> makeGetSubscriptions();
std::unique_ptr<Job> makeClearUnusedGmas();
std::unique_ptr<Job> makeMountAvailable();
std::unique_ptr<Job> makeDownloadAddons(bool mountAfterwards);
std::unique_ptr<Job> makeNotifyStart();
std::unique_ptr<Job> makeNotifyEnd();
std::unique_ptr<Job> makeUpdateTotals(int remaining, int total);
std::unique_ptr<Job> makeDownloadFile(const SubscriptionRecord& record);
std::unique_ptr<Job> makeOnSubscribed(uint64_t id);

}   // namespace workshop
}   // namespace g64fs
