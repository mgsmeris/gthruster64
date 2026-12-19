// The console interfaces engine.dll serves and reads, as GMod x64 lays them out. engine.dll forces every
// layout and slot order in this file: it calls into our ConVar and ConCommand objects and we call into its ICvar.
//
// Slot orders were read from the stock materialsystem.dll (sha256 2f26f006...e788): the ICvar slots it calls,
// and the vtables of its ConCommandBase (10 slots), ConCommand (13), ConVar (18) and the IConVar sub-object (5).
// MSVC lays overloaded virtuals of one class in reverse order of declaration (observed in the stock IConVar:
// SetValue(int) is slot 0 and SetValue(const char*) slot 2, and in ICvar's QueueMaterialThreadSetValue), so the
// overloads below keep the SDK's declaration order and the compiler gives the same layout; console_test.cpp
// calls the slots through the raw vtable to pin it.
#pragma once
#include <cstdint>

namespace g64sdk {

using CVarDLLIdentifier = int;
using CreateInterfaceFn = void* (*)(const char* name, int* returnCode);

enum ConVarFlags : int {
    FCVAR_UNREGISTERED = 1 << 0,
    FCVAR_HIDDEN = 1 << 4,
    FCVAR_ARCHIVE = 1 << 7,
    FCVAR_CHEAT = 1 << 14,
    FCVAR_NEVER_AS_STRING = 1 << 12,
    FCVAR_DONTRECORD = 1 << 17,
    FCVAR_RELOAD_MATERIALS = 1 << 20,
    FCVAR_RELOAD_TEXTURES = 1 << 21,
    FCVAR_MATERIAL_SYSTEM_THREAD = 1 << 23,
    FCVAR_MATERIAL_THREAD_MASK = FCVAR_RELOAD_MATERIALS | FCVAR_RELOAD_TEXTURES | FCVAR_MATERIAL_SYSTEM_THREAD,
};

class IConVar;
class ConCommandBase;
class ConVar;
class ConCommand;

using FnChangeCallback = void (*)(IConVar* var, const char* oldValue, float oldFloatValue);

// What a console command handler receives. The engine builds it; the handlers here only read the argument count
// and the argument pointers, which sit at the offsets the stock handlers read (argc at 0, argv[1] at 0x410).
struct CCommandLayout {
    static constexpr int kMaxArgs = 64;
    static constexpr int kBufferBytes = 512;

    int argc;
    int argv0Size;
    char argsBuffer[kBufferBytes];
    char argvBuffer[kBufferBytes];
    const char* argv[kMaxArgs];

    const char* arg(int index) const { return index < argc ? argv[index] : ""; }
};
static_assert(offsetof(CCommandLayout, argv) == 0x408);

class ICommandCallback {
public:
    virtual void CommandCallback(const CCommandLayout& command) = 0;
};

class IConVar {
public:
    virtual void SetValue(const char* value) = 0;
    virtual void SetValue(float value) = 0;
    virtual void SetValue(int value) = 0;
    virtual const char* GetName() const = 0;
    virtual bool IsFlagSet(int flag) const = 0;
};

class IConsoleDisplayFunc;
class ICvarQuery;
struct ConsoleColor;

// engine.dll's console. Only the slots this DLL calls have a name that matters; the others keep the SDK's names
// so the vtable has the right length. GMod's ICvar has no PublishToVXConsole: IsMaterialThreadSetAllowed is
// slot 28 (0xE0), not 29.
class ICvar {
public:
    // IAppSystem, slots 0-4
    virtual bool Connect(CreateInterfaceFn factory) = 0;
    virtual void Disconnect() = 0;
    virtual void* QueryInterface(const char* name) = 0;
    virtual int Init() = 0;
    virtual void Shutdown() = 0;

    virtual CVarDLLIdentifier AllocateDLLIdentifier() = 0;                       // 5
    virtual void RegisterConCommand(ConCommandBase* command) = 0;                // 6
    virtual void UnregisterConCommand(ConCommandBase* command) = 0;              // 7
    virtual void UnregisterConCommands(CVarDLLIdentifier id) = 0;                // 8
    virtual const char* GetCommandLineValue(const char* name) = 0;               // 9
    virtual ConCommandBase* FindCommandBase(const char* name) = 0;               // 10, 11
    virtual const ConCommandBase* FindCommandBase(const char* name) const = 0;
    virtual ConVar* FindVar(const char* name) = 0;                               // 12, 13 (the stock DLL calls 13)
    virtual const ConVar* FindVar(const char* name) const = 0;
    virtual ConCommand* FindCommand(const char* name) = 0;                       // 14, 15
    virtual const ConCommand* FindCommand(const char* name) const = 0;
    virtual ConCommandBase* GetCommands() = 0;                                   // 16, 17
    virtual const ConCommandBase* GetCommands() const = 0;
    virtual void InstallGlobalChangeCallback(FnChangeCallback callback) = 0;     // 18
    virtual void RemoveGlobalChangeCallback(FnChangeCallback callback) = 0;      // 19
    virtual void CallGlobalChangeCallbacks(ConVar* var, const char* oldValue, float oldFloatValue) = 0;   // 20
    virtual void InstallConsoleDisplayFunc(IConsoleDisplayFunc* func) = 0;       // 21
    virtual void RemoveConsoleDisplayFunc(IConsoleDisplayFunc* func) = 0;        // 22
    virtual void ConsoleColorPrintf(const ConsoleColor& color, const char* format, ...) const = 0;   // 23
    virtual void ConsolePrintf(const char* format, ...) const = 0;               // 24
    virtual void ConsoleDPrintf(const char* format, ...) const = 0;              // 25
    virtual void RevertFlaggedConVars(int flag) = 0;                             // 26
    virtual void InstallCVarQuery(ICvarQuery* query) = 0;                        // 27
    virtual bool IsMaterialThreadSetAllowed() const = 0;                         // 28
    virtual void QueueMaterialThreadSetValue(ConVar* var, const char* value) = 0;   // 29-31 (float, int, const char*)
    virtual void QueueMaterialThreadSetValue(ConVar* var, int value) = 0;
    virtual void QueueMaterialThreadSetValue(ConVar* var, float value) = 0;
    virtual bool HasQueuedMaterialThreadConVarSets() const = 0;                  // 32
    virtual int ProcessQueuedMaterialThreadConVarSets() = 0;                     // 33
};

}   // namespace g64sdk
