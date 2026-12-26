// The GPU side of the hardware morphs on the D3D12 renderer: MorphHost over the render context's mesh path. It makes the
// two render targets, builds each morph's delta and side/speed textures and its MorphAccumulate material, and draws the
// weight points and the accumulation rectangles with the stock shaders of stdshader_dx9.dll (MorphWeight, MorphAccumulate).
// Everything here runs on the thread that draws.
#pragma once
#include <string>
#include <vector>

#include "material_dict.h"
#include "morph.h"
#include "render_context.h"
#include "texture_stack.h"

namespace g64ms {

class MorphRenderer final : public MorphHost {
public:
    MorphRenderer(RenderContext& context, TextureStack& textures, MaterialDict& materials);

    void* createRenderTarget(const char* name, int width, int height) override;
    void destroyRenderTarget(void* target) override;
    int textureWidth(void* target) override;
    int textureHeight(void* target) override;
    int textureBytes(void* target) override;
    bool createMaterials() override;
    void destroyMaterials() override;
    void forwardUnresolved() override {}
    void beginPass(MorphList& list) override;
    bool drawWeights(int position, Morph& morph, std::span<const MorphWeight> weights, std::span<const int> activeTargets) override;
    void endPass(MorphList& list, const MorphActiveTargets& active) override;
    void setTileConstants(const MorphTileConstants& constants) override;
    void prepareMorph(Morph& morph) override;
    void releaseMorph(Morph& morph) override;
    void warn(const char* text) override;

private:
    struct Gpu;
    struct SavedState {
        Material* material = nullptr;
        Material* bound = nullptr;   // as the game bound it (a sub-rectangle of material)
        int numBones = 0;
        bool flashlight = false;
        MaterialHeightClipMode_t heightClip = MATERIAL_HEIGHTCLIPMODE_DISABLE;
        bool clipping = true;
    };

    bool ensureGpu(Morph& morph);
    void drawMorph(int position, Morph& morph, std::span<const int> active);
    void drawWeightPoints();
    void saveState();
    void restoreState();

    RenderContext& context_;
    TextureStack& textures_;
    MaterialDict& materials_;
    Material* weightMaterial_ = nullptr;
    void* weightTarget_ = nullptr;
    void* accumulatorTarget_ = nullptr;
    SavedState saved_;
    int nextMorphId_ = 0;
    struct WeightPoint { float x, y; MorphWeight weight; };
    std::vector<WeightPoint> weightPoints_;       // of the pass, drawn at its end
    std::vector<const MorphRun*> activeRuns_;
};

}   // namespace g64ms
