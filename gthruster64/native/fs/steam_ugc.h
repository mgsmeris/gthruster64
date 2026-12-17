// The parts of the Steam client the workshop code talks to: ISteamUGC (workshop queries, item state, downloads), ISteamUser and
// ISteamUtils, and the callback registration of steam_api64.dll. They are reached as the stock DLL reaches them: the lazily
// initialised interface slots of steam_api.h (SteamInternal_ContextInit) and the flat registration exports. Every query answers
// "not available" when the game runs without Steam.
#pragma once
#include "steam.h"

#include <cstdint>
#include <string>

namespace g64fs {

using PublishedFileId = uint64_t;
using UgcQueryHandle = uint64_t;
using SteamApiCall = uint64_t;

namespace ugc_item_state {
constexpr uint32_t Subscribed = 1, LegacyItem = 2, Installed = 4, NeedsUpdate = 8, Downloading = 16, DownloadPending = 32;
}

// CCallbackBase of steam_api.h. The two Run overloads and the size query keep the declaration order of the SDK, so that the vtable
// the Steam client calls through has the same slots as the one of a callback compiled with the SDK.
class CallbackBase {
public:
    virtual void Run(void* parameter) = 0;
    virtual void Run(void* parameter, bool ioFailure, SteamApiCall call) = 0;
    virtual int GetCallbackSizeBytes() = 0;

    uint8_t flags = 0;
    int callbackId = 0;

protected:
    ~CallbackBase() = default;
};

// The exports of steam_api64.dll that the workshop code uses. The defaults are resolved from the module the game loaded;
// tests install their own.
struct SteamApiExports {
    void* (*contextInit)(void* initData);
    int32_t (*currentUser)();
    void* (*findInterface)(int32_t user, const char* version);
    void (*registerCallback)(CallbackBase* callback, int callbackId);
    void (*unregisterCallback)(CallbackBase* callback);
    void (*registerCallResult)(CallbackBase* callback, SteamApiCall call);
    void (*unregisterCallResult)(CallbackBase* callback, SteamApiCall call);
};
void setSteamApiExports(const SteamApiExports* exports);   // null restores the exports of steam_api64.dll
const SteamApiExports* steamApiExports();                  // null when the module is not loaded

// The ISteamUGC slots the workshop code calls (STEAMUGC_INTERFACE_VERSION021).
namespace ugc_slot {
constexpr int CreateQueryUgcDetailsRequest = 3, SendQueryUgcRequest = 4, GetQueryUgcResult = 5, ReleaseQueryUgcRequest = 21;
constexpr int GetNumSubscribedItems = 74, GetSubscribedItems = 75, GetItemState = 76, GetItemInstallInfo = 77, GetItemDownloadInfo = 78, DownloadItem = 79;
}   // namespace ugc_slot

struct UgcDetails;

// One of the interface slots of the stock DLL: a struct that SteamInternal_ContextInit fills with the interface pointer on first use.
class SteamUgc {
public:
    static SteamUgc& instance();

    bool available();
    // A null pointer when Steam does not have the interface.
    void* interfacePointer();

    uint32_t numSubscribedItems();
    uint32_t subscribedItems(PublishedFileId* ids, uint32_t capacity);
    uint32_t itemState(PublishedFileId id);
    // Folder of the installed item; false when it is not installed.
    bool itemInstallInfo(PublishedFileId id, uint64_t& sizeOnDisk, char* folder, uint32_t capacity, uint32_t& timestamp);
    UgcQueryHandle createDetailsQuery(const PublishedFileId* ids, uint32_t count);   // ~0 when it fails
    SteamApiCall sendQuery(UgcQueryHandle query);                                    // 0 when it fails
    bool queryResult(UgcQueryHandle query, uint32_t index, UgcDetails& details);
    void releaseQuery(UgcQueryHandle query);
    bool downloadItem(PublishedFileId id, bool highPriority);
    bool itemDownloadInfo(PublishedFileId id, uint64_t& bytesDownloaded, uint64_t& bytesTotal);
};

// ISteamUser::BLoggedOn and ISteamUtils::GetAppID, the guards of the subscription callbacks.
bool steamUserLoggedOn();
bool steamUserAvailable();
uint32_t steamUtilsAppId();

}   // namespace g64fs
