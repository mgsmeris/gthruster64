// The console variables and commands the stock materialsystem.dll registers (77 objects: 65 ConVars and 12
// ConCommands, census in docs/gmod-materialsystem-cvars.md) and the dxsupport-driven ones it creates at run
// time. Names, defaults, flags, help texts, limits and the change callbacks are the stock ones, so config.cfg,
// autoexec, launch options and the video options page see no difference (docs/materialsystem-rewrite.md 3.10).
//
// What a command or callback does to the material system goes through ConsoleHost, which the material system
// implements; this file knows only the console.
#pragma once
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "../gamesdk/convar.h"

namespace g64ms {

// The console types (ConVar, ICvar and the rest) are shared with the other DLLs we build.
using namespace g64sdk;

class ConsoleHost {
public:
    virtual ~ConsoleHost() = default;

    virtual void message(const char* text) = 0;
    // mat_managedtextures changed: the stock handler releases and reacquires every device resource.
    virtual void releaseResources() = 0;
    virtual void reacquireResources() = 0;
    // mat_proxy went from non-zero to zero: forget the missing-material list, uncache and recache materials,
    // then release and restore the shader objects (IShaderUtil 11 and 12 in the stock handler).
    virtual void proxyModeDisabled() = 0;
    virtual void printUsedMaterials(const char* substring, bool verbose) = 0;
    virtual void printUsedTextures() = 0;
    virtual void reloadMaterials(const char* substring) = 0;
    virtual void reloadTextures() = 0;
    virtual void reloadTexture(const char* name) = 0;
    // mat_dumpmaterials: every material with its reference count; `referencedOnly` skips the unreferenced ones.
    virtual void dumpMaterials(bool referencedOnly) = 0;
    virtual void dumpTextures() = 0;
    virtual bool hdrEnabled() = 0;
    virtual int hwMorphMemoryBytes() = 0;
};

// One "convar.<name>" entry of the dxsupport "config" section.
struct DxSupportEntry {
    std::string_view key;
    std::string_view value;
};

enum class ChangeAction : uint8_t { None, ManagedTextures, ProxyMode, ShowMipLevels };

enum class CommandAction : uint8_t {
    DumpMaterials,
    DumpTextures,
    ReportHdr,
    ReportHwMorphMemory,
    TextureLodSync,
    ReloadAllMaterials,
    ReloadMaterial,
    ReloadTexture,
    ReloadTextures,
    ShowMaterials,
    ShowMaterialsVerbose,
    ShowTextures,
};

// Rows of the census table (console_census.inc).
struct ConVarRow {
    const char* name;
    const char* defaultValue;
    int flags;
    const char* help;
    bool hasMin;
    float min;
    bool hasMax;
    float max;
    ChangeAction onChange;
};

struct CommandRow {
    const char* name;
    int flags;
    const char* help;
    CommandAction action;
};

class MaterialConsole {
public:
    explicit MaterialConsole(ConsoleHost& host);
    ~MaterialConsole();
    MaterialConsole(const MaterialConsole&) = delete;
    MaterialConsole& operator=(const MaterialConsole&) = delete;

    // Registers every object with the engine's ICvar (the stock DLL does it in ConVar_Register(0, 0) at
    // Connect). False when `cvar` is null.
    bool registerAll(ICvar* cvar);
    // Unregisters by DLL identifier; ConVar objects stay valid until the console is destroyed.
    void unregisterAll();

    // The ConVar this console owns under `name` (census or dxsupport-created), or null.
    ConVar* find(std::string_view name) const;
    size_t conVarCount() const { return conVars_.size(); }
    size_t commandCount() const { return commands_.size(); }
    std::span<const ConVarRow> conVarRows() const;
    std::span<const CommandRow> commandRows() const;

    // GetRecommendedConfigurationInfo's use of the dxsupport "config" section (stock function 0x25700). Entries
    // whose name is not in the whitelist are reported and skipped; a value given on the command line wins
    // unless `forceAll` (mat_dxlevel always takes the file's value); an unknown variable is created.
    void applyDxSupport(std::span<const DxSupportEntry> entries, bool forceAll);
    static std::span<const char* const> dxSupportNames();

private:
    class CommandHandler;

    static void onManagedTexturesChanged(IConVar* var, const char* oldValue, float oldFloatValue);
    static void onProxyModeChanged(IConVar* var, const char* oldValue, float oldFloatValue);
    static void onShowMipLevelsChanged(IConVar* var, const char* oldValue, float oldFloatValue);
    static FnChangeCallback changeCallbackFor(ChangeAction action);

    void runCommand(CommandAction action, const CCommandLayout& command);
    void runTextureLodSync(const CCommandLayout& command);
    void registerOne(ConCommandBase* object);
    void say(const char* format, ...);

    ConsoleHost& host_;
    ICvar* cvar_ = nullptr;
    std::vector<std::unique_ptr<ConVar>> conVars_;
    // conVars_ by name, the key being the variable's own: the engine asks for the configuration every frame (UpdateConfig), which
    // reads some fifty of them by name.
    std::unordered_map<std::string_view, ConVar*> byName_;
    std::vector<std::unique_ptr<ConCommand>> commands_;
    std::vector<std::unique_ptr<CommandHandler>> handlers_;
    std::deque<std::string> ownedStrings_;    // names and values of the dxsupport-created variables
    bool registered_ = false;

    static inline MaterialConsole* active_ = nullptr;   // the change callbacks carry no context
};

}   // namespace g64ms
