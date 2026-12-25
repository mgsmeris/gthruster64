// One loaded shader DLL (stdshader_dx9.dll or game_shader_generic_garrysmod.dll) and the catalog of the shaders the
// loaded DLLs provide.
#pragma once
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "gmod/ishader.h"
#include "shader_catalog.h"

namespace g64ms {

class ShaderDll {
public:
    // Loads the module (its own folder is searched for tier0 and vstdlib), asks it for ShaderDLL004 and connects it
    // with `factory`, which must answer ShaderSystem002, MaterialSystemHardwareConfig012 and VMaterialSystemConfig002.
    // Null with `error` set when any step fails. `original`: the loaded module this file is a copy of, if it is one.
    static std::unique_ptr<ShaderDll> load(const std::wstring& path, CreateInterfaceFn factory, std::string& error, const ShaderDll* original = nullptr);
    ~ShaderDll();
    ShaderDll(const ShaderDll&) = delete;
    ShaderDll& operator=(const ShaderDll&) = delete;

    int shaderCount() const { return dll_->ShaderCount(); }
    IShader* shader(int index) const { return dll_->GetShader(index); }

private:
    ShaderDll(void* module, IShaderDllInternal* dll) : module_(module), dll_(dll) {}

    void* module_;
    IShaderDllInternal* dll_;
};

// The shaders of the DLLs added so far; a shader of a later DLL replaces one of the same name (the game's own DLL
// is loaded after the standard one and overrides it). add runs before any material is made; find is then called by the
// material load jobs of every thread.
class LoadedShaderCatalog final : public ShaderCatalog {
public:
    void add(const ShaderDll& dll);
    const ShaderDef* find(std::string_view name) const override;
    size_t size() const { return byLowerName_.size(); }
    // The shader at `index` in name order (the order the material system lists them in).
    IShader* shaderAt(size_t index) const { return std::next(byLowerName_.begin(), static_cast<std::ptrdiff_t>(index))->second.def.shader; }

private:
    struct Entry {
        ShaderDef def;
        bool paramsRead = false;   // under paramsLock_
    };
    mutable std::map<std::string, Entry> byLowerName_;
    mutable std::mutex paramsLock_;   // the lazy read of a shader's parameter list
};

}   // namespace g64ms
