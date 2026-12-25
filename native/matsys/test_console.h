// The game's console (vstdlib.dll) for a test process, with what engine.dll adds to it and the shader DLLs count on: the variable
// mat_color_projection, and the query that lets DLLs register the same variable each. Build with gamesdk\convar.cpp.
#pragma once
#include <windows.h>

#include <cstring>

#include "gamesdk/convar.h"

namespace {

struct LinkableVariables {
    virtual bool Connect(g64sdk::CreateInterfaceFn) { return true; }
    virtual void Disconnect() {}
    virtual void* QueryInterface(const char*) { return nullptr; }
    virtual int Init() { return 1; }
    virtual void Shutdown() {}
    virtual bool AreConVarsLinkable(const g64sdk::ConVar*, const g64sdk::ConVar*) { return true; }
};

g64sdk::ICvar* gameConsole() {
    static g64sdk::ICvar* const console = [] {
        using GetFactory = g64sdk::CreateInterfaceFn (*)();
        const auto getFactory = reinterpret_cast<GetFactory>(GetProcAddress(GetModuleHandleA("vstdlib.dll"), "VStdLib_GetICVarFactory"));
        auto* cvar = getFactory ? static_cast<g64sdk::ICvar*>(getFactory()("VEngineCvar004", nullptr)) : nullptr;
        if (cvar) {
            static LinkableVariables query;
            cvar->InstallCVarQuery(reinterpret_cast<g64sdk::ICvarQuery*>(&query));
            g64sdk::ConVar::setCvar(cvar);
            static g64sdk::ConVar colorProjection(g64sdk::ConVar::Spec{"mat_color_projection", "0"});
            cvar->RegisterConCommand(&colorProjection);
        }
        return cvar;
    }();
    return console;
}

}   // namespace
