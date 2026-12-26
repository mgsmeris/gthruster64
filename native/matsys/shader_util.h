// IShaderUtil ("VShaderUtil001"): what the shader API (sa12) asks of the material system. In GMod it is the second
// base of CMaterialSystem (36 slots, docs/gmod-materialsystem.md); sa12 reaches it through the factory it was
// connected with, so the layout is forced by it. Not queued: every mesh hook answers "go ahead".
#pragma once
#include <algorithm>
#include <atomic>
#include <iterator>

#include "materialsystem/materialsystem_config.h"
#include "shaderapi/ishaderutil.h"

#include "clear_buffer_quad.h"
#include "color_correction.h"
#include "immediate_context.h"
#include "draw_run.h"
#include "lightmaps.h"
#include "shader_services.h"

namespace g64ms {

// Who knows the render targets of the context that is drawing (IShaderUtil::GetRenderTargetEx).
class RenderTargetSource {
public:
    virtual ~RenderTargetSource() = default;
    virtual ITexture* renderTarget(int id) const = 0;
};

class ShaderUtil final : public IShaderUtil {
public:
    ShaderUtil(MaterialSystem_Config_t& config, LightmapPages& lightmaps) : config_(config), lightmaps_(lightmaps) {}

    // IAppSystem
    bool Connect(CreateInterfaceFn) override { return true; }
    void Disconnect() override {}
    void* QueryInterface(const char*) override { return nullptr; }
    InitReturnVal_t Init() override { return INIT_OK; }
    void Shutdown() override {}

    MaterialSystem_Config_t& GetConfig() override { return config_; }
    bool ConvertImageFormat(unsigned char* src, ImageFormat srcFormat, unsigned char* dst, ImageFormat dstFormat, int width, int height,
                            int srcStride, int dstStride) override;
    int GetMemRequired(int width, int height, int depth, ImageFormat format, bool mipmap) override;
    const ImageFormatInfo_t& ImageFormatInfo(ImageFormat format) const override;
    void BindStandardTexture(Sampler_t sampler, StandardTextureId_t id) override;
    void GetLightmapDimensions(int* width, int* height) override;
    void ReleaseShaderObjects() override {}
    void RestoreShaderObjects(CreateInterfaceFn, int) override {}
    bool IsInStubMode() override { return false; }
    bool InFlashlightMode() const override { return flashlightMode_; }
    void NoteAnisotropicLevel(int level) override { anisotropicLevel_ = level; }
    bool InEditorMode() const override { return false; }
    ::MorphFormat_t GetBoundMorphFormat() override { return boundMorphFormat_; }
    ::ITexture* GetRenderTargetEx(int id) override;
    void DrawClearBufferQuad(unsigned char r, unsigned char g, unsigned char b, unsigned char a, bool clearColour, bool clearAlpha, bool clearDepth) override;
    bool OnDrawMesh(IMesh*, int, int) override { return true; }
    bool OnDrawMesh(IMesh*, CPrimList*, int) override { return true; }
    bool OnSetFlexMesh(IMesh*, IMesh*, int) override { return true; }
    bool OnSetColorMesh(IMesh*, IMesh*, int) override { return true; }
    bool OnSetPrimitiveType(IMesh*, MaterialPrimitiveType_t) override { return true; }
    bool OnFlushBufferedPrimitives() override { return true; }
    void SyncMatrices() override {}
    void SyncMatrix(MaterialMatrixMode_t) override {}
    void BindStandardVertexTexture(VertexTextureSampler_t sampler, StandardTextureId_t id) override;
    void GetStandardTextureDimensions(int* width, int* height, StandardTextureId_t id) override;
    int MaxHWMorphBatchCount() const override { return 0; }
    void GetCurrentColorCorrection(ShaderColorCorrectionInfo_t* info) override;
    void OnThreadEvent(uint32) override {}
    MaterialThreadMode_t GetThreadMode() override { return MATERIAL_SINGLE_THREADED; }
    bool IsRenderThreadSafe() override { return true; }
    void UncacheUnusedMaterials(bool) override {}

    int anisotropicLevel() const { return anisotropicLevel_; }
    void setShaderApi(IShaderAPI* api) { api_ = api; }
    // The pieces DrawClearBufferQuad and GetRenderTargetEx need; neither is owned.
    void setClearBufferQuad(ClearBufferQuad* quad, ImmediateContext* context) { clearQuad_ = quad; clearContext_ = context; }
    void setRenderTargetSource(const RenderTargetSource* source) { targets_ = source; }
    void setFlashlightMode(bool enabled) { flashlightMode_ = enabled; }
    // Where the colour-correction pass reads its weights from; null reports no correction.
    void setColorCorrection(IColorCorrectionSystem* system) { colorCorrection_ = system; }
    IColorCorrectionSystem* colorCorrection() const { return colorCorrection_; }
    // Where the standard textures come from that are files or have a name of their own.
    void setTextures(TextureServices* textures) { textures_ = textures; }
    // What TEXTURE_FRAME_BUFFER_FULL_TEXTURE_0 and _1 bind (stock 0x34A48); null: they bind nothing. Not owned, as in stock.
    static constexpr int kFrameBufferCopies = 2;
    void setFrameBufferCopy(int index, ITexture* texture) { if (index >= 0 && index < kFrameBufferCopies) frameBufferCopies_[index] = texture; }
    // The cubemap TEXTURE_LOCAL_ENV_CUBEMAP binds: the one the map's env_cubemap entity nearest the surface chose.
    void setLocalCubemap(intptr_t handle) { localCubemap_ = handle; }
    intptr_t localCubemap() const { return localCubemap_; }
    // The format of the morph the context bound (0: none); the shader API reports it to the shaders.
    void setBoundMorphFormat(int format) { boundMorphFormat_ = format; }
    // A parallel run's worker utility (parallel_draws.h): everything of `from` but the API it binds through.
    void copySettingsFrom(const ShaderUtil& from) {
        clearQuad_ = from.clearQuad_; clearContext_ = from.clearContext_; targets_ = from.targets_;
        colorCorrection_ = from.colorCorrection_; textures_ = from.textures_;
        shadowNoise_.store(from.shadowNoise_.load()); identityLightwarp_.store(from.identityLightwarp_.load());
        morphAccumulator_.store(from.morphAccumulator_.load()); morphWeights_.store(from.morphWeights_.load());
        std::copy(std::begin(from.frameBufferCopies_), std::end(from.frameBufferCopies_), frameBufferCopies_);
        anisotropicLevel_ = from.anisotropicLevel_; flashlightMode_ = from.flashlightMode_;
        localCubemap_ = from.localCubemap_; boundMorphFormat_ = from.boundMorphFormat_;
    }

private:
    // The texture of a name (a game file or a render target), held in `slot` once loaded.
    ITexture* heldTexture(std::atomic<ITexture*>& slot, const char* name, const char* group);
    // The render target of a morph standard texture id; null for any other id, or without textures.
    ITexture* morphTexture(StandardTextureId_t id);

    MaterialSystem_Config_t& config_;
    LightmapPages& lightmaps_;
    IShaderAPI* api_ = nullptr;
    ClearBufferQuad* clearQuad_ = nullptr;
    ImmediateContext* clearContext_ = nullptr;
    const RenderTargetSource* targets_ = nullptr;
    IColorCorrectionSystem* colorCorrection_ = nullptr;
    TextureServices* textures_ = nullptr;
    std::atomic<ITexture*> shadowNoise_{nullptr}, identityLightwarp_{nullptr};   // TEXTURE_SHADOW_NOISE_2D, TEXTURE_IDENTITY_LIGHTWARP
    std::atomic<ITexture*> morphAccumulator_{nullptr}, morphWeights_{nullptr};
    ITexture* frameBufferCopies_[kFrameBufferCopies] = {};
    int anisotropicLevel_ = 1;
    bool flashlightMode_ = false;
    intptr_t localCubemap_ = 0;
    int boundMorphFormat_ = 0;
};

}   // namespace g64ms
