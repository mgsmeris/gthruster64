// The IVTFTexture a texture regenerator writes its pixels into: memory for every frame, face and
// mip of a texture of the size and format the regenerator was asked for. Unlike the game's, it
// is never read from or written to a file, and it does no global scratch work: any thread may use
// its own.
#pragma once
#include "../../core/g64core.h"
#include "gmod_interfaces.h"

#include <vector>

namespace g64tex {

class ScratchVtf final : public gmod::IVTFTexture {
public:
    using Rect = gmod::Rect;

    // Functions the offline VTF tools use (spheremaps, post-processing, cubemap border matching) are not
    // implemented: no game code path calls them. They leave the texture unchanged and log once.
    bool Init(int width, int height, int depth, ImageFormat format, int flags, int frameCount, int forceMipCount) override;
    void SetBumpScale(float scale) override { bumpScale_ = scale; }
    void SetReflectivity(const gmod::Vector3& reflectivity) override { reflectivity_ = reflectivity; }
    void InitLowResImage(int width, int height, ImageFormat format) override;
    void* SetResourceData(uint32_t type, const void* data, size_t bytes) override;
    void* GetResourceData(uint32_t type, size_t* bytes) const override;
    bool HasResourceEntry(uint32_t type) const override { return findResource(type) != nullptr; }
    unsigned int GetResourceTypes(uint32_t* types, int capacity) const override;
    bool Unserialize(gmod::CUtlBuffer& buffer, bool headerOnly, int skipMipLevels) override;
    bool Serialize(gmod::CUtlBuffer& buffer) override;
    void LowResFileInfo(int* startLocation, int* sizeInBytes) const override;
    void ImageFileInfo(int frame, int face, int mip, int* startLocation, int* sizeInBytes) const override;
    int FileSize(int mipSkipCount) const override;
    int Width() const override { return width_; }
    int Height() const override { return height_; }
    int Depth() const override { return depth_; }
    int MipCount() const override { return mips_; }
    int RowSizeInBytes(int mipLevel) const override;
    int FaceSizeInBytes(int mipLevel) const override;
    ImageFormat Format() const override { return format_; }
    int FaceCount() const override { return faces_; }
    int FrameCount() const override { return frames_; }
    int Flags() const override { return flags_; }
    float BumpScale() const override { return bumpScale_; }
    int LowResWidth() const override { return lowResWidth_; }
    int LowResHeight() const override { return lowResHeight_; }
    ImageFormat LowResFormat() const override { return lowResFormat_; }
    const gmod::Vector3& Reflectivity() const override { return reflectivity_; }
    bool IsCubeMap() const override { return (flags_ & VtfFlagEnvMap) != 0; }
    bool IsNormalMap() const override { return (flags_ & VtfFlagNormal) != 0; }
    bool IsVolumeTexture() const override { return depth_ > 1; }
    void ComputeMipLevelDimensions(int mipLevel, int* width, int* height, int* depth) const override;
    int ComputeMipSize(int mipLevel) const override;
    void ComputeMipLevelSubRect(Rect* source, int mipLevel, Rect* subRect) const override;
    int ComputeFaceSize(int startingMipLevel) const override;
    int ComputeTotalSize() const override;
    unsigned char* ImageData() override { return image_.data(); }
    unsigned char* ImageData(int frame, int face, int mipLevel) override;
    unsigned char* ImageData(int frame, int face, int mipLevel, int x, int y, int z) override;
    unsigned char* LowResImageData() override { return lowRes_.data(); }
    void ConvertImageFormat(ImageFormat format, bool normalToDuDv) override;
    void GenerateSpheremap(gmod::LookDir lookDir) override;
    void GenerateHemisphereMap(unsigned char* sphereMapBitsRgba, int targetWidth, int targetHeight, gmod::LookDir lookDir, int frame) override;
    void FixCubemapFaceOrientation() override;
    void GenerateMipmaps() override;
    void PutOneOverMipLevelInAlpha() override;
    void ComputeReflectivity() override;
    void ComputeAlphaFlags() override;
    bool ConstructLowResImage() override;
    void PostProcess(bool generateSpheremap, gmod::LookDir lookDir, bool allowFixCubemapOrientation) override;
    void MatchCubeMapBorders(int stage, ImageFormat finalFormat, bool skybox) override;
    void SetAlphaTestThreshholds(float base, float highFrequency) override;
    void SetPostProcessingSettings(const gmod::VtfProcessingOptions* options) override;

    // The log that unsupported tool calls report to (null: silent).
    static void setCore(const G64Core* core);

private:
    static constexpr int VtfFlagNormal = 0x80, VtfFlagEnvMap = 0x4000, VtfFlagNoMip = 0x100;
    struct Resource {
        uint32_t type;
        std::vector<uint8_t> bytes;
    };

    const Resource* findResource(uint32_t type) const;
    uint64_t mipOffset(int mip) const;
    void mipDimensions(int mip, uint32_t& width, uint32_t& height, uint32_t& depth) const;
    void reportUnsupported(const char* function) const;
    bool decodeMip(int frame, int face, int mip, std::vector<float>& pixels) const;
    bool encodeMip(int frame, int face, int mip, const std::vector<float>& pixels);

    int width_ = 0, height_ = 0, depth_ = 1, mips_ = 1, frames_ = 1, faces_ = 1, flags_ = 0;
    ImageFormat format_ = ImageFormat::Unknown;
    float bumpScale_ = 1.0f;
    gmod::Vector3 reflectivity_ = {1, 1, 1};
    std::vector<uint8_t> image_;       // frame, then face, then mip from the largest down
    uint64_t faceBytes_ = 0;           // bytes of one face with all its mips
    ImageFormat lowResFormat_ = ImageFormat::Unknown;
    int lowResWidth_ = 0, lowResHeight_ = 0;
    std::vector<uint8_t> lowRes_;
    std::vector<Resource> resources_;
    float alphaTestBase_ = 0, alphaTestHighFrequency_ = 0;
    gmod::VtfProcessingOptions options_ = {};
};

}   // namespace g64tex
