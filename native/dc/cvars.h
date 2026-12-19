// The console variables the stock datacache.dll registers with the engine (docs/datacache-rewrite.md 9.4), as
// the x64 ConVar objects of gamesdk/convar.h. The engine reads their fields directly (GetInt and GetFloat are
// inline in the SDK) and calls their virtuals when the console changes them, so the object layout is the
// engine's; it was checked against the stock DLL's own ConVar and IConVar vtables (docs 10.4).
#pragma once
#include <memory>
#include <vector>

#include "../gamesdk/convar.h"

namespace g64dc {

// Index of each variable the loaders read.
enum class Cvar : int {
    LoadMeshAsync,
    LoadVCollideAsync,
    LoadAnimsAsync,
    ForceData,
    DataCacheSize,
    Count
};

class CvarSet {
public:
    // Registers every variable through the engine's ICvar (VEngineCvar004). Without an ICvar the variables
    // still exist and hold their defaults. Safe to call again after unregisterAll.
    void registerAll(void* cvarInterface);
    void unregisterAll();

    int getInt(Cvar which) const;
    void setInt(Cvar which, int value);

    // Every variable of the set, in registration order (the layout test walks them).
    const std::vector<std::unique_ptr<g64sdk::ConVar>>& all() const { return vars_; }

private:
    void createAll();

    std::vector<std::unique_ptr<g64sdk::ConVar>> vars_;
    g64sdk::ConVar* byIndex_[static_cast<int>(Cvar::Count)] = {};
    g64sdk::ICvar* interface_ = nullptr;
    int dllIdentifier_ = 0;
};

CvarSet& cvars();

}   // namespace g64dc
