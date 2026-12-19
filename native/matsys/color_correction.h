// COLORCORRECTION_VERSION_1: the colour-correction lookup tables. A lookup is a 32x32x32 table of RGB bytes
// indexed by a 5-5-5 colour; up to four of them, weighted, are blended by a full-screen pass over the finished
// frame (the pass belongs to the shader side; this object keeps the tables, the weights and what the pass
// needs to know: ShaderColorCorrectionInfo_t and which texture sits in which of the four slots).
//
// The interface is the SDK's IColorCorrectionSystem (29 slots) except that the handle is 64 bits, as in the
// stock DLL (it compares and passes it in full registers). The behaviour is read from the stock
// CColorCorrectionSystem (vtable RVA 0xAD898 in materialsystem.dll, sha256 2f26f006...e788), slot by slot.
//
// The vtable order is the compiler's for these overloads (reversed declaration order inside each overload
// group), which equals the stock one; color_correction_test calls all 29 slots through the raw vtable.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace g64ms {

using ColorCorrectionHandle = uint64_t;
constexpr ColorCorrectionHandle kIdentityLookup = ~0ull;      // "no correction": reads give the input colour back
constexpr ColorCorrectionHandle kLookupExists = 0xFFFFFFFEull;   // what AddLookup returns for a name already added

struct Color24 {
    uint8_t r, g, b;
};

struct RGBX5551 {
    uint16_t r : 5;
    uint16_t g : 5;
    uint16_t b : 5;
    uint16_t x : 1;
};

// What the blend pass reads each frame (SDK ShaderColorCorrectionInfo_t, 0x1C bytes).
struct ShaderColorCorrectionInfo {
    bool enabled;
    int lookupCount;
    float defaultWeight;
    float lookupWeights[4];
};

class IColorCorrectionSystem {
public:
    virtual void Init() = 0;
    virtual void Shutdown() = 0;

    virtual ColorCorrectionHandle AddLookup(const char* name) = 0;
    virtual bool RemoveLookup(ColorCorrectionHandle handle) = 0;

    virtual void SetLookupWeight(ColorCorrectionHandle handle, float weight) = 0;
    virtual float GetLookupWeight(ColorCorrectionHandle handle) = 0;
    virtual float GetLookupWeight(int index) = 0;

    virtual void LockLookup() = 0;
    virtual void LockLookup(ColorCorrectionHandle handle) = 0;

    virtual void UnlockLookup() = 0;
    virtual void UnlockLookup(ColorCorrectionHandle handle) = 0;

    virtual void SetLookup(RGBX5551 in, Color24 out) = 0;
    virtual void SetLookup(ColorCorrectionHandle handle, RGBX5551 in, Color24 out) = 0;

    virtual Color24 GetLookup(RGBX5551 in) = 0;
    virtual Color24 GetLookup(ColorCorrectionHandle handle, RGBX5551 in) = 0;

    virtual void LoadLookup(const char* name) = 0;
    virtual void LoadLookup(ColorCorrectionHandle handle, const char* name) = 0;

    virtual void CopyLookup(const Color24* source) = 0;
    virtual void CopyLookup(ColorCorrectionHandle handle, const Color24* source) = 0;

    virtual void ResetLookup(ColorCorrectionHandle handle) = 0;
    virtual void ResetLookup() = 0;

    virtual void ReleaseTextures() = 0;
    virtual void RestoreTextures() = 0;

    virtual void ResetLookupWeights() = 0;

    virtual int GetNumLookups() = 0;

    virtual Color24 ConvertToColor24(RGBX5551 in) = 0;

    virtual void SetResetable(ColorCorrectionHandle handle, bool resetable) = 0;

    virtual void EnableColorCorrection(bool enable) = 0;

    virtual void GetCurrentColorCorrection(ShaderColorCorrectionInfo* info) = 0;
};

constexpr int kLookupEdge = 32;
constexpr int kLookupEntries = kLookupEdge * kLookupEdge * kLookupEdge;
constexpr size_t kLookupBytes = kLookupEntries * sizeof(Color24);
constexpr int kBlendSlots = 4;
constexpr const char* kDefaultLookupName = "unnamed";

// The index of a colour in a table: blue, green, red from the top bits, as the stock code computes it.
constexpr int LookupIndex(RGBX5551 color) {
    return (color.b << 10) | (color.g << 5) | color.r;
}

// 5 bits to 8 by replicating the top three bits into the bottom.
constexpr Color24 ExpandColor(RGBX5551 color) {
    return {static_cast<uint8_t>((color.r << 3) | (color.r >> 2)), static_cast<uint8_t>((color.g << 3) | (color.g >> 2)),
            static_cast<uint8_t>((color.b << 3) | (color.b >> 2))};
}

// What the system needs from the renderer and the file system.
class ColorCorrectionHost {
public:
    virtual ~ColorCorrectionHost() = default;
    // A 32x32x32 volume texture named "ColorCorrection - <handle>" in the "Other textures" group.
    virtual void* createLookupTexture(ColorCorrectionHandle handle) = 0;
    virtual void destroyLookupTexture(void* texture) = 0;
    virtual void uploadLookupTexture(void* texture, const Color24* table) = 0;   // after UnlockLookup
    virtual void releaseLookupTexture(void* texture) = 0;                       // device lost
    virtual void restoreLookupTexture(void* texture) = 0;
    // Slot 0..3 of the blend pass; null clears the slot.
    virtual void bindLookupTexture(int slot, void* texture) = 0;
    // The file named by the game's raw lookup, through the "GAME" search path.
    virtual bool readLookupFile(const char* name, std::vector<uint8_t>& bytes) = 0;
    virtual void warn(const char* text) = 0;
};

class ColorCorrectionSystem final : public IColorCorrectionSystem {
public:
    explicit ColorCorrectionSystem(ColorCorrectionHost& host) : host_(host) {}
    ~ColorCorrectionSystem() { Shutdown(); }

    void Init() override;
    void Shutdown() override;

    ColorCorrectionHandle AddLookup(const char* name) override;
    bool RemoveLookup(ColorCorrectionHandle handle) override;

    void SetLookupWeight(ColorCorrectionHandle handle, float weight) override;
    float GetLookupWeight(ColorCorrectionHandle handle) override;
    float GetLookupWeight(int index) override;

    void LockLookup() override;
    void LockLookup(ColorCorrectionHandle handle) override;
    void UnlockLookup() override;
    void UnlockLookup(ColorCorrectionHandle handle) override;

    void SetLookup(RGBX5551 in, Color24 out) override;
    void SetLookup(ColorCorrectionHandle handle, RGBX5551 in, Color24 out) override;
    Color24 GetLookup(RGBX5551 in) override;
    Color24 GetLookup(ColorCorrectionHandle handle, RGBX5551 in) override;

    void LoadLookup(const char* name) override;
    void LoadLookup(ColorCorrectionHandle handle, const char* name) override;
    void CopyLookup(const Color24* source) override;
    void CopyLookup(ColorCorrectionHandle handle, const Color24* source) override;
    void ResetLookup(ColorCorrectionHandle handle) override;
    void ResetLookup() override;

    void ReleaseTextures() override;
    void RestoreTextures() override;
    void ResetLookupWeights() override;
    int GetNumLookups() override;
    Color24 ConvertToColor24(RGBX5551 in) override { return ExpandColor(in); }
    void SetResetable(ColorCorrectionHandle handle, bool resetable) override;
    void EnableColorCorrection(bool enable) override { enabled_ = enable; }
    void GetCurrentColorCorrection(ShaderColorCorrectionInfo* info) override;

private:
    struct Lookup {
        ColorCorrectionHandle handle = 0;
        void* texture = nullptr;
        std::unique_ptr<Color24[]> table;
        bool locked = false;
        float weight = 1.0f;
        bool resettable = true;
    };

    Lookup* find(ColorCorrectionHandle handle);
    Lookup* findDefault() { return find(defaultHandle_); }
    ColorCorrectionHandle intern(std::string_view name);
    void fillIdentity(Lookup& lookup);
    void upload(Lookup& lookup);
    void destroy(Lookup& lookup);
    // Keeps the lookups ordered by weight, heaviest first, and puts the first four in the blend slots.
    void sortAndBind();
    void unbind(void* texture);

    ColorCorrectionHost& host_;
    std::vector<std::unique_ptr<Lookup>> lookups_;
    std::unordered_map<std::string, ColorCorrectionHandle> symbols_;
    ColorCorrectionHandle defaultHandle_ = kIdentityLookup;
    float defaultWeight_ = 0.0f;
    bool enabled_ = true;
    void* bound_[kBlendSlots] = {};
};

}   // namespace g64ms
