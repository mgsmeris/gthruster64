#include "shader_dll.h"

#include <windows.h>
#include <cstdio>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>

#include "../gamesdk/convar.h"

namespace g64ms {

namespace {

constexpr const char* kShaderDllInterface = "ShaderDLL004";
constexpr bool kIsMaterialSystem = false;

std::string lowerCase(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// The console links a copy's variables to the original's of the same name, whose value, and change callback, count from then on. A copy
// that brings a callback of its own only makes the console complain ("has multiple different change callbacks"), so it brings none. The
// two are the same file: a variable of the original is found at the same place in the copy.
void dropChangeCallbacks(HMODULE copy, HMODULE original, CreateInterfaceFn factory) {
    constexpr size_t kChangeCallback = 0x70;
    auto* cvar = static_cast<g64sdk::ICvar*>(factory("VEngineCvar004", nullptr));
    if (!cvar) return;
    const auto from = reinterpret_cast<uintptr_t>(original), to = reinterpret_cast<uintptr_t>(copy);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(original);
    const size_t imageBytes = reinterpret_cast<const IMAGE_NT_HEADERS64*>(from + static_cast<uintptr_t>(dos->e_lfanew))->OptionalHeader.SizeOfImage;
    for (const g64sdk::ConCommandBase* command = cvar->GetCommands(); command; command = command->next()) {
        const uintptr_t offset = reinterpret_cast<uintptr_t>(command) - from;
        if (offset > imageBytes - sizeof(g64sdk::ConVar) || command->IsCommand()) continue;
        void** const own = reinterpret_cast<void**>(to + offset);
        const uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(command);
        if (reinterpret_cast<uintptr_t>(*own) - to != vtable - from) continue;   // not made yet, or not the same object
        own[kChangeCallback / sizeof(void*)] = nullptr;
    }
}

}   // namespace

std::unique_ptr<ShaderDll> ShaderDll::load(const std::wstring& path, CreateInterfaceFn factory, std::string& error, const ShaderDll* original) {
    HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    if (!module) {
        error = "cannot load the shader DLL, error " + std::to_string(GetLastError());
        return nullptr;
    }
    const auto createInterface = reinterpret_cast<CreateInterfaceFn>(GetProcAddress(module, "CreateInterface"));
    auto* dll = createInterface ? static_cast<IShaderDllInternal*>(createInterface(kShaderDllInterface, nullptr)) : nullptr;
    if (!dll) {
        error = "the module has no ShaderDLL004";
        FreeLibrary(module);
        return nullptr;
    }
    if (original) dropChangeCallbacks(module, static_cast<HMODULE>(original->module_), factory);
    // Not "is the material system", as stock (materialsystem 0x4A4FA): the DLL then takes the engine's ICvar and registers its console
    // variables there. Without it color_projection looks one up through a null pointer, and mat_fullbright, r_showz_power and the others
    // stay at their defaults whatever the player sets.
    if (!dll->Connect(factory, kIsMaterialSystem)) {
        error = "ShaderDLL004::Connect refused the factory";
        FreeLibrary(module);
        return nullptr;
    }
    return std::unique_ptr<ShaderDll>(new ShaderDll(module, dll));
}

ShaderDll::~ShaderDll() {
    dll_->Disconnect(kIsMaterialSystem);
    FreeLibrary(static_cast<HMODULE>(module_));
}

void LoadedShaderCatalog::add(const ShaderDll& dll) {
    for (int i = 0; i < dll.shaderCount(); ++i) {
        IShader* shader = dll.shader(i);
        Entry entry;
        entry.def.name = shader->GetName();
        entry.def.shader = shader;
        byLowerName_[lowerCase(entry.def.name)] = std::move(entry);
    }
}

// A shader's parameter list is read when the shader is first asked for: a few shaders of the stock DLL (the
// screenspace_general family) fault when their table is walked, and nothing but the unused shader needs it. Two load
// jobs can ask for the same shader first, so the read is under a lock; the list is never changed afterwards.
const ShaderDef* LoadedShaderCatalog::find(std::string_view name) const {
    const auto it = byLowerName_.find(lowerCase(name));
    if (it == byLowerName_.end()) return nullptr;
    Entry& entry = it->second;
    std::lock_guard<std::mutex> lock(paramsLock_);
    if (!entry.paramsRead) {
        const IShader* shader = entry.def.shader;
        const int paramCount = shader->GetNumParams();
        entry.def.params.reserve(static_cast<size_t>(paramCount));
        for (int p = 0; p < paramCount; ++p)
            entry.def.params.push_back({shader->GetParamName(p), static_cast<ShaderParamType>(shader->GetParamType(p))});
        entry.paramsRead = true;
    }
    return &entry.def;
}

}   // namespace g64ms