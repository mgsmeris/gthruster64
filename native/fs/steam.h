// The Steam client's ISteamApps interface, reached the way the stock DLL does: through the flat exports of steam_api64.dll that the
// game has loaded. Every query answers "not available" when Steam is not running or has not been initialised for the process.
#pragma once
#include <cstdint>
#include <string>

namespace g64fs {

using SteamAppId = uint32_t;

class SteamApps {
public:
    // The interface for the calling process, or an object that answers false and "" for everything.
    static SteamApps& instance();

    bool isSubscribedApp(SteamAppId app);
    bool isAppInstalled(SteamAppId app);
    // The install folder of the app; empty when it is not installed or the interface is missing.
    std::string installDirectory(SteamAppId app);

private:
    void* interfacePointer();

    void* apps_ = nullptr;
    bool resolved_ = false;
};

}   // namespace g64fs
