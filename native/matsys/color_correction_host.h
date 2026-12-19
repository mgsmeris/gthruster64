// The colour-correction system on the shader API: the lookup volumes are 32x32x32 textures, the four heaviest sit in the standard
// textures TEXTURE_COLOR_CORRECTION_VOLUME_0..3, and the stock ColorCorrection shader (the pass the engine draws over the finished
// frame) blends them with the weights ShaderUtil::GetCurrentColorCorrection reports.
//
// The game thread edits lookups while the render thread reads the weights, so the system is served through a facade that takes
// one lock per call.
#pragma once
#include <mutex>

#include "shaderapi/ishaderapi.h"

#include "color_correction.h"
#include "game_files.h"

namespace g64ms {

class ShaderApiColorCorrectionHost final : public ColorCorrectionHost {
public:
    ShaderApiColorCorrectionHost(IShaderAPI& api, VmtFileSource& files) : api_(api), files_(files) {}

    void* createLookupTexture(ColorCorrectionHandle handle) override;
    void destroyLookupTexture(void* texture) override;
    void uploadLookupTexture(void* texture, const Color24* table) override;
    void releaseLookupTexture(void* texture) override;
    void restoreLookupTexture(void* texture) override;
    void bindLookupTexture(int slot, void* texture) override;
    bool readLookupFile(const char* name, std::vector<uint8_t>& bytes) override;
    void warn(const char* text) override;

private:
    // A texture handle travels through the system as a pointer-sized token.
    static ShaderAPITextureHandle_t handleOf(void* texture) { return reinterpret_cast<ShaderAPITextureHandle_t>(texture); }

    IShaderAPI& api_;
    VmtFileSource& files_;
};

// IColorCorrectionSystem with every call under one lock.
class LockedColorCorrection final : public IColorCorrectionSystem {
public:
    explicit LockedColorCorrection(IColorCorrectionSystem& inner) : inner_(inner) {}

    void Init() override { const Guard guard(lock_); inner_.Init(); }
    void Shutdown() override { const Guard guard(lock_); inner_.Shutdown(); }
    ColorCorrectionHandle AddLookup(const char* name) override { const Guard guard(lock_); return inner_.AddLookup(name); }
    bool RemoveLookup(ColorCorrectionHandle handle) override { const Guard guard(lock_); return inner_.RemoveLookup(handle); }
    void SetLookupWeight(ColorCorrectionHandle handle, float weight) override { const Guard guard(lock_); inner_.SetLookupWeight(handle, weight); }
    float GetLookupWeight(ColorCorrectionHandle handle) override { const Guard guard(lock_); return inner_.GetLookupWeight(handle); }
    float GetLookupWeight(int index) override { const Guard guard(lock_); return inner_.GetLookupWeight(index); }
    void LockLookup() override { const Guard guard(lock_); inner_.LockLookup(); }
    void LockLookup(ColorCorrectionHandle handle) override { const Guard guard(lock_); inner_.LockLookup(handle); }
    void UnlockLookup() override { const Guard guard(lock_); inner_.UnlockLookup(); }
    void UnlockLookup(ColorCorrectionHandle handle) override { const Guard guard(lock_); inner_.UnlockLookup(handle); }
    void SetLookup(RGBX5551 in, Color24 out) override { const Guard guard(lock_); inner_.SetLookup(in, out); }
    void SetLookup(ColorCorrectionHandle handle, RGBX5551 in, Color24 out) override { const Guard guard(lock_); inner_.SetLookup(handle, in, out); }
    Color24 GetLookup(RGBX5551 in) override { const Guard guard(lock_); return inner_.GetLookup(in); }
    Color24 GetLookup(ColorCorrectionHandle handle, RGBX5551 in) override { const Guard guard(lock_); return inner_.GetLookup(handle, in); }
    void LoadLookup(const char* name) override { const Guard guard(lock_); inner_.LoadLookup(name); }
    void LoadLookup(ColorCorrectionHandle handle, const char* name) override { const Guard guard(lock_); inner_.LoadLookup(handle, name); }
    void CopyLookup(const Color24* source) override { const Guard guard(lock_); inner_.CopyLookup(source); }
    void CopyLookup(ColorCorrectionHandle handle, const Color24* source) override { const Guard guard(lock_); inner_.CopyLookup(handle, source); }
    void ResetLookup(ColorCorrectionHandle handle) override { const Guard guard(lock_); inner_.ResetLookup(handle); }
    void ResetLookup() override { const Guard guard(lock_); inner_.ResetLookup(); }
    void ReleaseTextures() override { const Guard guard(lock_); inner_.ReleaseTextures(); }
    void RestoreTextures() override { const Guard guard(lock_); inner_.RestoreTextures(); }
    void ResetLookupWeights() override { const Guard guard(lock_); inner_.ResetLookupWeights(); }
    int GetNumLookups() override { const Guard guard(lock_); return inner_.GetNumLookups(); }
    Color24 ConvertToColor24(RGBX5551 in) override { const Guard guard(lock_); return inner_.ConvertToColor24(in); }
    void SetResetable(ColorCorrectionHandle handle, bool resetable) override { const Guard guard(lock_); inner_.SetResetable(handle, resetable); }
    void EnableColorCorrection(bool enable) override { const Guard guard(lock_); inner_.EnableColorCorrection(enable); }
    void GetCurrentColorCorrection(ShaderColorCorrectionInfo* info) override { const Guard guard(lock_); inner_.GetCurrentColorCorrection(info); }

private:
    using Guard = std::lock_guard<std::mutex>;

    IColorCorrectionSystem& inner_;
    std::mutex lock_;
};

// The system, its host and the facade, created with the render backend.
class ColorCorrectionService {
public:
    ColorCorrectionService(IShaderAPI& api, VmtFileSource& files) : host_(api, files), system_(host_), front_(system_) {}

    IColorCorrectionSystem& front() { return front_; }

private:
    ShaderApiColorCorrectionHost host_;
    ColorCorrectionSystem system_;
    LockedColorCorrection front_;
};

}   // namespace g64ms
