#include "steam_ugc.h"

#include "addon_records.h"

#include <windows.h>

namespace g64fs {
namespace {

constexpr const char* kUgcVersion = "STEAMUGC_INTERFACE_VERSION021";
constexpr const char* kUserVersion = "SteamUser023";
constexpr const char* kUtilsVersion = "SteamUtils010";
constexpr int kUserLoggedOnSlot = 1;
constexpr int kUtilsGetAppIdSlot = 9;
constexpr uint64_t kInvalidQuery = ~0ull;

// The static of steam_api.h's context accessors: a function that fills `interfacePointer`, a counter Steam uses to know whether the
// function has run for the current Steam session, and the pointer itself, which SteamInternal_ContextInit hands back by address.
struct ContextSlot {
    void (*initialise)(void* context);
    uintptr_t counter;
    void* interfacePointer;
};

template <class Result, class... Arguments>
Result callSlot(void* object, int slot, Arguments... arguments) {
    void** const vtable = *static_cast<void***>(object);
    return reinterpret_cast<Result (*)(void*, Arguments...)>(vtable[slot])(object, arguments...);
}

HMODULE steamApiModule() { return GetModuleHandleA("steam_api64.dll"); }

// `utilities` interfaces belong to no user: the stock code asks for them with user handle 0.
void* userInterface(const char* version, bool utilities) {
    const SteamApiExports* const exports = steamApiExports();
    if (!exports || !exports->currentUser || !exports->findInterface) return nullptr;
    return exports->findInterface(utilities ? 0 : exports->currentUser(), version);
}

void initialiseUgc(void* context) { *static_cast<void**>(context) = userInterface(kUgcVersion, false); }
void initialiseUser(void* context) { *static_cast<void**>(context) = userInterface(kUserVersion, false); }
void initialiseUtils(void* context) { *static_cast<void**>(context) = userInterface(kUtilsVersion, true); }

ContextSlot g_ugcSlot{&initialiseUgc, 0, nullptr};
ContextSlot g_userSlot{&initialiseUser, 0, nullptr};
ContextSlot g_utilsSlot{&initialiseUtils, 0, nullptr};

SteamApiExports g_resolved{};
bool g_resolvedOnce = false;
const SteamApiExports* g_override = nullptr;

void* interfaceOf(ContextSlot& slot) {
    const SteamApiExports* const exports = steamApiExports();
    if (!exports) return nullptr;
    void* const context = exports->contextInit(&slot);
    return context ? *static_cast<void**>(context) : nullptr;
}

}   // namespace

void setSteamApiExports(const SteamApiExports* exports) { g_override = exports; }

const SteamApiExports* steamApiExports() {
    if (g_override) return g_override;
    if (g_resolvedOnce) return g_resolved.contextInit ? &g_resolved : nullptr;
    const HMODULE module = steamApiModule();
    if (!module) return nullptr;   // not cached: Steam's module may be loaded later
    g_resolvedOnce = true;
    g_resolved.contextInit = reinterpret_cast<void* (*)(void*)>(GetProcAddress(module, "SteamInternal_ContextInit"));
    g_resolved.currentUser = reinterpret_cast<int32_t (*)()>(GetProcAddress(module, "SteamAPI_GetHSteamUser"));
    g_resolved.findInterface = reinterpret_cast<void* (*)(int32_t, const char*)>(GetProcAddress(module, "SteamInternal_FindOrCreateUserInterface"));
    g_resolved.registerCallback = reinterpret_cast<void (*)(CallbackBase*, int)>(GetProcAddress(module, "SteamAPI_RegisterCallback"));
    g_resolved.unregisterCallback = reinterpret_cast<void (*)(CallbackBase*)>(GetProcAddress(module, "SteamAPI_UnregisterCallback"));
    g_resolved.registerCallResult = reinterpret_cast<void (*)(CallbackBase*, SteamApiCall)>(GetProcAddress(module, "SteamAPI_RegisterCallResult"));
    g_resolved.unregisterCallResult = reinterpret_cast<void (*)(CallbackBase*, SteamApiCall)>(GetProcAddress(module, "SteamAPI_UnregisterCallResult"));
    return g_resolved.contextInit ? &g_resolved : nullptr;
}

SteamUgc& SteamUgc::instance() {
    static SteamUgc ugc;
    return ugc;
}

void* SteamUgc::interfacePointer() { return interfaceOf(g_ugcSlot); }
bool SteamUgc::available() { return interfacePointer() != nullptr; }

uint32_t SteamUgc::numSubscribedItems() {
    void* const ugc = interfacePointer();
    return ugc ? callSlot<uint32_t>(ugc, ugc_slot::GetNumSubscribedItems, false) : 0;
}

uint32_t SteamUgc::subscribedItems(PublishedFileId* ids, uint32_t capacity) {
    void* const ugc = interfacePointer();
    return ugc ? callSlot<uint32_t>(ugc, ugc_slot::GetSubscribedItems, ids, capacity, false) : 0;
}

uint32_t SteamUgc::itemState(PublishedFileId id) {
    void* const ugc = interfacePointer();
    return ugc ? callSlot<uint32_t>(ugc, ugc_slot::GetItemState, id) : 0;
}

bool SteamUgc::itemInstallInfo(PublishedFileId id, uint64_t& sizeOnDisk, char* folder, uint32_t capacity, uint32_t& timestamp) {
    void* const ugc = interfacePointer();
    return ugc && callSlot<bool>(ugc, ugc_slot::GetItemInstallInfo, id, &sizeOnDisk, folder, capacity, &timestamp);
}

UgcQueryHandle SteamUgc::createDetailsQuery(const PublishedFileId* ids, uint32_t count) {
    void* const ugc = interfacePointer();
    return ugc ? callSlot<UgcQueryHandle>(ugc, ugc_slot::CreateQueryUgcDetailsRequest, ids, count) : kInvalidQuery;
}

SteamApiCall SteamUgc::sendQuery(UgcQueryHandle query) {
    void* const ugc = interfacePointer();
    return ugc ? callSlot<SteamApiCall>(ugc, ugc_slot::SendQueryUgcRequest, query) : 0;
}

bool SteamUgc::queryResult(UgcQueryHandle query, uint32_t index, UgcDetails& details) {
    void* const ugc = interfacePointer();
    return ugc && callSlot<bool>(ugc, ugc_slot::GetQueryUgcResult, query, index, &details);
}

void SteamUgc::releaseQuery(UgcQueryHandle query) {
    if (void* const ugc = interfacePointer()) callSlot<bool>(ugc, ugc_slot::ReleaseQueryUgcRequest, query);
}

bool SteamUgc::downloadItem(PublishedFileId id, bool highPriority) {
    void* const ugc = interfacePointer();
    return ugc && callSlot<bool>(ugc, ugc_slot::DownloadItem, id, highPriority);
}

bool SteamUgc::itemDownloadInfo(PublishedFileId id, uint64_t& bytesDownloaded, uint64_t& bytesTotal) {
    void* const ugc = interfacePointer();
    return ugc && callSlot<bool>(ugc, ugc_slot::GetItemDownloadInfo, id, &bytesDownloaded, &bytesTotal);
}

bool steamUserAvailable() { return interfaceOf(g_userSlot) != nullptr; }

bool steamUserLoggedOn() {
    void* const user = interfaceOf(g_userSlot);
    return user && callSlot<bool>(user, kUserLoggedOnSlot);
}

uint32_t steamUtilsAppId() {
    void* const utils = interfaceOf(g_utilsSlot);
    return utils ? callSlot<uint32_t>(utils, kUtilsGetAppIdSlot) : 0;
}

}   // namespace g64fs
