// Addon::Task::GetSubscriptions and Steamworks::SubscribedFiles: the list of the user's subscribed workshop items and their details.
#include "addon_tasks.h"

#include "addon_records.h"
#include "path.h"
#include "steam_ugc.h"

#include <algorithm>
#include <memory>
#include <vector>

extern "C" {
__declspec(dllimport) void Warning(const char* format, ...);
}

namespace g64fs {
namespace {

constexpr uint32_t kQueryPageSize = 800;           // items per SteamUGC details query
constexpr int kQueryCompletedCallbackId = 3401;    // SteamUGCQueryCompleted_t
constexpr uint64_t kInvalidQuery = ~0ull;
constexpr uint32_t kFirstAddedToListKey = 1000000; // details without a subscription time are numbered down from here

// SteamUGCQueryCompleted_t.
struct QueryCompleted {
    UgcQueryHandle handle;
    int32_t result;
    uint32_t numResultsReturned;
    uint32_t totalMatchingResults;
    bool cachedData;
};

// Steamworks::SubscribedFiles: asks Steam for the ids of every subscription, then for their details, 800 at a time.
class SubscribedFiles final : public CallbackBase {
public:
    SubscribedFiles() { callbackId = kQueryCompletedCallbackId; }
    ~SubscribedFiles() {
        if (call_ != 0) steamApiExports()->unregisterCallResult(this, call_);
    }

    bool isDone() const { return pendingQueries_ == 0 && !running_; }
    bool succeeded() const { return succeeded_; }
    size_t receivedCount() const { return received_; }
    const std::vector<PublishedFileId>& ids() const { return ids_; }
    const std::vector<std::unique_ptr<UgcDetails>>& details() const { return details_; }

    void request() {
        if (running_ || pendingQueries_ != 0) return;
        SteamUgc& ugc = SteamUgc::instance();
        if (!ugc.available()) {
            Warning("Error! Cannot retrieve SteamUGC. Make sure your Steam is up to date.\n");
            return;
        }
        running_ = true;
        nextPage_ = 0;
        details_.clear();
        total_ = ugc.numSubscribedItems();
        notRequested_ = total_;
        ids_.assign(total_, 0);
        const uint32_t got = ugc.subscribedItems(ids_.data(), total_);
        if (got != total_) Warning("SubscribedFiles: File count mismatch! Got %i vs %i expected\n", static_cast<int>(got), static_cast<int>(total_));
        requestNextPage();
    }

    void Run(void* parameter) override { Run(parameter, false, call_); }
    void Run(void* parameter, bool ioFailure, SteamApiCall) override {
        call_ = 0;
        onQueryCompleted(*static_cast<const QueryCompleted*>(parameter), ioFailure);
    }
    int GetCallbackSizeBytes() override { return sizeof(QueryCompleted); }

private:
    void requestNextPage() {
        SteamUgc& ugc = SteamUgc::instance();
        const uint32_t first = nextPage_ * kQueryPageSize;
        const uint32_t count = std::min(total_ - first, kQueryPageSize);
        notRequested_ -= count;
        const UgcQueryHandle query = ugc.createDetailsQuery(ids_.data() + first, count);
        if (query == kInvalidQuery) {
            Warning("Failed to CreateQueryUserUGCRequest for subscription list\n");
            running_ = false;
            return;
        }
        const SteamApiCall call = ugc.sendQuery(query);
        if (call == 0) {
            Warning("Failed to SendQueryUGCRequest for subscription list\n");
            running_ = false;
            return;
        }
        if (call_ != 0) steamApiExports()->unregisterCallResult(this, call_);
        call_ = call;
        steamApiExports()->registerCallResult(this, call);
        ++nextPage_;
        ++pendingQueries_;
    }

    void onQueryCompleted(const QueryCompleted& completed, bool ioFailure) {
        SteamUgc& ugc = SteamUgc::instance();
        --pendingQueries_;
        if (ioFailure || completed.result != 1) {
            Warning("Error getting subcriptions list! Error: %s\n", workshop::resultText(completed.result).c_str());
            workshop::raiseHook("subscriptions_failed", 1, "");
            ugc.releaseQuery(completed.handle);
            running_ = false;
            return;
        }
        for (uint32_t index = 0; index < completed.numResultsReturned; ++index) {
            auto details = std::make_unique<UgcDetails>();
            if (!ugc.queryResult(completed.handle, index, *details)) {
                Warning("SubscribedFiles: GetQueryUGCResult failed!\n");
                continue;
            }
            ++received_;
            details_.push_back(std::move(details));
        }
        if (notRequested_ != 0) requestNextPage();
        ugc.releaseQuery(completed.handle);
        if (pendingQueries_ == 0) {
            succeeded_ = true;
            running_ = false;
        }
    }

    bool running_ = false;
    bool succeeded_ = false;
    uint32_t nextPage_ = 0;
    uint32_t pendingQueries_ = 0;
    uint32_t notRequested_ = 0;
    uint32_t total_ = 0;
    size_t received_ = 0;
    SteamApiCall call_ = 0;
    std::vector<PublishedFileId> ids_;
    std::vector<std::unique_ptr<UgcDetails>> details_;
};

// "addons/<name>_<id>.gma" files of an older workshop client move to cache/workshop/<id>.gma.
void moveLegacyDownloads() {
    FileSystem& fs = workshop::files();
    std::vector<std::string> names;
    FindHandle handle = kInvalidFindHandle;
    for (const char* name = fs.findFirst("addons/*.gma", "MOD", handle); name; name = fs.findNext(handle)) names.emplace_back(name);
    if (handle != kInvalidFindHandle) fs.findClose(handle);

    for (const std::string& name : names) {
        std::string stem = toLowerAscii(name);
        stem.resize(stem.rfind('.') == std::string::npos ? stem.size() : stem.rfind('.'));
        const size_t separator = stem.rfind('_');
        if (separator == std::string::npos) continue;
        const std::string target = "cache/workshop/" + stem.substr(separator + 1) + ".gma";
        fs.removeFile(target, "MOD");
        fs.renameFile("addons/" + name, target, "MOD");
    }
}

// The files of cache/workshop that no installed workshop item owns are listed for the menu, which offers to delete them.
void reportUnusedCacheFiles() {
    FileSystem& fs = workshop::files();
    std::string unused;
    FindHandle handle = kInvalidFindHandle;
    for (const char* name = fs.findFirst("cache/workshop/*.gma", "MOD", handle); name; name = fs.findNext(handle)) {
        std::string stem = toLowerAscii(name);
        stem.resize(stem.rfind('.') == std::string::npos ? stem.size() : stem.rfind('.'));
        const uint64_t id = std::strtoull(stem.c_str(), nullptr, 10);
        if (id != 0 && (SteamUgc::instance().itemState(id) & ugc_item_state::Installed)) continue;
        unused += "cache/workshop/" + std::string(name) + ";";
    }
    if (handle != kInvalidFindHandle) fs.findClose(handle);
    if (!unused.empty()) workshop::raiseHook("menu_cleanupgmas", 0, unused.c_str());
}

class GetSubscriptions final : public Job {
public:
    void start() override {
        done_ = false;
        callVirtual<void>(addon_, addon_slot::Clear);
        files_ = std::make_unique<SubscribedFiles>();
        files_->request();
        for (const PublishedFileId id : files_->ids()) callVirtual<void>(addon_, addon_slot::FromSteamState, id);
    }

    void update() override {
        if (!files_->isDone()) {
            if (workshop::Notifier notifier(addon_); notifier)
                notifier.subscriptionProgress(static_cast<int>(files_->receivedCount()), static_cast<int>(SteamUgc::instance().numSubscribedItems()));
            return;
        }
        if (!files_->succeeded()) callVirtual<void>(addon_, addon_slot::ClearMissingInfoTitles);
        moveLegacyDownloads();

        uint32_t addedToListKey = kFirstAddedToListKey;
        for (const std::unique_ptr<UgcDetails>& received : files_->details()) {
            UgcDetails details = *received;
            if (details.timeAddedToUserList == 0) details.timeAddedToUserList = addedToListKey--;
            callVirtual<bool>(addon_, addon_slot::AddToIndex, &details);
        }
        reportUnusedCacheFiles();
        done_ = true;
        if (workshop::Notifier notifier(addon_); notifier) notifier.finished();
    }

    bool isDone() override { return done_; }

private:
    std::unique_ptr<SubscribedFiles> files_;
    bool done_ = false;
};

}   // namespace

namespace workshop {
std::unique_ptr<Job> makeGetSubscriptions() { return std::make_unique<GetSubscriptions>(); }
}   // namespace workshop

}   // namespace g64fs
