#include "color_correction.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace g64ms {

namespace {

constexpr int kColorCorrectionBadSizeMessageBytes = 256;

}   // namespace

ColorCorrectionHandle ColorCorrectionSystem::intern(std::string_view name) {
    std::string key(name);
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto it = symbols_.find(key);
    if (it != symbols_.end()) return it->second;
    const ColorCorrectionHandle handle = symbols_.size() + 1;
    symbols_.emplace(std::move(key), handle);
    return handle;
}

ColorCorrectionSystem::Lookup* ColorCorrectionSystem::find(ColorCorrectionHandle handle) {
    for (auto& lookup : lookups_)
        if (lookup->handle == handle) return lookup.get();
    return nullptr;
}

void ColorCorrectionSystem::Init() {
    defaultHandle_ = intern(kDefaultLookupName);
    defaultWeight_ = 0.0f;
    enabled_ = true;
}

void ColorCorrectionSystem::Shutdown() {
    for (auto& lookup : lookups_) destroy(*lookup);
    lookups_.clear();
}

void ColorCorrectionSystem::unbind(void* texture) {
    for (int slot = 0; slot < kBlendSlots; ++slot) {
        if (bound_[slot] != texture) continue;
        host_.bindLookupTexture(slot, nullptr);
        bound_[slot] = nullptr;
    }
}

void ColorCorrectionSystem::destroy(Lookup& lookup) {
    if (!lookup.texture) return;
    unbind(lookup.texture);
    host_.destroyLookupTexture(lookup.texture);
    lookup.texture = nullptr;
}

void ColorCorrectionSystem::upload(Lookup& lookup) {
    host_.uploadLookupTexture(lookup.texture, lookup.table.get());
}

void ColorCorrectionSystem::fillIdentity(Lookup& lookup) {
    for (int index = 0; index < kLookupEntries; ++index) {
        RGBX5551 color{};
        color.r = index & 31;
        color.g = (index >> 5) & 31;
        color.b = (index >> 10) & 31;
        lookup.table[index] = ExpandColor(color);
    }
}

void ColorCorrectionSystem::sortAndBind() {
    std::stable_sort(lookups_.begin(), lookups_.end(), [](const auto& a, const auto& b) { return a->weight > b->weight; });
    for (int slot = 0; slot < kBlendSlots; ++slot) {
        void* texture = slot < static_cast<int>(lookups_.size()) ? lookups_[slot]->texture : nullptr;
        host_.bindLookupTexture(slot, texture);
        bound_[slot] = texture;
    }
}

ColorCorrectionHandle ColorCorrectionSystem::AddLookup(const char* name) {
    const ColorCorrectionHandle handle = intern(name);
    if (handle == kIdentityLookup) return handle;
    if (find(handle)) return kLookupExists;

    auto lookup = std::make_unique<Lookup>();
    lookup->handle = handle;
    lookup->table = std::make_unique<Color24[]>(kLookupEntries);
    lookup->texture = host_.createLookupTexture(handle);
    Lookup& added = *lookups_.emplace_back(std::move(lookup));
    added.locked = true;
    fillIdentity(added);
    added.locked = false;
    upload(added);
    SetLookupWeight(handle, 1.0f);
    return handle;
}

bool ColorCorrectionSystem::RemoveLookup(ColorCorrectionHandle handle) {
    if (handle == kIdentityLookup) return false;
    const auto it = std::find_if(lookups_.begin(), lookups_.end(), [&](const auto& lookup) { return lookup->handle == handle; });
    if (it == lookups_.end()) return false;
    destroy(**it);
    lookups_.erase(it);
    return true;
}

// Only a larger weight replaces the stored one: several callers asking for the same lookup in a frame give the
// strongest request, and ResetLookupWeights starts the next frame from zero.
void ColorCorrectionSystem::SetLookupWeight(ColorCorrectionHandle handle, float weight) {
    if (handle == kIdentityLookup) {
        defaultWeight_ = weight;
        return;
    }
    if (Lookup* lookup = find(handle); lookup && weight > lookup->weight) lookup->weight = weight;
    sortAndBind();
}

float ColorCorrectionSystem::GetLookupWeight(ColorCorrectionHandle handle) {
    if (handle == kIdentityLookup) return defaultWeight_;
    const Lookup* lookup = find(handle);
    return lookup ? lookup->weight : 0.0f;
}

float ColorCorrectionSystem::GetLookupWeight(int index) {
    if (index == -1) return defaultWeight_;
    if (index < 0 || index >= static_cast<int>(lookups_.size())) return 0.0f;
    return lookups_[index]->weight;
}

void ColorCorrectionSystem::LockLookup() {
    if (!findDefault()) AddLookup(kDefaultLookupName);
    LockLookup(defaultHandle_);
}

void ColorCorrectionSystem::LockLookup(ColorCorrectionHandle handle) {
    if (handle == kIdentityLookup) return;
    if (Lookup* lookup = find(handle)) lookup->locked = true;
}

void ColorCorrectionSystem::UnlockLookup() {
    if (findDefault()) UnlockLookup(defaultHandle_);
}

void ColorCorrectionSystem::UnlockLookup(ColorCorrectionHandle handle) {
    if (handle == kIdentityLookup) return;
    Lookup* lookup = find(handle);
    if (!lookup) return;
    lookup->locked = false;
    upload(*lookup);
}

void ColorCorrectionSystem::SetLookup(RGBX5551 in, Color24 out) {
    if (findDefault()) SetLookup(defaultHandle_, in, out);
}

void ColorCorrectionSystem::SetLookup(ColorCorrectionHandle handle, RGBX5551 in, Color24 out) {
    if (handle == kIdentityLookup) return;
    if (Lookup* lookup = find(handle)) lookup->table[LookupIndex(in)] = out;
}

Color24 ColorCorrectionSystem::GetLookup(RGBX5551 in) {
    if (!findDefault()) AddLookup(kDefaultLookupName);
    return GetLookup(defaultHandle_, in);
}

Color24 ColorCorrectionSystem::GetLookup(ColorCorrectionHandle handle, RGBX5551 in) {
    if (handle == kIdentityLookup) return ExpandColor(in);
    const Lookup* lookup = find(handle);
    return lookup ? lookup->table[LookupIndex(in)] : Color24{0, 0, 0};
}

void ColorCorrectionSystem::LoadLookup(const char* name) {
    if (findDefault()) LoadLookup(defaultHandle_, name);
}

void ColorCorrectionSystem::LoadLookup(ColorCorrectionHandle handle, const char* name) {
    if (handle == kIdentityLookup) return;
    Lookup* lookup = find(handle);
    if (!lookup) return;
    std::vector<uint8_t> bytes;
    if (!host_.readLookupFile(name, bytes)) return;
    if (bytes.size() != kLookupBytes) {
        char message[kColorCorrectionBadSizeMessageBytes];
        std::snprintf(message, sizeof(message), "CColorCorrectionSystem: Raw file '%s' has bad size (%d)\n", name,
                      static_cast<int>(bytes.size()));
        host_.warn(message);
        return;
    }
    std::memcpy(lookup->table.get(), bytes.data(), kLookupBytes);
}

void ColorCorrectionSystem::CopyLookup(const Color24* source) {
    if (findDefault()) CopyLookup(defaultHandle_, source);
}

void ColorCorrectionSystem::CopyLookup(ColorCorrectionHandle handle, const Color24* source) {
    if (handle == kIdentityLookup) return;
    if (Lookup* lookup = find(handle)) std::memcpy(lookup->table.get(), source, kLookupBytes);
}

void ColorCorrectionSystem::ResetLookup() {
    if (findDefault()) ResetLookup(defaultHandle_);
}

void ColorCorrectionSystem::ResetLookup(ColorCorrectionHandle handle) {
    if (handle == kIdentityLookup) return;
    if (Lookup* lookup = find(handle)) fillIdentity(*lookup);
}

void ColorCorrectionSystem::ReleaseTextures() {
    for (auto& lookup : lookups_) host_.releaseLookupTexture(lookup->texture);
}

void ColorCorrectionSystem::RestoreTextures() {
    for (auto& lookup : lookups_) {
        host_.restoreLookupTexture(lookup->texture);
        upload(*lookup);
    }
}

void ColorCorrectionSystem::ResetLookupWeights() {
    defaultWeight_ = 0.0f;
    for (auto& lookup : lookups_) lookup->weight = lookup->resettable ? 0.0f : 1.0f;
}

// The lookups are ordered by weight, so the active ones are a prefix.
int ColorCorrectionSystem::GetNumLookups() {
    int active = 0;
    const int limit = std::min(static_cast<int>(lookups_.size()), kBlendSlots);
    while (active < limit && lookups_[active]->weight > 0.0f) ++active;
    return active;
}

void ColorCorrectionSystem::SetResetable(ColorCorrectionHandle handle, bool resetable) {
    if (Lookup* lookup = find(handle)) lookup->resettable = resetable;
}

void ColorCorrectionSystem::GetCurrentColorCorrection(ShaderColorCorrectionInfo* info) {
    const int active = GetNumLookups();
    info->enabled = enabled_ && (active > 0 || defaultWeight_ != 0.0f);
    info->lookupCount = active;

    const int used = std::min(static_cast<int>(lookups_.size()), kBlendSlots);
    float total = 0.0f;
    for (int i = 0; i < kBlendSlots; ++i) {
        info->lookupWeights[i] = i < used ? lookups_[i]->weight : 0.0f;
        total += info->lookupWeights[i];
    }
    // A sum above one (the stock test is against 0.999) is normalised and leaves nothing for the unlooked
    // picture; below it the remainder is the weight of the picture as rendered.
    if (static_cast<double>(total) > 0.999) {
        info->defaultWeight = 0.0f;
        const float scale = 1.0f / total;
        for (float& weight : info->lookupWeights) weight *= scale;
    } else {
        info->defaultWeight = 1.0f - total;
    }
}

}   // namespace g64ms
