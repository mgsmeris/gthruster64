#include "steam.h"

#include <windows.h>

namespace g64fs {
namespace {

constexpr const char* kAppsInterfaceVersion = "STEAMAPPS_INTERFACE_VERSION009";
constexpr uint32_t kInstallDirectoryCapacity = 260;

// Slots of ISteamApps (version 009).
constexpr int kIsSubscribedAppSlot = 6;
constexpr int kGetAppInstallDirSlot = 18;
constexpr int kIsAppInstalledSlot = 19;

using GetHSteamUserFn = int32_t (*)();
using FindOrCreateUserInterfaceFn = void* (*)(int32_t, const char*);

template <class Result, class... Arguments>
Result callSlot(void* object, int slot, Arguments... arguments) {
    void** const vtable = *static_cast<void***>(object);
    return reinterpret_cast<Result (*)(void*, Arguments...)>(vtable[slot])(object, arguments...);
}

}   // namespace

SteamApps& SteamApps::instance() {
    static SteamApps apps;
    return apps;
}

void* SteamApps::interfacePointer() {
    if (resolved_ && apps_) return apps_;
    const HMODULE steamApi = GetModuleHandleA("steam_api64.dll");
    if (!steamApi) return nullptr;
    const auto getUser = reinterpret_cast<GetHSteamUserFn>(GetProcAddress(steamApi, "SteamAPI_GetHSteamUser"));
    const auto findInterface = reinterpret_cast<FindOrCreateUserInterfaceFn>(GetProcAddress(steamApi, "SteamInternal_FindOrCreateUserInterface"));
    if (!getUser || !findInterface) return nullptr;
    const int32_t user = getUser();
    if (user == 0) return nullptr;   // SteamAPI_Init has not run in this process
    apps_ = findInterface(user, kAppsInterfaceVersion);
    resolved_ = apps_ != nullptr;
    return apps_;
}

bool SteamApps::isSubscribedApp(SteamAppId app) {
    void* const apps = interfacePointer();
    return apps && callSlot<bool>(apps, kIsSubscribedAppSlot, app);
}

bool SteamApps::isAppInstalled(SteamAppId app) {
    void* const apps = interfacePointer();
    return apps && callSlot<bool>(apps, kIsAppInstalledSlot, app);
}

std::string SteamApps::installDirectory(SteamAppId app) {
    void* const apps = interfacePointer();
    if (!apps) return {};
    char buffer[kInstallDirectoryCapacity];
    if (callSlot<uint32_t>(apps, kGetAppInstallDirSlot, app, buffer, kInstallDirectoryCapacity) == 0) return {};
    buffer[kInstallDirectoryCapacity - 1] = '\0';
    return buffer;
}

}   // namespace g64fs
