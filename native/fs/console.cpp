#include "console.h"

#include <iterator>

extern "C" {
__declspec(dllimport) void Warning(const char* format, ...);
}

namespace g64fs {
namespace {

// A console command whose handler is a plain function.
class FunctionCommand final : public g64sdk::ICommandCallback {
public:
    explicit FunctionCommand(void (*run)()) : run_(run) {}
    void CommandCallback(const g64sdk::CCommandLayout&) override { run_(); }

private:
    void (*run_)();
};

// A command object that owns its handler.
class OwnedCommand final : public g64sdk::ConCommand {
public:
    OwnedCommand(const char* name, const char* help, int flags, void (*run)()) : g64sdk::ConCommand(name, &handler_, help, flags), handler_(run) {}

private:
    FunctionCommand handler_;
};

struct VariableTemplate {
    const char* name;
    const char* defaultValue;
    const char* help;
};

constexpr VariableTemplate kBeforeAsyncCommands[] = {
    {"fs_tellmeyoursecrets", "0", "0:Off, 1:On, 2:Extra"},
    {"fs_report_sync_opens", "0", "0:Off, 1:Always, 2:Not during load"},
    {"fs_warning_mode", "0", "0:Off, 1:Warn main thread, 2:Warn other threads"},
    {"fs_monitor_read_from_pack", "0", "0:Off, 1:Any, 2:Sync only"},
    {"filesystem_buffer_size", "0", "Size of per file buffers. 0 for none"},
    {"async_mode", "0", "Set the async filesystem mode (0 = async, 1 = synchronous)"},
    {"async_simulate_delay", "0", "Simulate a delay of up to a set msec per file operation"},
    {"async_allow_held_files", "1", "Allow AsyncBegin/EndRead()"},
};
constexpr VariableTemplate kAfterAsyncCommands[] = {
    {"filesystem_unbuffered_io", "1", ""},
    {"filesystem_native", "1", "Use native FS or STDIO"},
    {"filesystem_max_stdio_read", "16", ""},
    {"filesystem_use_overlapped_io", "1", ""},
    {"loader_spew_info", "0", "0:Off, 1:Timing, 2:Completions, 3:Late Completions, 4:Purges, -1:All "},
    {"loader_spew_info_ex", "0", "(internal)"},
};

// The last variable the stock DLL creates.
constexpr VariableTemplate kLzmaBuffer = {"lzma_persistent_buffer", "0",
     "If set, attempt to keep a persistent buffer for the LZMA decoder dictionary. This avoids re-allocating a ~16-64meg buffer for each "
     "operation, at the expensive of keeping extra memory around when it is not in-use."};

void createVariables(Console& console, const VariableTemplate* first, const VariableTemplate* last) {
    for (const VariableTemplate* at = first; at != last; ++at) console.createVariable(at->name, at->defaultValue, 0, at->help);
}

}   // namespace

void createFileSystemConsoleObjects(const AsyncCommandHandlers& async) {
    Console& console = Console::instance();
    createVariables(console, std::begin(kBeforeAsyncCommands), std::end(kBeforeAsyncCommands));
    console.createCommand("async_suspend", "", 0, async.suspend);
    console.createCommand("async_resume", "", 0, async.resume);
    createVariables(console, std::begin(kAfterAsyncCommands), std::end(kAfterAsyncCommands));
    // The stock DLL also registers the variable that tier1's ConVarRef falls back to for a name nothing has: empty name, value "0".
    console.createVariable("", "0", 0, "");
    createVariables(console, &kLzmaBuffer, &kLzmaBuffer + 1);
}

Console& Console::instance() {
    static Console* const console = new Console();   // outlives the engine's references to the objects it owns
    return *console;
}

void Console::connect(g64sdk::CreateInterfaceFn factory) {
    if (!factory || cvar_) return;
    cvar_ = static_cast<g64sdk::ICvar*>(factory(kConsoleInterfaceName, nullptr));
    g64sdk::ConVar::setCvar(cvar_);
}

void Console::disconnect() {
    cvar_ = nullptr;
    registered_ = false;
    g64sdk::ConVar::setCvar(nullptr);
}

void Console::registerPending() {
    if (!cvar_ || registered_) return;
    registered_ = true;
    g64sdk::ConCommandBase::setDllIdentifier(cvar_->AllocateDLLIdentifier());
    for (auto at = pending_.rbegin(); at != pending_.rend(); ++at) cvar_->RegisterConCommand(*at);
    pending_.clear();
    cvar_->ProcessQueuedMaterialThreadConVarSets();
}

g64sdk::ConVar* Console::findVariable(const char* name) const { return cvar_ ? cvar_->FindVar(name) : nullptr; }

g64sdk::ConCommand* Console::findCommand(const char* name) const { return cvar_ ? cvar_->FindCommand(name) : nullptr; }

g64sdk::ConVar* Console::referenceVariable(const char* name) {
    g64sdk::ConVar* const variable = findVariable(name);
    if (variable) return variable;
    if (cvar_ || warnOnceWithoutConsole_) Warning("ConVarRef %s doesn't point to an existing ConVar\n", name);
    warnOnceWithoutConsole_ = false;
    return nullptr;
}

const char* Console::keep(const char* text) {
    strings_.emplace_back(text ? text : "");
    return strings_.back().c_str();
}

void Console::add(std::unique_ptr<g64sdk::ConCommandBase> object) {
    g64sdk::ConCommandBase* const base = object.get();
    objects_.push_back(std::move(object));
    if (registered_) cvar_->RegisterConCommand(base);
    else pending_.push_back(base);
}

g64sdk::ConVar* Console::createVariable(const char* name, const char* defaultValue, int flags, const char* help, g64sdk::FnChangeCallback onChange) {
    g64sdk::ConVar::Spec spec;
    spec.name = keep(name);
    spec.defaultValue = keep(defaultValue);
    spec.flags = flags;
    spec.help = keep(help);
    spec.changeCallback = onChange;
    auto variable = std::make_unique<g64sdk::ConVar>(spec);
    g64sdk::ConVar* const result = variable.get();
    add(std::move(variable));
    return result;
}

g64sdk::ConCommand* Console::createCommand(const char* name, const char* help, int flags, void (*run)()) {
    auto command = std::make_unique<OwnedCommand>(keep(name), keep(help), flags, run);
    g64sdk::ConCommand* const result = command.get();
    add(std::move(command));
    return result;
}

void setVariableText(g64sdk::ConVar& variable, const char* text) { static_cast<g64sdk::IConVar&>(variable).SetValue(text); }

}   // namespace g64fs
