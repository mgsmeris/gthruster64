// The set of materials: name lookup, loading from .vmt files, manual materials, the error material and the
// list of materials that could not be found. This is what IMaterialSystem's FindMaterialEx, CreateMaterial,
// FirstMaterial/NextMaterial/InvalidMaterial and the missing-material list slots (122, 124, 125) call.
#pragma once
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "material.h"
#include "names.h"

namespace g64ms {

using MaterialHandle = uint16_t;
constexpr MaterialHandle kInvalidMaterial = 0xFFFF;

struct MaterialDictStats {
    uint64_t lookups = 0;
    uint64_t hits = 0;
    uint64_t loads = 0;
    uint64_t missing = 0;
};

class MaterialDict {
public:
    MaterialDict(VmtFileSource& files, const ShaderCatalog& shaders, MaterialConditions conditions = {});
    ~MaterialDict();
    MaterialDict(const MaterialDict&) = delete;
    MaterialDict& operator=(const MaterialDict&) = delete;

    // FindMaterialEx: the cached material, else the .vmt loaded and cached, else the error material (and the
    // name goes on the missing list when `complain`). Null only when the name is longer than the stock limit.
    // The reference count is not changed: the caller increments it, as with the stock engine.
    Material* find(std::string_view name, std::string_view textureGroup, bool complain);

    // CreateMaterial: a manual material from an already built document. The name is looked up with the manual
    // flag, so "!name" in find() reaches it. Always a new material, as stock (RVA 0x19B70 constructs one and
    // inserts it into a tree that keeps duplicates, 0x12FE0): a name already taken stays with the first material,
    // the new one is reached by its pointer and the material list, and takes the name over when the first goes.
    Material* create(std::string_view name, std::unique_ptr<VmtDoc> source);
    // The manual material of this name, or null; nothing is loaded and the missing list is untouched (FindProceduralMaterial).
    Material* findManual(std::string_view name) const;

    Material* errorMaterial() { return error_; }
    // True when a material of this name is in the dictionary; nothing is loaded.
    bool isLoaded(std::string_view name) const;
    Material* at(MaterialHandle handle) const;
    MaterialHandle first() const;
    MaterialHandle next(MaterialHandle handle) const;
    size_t count() const { return live_; }

    // The missing-material list: every distinct name asked for with complain set and not found.
    const std::vector<std::string>& missingNames() const { return missing_; }
    // IMaterialSystem 122 and 124: ask whether a name is on the list, and put it there. A name above the
    // engine's length limit is never on the list.
    bool isMissing(std::string_view name) const;
    void noteMissingName(std::string_view name);
    void clearMissing();

    // Var names are interned: the 16-bit symbol IMaterialVar::GetNameAsSymbol returns.
    uint16_t varSymbol(std::string_view name, bool create);

    const ShaderCatalog& shaders() const { return shaders_; }
    // The shader binding that prepares and draws materials; null in a test that only reads files.
    void setShaderRuntime(MaterialShaderRuntime* runtime) { runtime_ = runtime; }
    MaterialShaderRuntime* shaderRuntime() const { return runtime_; }
    // The proxy factory client.dll installed and the KeyValues bridge; materials build their proxies from it.
    MaterialProxyHost& proxyHost() { return proxyHost_; }
    const MaterialConditions& conditions() const { return conditions_; }
    const MaterialDictStats& stats() const { return stats_; }

    // Frees a material nobody references (IMaterial::DeleteIfUnreferenced).
    void destroy(Material* material);

private:
    Material* add(std::unique_ptr<Material> material, const NormalizedName& key);
    void noteMissing(const NormalizedName& key);
    // Gives the name `from` holds to a live material of the same name, if `from` shadows one; false when none does.
    bool passNameOn(const NormalizedName& key, MaterialHandle from);

    VmtFileSource& files_;
    const ShaderCatalog& shaders_;
    MaterialProxyHost proxyHost_;
    MaterialConditions conditions_;
    NameTable names_;
    NameTable missingNames_;
    std::vector<std::unique_ptr<Material>> slots_;
    // Live materials whose name is held by another material (a second CreateMaterial of a name).
    size_t shadowed_ = 0;
    std::vector<MaterialHandle> freeHandles_;
    std::vector<std::string> missing_;
    std::unordered_map<std::string, uint16_t> varSymbols_;
    MaterialShaderRuntime* runtime_ = nullptr;
    Material* error_ = nullptr;
    size_t live_ = 0;
    MaterialDictStats stats_;
};

}   // namespace g64ms
