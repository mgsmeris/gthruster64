// What a texture name stands for besides a texture of that name, as the lookup of the stock texture manager has it (0x4D5B0): a name that
// is not in use may be an alias of another, or "[lightmapN]", a lightmap page of the engine. Every lookup goes through it: the
// game's, a material's and a prop's $lightmap.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "render/textures/gmod_interfaces.h"

namespace g64ms {

// The ITexture of the lightmap page (stock's class over a bare handle, vtable 0xB64E0): it knows its name and nothing of its picture.
class LightmapPageTexture final : public g64tex::gmod::ITexture {
public:
    LightmapPageTexture(std::string name, int page) : name_(std::move(name)), page_(page) {}
    int page() const { return page_; }
    // Null for a texture of another kind.
    static LightmapPageTexture* from(g64tex::gmod::ITexture* texture) {
        const void* table = s_table.load(std::memory_order_relaxed);
        return table && texture && *reinterpret_cast<const void* const*>(texture) == table ? static_cast<LightmapPageTexture*>(texture) : nullptr;
    }
    void publish() { s_table.store(*reinterpret_cast<const void* const*>(static_cast<g64tex::gmod::ITexture*>(this)), std::memory_order_relaxed); }
    bool isUsed() const { return references_.load(std::memory_order_relaxed) > 0; }

    const char* GetName() const override { return name_.c_str(); }
    int GetMappingWidth() const override { return 1; }
    int GetMappingHeight() const override { return 1; }
    int GetActualWidth() const override { return 1; }
    int GetActualHeight() const override { return 1; }
    int GetNumAnimationFrames() const override { return 1; }
    bool IsTranslucent() const override { return false; }
    bool IsMipmapped() const override { return false; }
    void GetLowResColorSample(float, float, float*) const override {}
    void* GetResourceData(uint32_t, size_t*) const override { return nullptr; }
    void IncrementReferenceCount() override { references_.fetch_add(1, std::memory_order_relaxed); }
    void DecrementReferenceCount() override { references_.fetch_sub(1, std::memory_order_relaxed); }
    void SetTextureRegenerator(g64tex::gmod::ITextureRegenerator*) override {}
    void Download(g64tex::gmod::Rect*, int) override {}
    int GetApproximateVidMemBytes() const override { return 32; }
    bool IsError() const override { return false; }
    bool IsVolumeTexture() const override { return false; }
    int GetMappingDepth() const override { return 1; }
    int GetActualDepth() const override { return 1; }
    g64tex::ImageFormat GetImageFormat() const override { return g64tex::ImageFormat::Unknown; }
    g64tex::gmod::NormalDecodeMode GetNormalDecodeMode() const override { return g64tex::gmod::NormalDecodeMode::None; }
    bool IsRenderTarget() const override { return false; }
    bool IsCubeMap() const override { return false; }
    bool IsNormalMap() const override { return false; }
    bool IsProcedural() const override { return true; }
    void DeleteIfUnreferenced() override {}
    void SwapContents(g64tex::gmod::ITexture*) override {}
    unsigned int GetFlags() const override { return 0; }
    void ForceLODOverride(int) override {}
    bool SaveToFile(const char*) override { return false; }

private:
    static inline std::atomic<const void*> s_table{nullptr};
    std::string name_;
    int page_;
    std::atomic<int> references_{0};
};

// Names are normalised (TextureSystem::normalizeName). Every call from any thread, but for usePages.
class TextureNames {
public:
    void setAlias(std::string alias, std::string realName) {
        std::unique_lock lock(mutex_);
        aliases_[std::move(alias)] = std::move(realName);
        anyAlias_.store(true, std::memory_order_release);
    }
    void removeAlias(const std::string& alias) {
        std::unique_lock lock(mutex_);
        aliases_.erase(alias);
        anyAlias_.store(!aliases_.empty(), std::memory_order_release);
    }
    // The name behind `name`, or none.
    std::optional<std::string> aliased(const std::string& name) const {
        if (!anyAlias_.load(std::memory_order_acquire)) return std::nullopt;
        std::shared_lock lock(mutex_);
        const auto found = aliases_.find(name);
        return found == aliases_.end() ? std::nullopt : std::optional(found->second);
    }

    // What gives the shader API handle of a lightmap page; with every thread that draws stopped.
    void usePages(std::function<intptr_t(int)> handleOf) { handleOf_ = std::move(handleOf); }
    // How many lightmap pages the map has now: only their names make a new texture (0x4E620).
    void setLightmapPages(int count) { lightmapPages_.store(count, std::memory_order_release); }
    // The texture of a name that starts with "[lightmap" and the number of a page, else null. As stock (0x4D69F) what follows the
    // number does not matter, and no number is page 0.
    LightmapPageTexture* lightmapPage(const std::string& name) {
        constexpr std::string_view kPrefix = "[lightmap";
        if (!name.starts_with(kPrefix)) return nullptr;
        std::unique_lock lock(mutex_);
        const auto found = pageTextures_.find(name);
        const int count = lightmapPages_.load(std::memory_order_acquire), page = std::atoi(name.c_str() + kPrefix.size());
        const bool there = page >= 0 && page < count;
        if (found != pageTextures_.end()) return there || found->second->isUsed() ? found->second.get() : nullptr;
        if (!there) return nullptr;
        auto texture = std::make_unique<LightmapPageTexture>(name, page);
        texture->publish();
        return pageTextures_.emplace(name, std::move(texture)).first->second.get();
    }
    intptr_t lightmapHandle(const LightmapPageTexture& texture) const { return handleOf_ ? handleOf_(texture.page()) : 0; }

private:
    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, std::string> aliases_;
    std::atomic<bool> anyAlias_{false};
    std::atomic<int> lightmapPages_{0};
    std::map<std::string, std::unique_ptr<LightmapPageTexture>> pageTextures_;   // each as long as this object: whoever names one holds a pointer
    std::function<intptr_t(int)> handleOf_;
};

}   // namespace g64ms
