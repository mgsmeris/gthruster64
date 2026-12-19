// The binary interfaces of GMod's x64 game DLLs that the texture code has to match slot for slot,
// because client.dll, vguimatsurface.dll and engine.dll (which we do not replace) call them:
//
//   ITexture            30 slots (docs/gmod-materialsystem.md section 6; each slot's body checked in the stock
//                       materialsystem.dll). The game's header has 34: ClearTexture, CreateRenderTargetSurface,
//                       CopyToStagingTexture and SetErrorTexture are absent. There is no virtual destructor.
//   ITextureRegenerator 2 slots; procedural texture owners (vguimatsurface's font pages, client.dll) implement it.
//   IVTFTexture         54 slots (sa12/gmod-vtf.md): the object a regenerator is handed to write pixels into.
//                       The overloads of ImageData sit in the vtable in reverse declaration order, so the
//                       declaration order here is the SDK's.
//
// Nothing else of Valve's layout is kept: the texture system behind these classes is our own.
#pragma once
#include "image_format.h"

#include <cstddef>
#include <cstdint>

namespace g64tex::gmod {

struct Rect {
    int x, y, width, height;
};

// The game's Vector: three floats, no virtual functions.
struct Vector3 {
    float x, y, z;
};

enum class LookDir : int { DownX, DownNegX, DownY, DownNegY, DownZ, DownNegZ };

enum class NormalDecodeMode : int { None, Ati2n, Ati2nAlpha };

// Passed by pointer to SetPostProcessingSettings; cbSize tells the version (32 bytes).
struct VtfProcessingOptions {
    uint32_t size;
    uint32_t flags0;
    uint8_t decayGoal[4];
    uint8_t notDecayMips[4];
    float decayExponentBase[4];
};
static_assert(sizeof(VtfProcessingOptions) == 0x20);

class CUtlBuffer;   // the game's buffer; only its address crosses the interface
class IVTFTexture;
class ITexture;

constexpr ImageFormat kImageFormatDefault = static_cast<ImageFormat>(-2);

class ITextureRegenerator {
public:
    virtual void RegenerateTextureBits(ITexture* texture, IVTFTexture* vtf, Rect* rect) = 0;
    virtual void Release() = 0;
};

class ITexture {
public:
    virtual const char* GetName() const = 0;
    virtual int GetMappingWidth() const = 0;
    virtual int GetMappingHeight() const = 0;
    virtual int GetActualWidth() const = 0;
    virtual int GetActualHeight() const = 0;
    virtual int GetNumAnimationFrames() const = 0;
    virtual bool IsTranslucent() const = 0;
    virtual bool IsMipmapped() const = 0;
    virtual void GetLowResColorSample(float s, float t, float* color) const = 0;
    virtual void* GetResourceData(uint32_t type, size_t* bytes) const = 0;
    virtual void IncrementReferenceCount() = 0;
    virtual void DecrementReferenceCount() = 0;
    virtual void SetTextureRegenerator(ITextureRegenerator* regenerator) = 0;
    virtual void Download(Rect* rect = nullptr, int additionalCreationFlags = 0) = 0;
    virtual int GetApproximateVidMemBytes() const = 0;
    virtual bool IsError() const = 0;
    virtual bool IsVolumeTexture() const = 0;
    virtual int GetMappingDepth() const = 0;
    virtual int GetActualDepth() const = 0;
    virtual ImageFormat GetImageFormat() const = 0;
    virtual NormalDecodeMode GetNormalDecodeMode() const = 0;
    virtual bool IsRenderTarget() const = 0;
    virtual bool IsCubeMap() const = 0;
    virtual bool IsNormalMap() const = 0;
    virtual bool IsProcedural() const = 0;
    virtual void DeleteIfUnreferenced() = 0;
    virtual void SwapContents(ITexture* other) = 0;
    virtual unsigned int GetFlags() const = 0;
    virtual void ForceLODOverride(int lodsUpOrDown) = 0;
    virtual bool SaveToFile(const char* fileName) = 0;

protected:
    ~ITexture() = default;
};

class IVTFTexture {
public:
    virtual ~IVTFTexture() = default;
    virtual bool Init(int width, int height, int depth, ImageFormat format, int flags, int frameCount, int forceMipCount = -1) = 0;
    virtual void SetBumpScale(float scale) = 0;
    virtual void SetReflectivity(const Vector3& reflectivity) = 0;
    virtual void InitLowResImage(int width, int height, ImageFormat format) = 0;
    virtual void* SetResourceData(uint32_t type, const void* data, size_t bytes) = 0;
    virtual void* GetResourceData(uint32_t type, size_t* bytes) const = 0;
    virtual bool HasResourceEntry(uint32_t type) const = 0;
    virtual unsigned int GetResourceTypes(uint32_t* types, int capacity) const = 0;
    virtual bool Unserialize(CUtlBuffer& buffer, bool headerOnly = false, int skipMipLevels = 0) = 0;
    virtual bool Serialize(CUtlBuffer& buffer) = 0;
    virtual void LowResFileInfo(int* startLocation, int* sizeInBytes) const = 0;
    virtual void ImageFileInfo(int frame, int face, int mip, int* startLocation, int* sizeInBytes) const = 0;
    virtual int FileSize(int mipSkipCount = 0) const = 0;
    virtual int Width() const = 0;
    virtual int Height() const = 0;
    virtual int Depth() const = 0;
    virtual int MipCount() const = 0;
    virtual int RowSizeInBytes(int mipLevel) const = 0;
    virtual int FaceSizeInBytes(int mipLevel) const = 0;
    virtual ImageFormat Format() const = 0;
    virtual int FaceCount() const = 0;
    virtual int FrameCount() const = 0;
    virtual int Flags() const = 0;
    virtual float BumpScale() const = 0;
    virtual int LowResWidth() const = 0;
    virtual int LowResHeight() const = 0;
    virtual ImageFormat LowResFormat() const = 0;
    virtual const Vector3& Reflectivity() const = 0;
    virtual bool IsCubeMap() const = 0;
    virtual bool IsNormalMap() const = 0;
    virtual bool IsVolumeTexture() const = 0;
    virtual void ComputeMipLevelDimensions(int mipLevel, int* width, int* height, int* depth) const = 0;
    virtual int ComputeMipSize(int mipLevel) const = 0;
    virtual void ComputeMipLevelSubRect(Rect* source, int mipLevel, Rect* subRect) const = 0;
    virtual int ComputeFaceSize(int startingMipLevel = 0) const = 0;
    virtual int ComputeTotalSize() const = 0;
    virtual unsigned char* ImageData() = 0;
    virtual unsigned char* ImageData(int frame, int face, int mipLevel) = 0;
    virtual unsigned char* ImageData(int frame, int face, int mipLevel, int x, int y, int z = 0) = 0;
    virtual unsigned char* LowResImageData() = 0;
    virtual void ConvertImageFormat(ImageFormat format, bool normalToDuDv) = 0;
    virtual void GenerateSpheremap(LookDir lookDir = LookDir::DownZ) = 0;
    virtual void GenerateHemisphereMap(unsigned char* sphereMapBitsRgba, int targetWidth, int targetHeight, LookDir lookDir, int frame) = 0;
    virtual void FixCubemapFaceOrientation() = 0;
    virtual void GenerateMipmaps() = 0;
    virtual void PutOneOverMipLevelInAlpha() = 0;
    virtual void ComputeReflectivity() = 0;
    virtual void ComputeAlphaFlags() = 0;
    virtual bool ConstructLowResImage() = 0;
    virtual void PostProcess(bool generateSpheremap, LookDir lookDir = LookDir::DownZ, bool allowFixCubemapOrientation = true) = 0;
    virtual void MatchCubeMapBorders(int stage, ImageFormat finalFormat, bool skybox) = 0;
    virtual void SetAlphaTestThreshholds(float base, float highFrequency) = 0;
    virtual void SetPostProcessingSettings(const VtfProcessingOptions* options) = 0;
};

}   // namespace g64tex::gmod
