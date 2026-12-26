// The set of materials: name lookup, loading from .vmt files, manual materials, the error material and the
// list of materials that could not be found. This is what IMaterialSystem's FindMaterialEx, CreateMaterial,
// FirstMaterial/NextMaterial/InvalidMaterial and the missing-material list slots (122, 124, 125) call.
#pragma once
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "material.h"
#include "material_loader.h"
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

// Thread safety: the dictionary's tables are guarded by one mutex, so any thread may look materials up and create them (the
// prefetch entry does); materials are destroyed, enumerated and uncached by the game thread. The variable-name table has its own
// lock because the load jobs intern names while they build variables.
class MaterialDict {
public:
    MaterialDict(VmtFileSource& files, const ShaderCatalog& shaders, MaterialConditions conditions = {});
    ~MaterialDict();
    MaterialDict(const MaterialDict&) = delete;
    MaterialDict& operator=(const MaterialDict&) = delete;

    // Switches to streaming: a material found by name is made at once, unread, and its load job (read, parse, variables, shader
    // initialisation) runs on the core's workers. Before this call, and in every test without a core, find does that work itself.
    // Call it before the first material is made and before the shader runtime is set.
    void enableStreaming(const G64Core* core);
    bool streaming() const { return loader_->threaded(); }
    MaterialLoader& loader() { return *loader_; }

    // FindMaterialEx: the cached material, else the .vmt loaded and cached, else the error material (and the
    // name goes on the missing list when `complain`). Null only when the name is longer than the stock limit.
    // The reference count is not changed: the caller increments it, as with the stock engine. When streaming, a file that
    // exists gives a material whose load job is queued with `priority`; one that is not there is the error material at once.
    // `onModel` is FindMaterialEx's context: a material read for it is read without $ignorez.
    Material* find(std::string_view name, std::string_view textureGroup, bool complain, G64Priority priority = G64_LOAD, bool onModel = false);
    // find, with a reference taken before the lock is let go: for a caller on another thread than the one that frees materials
    // (a load job naming a sub-rectangle's page), where a plain find could hand out a material destroy() frees before the caller
    // references it. The caller owns the reference. Null only where find gives null.
    Material* findReferenced(std::string_view name, std::string_view textureGroup, bool complain, G64Priority priority = G64_LOAD);
    // Warms a material for a later find: any thread, which reads the file; the rest is the load job's. It never decides anything about
    // the material: one whose reading depends on more than its file is left for the find that uses it, and one from before an addon was
    // mounted is made anew by the first find. False when there is no such file or the name is not usable.
    bool prefetch(std::string_view name, std::string_view textureGroup, G64Priority priority);

    // Reads and expands the .vmt of a material the dictionary made unread (the load job's first step). Null when it cannot be read.
    std::unique_ptr<VmtDoc> readDocument(std::string_view name);
    // OverlayPatchFile for the material `name`.
    void overlayPatchFile(std::string_view name, VmtDoc& target);

    // The material draws are recorded against while a material's load job has not ended: its draws are skipped.
    Material& hiddenMaterial() { return *hidden_; }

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
    // Game thread. The game calls this after it has mounted an addon: names that had no file may have one now, and others another file.
    void clearMissing();

    // Var names are interned: the 16-bit symbol IMaterialVar::GetNameAsSymbol returns.
    uint16_t varSymbol(std::string_view name, bool create);

    const ShaderCatalog& shaders() const { return shaders_; }
    // The shader binding that prepares and draws materials; null in a test that only reads files.
    void setShaderRuntime(MaterialShaderRuntime* runtime);
    // Takes back every queued load job and waits for the running ones; from then on prefetches start no new ones. Teardown: before
    // the runtime is swapped or the dictionary's members go, since a job reads both.
    void cancelLoads();
    MaterialShaderRuntime* shaderRuntime() const { return runtime_; }
    // The proxy factory client.dll installed and the KeyValues bridge; materials build their proxies from it.
    MaterialProxyHost& proxyHost() { return proxyHost_; }
    const MaterialConditions& conditions() const { return conditions_; }
    const MaterialDictStats& stats() const { return stats_; }

    // Frees a material nobody references (IMaterial::DeleteIfUnreferenced); one referenced by the time the lock is held stays.
    void destroy(Material* material);

private:
    Material* add(std::unique_ptr<Material> material, const NormalizedName& key);
    void noteMissing(const NormalizedName& key);
    // Gives the name `from` holds to a live material of the same name, if `from` shadows one; false when none does.
    bool passNameOn(const NormalizedName& key, MaterialHandle from);

    Material* findOrLoad(std::string_view name, std::string_view textureGroup, bool complain, G64Priority priority, bool reference, bool onModel = false);
    Material* loadSynchronously(const NormalizedName& key, std::string_view textureGroup, bool complain, bool reference, bool onModel);
    Material* loadStreaming(const NormalizedName& key, std::string_view textureGroup, bool complain, G64Priority priority, bool reference, bool onModel);
    // Adds a material that is still to be read and queues its load job, or gives the one another thread has added under the name
    // meanwhile. Called with mutex_ held: once the material is in the tables another thread may destroy it.
    Material* addUnread(std::unique_ptr<Material>& material, const NormalizedName& key, G64Priority priority);
    // The material as found, referenced when asked; called with mutex_ held.
    static Material* handOut(Material* material, bool reference);
    // Takes a material out of the tables and gives its name back; called with mutex_ held.
    std::unique_ptr<Material> takeOut(MaterialHandle handle);
    // Whether the material was prefetched before an addon was mounted and nobody has it yet: then it is taken out, and the name is free
    // for a new one. Called with mutex_ held, on any thread.
    bool dropStale(MaterialHandle handle);

    VmtFileSource& files_;
    const ShaderCatalog& shaders_;
    MaterialProxyHost proxyHost_;
    MaterialConditions conditions_;
    std::unique_ptr<MaterialLoader> loader_;   // before the materials: it outlives them
    mutable std::mutex mutex_;                 // names_, missingNames_, slots_, freeHandles_, missing_, live_, shadowed_, closing_, stats_
    NameTable names_;
    NameTable missingNames_;
    std::vector<std::unique_ptr<Material>> slots_;
    std::unique_ptr<Material> hidden_;
    std::vector<std::unique_ptr<Material>> stale_;   // dropStale's, for the game thread to free: that can wait for the render queue
    uint32_t mounts_ = 1;                            // raised by clearMissing; stale_ and mounts_ are mutex_'s
    // Live materials whose name is held by another material (a second CreateMaterial of a name).
    size_t shadowed_ = 0;
    bool closing_ = false;   // cancelLoads was called
    std::vector<MaterialHandle> freeHandles_;
    std::vector<std::string> missing_;
    std::shared_mutex varSymbolMutex_;
    std::unordered_map<std::string, uint16_t> varSymbols_;
    MaterialShaderRuntime* runtime_ = nullptr;
    Material* error_ = nullptr;
    size_t live_ = 0;
    MaterialDictStats stats_;
};

}   // namespace g64ms
