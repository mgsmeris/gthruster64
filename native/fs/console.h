// The engine's console as this DLL uses it: the ICvar the engine's factory serves, and the console variables and commands this DLL owns.
// Like the stock DLL, it connects to the console in VFileSystem022::Connect, creates its objects up front and registers them with the
// engine in Init (the tier1 ConVar_Register); objects created after that register at once.
#pragma once
#include "../gamesdk/convar.h"

#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace g64fs {

constexpr const char* kConsoleInterfaceName = "VEngineCvar004";

// The flags of the console variable a gamemode's "settings" block creates, without and with "replicate".
constexpr int kGamemodeSettingFlags = 0x80180;
constexpr int kGamemodeReplicatedSettingFlags = 0x82180;

class Console {
public:
    static Console& instance();

    // Asks the factory for the engine's console (tier1 ConnectTier1Libraries). Nothing is replaced when one is connected already.
    void connect(g64sdk::CreateInterfaceFn factory);
    void disconnect();

    // ConVar_Register: takes a DLL identifier from the console and registers everything created so far, newest first.
    void registerPending();

    // ICvar::FindVar and ICvar::FindCommand; null without a console.
    g64sdk::ConVar* findVariable(const char* name) const;
    g64sdk::ConCommand* findCommand(const char* name) const;

    // A ConVarRef: the variable named `name`, or null (the stock reference warns when there is none: every time with a console,
    // once without one).
    g64sdk::ConVar* referenceVariable(const char* name);

    // The text of the strings is copied; the object lives until the process ends, as a tier1 static does.
    g64sdk::ConVar* createVariable(const char* name, const char* defaultValue, int flags, const char* help, g64sdk::FnChangeCallback onChange = nullptr);
    g64sdk::ConCommand* createCommand(const char* name, const char* help, int flags, void (*run)());

private:
    Console() = default;

    const char* keep(const char* text);
    void add(std::unique_ptr<g64sdk::ConCommandBase> object);

    g64sdk::ICvar* cvar_ = nullptr;
    bool registered_ = false;
    bool warnOnceWithoutConsole_ = true;
    std::deque<std::string> strings_;
    std::vector<std::unique_ptr<g64sdk::ConCommandBase>> objects_;
    std::vector<g64sdk::ConCommandBase*> pending_;
};

// What the console commands of the file system do.
struct AsyncCommandHandlers {
    void (*suspend)();
    void (*resume)();
};

// The variables and commands the stock DLL creates when it loads (filesystem_*, fs_*, async_*, loader_spew_*, lzma_persistent_buffer),
// in the order its initialisers run. The stock `loader_dump_table` command belongs to the queued loader, which this DLL does not have.
void createFileSystemConsoleObjects(const AsyncCommandHandlers& async);

// Sets a console variable through the IConVar interface of the variable object, as the stock code does through a ConVarRef.
void setVariableText(g64sdk::ConVar& variable, const char* text);

}   // namespace g64fs
