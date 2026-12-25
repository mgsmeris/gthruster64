// The ITexture the game holds for one of our textures: the 30-slot front of gmod_interfaces.h
// over a Texture. The semantics of each slot follow the stock CTexture where its disassembly
// was read (IsTranslucent, IsMipmapped, GetLowResColorSample, GetResourceData, the reference
// counting rules, GetNormalDecodeMode); the others are noted at their definition.
#pragma once
#include <atomic>
#include "gmod_interfaces.h"
#include "scratch_vtf.h"
#include "texture_system.h"

namespace g64tex {

class TextureFront final : public gmod::ITexture, public Texture::Front {
public:
    // The front of `texture`, made on first use. It lives as long as the texture does.
    static TextureFront* of(TextureSystem& system, Texture* texture);
    // The texture behind an ITexture the game passes back, or null if it is not one of ours.
    // Called for every texture a draw binds: the class is final and ITexture its first base, so an object whose first pointer is
    // TextureFront's ITexture table is one of ours; dynamic_cast answers only for anything else.
    static TextureFront* from(gmod::ITexture* texture) {
        if (!texture) return nullptr;
        const void* table = s_table.load(std::memory_order_relaxed);
        if (table && *reinterpret_cast<const void* const*>(texture) == table) return static_cast<TextureFront*>(texture);
        return dynamic_cast<TextureFront*>(texture);
    }

    Texture& texture() const { return *texture_; }

    const char* GetName() const override { return texture_->name().c_str(); }
    int GetMappingWidth() const override;
    int GetMappingHeight() const override;
    int GetActualWidth() const override;
    int GetActualHeight() const override;
    int GetNumAnimationFrames() const override;
    bool IsTranslucent() const override;
    bool IsMipmapped() const override;
    void GetLowResColorSample(float s, float t, float* color) const override;
    void* GetResourceData(uint32_t type, size_t* bytes) const override;
    void IncrementReferenceCount() override { texture_->addRef(); }
    void DecrementReferenceCount() override { system_.release(texture_); }
    void SetTextureRegenerator(gmod::ITextureRegenerator* regenerator) override;
    void Download(gmod::Rect* rect, int additionalCreationFlags) override;
    int GetApproximateVidMemBytes() const override;
    // The texture named "error" is a texture like any other in stock: only one that shows it for want of its file is an error.
    bool IsError() const override { return failed() && texture_->name() != "error"; }
    bool IsVolumeTexture() const override;
    int GetMappingDepth() const override;
    int GetActualDepth() const override;
    ImageFormat GetImageFormat() const override;
    gmod::NormalDecodeMode GetNormalDecodeMode() const override { return gmod::NormalDecodeMode::None; }
    bool IsRenderTarget() const override { return texture_->isRenderTarget(); }
    bool IsCubeMap() const override;
    bool IsNormalMap() const override;
    bool IsProcedural() const override { return texture_->isProcedural(); }
    void DeleteIfUnreferenced() override { system_.removeIfUnreferenced(texture_); }
    void SwapContents(gmod::ITexture* other) override;
    unsigned int GetFlags() const override;
    void ForceLODOverride(int lodsUpOrDown) override;
    bool SaveToFile(const char* fileName) override;
    // The file's; stock (0x3E53E) gives a file that failed 0.5, and textures without a file have none.
    void reflectivity(float& r, float& g, float& b) const;

    void textureDestroyed() override;

private:
    TextureFront(TextureSystem& system, Texture* texture) : system_(system), texture_(texture) {
        s_table.store(*reinterpret_cast<const void* const*>(static_cast<gmod::ITexture*>(this)), std::memory_order_relaxed);
    }
    static inline std::atomic<const void*> s_table{nullptr};   // TextureFront's ITexture table, from the first front made
    ~TextureFront();

    const TextureProps& props() const;
    // Known once the header is read: asked right after FindTexture, a texture without a file said that it was none.
    bool failed() const {
        texture_->waitForHeader();
        return texture_->state() == TextureState::Failed;
    }
    void regenerate(gmod::Rect* rect, uint32_t extraFlags);

    TextureSystem& system_;
    Texture* texture_;
    gmod::ITextureRegenerator* regenerator_ = nullptr;
    ScratchVtf scratch_;           // the pixels a regenerator writes into, kept so that sub-rect updates keep the rest
    bool scratchReady_ = false;
};

}   // namespace g64tex
