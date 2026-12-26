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

#include <span>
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

// One active flex of a group: the weights the weight stage made of it (flex.h), for the model's flex record `record`.
struct FlexWeight {
    uint32_t record;
    float values[4];
};

// The flexes of one group of the model being drawn: `count` weights from `first` on, in FlexDraw::weights.
struct FlexGroup {
    GeometryHandle geometry;
    uint32_t group;
    uint32_t first, count;
};

// The flexes of the pass being drawn, its groups in draw order. The host finds the morph of the range being drawn and accumulates the weights of
// its group into it; a range of a group that is not here, or one without a morph, is drawn unflexed. A host may accumulate the groups to
// come in the same pass.
struct FlexDraw {
    std::span<const FlexGroup> groups;
    std::span<const FlexWeight> weights;
    // The place of a group in `groups`, or groups.size().
    size_t find(GeometryHandle geometry, uint32_t group) const {
        size_t i = 0;
        while (i < groups.size() && !(groups[i].geometry == geometry && groups[i].group == group)) ++i;
        return i;
    }
    std::span<const FlexWeight> weightsOf(const FlexGroup& of) const { return weights.subspan(of.first, of.count); }
};

// The flex pass both hosts run over a context's morph interface (stock studiorender's hardware morph path): a morph made from the range's
// flex vertices once, then for each draw the weights are accumulated into it and it is bound; the draws that follow are flexed until it is
// unbound. The morph's vertex ids count from the range's base vertex.
IMorph* createRangeMorph(g64ms::IMatRenderContext& context, const RangeMorph& data);
void bindRangeMorph(g64ms::IMatRenderContext& context, IMorph* morph, const RangeMorph& data, std::span<const FlexWeight> weights);
// The accumulation alone, between BeginMorphAccumulation and EndMorphAccumulation.
void accumulateRangeMorph(g64ms::IMatRenderContext& context, IMorph* morph, const RangeMorph& data, std::span<const FlexWeight> weights);
void unbindRangeMorph(g64ms::IMatRenderContext& context);

class StreamHost {
public:
    virtual ~StreamHost() = default;
    // Binds the material of `token` with `constants` for the draws that follow. Called again whenever the constants change.
    virtual void bind(g64ms::IMatRenderContext& context, BindToken token, const DrawConstants& constants) = 0;
    // Ends the draws of the bind: the stock host puts the variables it changed back.
    virtual void unbind(g64ms::IMatRenderContext& context) { (void)context; }
    // One range of a geometry; `colors` is the colour stream set for the draw, or null, `flex` the flexes of the group the draw is in, or null.
    virtual void drawGeometry(g64ms::IMatRenderContext& context, GeometryHandle geometry, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount,
                              const ColorStream* colors, const FlexDraw* flex) = 0;
    // The draws that follow are a static prop's model pass (SubStream::setGroupable), until it is called with false.
    virtual void groupDraws(bool on) { (void)on; }
    // Whether bind() calls the material's proxies, as the stock material system's does. Else they have run on the game thread.
    virtual bool bindRunsProxies() const { return false; }
    // `___glintbuildmaterial`, the material the render target glint is drawn with; null when it cannot be made.
    virtual g64ms::IMaterial* glintMaterial() = 0;
    // Writes the 32x32 BGRA image of an eye's glint into a procedural texture. Where this runs is the host's rule.
    virtual void uploadGlintImage(TextureHandle texture, const uint8_t* image) = 0;
};

class ContextStream : public SubStream {
public:
    ContextStream(g64ms::IMatRenderContext& context, StreamHost& host);
    ~ContextStream() override;
    ContextStream(const ContextStream&) = delete;
    ContextStream& operator=(const ContextStream&) = delete;

    void setLighting(const Vec4* ambientCube, int lightCount, const LightDesc* lights) override;
    static void setAmbientCube(g64ms::IMatRenderContext& context, const Vec4* ambientCube);
    static void setLocalLights(g64ms::IMatRenderContext& context, int lightCount, const LightDesc* lights);
    static void setFlashlight(g64ms::IMatRenderContext& context, const ShadowState& shadow);
    void setEyeParams(const EyeShaderParams& params) override;
    void setGlint(const EyeGlintDraw& glint) override;
    void setColorStream(const ColorStream* stream) override;
    void setGroupable(bool on) override;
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
    void pushModelMatrix();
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
    static constexpr uint16_t kNotLoaded = 0xFFFE;
    std::vector<uint16_t> loadedBones_;   // slot -> the bone of the palette it has: only the changes are loaded
    bool bonesDirty_ = false;
    bool matrixPushed_ = false;
    bool flashlightOn_ = false;
    bool weightsSet_ = false;
    ColorStream colorStream_;
    bool hasColorStream_ = false;
    bool groupable_ = false;
    // The flexes recorded for the group being drawn: the draws that follow, until another group's weights come, carry them.
    std::vector<FlexGroup> flexGroups_;    // of the pass being drawn, in draw order
    std::vector<FlexWeight> flexWeights_;
};


}   // namespace sr
