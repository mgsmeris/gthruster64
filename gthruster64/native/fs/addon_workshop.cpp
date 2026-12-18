// The task queue of the Addon object and the tasks that do not need their own file (stock classes Addon::Task::*), plus the slots
// that read the workshop state. docs/fs-rewrite.md ("Milestone 6") lists the stock RVA of every function recovered here.
#include "addon_tasks.h"

#include "addon_records.h"
#include "path.h"
#include "report.h"
#include "steam_ugc.h"
#include "subsystems.h"

#include <cstring>
#include <deque>
#include <new>
#include <string_view>
#include <vector>

extern "C" {
__declspec(dllimport) void Msg(const char* format, ...);
__declspec(dllimport) void Warning(const char* format, ...);
void* CreateInterface(const char* name, int* returnCode);
}

namespace g64fs {
namespace {

using workshop::Notifier;

constexpr uint32_t kGarrysModAppId = 4000;
constexpr int kSubscribedCallbackId = 1321;         // the publish/subscribe notifications of the remote storage interface
constexpr int kUnsubscribedCallbackId = 1322;
constexpr int kFileDetailsResultCallbackId = 3402;  // SteamUGCRequestUGCDetailsResult_t
constexpr int kRequestUgcDetailsSlot = 43;

// Slots of the game interface used here. IsDedicated and the UGC accessor are not named in game_interface.h.
constexpr int kGameIsDedicatedServer = 2;
constexpr int kGameUgcInterface = 15;

constexpr int kScriptHostRun = 8;
constexpr uint32_t kInstallFolderCapacity = 260;     // slot 16's buffer
constexpr uint32_t kSteamStateFolderCapacity = 0x400; // slot 27's buffer

FileSystem* g_files = nullptr;

bool isDedicatedServer() {
    void* const game = gameInterface();
    return game && callVirtual<bool>(game, kGameIsDedicatedServer);
}

// The test 4B930: a client without a logged-in Steam user cannot download anything.
bool isOffline() {
    if (isDedicatedServer()) return true;
    return !steamUserAvailable() || !steamUserLoggedOn();
}

bool endsWithIgnoringCase(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size()) return false;
    return toLowerAscii(text.substr(text.size() - suffix.size())) == suffix;
}

// Slot 119 of the file system: the engine reads it to notice that the files it cached may be stale.
void incrementFileSystemGeneration() {
    void* const fileSystem = CreateInterface(kMainInterfaceName, nullptr);
    if (fileSystem) callVirtual<int>(fileSystem, slot::GenerationCounterIncrement);
}

// ---------------------------------------------------------------------------------------------
// The queue

class JobQueue {
public:
    void add(void* addon, Job* job) {
        job->attach(addon);
        jobs_.push_back(job);
        publishSize();
    }

    enum class Step { Empty, Running, Finished };

    // One step of slot 9: runs the first task, starting it first when it has not run yet.
    Step runFront() {
        if (jobs_.empty()) return Step::Empty;
        Job* const front = jobs_.front();
        if (front != current_) {
            current_ = front;
            front->start();
        }
        current_->update();
        if (!current_->isDone()) return Step::Running;
        delete current_;
        jobs_.pop_front();
        current_ = nullptr;
        publishSize();
        return Step::Finished;
    }

    bool empty() const { return jobs_.empty(); }

    void bindSizeField(uint64_t* field) {
        sizeField_ = field;
        publishSize();
    }

private:
    void publishSize() {
        if (sizeField_) *sizeField_ = jobs_.size();
    }

    std::deque<Job*> jobs_;
    Job* current_ = nullptr;
    uint64_t* sizeField_ = nullptr;
};

JobQueue g_queue;

template <class Task>
void queue(void* addon, std::unique_ptr<Task> task) {
    callVirtual<void>(addon, addon_slot::AddJob, static_cast<Job*>(task.release()));
}

// ---------------------------------------------------------------------------------------------
// Small tasks

// Addon::Task::AddFloatingAddons: slot 24 scans the addons folder.
class AddFloatingAddons final : public Job {
public:
    void start() override { callVirtual<void>(addon_, addon_slot::ScanFloatingAddons); }
    void update() override {}
    bool isDone() override { return true; }
};

// Addon::Task::NotifyStart and NotifyEnd tell the interface that a batch of downloads begins and ends.
class NotifyStart final : public Job {
public:
    void start() override {
        if (Notifier notifier(addon_); notifier) notifier.started();
    }
    void update() override {}
    bool isDone() override { return true; }
};

class NotifyEnd final : public Job {
public:
    void start() override {
        if (Notifier notifier(addon_); notifier) notifier.finished();
    }
    void update() override {}
    bool isDone() override { return true; }
};

class UpdateTotals final : public Job {
public:
    UpdateTotals(int remaining, int total) : remaining_(remaining), total_(total) {}
    void start() override {
        if (Notifier notifier(addon_); notifier) notifier.totals(remaining_, total_);
    }
    void update() override {}
    bool isDone() override { return true; }

private:
    int remaining_;
    int total_;
};

// Addon::Task::ClearUnusedGMAs: a file of cache/workshop that is not a workshop id, or of an item Steam no longer has installed, goes.
class ClearUnusedGmas final : public Job {
public:
    void start() override {
        Msg("ClearUnusedGMAs: Starting work...\n");
        done_ = false;
    }

    void update() override {
        FileSystem& fs = workshop::files();
        FindHandle handle = kInvalidFindHandle;
        for (const char* name = fs.findFirst("cache/workshop/*.gma", "MOD", handle); name; name = fs.findNext(handle)) {
            const std::string path = std::string("cache/workshop/") + name;
            std::string stem = toLowerAscii(name);
            stem.resize(stem.rfind('.') == std::string::npos ? stem.size() : stem.rfind('.'));
            const uint64_t id = std::strtoull(stem.c_str(), nullptr, 10);
            if (id == 0) {
                Warning("\tRemoving '%s' - Invalid filename, must be Workshop ID\n", path.c_str());
            } else if (SteamUgc::instance().itemState(id) & ugc_item_state::Installed) {
                continue;
            } else {
                Warning("\tRemoving '%s' - Workshop item is no longer installed\n", path.c_str());
            }
            fs.removeFile(path, "MOD");
        }
        if (handle != kInvalidFindHandle) fs.findClose(handle);
        Msg("ClearUnusedGMAs: Finished!\n");
        done_ = true;
    }

    bool isDone() override { return done_; }

private:
    bool done_ = false;
};

// Addon::Task::MountAvailable: after two idle updates, remounts every addon and tells the gamemode list and the engine's caches.
class MountAvailable final : public Job {
public:
    void start() override {
        if (!callVirtual<bool>(addon_, addon_slot::IsMountPending)) return;
        if (Notifier notifier(addon_); notifier) notifier.message("#ugc.mounting");
    }

    void update() override {
        if (idleUpdates_ < kIdleUpdates) {
            ++idleUpdates_;
            return;
        }
        Msg("Addons have changes - remounting\n");
        callVirtual<void>(addon_, addon_slot::Clear);
        callVirtual<void>(addon_, addon_slot::UpdateModPath);
        callVirtual<void>(subsystemObject(Subsystem::Gamemode), kGamemodeScan);
        incrementFileSystemGeneration();
        if (Notifier notifier(addon_); notifier) notifier.finished();
        done_ = true;
    }

    bool isDone() override { return done_; }

private:
    static constexpr int kIdleUpdates = 2;
    static constexpr int kGamemodeScan = 2;

    bool done_ = false;
    int idleUpdates_ = 0;
};

// Addon::Task::DownloadAddons: for every subscription that still lacks its file, a download; then the mount.
class DownloadAddons final : public Job {
public:
    explicit DownloadAddons(bool mountAfterwards) : mountAfterwards_(mountAfterwards) {}

    void start() override {
        const ListContainer& subscribed = *callVirtual<ListContainer*>(addon_, addon_slot::ListSubscribed);
        int wanted = 0;
        forEachWanted(subscribed, [&](SubscribedAddon&) { ++wanted; });
        if (wanted > 0) {
            queue(addon_, workshop::makeNotifyStart());
            int remaining = wanted;
            forEachWanted(subscribed, [&](SubscribedAddon& addon) {
                --remaining;
                queue(addon_, workshop::makeUpdateTotals(remaining, wanted));
                queue(addon_, workshop::makeDownloadFile(recordOf(addon)));
            });
            queue(addon_, workshop::makeNotifyEnd());
        } else if (!mountAfterwards_) {
            return;
        } else {
            callVirtual<void>(addon_, addon_slot::SetMountPending);
        }
        queue(addon_, workshop::makeMountAvailable());
    }

    void update() override {}
    bool isDone() override { return true; }

private:
    // An addon is wanted unless its details are known and its file is already there.
    template <class Visitor>
    static void forEachWanted(const ListContainer& list, Visitor&& visit) {
        for (ListNode* link = list.head->next; link != list.head; link = link->next) {
            SubscribedAddon& addon = *reinterpret_cast<SubscribedAddon*>(link);
            if (addon.flagC5 != 0 && addon.flagC4 == 0) continue;
            visit(addon);
        }
    }

    bool mountAfterwards_;
};

// ---------------------------------------------------------------------------------------------
// Addon::Task::OnSubscribed: the details of an item that was subscribed while the game runs.

class OnSubscribed final : public Job {
public:
    explicit OnSubscribed(uint64_t id) : id_(id) {}

    void start() override {
        request_ = std::make_unique<Request>(*this);
        SteamUgc& ugc = SteamUgc::instance();
        void* const ugcInterface = ugc.interfacePointer();
        const SteamApiCall call = ugcInterface ? callVirtual<SteamApiCall>(ugcInterface, kRequestUgcDetailsSlot, id_, 0u) : 0;
        if (call == 0) {
            done_ = true;
            return;
        }
        request_->arm(call);
    }

    void update() override {}
    bool isDone() override { return done_; }

private:
    // Steamworks::FileDetails::Request: the call result of RequestUGCDetails.
    class Request final : public CallbackBase {
    public:
        explicit Request(OnSubscribed& owner) : owner_(owner) { callbackId = kFileDetailsResultCallbackId; }
        ~Request() {
            if (call_ != 0) steamApiExports()->unregisterCallResult(this, call_);
        }

        void arm(SteamApiCall call) {
            call_ = call;
            steamApiExports()->registerCallResult(this, call);
        }

        void Run(void* parameter) override { Run(parameter, false, call_); }
        void Run(void* parameter, bool ioFailure, SteamApiCall) override {
            const UgcDetails& details = *static_cast<const UgcDetails*>(parameter);
            const bool failed = ioFailure || details.result != 1;
            call_ = 0;
            owner_.receive(details, failed);
        }
        int GetCallbackSizeBytes() override { return sizeof(UgcDetails) + 8; }

    private:
        OnSubscribed& owner_;
        SteamApiCall call_ = 0;
    };

    void receive(const UgcDetails& details, bool failed) {
        Msg("Got Subscription details!\n");
        done_ = true;
        if (failed) {
            Warning("Error getting new subscription! %s.\n", workshop::resultText(details.result).c_str());
            return;
        }
        callVirtual<void>(addon_, addon_slot::AddDetails, &details);
    }

    uint64_t id_;
    bool done_ = false;
    std::unique_ptr<Request> request_;
};

// ---------------------------------------------------------------------------------------------
// The subscription callbacks of slot 8

struct PublishedFileEvent {
    uint64_t publishedFileId;
    int32_t appId;
};

class SubscriptionCallback final : public CallbackBase {
public:
    using Handler = void (*)(void* addon, const PublishedFileEvent& event);

    void attach(void* addon, Handler handler, int id) {
        if (flags & 1) steamApiExports()->unregisterCallback(this);
        addon_ = addon;
        handler_ = handler;
        steamApiExports()->registerCallback(this, id);
    }

    void Run(void* parameter) override { handler_(addon_, *static_cast<const PublishedFileEvent*>(parameter)); }
    void Run(void* parameter, bool, SteamApiCall) override { Run(parameter); }
    int GetCallbackSizeBytes() override { return sizeof(PublishedFileEvent); }

private:
    void* addon_ = nullptr;
    Handler handler_ = nullptr;
};

SubscriptionCallback g_subscribedCallback;
SubscriptionCallback g_unsubscribedCallback;

// The guards both callbacks share: a client with a logged-in user, and the event is about this game.
bool isOwnEvent(const PublishedFileEvent& event) {
    return !isDedicatedServer() && steamUserAvailable() && steamUserLoggedOn() && static_cast<uint32_t>(event.appId) == steamUtilsAppId();
}

void onSubscribed(void* addon, const PublishedFileEvent& event) {
    if (!isOwnEvent(event) || callVirtual<bool>(addon, addon_slot::IsKnown, event.publishedFileId)) return;
    queue(addon, workshop::makeOnSubscribed(event.publishedFileId));
}

template <class Node>
Node* findById(const ListContainer& list, uint64_t id, uint64_t Node::*idField) {
    for (ListNode* link = list.head->next; link != list.head; link = link->next)
        if (reinterpret_cast<Node*>(link)->*idField == id) return reinterpret_cast<Node*>(link);
    return nullptr;
}

void unlinkNode(ListContainer& list, ListNode* node) {
    node->previous->next = node->next;
    node->next->previous = node->previous;
    --list.size;
}

void onUnsubscribed(void* addon, const PublishedFileEvent& event) {
    if (!isOwnEvent(event)) return;
    const uint64_t id = event.publishedFileId;
    callVirtual<void>(addon, addon_slot::SetShouldMount, id, true);

    ListContainer& subscribed = *callVirtual<ListContainer*>(addon, addon_slot::ListSubscribed);
    if (SubscribedAddon* const known = findById(subscribed, id, &SubscribedAddon::workshopId)) {
        callVirtual<void>(addon, addon_slot::Unmount, id, "addon unsubscribed");
        if (known->flagC7) workshop::files().removeFile(known->cachePath, "MOD");
        unlinkNode(subscribed, &known->links);
        delete known;
        callVirtual<void>(addon, addon_slot::SetMountPending);
        queue(addon, workshop::makeMountAvailable());
    } else {
        ListContainer& items = *callVirtual<ListContainer*>(addon, addon_slot::ListNonAddonItems);
        if (NonAddonItemNode* const item = findById(items, id, &NonAddonItemNode::workshopId)) {
            unlinkNode(items, &item->links);
            delete item;
        }
    }
    if (Notifier notifier(addon); notifier) notifier.detailsReady();
}

// ---------------------------------------------------------------------------------------------
// The slots

// Slot 22 (485E0).
void addJob(void* addon, Job* job) { g_queue.add(addon, job); }

// Slot 20 (490C0) is answered from the field at +0xb0 that the queue keeps; nothing to do here.

// Slot 9 (4F210): one step of the queue; when it is empty, the details that arrived (slot 26) go into the index (slot 25).
void think(void* addon) {
    JobQueue::Step step;
    while ((step = g_queue.runFront()) == JobQueue::Step::Finished) {
    }
    if (step == JobQueue::Step::Running) return;
    ListContainer& details = *callVirtual<ListContainer*>(addon, addon_slot::ListDetails);
    if (details.size == 0 || !g_queue.empty()) return;

    int added = 0;
    for (ListNode* link = details.head->next; link != details.head; link = link->next) {
        callVirtual<bool>(addon, addon_slot::AddToIndex, reinterpret_cast<char*>(link) + sizeof(ListNode));
        ++added;
    }
    for (ListNode* link = details.head->next; link != details.head;) {
        ListNode* const next = link->next;
        delete[] reinterpret_cast<char*>(link);
        link = next;
    }
    details.head->next = details.head->previous = details.head;
    details.size = 0;
    queue(addon, workshop::makeDownloadAddons(true));
    if (added > 0)
        if (Notifier notifier(addon); notifier) notifier.detailsReady();
}

// Slot 15 (491B0): queues a ClearUnusedGMAs task.
void queueClearUnusedGmas(void* addon) { queue(addon, workshop::makeClearUnusedGmas()); }

// Slot 8 (4EEF0): starts the workshop for this session. A dedicated server only scans its addons folder (the stock code also fetches
// the collection of host_workshop_collection first; that part is not recovered). A client listens for subscription changes and
// queues the tasks that read the subscriptions and mount them; the download task only when a Steam user is logged in.
void startWorkshop(void* addon, const char* /*collection*/, bool /*collectionFlag*/) {
    void* const game = gameInterface();
    if (!game) {
        report("filesystem: the Addon workshop cannot start before the engine has handed over its interface\n");
        return;
    }
    if (isDedicatedServer()) {
        callVirtual<void>(addon, addon_slot::ScanFloatingAddons);
        return;
    }
    g_subscribedCallback.attach(addon, &onSubscribed, kSubscribedCallbackId);
    g_unsubscribedCallback.attach(addon, &onUnsubscribed, kUnsubscribedCallbackId);
    queue(addon, std::make_unique<AddFloatingAddons>());
    queue(addon, workshop::makeGetSubscriptions());
    queue(addon, workshop::makeMountAvailable());
    if (!isOffline()) queue(addon, workshop::makeDownloadAddons(false));
    callVirtual<void>(addon, addon_slot::Think);
}

// The ISteamUGC pointer that slot 16 takes from the game interface rather than from the Steam context.
void* gameUgcInterface() {
    void* const game = gameInterface();
    return game ? callVirtual<void*>(game, kGameUgcInterface) : nullptr;
}

constexpr int kGetItemInstallInfoSlot = ugc_slot::GetItemInstallInfo;

// Slot 16 (4A660): "<folder>/<file>" of the first file in the install folder of a workshop item that is an addon (gma), or, unless
// `addonsOnly`, a dupe, save or demo. An empty string when the item is not installed.
std::string* findInstalledFile(void*, std::string* result, uint64_t id, bool addonsOnly) {
    new (result) std::string();
    void* const ugc = gameUgcInterface();
    char folder[kInstallFolderCapacity] = {};
    uint64_t size = 0;
    uint32_t timestamp = 0;
    if (!ugc || !callVirtual<bool>(ugc, kGetItemInstallInfoSlot, id, &size, folder, kInstallFolderCapacity, &timestamp)) return result;

    FileSystem& fs = workshop::files();
    FindHandle handle = kInvalidFindHandle;
    for (const char* name = fs.findFirst(std::string(folder) + "/*.*", "", handle); name; name = fs.findNext(handle)) {
        const std::string_view file(name);
        const size_t dot = file.rfind('.');
        const std::string extension = dot == std::string_view::npos ? std::string() : std::string(file.substr(dot + 1));
        if (extension != "gma" && addonsOnly) continue;
        if (extension == "gma" || extension == "dupe" || extension == "gms" || extension == "dem") {
            *result = std::string(folder) + "/" + name;
            break;
        }
    }
    if (handle != kInvalidFindHandle) fs.findClose(handle);
    return result;
}

// The placeholder subscription of a workshop item that has no details yet.
constexpr const char* kNoSteamInfo = "No info about this addon from Steam";

// Slot 27 (48870): takes the Steam state of a subscribed item. A save, dupe or demo goes to the list of ids that are not addons; anything else
// becomes a subscription with a placeholder name, which the details fill in later.
void addSubscriptionFromSteam(void* addon, uint64_t id) {
    SteamUgc& ugc = SteamUgc::instance();
    const uint32_t state = ugc.itemState(id);
    if (!(state & ugc_item_state::Subscribed)) {
        Warning("Subscription %llu doesn't have subscribed state?\n", static_cast<unsigned long long>(id));
        return;
    }

    constexpr uint8_t kNoFile = 1, kDupe = 2, kSave = 3, kDemo = 4;
    uint8_t rank = kNoFile;
    if (!(state & ugc_item_state::LegacyItem)) {
        char folder[kSteamStateFolderCapacity] = {};
        uint64_t size = 0;
        uint32_t timestamp = 0;
        if (ugc.itemInstallInfo(id, size, folder, sizeof(folder), timestamp)) {
            FileSystem& fs = workshop::files();
            FindHandle handle = kInvalidFindHandle;
            for (const char* name = fs.findFirst(std::string(folder) + "/*.*", "MOD", handle); name; name = fs.findNext(handle)) {
                if (endsWithIgnoringCase(name, ".gms")) rank = kSave;
                if (endsWithIgnoringCase(name, ".dupe")) rank = kDupe;
                if (endsWithIgnoringCase(name, ".dem")) rank = kDemo;
            }
            if (handle != kInvalidFindHandle) fs.findClose(handle);
        }
    }

    if (rank != kNoFile) {
        auto* const node = new NonAddonItemNode{};
        node->title = "Unknown UGC Addon #" + std::to_string(id);
        node->type = rank == kSave ? "save" : rank == kDemo ? "demo" : "dupe";
        node->workshopId = id;
        node->rank = rank;
        node->flag69 = 1;
        ListContainer& items = *callVirtual<ListContainer*>(addon, addon_slot::ListNonAddonItems);
        node->links.next = items.head;
        node->links.previous = items.head->previous;
        items.head->previous->next = &node->links;
        items.head->previous = &node->links;
        ++items.size;
        return;
    }

    SubscriptionRecord record{};
    record.name = "Unknown Addon #" + std::to_string(id);
    record.error = kNoSteamInfo;
    record.workshopId = id;
    record.flagB4 = (state >> 3) & 1;
    record.flagB5 = (state >> 2) & 1;
    record.flagB7 = (state >> 1) & 1;
    record.flagB8 = 1;
    callVirtual<void>(addon, addon_slot::AddSubscription, &record);
}

// Slot 19 (4B6A0): why an addon with these details cannot be used, or an empty string.
std::string* detailsError(void*, std::string* result, const UgcDetails* details) {
    constexpr uint32_t kLegacyApiCutoff = 0x5e3351e0;   // items created after this date cannot be legacy items
    const char* text = "";
    if (details->banned) text = "Addon is banned";
    else if (details->fileType != 0) text = "Bad workshop file type";
    else if (details->title[0] == '\0') text = "Addon is hidden, banned or doesn't exist";
    else if (details->consumerAppId != kGarrysModAppId) text = "Bad consumer AppID";
    else if ((SteamUgc::instance().itemState(details->publishedFileId) & ugc_item_state::LegacyItem) && details->timeCreated > kLegacyApiCutoff)
        text = "Addon too new to use old API";
    return new (result) std::string(text);
}

// Slot 13 (494B0): the subscription whose file provides `path`, or null. The stock index keeps every file of every mounted addon;
// here the pack that the search paths resolve the file to is matched with the subscriptions' files.
const std::string* addonOfFile(void* addon, const std::string& path) {
    FileSystem& fs = workshop::files();
    Location location;
    if (!fs.locateFile(path, "GAME", kFilterNone, location) || !location.isPackFile()) return nullptr;
    const std::string pack = toLowerAscii(makeAbsolutePath(location.searchPath->root));

    const ListContainer& subscribed = *callVirtual<ListContainer*>(addon, addon_slot::ListSubscribed);
    for (ListNode* link = subscribed.head->next; link != subscribed.head; link = link->next) {
        SubscribedAddon& candidate = *reinterpret_cast<SubscribedAddon*>(link);
        for (const std::string* file : {&candidate.cachePath, &candidate.name}) {
            std::string fullPath;
            PathType type;
            if (!file->empty() && fs.relativeToFullPath(*file, "MOD", kFilterNone, fullPath, type) && toLowerAscii(makeAbsolutePath(fullPath)) == pack)
                return &candidate.name;
        }
    }
    return nullptr;
}

}   // namespace

namespace workshop {

FileSystem& files() { return *g_files; }

void raiseHook(const char* hook, int flag, const char* text) {
    void* const game = gameInterface();
    if (!game) return;
    void* const scriptHost = callVirtual<void*>(game, game_slot::ScriptHost);
    if (scriptHost) callVirtual<void>(scriptHost, kScriptHostRun, hook, flag, text);
}

std::string cachePathOf(uint64_t id) { return "cache/workshop/" + std::to_string(id) + ".gma"; }

// The table of 4F4D0: the results the workshop reports in words, "Steam error code <n>" for the others.
std::string resultText(int result) {
    struct Entry {
        int result;
        const char* text;
    };
    static constexpr Entry kTexts[] = {
        {1, "OK"}, {2, "Generic failure"}, {3, "No internet connection"}, {6, "Logged in elsewhere"},
        {8, "Invalid parameter (Weird symbols in name/descrption?)"}, {9, "File not found"}, {10, "Method is busy"},
        {15, "Access denied (Item hidden/banned?)"}, {16, "Timed out"}, {17, "Item/user is banned"}, {18, "Account not found"},
        {20, "Service unavailable"}, {21, "Not logged on"}, {24, "Insufficient privilege"}, {25, "Limit exceeded"},
        {34, "Log on session replaced (Your GSLT is used elsewhere)"}, {37, "Input/output failure"}, {51, "Operation suspended"},
        {52, "Operation cancelled"}, {54, "Disk drive full"}, {86, "Item(GSLT?) deleted"}, {93, "Time is not synched"},
        {102, "GSL token banned"}, {103, "GS owner denied"}, {106, "GSL token expired"}, {112, "Limited user account"},
    };
    for (const Entry& entry : kTexts)
        if (entry.result == result) return entry.text;
    return "Steam error code " + std::to_string(result);
}

std::unique_ptr<Job> makeAddFloatingAddons() { return std::make_unique<AddFloatingAddons>(); }
std::unique_ptr<Job> makeClearUnusedGmas() { return std::make_unique<ClearUnusedGmas>(); }
std::unique_ptr<Job> makeMountAvailable() { return std::make_unique<MountAvailable>(); }
std::unique_ptr<Job> makeDownloadAddons(bool mountAfterwards) { return std::make_unique<DownloadAddons>(mountAfterwards); }
std::unique_ptr<Job> makeNotifyStart() { return std::make_unique<NotifyStart>(); }
std::unique_ptr<Job> makeNotifyEnd() { return std::make_unique<NotifyEnd>(); }
std::unique_ptr<Job> makeUpdateTotals(int remaining, int total) { return std::make_unique<UpdateTotals>(remaining, total); }
std::unique_ptr<Job> makeOnSubscribed(uint64_t id) { return std::make_unique<OnSubscribed>(id); }

}   // namespace workshop

void registerWorkshopSlots(FileSystem& files, void** table, uint64_t* pendingJobs) {
    g_files = &files;
    g_queue.bindSizeField(pendingJobs);
    table[8] = reinterpret_cast<void*>(&startWorkshop);
    table[9] = reinterpret_cast<void*>(&think);
    table[13] = reinterpret_cast<void*>(&addonOfFile);
    table[15] = reinterpret_cast<void*>(&queueClearUnusedGmas);
    table[16] = reinterpret_cast<void*>(&findInstalledFile);
    table[19] = reinterpret_cast<void*>(&detailsError);
    table[22] = reinterpret_cast<void*>(&addJob);
    table[27] = reinterpret_cast<void*>(&addSubscriptionFromSteam);
}

}   // namespace g64fs
