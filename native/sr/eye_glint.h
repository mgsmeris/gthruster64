// The eye glint (docs/studiorender-rewrite.md 11.7): the light's reflection in an eyeball, drawn into a 32x32 procedural texture
// the eye shader reads as `$glint`. A transliteration of stock studiorender.dll 0x180024B30 (the textures), 0x180024610 (the
// list of glints: one or two per local light), 0x180024040 (one glint, five samples per pixel, added to the pixels in the
// texture's gamma) and the BGRA8888 case of the regenerator 0x180023AA0. The tests call the stock functions and compare.
//
// The stock render-target path (r_glint_procedural 0, hardware that can draw to a target: 0x1800261C0) draws the same glints
// through the material system: a quad per glint into the render target, which the EyeGlint shader turns into the falloff. The
// quads are built here (buildGlintVertices); the backend draws them. The decision between the two paths, the black texture for
// a small eye and the binding of `$glint` are those of 0x180024ED0 (EyeGlint::prepare).
#pragma once
#include "a2_api.h"
#include "context_block.h"
#include "eyes.h"
#include "gmod/studio_gmod.h"

#include <cstddef>
#include <cstdint>

namespace sr {

constexpr int kMaxGlints = 16;                          // the regenerator's list capacity
constexpr uint32_t kGlintTextureFlags = 0x300;           // the flags stock creates the procedural texture with (no mips, clamped)
constexpr float kDefaultTextureGamma = 2.2f;

// One glint: its position in texture units relative to the texture's centre, and its colour.
struct GlintDot {
    float x, y;
    float color[3];
};
static_assert(sizeof(GlintDot) == 0x14, "stock's list record stride");

// The two tables the mathlib builds with the texture gamma (stock 0x180065C10, read at 0x1807F4BB0 and 0x1807F4FB0): a channel
// value to linear light, and linear light scaled to 0..1023 back to a channel value.
struct GlintGamma {
    float toLinear[256];
    int fromLinear[1024];
};
void buildGlintGamma(float textureGamma, GlintGamma* out);

// The glints of one eye (stock 0x180024610): `eye` is the eye's frame, `eyeRadius` the eyeball's radius, `view` the camera. At
// most `maxCount` records are written; the count is returned.
int buildGlintList(const EyeFrame& eye, float eyeRadius, const ViewState& view, const LightDesc* lights, int lightCount, GlintDot* out, int maxCount);

// A BGRA8888 image.
struct GlintSurface {
    uint8_t* bits;
    int width, height, pitchBytes;
};

// One glint added to the pixels around its centre (stock 0x180024040).
void drawGlint(const GlintSurface& surface, const GlintGamma& gamma, float x, float y, const float color[3]);

// The regenerator's body: the image cleared, then every glint drawn in list order.
void renderGlints(const GlintSurface& surface, const GlintGamma& gamma, const GlintDot* dots, int count);

// The corners of the quads of the render target path for `count` glints (stock 0x1800261C0): four vertices per glint, written to
// `out`, in a target of `targetWidth` by `targetHeight` pixels. The quad covers the pixels from two before to one after the
// glint's centre; its corners are in the target's clip space, shifted half a pixel as the D3D9 pixel grid asks for.
void buildGlintVertices(const GlintDot* dots, int count, int targetWidth, int targetHeight, GlintVertex* out);

// What stock keeps in the regenerator object between the draw of an eye and the download: the eye, the camera and the lights.
struct GlintJob {
    EyeFrame eye;
    float eyeRadius = 0.0f;
    ViewState view;
    LightDesc lights[kMaxLocalLights] = {};
    int lightCount = 0;
};

// What decides an eye's glint besides the eye: the two console variables and the configuration (stock 0x180024ED0).
struct GlintOptions {
    bool alwaysDraw = false;                 // r_glint_alwaysdraw: no black texture for a small eye
    bool procedural = false;                 // r_glint_procedural: the procedural texture even where a render target would do
    float pixelWidthThreshold = 0.0f;        // StudioRenderConfig::eyeGlintPixelWidthLodThreshold
};

// The glint resources and their regenerator. Game thread only.
class EyeGlint final : public TextureFill {
public:
    EyeGlint(TextureService& textures, float textureGamma = kDefaultTextureGamma);
    ~EyeGlint() override { destroy(); }

    // Creates the render target `_rt_eyeglint`, the procedural texture `proc_eyeglint` (group "Model textures") with this
    // object as its regenerator, and finds `vgui/black`. Does nothing when they exist (stock tests the target's pointer).
    void create();
    // Releases what create() holds (stock 0x180027180).
    void destroy();
    bool created() const { return renderTarget_ != nullptr; }

    TextureHandle renderTarget() const { return renderTarget_; }
    TextureHandle proceduralTexture() const { return procedural_; }
    TextureHandle blackTexture() const { return black_; }

    // What `$glint` is for one eye (stock 0x180024ED0), made on the game thread while the draw is prepared; the stream replays it
    // in the draw's place. An eye smaller on screen than the threshold (unless `alwaysDraw`) gets the black texture. Otherwise
    // the render target path draws the glints as quads when the backend can (and `procedural` is clear); a render target with
    // no glint to draw gives the black texture. Else the procedural texture takes the 32x32 image. The image or the quads are
    // in `front`'s frame data, valid until the frame has been executed.
    EyeGlintDraw prepare(const GlintJob& job, RenderFront& front, const GlintOptions& options);

    // Stock's regenerator, run when the material system rebuilds the procedural texture itself: draws the last eye's glints.
    void fill(uint8_t* bits, int width, int height, int pitchBytes) override;

private:
    EyeGlintDraw prepareTarget(const GlintJob& job, RenderFront& front);
    EyeGlintDraw prepareImage(const GlintJob& job, RenderFront& front);

    TextureService& textures_;
    GlintGamma gamma_;
    TextureHandle renderTarget_ = nullptr;
    TextureHandle procedural_ = nullptr;
    TextureHandle black_ = nullptr;
    GlintJob job_;
};

}   // namespace sr
