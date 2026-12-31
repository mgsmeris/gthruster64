#include "material_dict.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>

#include "diag.h"

namespace g64ms {

namespace {

constexpr uint16_t kMaxVarSymbols = 0xFFFE;
// The one flag a material reads or leaves out by who asks for it first (Material::readForModel).
constexpr std::string_view kModelDependentKey = "$ignorez";
constexpr const char kErrorMaterialName[] = "___error";
// Stock 0x19511.
constexpr const char kErrorMaterialVmt[] = "\"UnlitGeneric\"\n{\n\t\"$model\" 1\n\t\"$decalscale\" 0.05\n\t\"$basetexture\" \"error\"\n}\n";
constexpr const char kErrorGroup[] = "Other";
constexpr const char kHiddenMaterialName[] = "___hidden";
constexpr const char kHiddenMaterialVmt[] = "\"Wireframe\"\n{\n\t\"$no_draw\" \"1\"\n}\n";
// TEXTURE_GROUP_OTHER, the group stock CreateMaterial gives every material it makes (RVA 0x19B83).
constexpr const char kManualGroup[] = "Other textures";

// The table of varSymbol. The load jobs intern names while they build variables, so it has a lock of its own.
struct VarNames {
    struct Hash {
        using is_transparent = void;
        size_t operator()(std::string_view name) const {
            constexpr uint64_t kOffset = 0xCBF29CE484222325ull, kPrime = 0x100000001B3ull;   // FNV-1a
            uint64_t hash = kOffset;
            for (const char c : name) hash = (hash ^ lowered(c)) * kPrime;
            return static_cast<size_t>(hash);
        }
    };
    struct Equal {
        using is_transparent = void;
        bool operator()(std::string_view a, std::string_view b) const {
            return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return lowered(x) == lowered(y); });
        }
    };
    static unsigned char lowered(char c) { return static_cast<unsigned char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c); }

    std::shared_mutex mutex;
    std::unordered_map<std::string, uint16_t, Hash, Equal> symbols;
};

VarNames& varNames() {
    static VarNames names;
    return names;
}

bool isUncName(std::string_view name) {
    return name.size() >= 2 && name[0] == '/' && name[1] == '/' && !(name.size() >= 3 && name[2] == '/');
}

NormalizedName keyOf(const std::string& name, bool manual) {
    NormalizedName key;
    key.length = static_cast<uint16_t>(std::min(name.size(), kMaxNameBytes - 1));
    std::memcpy(key.text, name.data(), key.length);
    key.text[key.length] = '\0';
    key.manual = manual;
    return key;
}

}   // namespace

MaterialDict::MaterialDict(VmtFileSource& files, const ShaderCatalog& shaders, MaterialConditions conditions)
    : files_(files), shaders_(shaders), conditions_(std::move(conditions)), loader_(std::make_unique<MaterialLoader>(nullptr)) {
    hidden_ = std::make_unique<Material>(*this, kHiddenMaterialName, kErrorGroup, true);
    auto hiddenDoc = std::make_unique<VmtDoc>();
    hiddenDoc->parseOwned(std::vector<char>(kHiddenMaterialVmt, kHiddenMaterialVmt + sizeof(kHiddenMaterialVmt) - 1));
    hidden_->setSource(std::move(hiddenDoc));
    hidden_->IncrementReferenceCount();

    auto error = std::make_unique<Material>(*this, kErrorMaterialName, kErrorGroup, true);
    error->markError();
    auto doc = std::make_unique<VmtDoc>();
    doc->parseOwned(std::vector<char>(kErrorMaterialVmt, kErrorMaterialVmt + sizeof(kErrorMaterialVmt) - 1));
    error->setSource(std::move(doc));
    error->IncrementReferenceCount();
    error_ = error.get();
    add(std::move(error), keyOf(kErrorMaterialName, true));
}

MaterialDict::~MaterialDict() {
    cancelLoads();
    // The slots die in index order, so a sub-rectangle may outlive its page: no material touches another from here on.
    for (const auto* all : {&slots_, &stale_})
        for (const std::unique_ptr<Material>& material : *all)
            if (material) material->forgetPage();
}

void MaterialDict::cancelLoads() {
    std::vector<Material*> materials;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closing_ = true;
        materials.reserve(slots_.size() + stale_.size());
        for (const auto* all : {&slots_, &stale_})
            for (const std::unique_ptr<Material>& material : *all)
                if (material) materials.push_back(material.get());
    }
    // Outside the lock: a running job takes it to find the materials its file names.
    for (Material* material : materials) material->cancelLoad();
}

void MaterialDict::enableStreaming(const G64Core* core) { loader_ = std::make_unique<MaterialLoader>(core); }

void MaterialDict::setShaderRuntime(MaterialShaderRuntime* runtime) {
    runtime_ = runtime;
    // The stand-in is bound by the render thread in the middle of a frame: its shader state is made here.
    if (runtime) hidden_->Precache();
}

std::unique_ptr<VmtDoc> MaterialDict::readDocument(std::string_view name, bool printErrors) {
    VmtParseOptions options;
    options.printErrors = printErrors;
    VmtLoadResult loaded;
    LoadVmt(files_, name, isUncName(name), options, loaded);
    if (loaded.status == VmtLoadStatus::FileNotFound) return nullptr;
    return std::make_unique<VmtDoc>(std::move(loaded.vmt));
}

void MaterialDict::overlayPatchFile(std::string_view name, VmtDoc& target) { OverlayPatchFile(files_, name, isUncName(name), {}, target); }

Material* MaterialDict::add(std::unique_ptr<Material> material, const NormalizedName& key) {
    MaterialHandle handle;
    if (!freeHandles_.empty()) {
        handle = freeHandles_.back();
        freeHandles_.pop_back();
    } else {
        if (slots_.size() >= kInvalidMaterial) return nullptr;
        handle = static_cast<MaterialHandle>(slots_.size());
        slots_.emplace_back();
    }
    material->setHandle(handle);
    Material* raw = material.get();
    slots_[handle] = std::move(material);
    names_.insert(key, handle);
    ++live_;
    return raw;
}

bool MaterialDict::isLoaded(std::string_view name) const {
    NormalizedName key;
    if (!NormalizeName(name, key)) return false;
    std::lock_guard lock(mutex_);
    return names_.find(key) != NameTable::kNotFound;
}

Material* MaterialDict::find(std::string_view name, std::string_view textureGroup, bool complain, G64Priority priority, bool onModel) {
    return findOrLoad(name, textureGroup, complain, priority, false, onModel);
}

Material* MaterialDict::findReferenced(std::string_view name, std::string_view textureGroup, bool complain, G64Priority priority) {
    return findOrLoad(name, textureGroup, complain, priority, true);
}

// Under the lock: destroy() checks the count under the same lock, so a material referenced here cannot be freed in between.
Material* MaterialDict::handOut(Material* material, bool reference) {
    if (!material) return nullptr;
    material->setPrefetchedAt(0);
    if (reference) material->IncrementReferenceCount();
    return material;
}

bool MaterialDict::prefetch(std::string_view name, std::string_view textureGroup, G64Priority priority) {
    if (!streaming()) return false;
    NormalizedName key;
    if (!NormalizeName(name, key)) return false;
    uint32_t mounts = 0;
    {
        std::lock_guard lock(mutex_);
        ++stats_.lookups;
        if (const uint32_t found = names_.find(key); found != NameTable::kNotFound && !dropStale(static_cast<MaterialHandle>(found))) {
            ++stats_.hits;
            return slots_[found].get() != error_;
        }
        if (key.manual || closing_) return false;
        mounts = mounts_;
    }
    const bool uncName = isUncName(key.view());
    if (!files_.exists(VmtPathOf(key.view(), uncName))) return false;
    VmtParseOptions quietly;
    quietly.printErrors = false;
    VmtLoadResult read;
    LoadVmt(files_, key.view(), uncName, quietly, read);
    if (read.status == VmtLoadStatus::FileNotFound) return false;
    // A file with mistakes is read, and complained about, when the material is used. So is a patch whose include is not there: it can
    // come with an addon until then.
    if (read.status != VmtLoadStatus::Ok || read.errorCount > 0 || read.vmt.anyKeyContains(kModelDependentKey)) return true;

    auto material = std::make_unique<Material>(*this, std::string(key.view()), std::string(textureGroup), false);
    material->markUnread();
    material->setPrereadSource(std::make_unique<VmtDoc>(std::move(read.vmt)));
    material->setPrefetchedAt(mounts);
    std::lock_guard lock(mutex_);
    return !closing_ && mounts == mounts_ && addUnread(material, key, priority);
}

Material* MaterialDict::findOrLoad(std::string_view name, std::string_view textureGroup, bool complain, G64Priority priority, bool reference, bool onModel) {
    NormalizedName key;
    if (!NormalizeName(name, key)) return nullptr;
    {
        std::lock_guard lock(mutex_);
        ++stats_.lookups;
        const uint32_t found = names_.find(key);
        if (found != NameTable::kNotFound && !dropStale(static_cast<MaterialHandle>(found))) {
            ++stats_.hits;
            return handOut(slots_[found].get(), reference);
        }
        if (key.manual) {
            if (complain) noteMissing(key);
            return handOut(error_, reference);
        }
    }
    return streaming() ? loadStreaming(key, textureGroup, complain, priority, reference, onModel) : loadSynchronously(key, textureGroup, complain, reference, onModel);
}

Material* MaterialDict::loadSynchronously(const NormalizedName& key, std::string_view textureGroup, bool complain, bool reference, bool onModel) {
    VmtLoadResult loaded;
    LoadVmt(files_, key.view(), isUncName(key.view()), {}, loaded);
    std::unique_ptr<Material> material;
    if (loaded.status != VmtLoadStatus::FileNotFound) {
        material = std::make_unique<Material>(*this, std::string(key.view()), std::string(textureGroup), false);
        if (onModel) material->readForModel();
        if (!material->setSource(std::make_unique<VmtDoc>(std::move(loaded.vmt)))) material.reset();
    }
    std::lock_guard lock(mutex_);
    if (!material) {
        if (complain) noteMissing(key);
        return handOut(error_, reference);
    }
    ++stats_.loads;
    return handOut(add(std::move(material), key), reference);
}

Material* MaterialDict::loadStreaming(const NormalizedName& key, std::string_view textureGroup, bool complain, G64Priority priority, bool reference, bool onModel) {
    if (!files_.exists(VmtPathOf(key.view(), isUncName(key.view())))) {
        std::lock_guard lock(mutex_);
        if (complain) noteMissing(key);
        return handOut(error_, reference);
    }
    auto material = std::make_unique<Material>(*this, std::string(key.view()), std::string(textureGroup), false);
    material->markUnread();
    if (onModel) material->readForModel();
    std::lock_guard lock(mutex_);
    return handOut(addUnread(material, key, priority), reference);
}

Material* MaterialDict::addUnread(std::unique_ptr<Material>& material, const NormalizedName& key, G64Priority priority) {
    if (const uint32_t raced = names_.find(key); raced != NameTable::kNotFound) {
        ++stats_.hits;
        return slots_[raced].get();
    }
    ++stats_.loads;
    Material* added = add(std::move(material), key);
    if (added) added->requestLoad(priority);
    return added;
}

Material* MaterialDict::create(std::string_view name, std::unique_ptr<VmtDoc> source) {
    NormalizedName key;
    if (!NormalizeName(name, key)) return nullptr;
    key.manual = true;
    auto material = std::make_unique<Material>(*this, std::string(key.view()), kManualGroup, true);
    material->setSource(std::move(source));
    std::lock_guard lock(mutex_);
    const bool taken = names_.find(key) != NameTable::kNotFound;
    Material* added = add(std::move(material), key);
    if (added && taken) ++shadowed_;
    if (added) added->requestLoad(G64_LOAD);
    return added;
}

Material* MaterialDict::findManual(std::string_view name) const {
    NormalizedName key;
    if (!NormalizeName(name, key)) return nullptr;
    key.manual = true;
    std::lock_guard lock(mutex_);
    const uint32_t found = names_.find(key);
    return found == NameTable::kNotFound ? nullptr : slots_[found].get();
}

Material* MaterialDict::at(MaterialHandle handle) const {
    std::lock_guard lock(mutex_);
    return handle < slots_.size() ? slots_[handle].get() : nullptr;
}

MaterialHandle MaterialDict::first() const {
    std::lock_guard lock(mutex_);
    for (size_t i = 0; i < slots_.size(); ++i)
        if (slots_[i]) return static_cast<MaterialHandle>(i);
    return kInvalidMaterial;
}

MaterialHandle MaterialDict::next(MaterialHandle handle) const {
    std::lock_guard lock(mutex_);
    for (size_t i = static_cast<size_t>(handle) + 1; i < slots_.size(); ++i)
        if (slots_[i]) return static_cast<MaterialHandle>(i);
    return kInvalidMaterial;
}

void MaterialDict::noteMissing(const NormalizedName& key) {
    if (missingNames_.insert(key, static_cast<uint32_t>(missing_.size()))) {
        missing_.emplace_back(key.view());
        ++stats_.missing;
    }
}

bool MaterialDict::isMissing(std::string_view name) const {
    NormalizedName key;
    if (!NormalizeName(name, key)) return false;
    std::lock_guard lock(mutex_);
    return missingNames_.find(key) != NameTable::kNotFound;
}

void MaterialDict::noteMissingName(std::string_view name) {
    NormalizedName key;
    if (!NormalizeName(name, key)) return;
    std::lock_guard lock(mutex_);
    noteMissing(key);
}

void MaterialDict::clearMissing() {
    std::vector<std::unique_ptr<Material>> stale;   // dies after the lock, as in destroy
    std::lock_guard lock(mutex_);
    stale.swap(stale_);
    if (++mounts_ == 0) mounts_ = 1;
    missing_.clear();
    missingNames_ = NameTable();
}

uint16_t MaterialDict::varSymbol(std::string_view name, bool create) {
    VarNames& names = varNames();
    {
        std::shared_lock lookup(names.mutex);
        if (const auto it = names.symbols.find(name); it != names.symbols.end()) return it->second;
    }
    if (!create) return kInvalidVarSymbol;
    std::unique_lock insertion(names.mutex);
    if (const auto it = names.symbols.find(name); it != names.symbols.end()) return it->second;   // another thread was first
    if (names.symbols.size() >= kMaxVarSymbols) return kInvalidVarSymbol;
    const uint16_t symbol = static_cast<uint16_t>(names.symbols.size());
    names.symbols.emplace(name, symbol);
    return symbol;
}

bool MaterialDict::passNameOn(const NormalizedName& key, MaterialHandle from) {
    if (shadowed_ == 0) return false;
    for (size_t i = 0; i < slots_.size(); ++i) {
        const Material* other = slots_[i].get();
        if (i == from || !other || other->IsManuallyCreated() != key.manual || other->nameString() != key.view()) continue;
        names_.assign(key, static_cast<uint32_t>(i));
        --shadowed_;
        return true;
    }
    return false;
}

void MaterialDict::destroy(Material* material) {
    if (!material || material == error_) return;
    std::unique_ptr<Material> doomed;   // dies after the lock: its destructor waits for a running load job and for the render queue
    std::lock_guard lock(mutex_);
    const MaterialHandle handle = material->handle();
    if (handle >= slots_.size() || slots_[handle].get() != material) return;
    // Checked again under the lock: findReferenced, on a load job, may have taken a reference since the caller looked.
    if (material->GetReferenceCount() > 0) return;
    doomed = takeOut(handle);
}

std::unique_ptr<Material> MaterialDict::takeOut(MaterialHandle handle) {
    const Material& material = *slots_[handle];
    const NormalizedName key = keyOf(material.nameString(), material.IsManuallyCreated());
    if (names_.find(key) != handle) {
        if (shadowed_ > 0) --shadowed_;
    } else if (!passNameOn(key, handle)) {
        names_.erase(key);
    }
    freeHandles_.push_back(handle);
    --live_;
    return std::move(slots_[handle]);
}

bool MaterialDict::dropStale(MaterialHandle handle) {
    const Material& material = *slots_[handle];
    if (material.prefetchedAt() == 0 || material.prefetchedAt() == mounts_ || material.GetReferenceCount() > 0) return false;
    stale_.push_back(takeOut(handle));
    return true;
}

}   // namespace g64ms
