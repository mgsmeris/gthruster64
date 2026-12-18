// A SubStream that carries its commands out at once on a material system render context (g64ms::IMatRenderContext), in the order
// and with the calls the stock studiorender makes (docs/studiorender-rewrite.md 3.5, stock 0x1800101C0 and the draw functions).
//
// Two owners use it. The renderer's executor runs it on the render thread over the render context, replaying the commands a worker
// recorded into an ordered slot; the stock-interface path of studiorender.dll runs it on the game thread over the context of any material
// system, which is how studiorender draws when the extension of the material system is missing. What differs between the two (how a
// bind token becomes a bound material with the draw's constants, how a geometry is drawn) is the host's.
//
// A stream is a state scope: it changes the model matrix, the bone and light state, the flashlight and the colour stream of the context
// for its draws and puts them back when it is destroyed.
#pragma once
#include "a2_api.h"

#include <vector>

#include "gmod/imatrendercontext.h"

namespace sr {

// What a draw carries beside its material: the colour modulation, and for an eye the constants stock writes into the eye material's
// variables and the `$glint` texture. A host that cannot override a variable for one draw (the stock path) sets the variable on the
// material before the draw and puts the old value back after it.
struct DrawConstants {
    float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    bool hasEye = false;
    EyeShaderParams eye = {};
    TextureHandle glint = nullptr;

    bool modulated() const { return color[0] != 1.0f || color[1] != 1.0f || color[2] != 1.0f || color[3] != 1.0f; }
    bool isDefault() const { return !modulated() && !hasEye && !glint; }
};

class StreamHost {
public:
    virtual ~StreamHost() = default;
    // Binds the material of `token` with `constants` for the draws that follow. Called again whenever the constants change.
    virtual void bind(g64ms::IMatRenderContext& context, BindToken token, const DrawConstants& constants) = 0;
    // Ends the draws of the bind: the stock host puts the variables it changed back.
    virtual void unbind(g64ms::IMatRenderContext& context) { (void)context; }
    // One range of a geometry; `colors` is the colour stream set for the draw, or null.
    virtual void drawGeometry(g64ms::IMatRenderContext& context, GeometryHandle geometry, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount,
                              const ColorStream* colors) = 0;
    // The flex weights of a group (the GPU accumulation of the weight stage). A host without it draws the group unflexed.
    virtual void morphWeights(g64ms::IMatRenderContext& context, GeometryHandle geometry, uint32_t group, const float weights[4], uint32_t record) {
        (void)context; (void)geometry; (void)group; (void)weights; (void)record;
    }
    // `___glintbuildmaterial`, the material the render target glint is drawn with; null when it cannot be made.
    virtual g64ms::IMaterial* glintMaterial() = 0;
    // Writes the 32x32 BGRA image of an eye's glint into a procedural texture. Where this runs is the host's rule.
    virtual void uploadGlintImage(TextureHandle texture, const uint8_t* image) = 0;
};

class ContextStream final : public SubStream {
public:
    ContextStream(g64ms::IMatRenderContext& context, StreamHost& host);
    ~ContextStream() override;
    ContextStream(const ContextStream&) = delete;
    ContextStream& operator=(const ContextStream&) = delete;

    void setLighting(const Vec4* ambientCube, int lightCount, const LightDesc* lights) override;
    void setEyeParams(const EyeShaderParams& params) override;
    void setGlint(const EyeGlintDraw& glint) override;
    void setColorStream(const ColorStream* stream) override;
    void setShadow(const ShadowState* shadow) override;
    void drawDynamic(const DynamicVertex* vertices, uint32_t vertexCount, const uint16_t* indices, uint32_t indexCount) override;
    void bind(BindToken token) override;
    void setColorModulation(const float rgba[4]) override;
    void setModelMatrix(const BoneMatrix& matrix) override;
    void setBonePalette(const BoneMatrix* bones, int count) override;
    void setBoneMap(const uint16_t* slotToBone, int count) override;
    void setNumBoneWeights(int count) override;
    void drawGeometry(GeometryHandle geometry, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount) override;
    void morphWeights(GeometryHandle geometry, uint32_t group, const float weights[4], uint32_t record) override;

private:
    void applyBinding();
    void loadBones();
    void drawGlintTarget(const EyeGlintDraw& glint);

    g64ms::IMatRenderContext& context_;
    StreamHost& host_;
    BindToken token_;
    DrawConstants constants_;
    bool bindingDirty_ = false;
    bool bound_ = false;
    std::vector<BoneMatrix> palette_;
    std::vector<uint16_t> boneMap_;       // empty: slot i is bone i
    bool bonesDirty_ = false;
    bool matrixPushed_ = false;
    bool flashlightOn_ = false;
    bool weightsSet_ = false;
    ColorStream colorStream_;
    bool hasColorStream_ = false;
};

// The most bone matrices of a draw the hardware skinning holds (studio.h MAXSTUDIOBONES for the hardware path).
constexpr int kMaxHardwareBones = 53;

}   // namespace sr
