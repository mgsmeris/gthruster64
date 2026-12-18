#include "material_dict.h"

#include <algorithm>
#include <cctype>
#include <cstring>

#include "diag.h"

namespace g64ms {

namespace {

constexpr uint16_t kMaxVarSymbols = 0xFFFE;
constexpr const char kErrorMaterialName[] = "___error";
constexpr const char kErrorMaterialVmt[] = "\"Wireframe\"\n{\n\t\"$color\" \"[1 0 1]\"\n}\n";
constexpr const char kErrorGroup[] = "Other";
// TEXTURE_GROUP_OTHER, the group stock CreateMaterial gives every material it makes (RVA 0x19B83).
constexpr const char kManualGroup[] = "Other textures";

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
    : files_(files), shaders_(shaders), conditions_(conditions) {
    auto error = std::make_unique<Material>(*this, kErrorMaterialName, kErrorGroup, true);
    error->markError();
    auto doc = std::make_unique<VmtDoc>();
    doc->parseOwned(std::vector<char>(kErrorMaterialVmt, kErrorMaterialVmt + sizeof(kErrorMaterialVmt) - 1));
    error->setSource(std::move(doc));
    error->IncrementReferenceCount();
    error_ = error.get();
    add(std::move(error), keyOf(kErrorMaterialName, true));
}

MaterialDict::~MaterialDict() = default;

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
    return NormalizeName(name, key) && names_.find(key) != NameTable::kNotFound;
}

Material* MaterialDict::find(std::string_view name, std::string_view textureGroup, bool complain) {
    ++stats_.lookups;
    NormalizedName key;
    if (!NormalizeName(name, key)) return nullptr;
    const uint32_t found = names_.find(key);
    if (found != NameTable::kNotFound) {
        ++stats_.hits;
        return slots_[found].get();
    }
    if (key.manual) {
        if (complain) noteMissing(key);
        return error_;
    }

    VmtLoadResult loaded;
    LoadVmt(files_, key.view(), isUncName(key.view()), {}, loaded);
    if (loaded.status == VmtLoadStatus::FileNotFound) {
        if (complain) noteMissing(key);
        return error_;
    }
    auto material = std::make_unique<Material>(*this, std::string(key.view()), std::string(textureGroup), false);
    if (!material->setSource(std::make_unique<VmtDoc>(std::move(loaded.vmt)))) {
        if (complain) noteMissing(key);
        return error_;
    }
    ++stats_.loads;
    return add(std::move(material), key);
}

Material* MaterialDict::create(std::string_view name, std::unique_ptr<VmtDoc> source) {
    NormalizedName key;
    if (!NormalizeName(name, key)) return nullptr;
    key.manual = true;
    const bool taken = names_.find(key) != NameTable::kNotFound;
    auto material = std::make_unique<Material>(*this, std::string(key.view()), kManualGroup, true);
    material->setSource(std::move(source));
    Material* added = add(std::move(material), key);
    if (added && taken) ++shadowed_;
    return added;
}

Material* MaterialDict::findManual(std::string_view name) const {
    NormalizedName key;
    if (!NormalizeName(name, key)) return nullptr;
    key.manual = true;
    const uint32_t found = names_.find(key);
    return found == NameTable::kNotFound ? nullptr : slots_[found].get();
}

Material* MaterialDict::at(MaterialHandle handle) const {
    return handle < slots_.size() ? slots_[handle].get() : nullptr;
}

MaterialHandle MaterialDict::first() const {
    for (size_t i = 0; i < slots_.size(); ++i)
        if (slots_[i]) return static_cast<MaterialHandle>(i);
    return kInvalidMaterial;
}

MaterialHandle MaterialDict::next(MaterialHandle handle) const {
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
    return NormalizeName(name, key) && missingNames_.find(key) != NameTable::kNotFound;
}

void MaterialDict::noteMissingName(std::string_view name) {
    NormalizedName key;
    if (NormalizeName(name, key)) noteMissing(key);
}

void MaterialDict::clearMissing() {
    missing_.clear();
    missingNames_ = NameTable();
}

uint16_t MaterialDict::varSymbol(std::string_view name, bool create) {
    std::string lower(name);
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto it = varSymbols_.find(lower);
    if (it != varSymbols_.end()) return it->second;
    if (!create || varSymbols_.size() >= kMaxVarSymbols) return kInvalidVarSymbol;
    const uint16_t symbol = static_cast<uint16_t>(varSymbols_.size());
    varSymbols_.emplace(std::move(lower), symbol);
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
    const MaterialHandle handle = material->handle();
    if (handle >= slots_.size() || slots_[handle].get() != material) return;
    const NormalizedName key = keyOf(material->nameString(), material->IsManuallyCreated());
    if (names_.find(key) != handle) {
        if (shadowed_ > 0) --shadowed_;
    } else if (!passNameOn(key, handle)) {
        names_.erase(key);
    }
    slots_[handle].reset();
    freeHandles_.push_back(handle);
    --live_;
}

}   // namespace g64ms
