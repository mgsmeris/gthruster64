// The console variables the stock datacache.dll registers with the engine (docs/datacache-rewrite.md 9.4),
// as real x64 ConVar objects. The engine reads their fields directly (GetInt, GetFloat are inline in the SDK)
// and calls their virtuals when the console changes them, so the layout is the engine's:
//   ConCommandBase: vptr 0, next 8, registered 16, name 24, help 32, flags 40;
//   IConVar vptr 48; ConVar: parent 56, default value 64, string 72, string length 80, float 84, int 88,
//   has-min 92, min 96, has-max 100, max 104, change callback 112.
#pragma once
#include <cstdint>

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
    // still exist and hold their defaults.
    void registerAll(void* cvarInterface);
    void unregisterAll();

    int getInt(Cvar which) const;
    void setInt(Cvar which, int value);

private:
    void* interface_ = nullptr;
    int dllIdentifier_ = 0;
};

CvarSet& cvars();

}   // namespace g64dc
