// What the studiorender draw path needs from the material system's command stream (docs/studiorender-rewrite.md 4.1,
// X1-X4, X6-X8). A2 provides the real implementation behind `G64MaterialSystem001`; the tests use sr_fake_a2.h.
//
// The game thread reserves an ordered slot per draw, in draw order, and prepares the material binds (proxies run there).
// Any worker later opens the slot as a sub-stream, records commands into it and closes it; the render thread executes the
// slots in order and waits for an unfinished one.
#pragma once
#include "bone_matrix.h"
#include "geometry_api.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace sr {

struct BindToken {
    uint64_t value = 0;              // 0: nothing to bind, the mesh is not drawn
    bool readsModelMatrix = true;    // RenderFront::readsModelMatrix, as the drawer found it; false: ranges that differ only in slot 0 may be joined
    explicit operator bool() const { return value != 0; }
};

using OrderedSlot = uint64_t;

// A vertex of a mesh a job builds (decals, eyes). Positions and normals are in model space; the bones are slots of the draw's
// palette and the vertex is skinned on the GPU like the model's own (stock draws decals and eyes through the same bone matrices).
struct DynamicVertex {
    float position[3];
    float normal[3];
    float texCoord[2];
    uint8_t bone[3];
    uint8_t numBones;
    float weight[3];
};
static_assert(sizeof(DynamicVertex) == 48, "the vertex stream A2 uploads for dynamic meshes");

// The values stock writes into the eye material's variables before each eye (`$eyeorigin`, `$irisu`, `$irisv`); they reach
// the shader as constants of the draw, so no material variable is touched off the game thread.
struct EyeShaderParams {
    float origin[3];
    float irisU[4];
    float irisV[4];
};

// Everything stock leaves in an eye material's variables when it draws the eye (studiorender 0xFFC0), where Lua reads it and the eye
// shader takes `$eyeup` and the place of the glint from.
struct EyeVars {
    float origin[3], up[3];
    float irisU[4], irisV[4];
    float glintU[4], glintV[4];
};

// The variables of an eye's material a draw writes: those of EyeVars in its order, and the glint's texture.
enum class EyeVar : uint8_t { Origin, Up, IrisU, IrisV, GlintU, GlintV, Glint };
inline constexpr const char* kEyeVarNames[] = {"$eyeorigin", "$eyeup", "$irisu", "$irisv", "$glintu", "$glintv", "$glint"};

// A texture of the material system, as the front sees it: opaque, reference counted by the front.
using TextureHandle = void*;

constexpr int kGlintTextureSize = 32;                    // the glint texture and render target are this many pixels square
constexpr int kGlintImageBytes = kGlintTextureSize * kGlintTextureSize * 4;

// A corner of a glint quad of the render target path (stock 0x1800261C0 writes these streams of the dynamic mesh: position,
// texture coordinate 0 the corner in pixels, texture coordinate 1 the glint's centre in pixels, texture coordinate 2 its colour).
struct GlintVertex {
    float position[3];
    float corner[2];
    float center[2];
    float color[3];
};
static_assert(sizeof(GlintVertex) == 0x28, "the vertex stream A2 uploads for the glint quads");

constexpr int kGlintVerticesPerQuad = 4;
constexpr int kGlintIndicesPerQuad = 6;

// What `$glint` is for one eye. `texture` is bound as the eye material's `$glint` for the draws that follow. Before that, in the
// order of the draws, the backend makes the texture's content for this eye (stock does it at the eye's draw, on the game thread):
//   `image` set     the texture is a procedural one; it is filled with these kGlintImageBytes of BGRA8888 pixels (the 32x32 image)
//   `vertices` set  the texture is a render target; its colour is cleared, then the quads (four vertices each, two triangles 0 1 2
//                   and 0 2 3, clip space positions with identity matrices) are drawn into it with the glint material
//                   `___glintbuildmaterial` (shader "EyeGlint"), and the previous target and viewport are restored afterwards
//   neither         the texture is bound as it is (the black texture of an eye too small to matter)
struct EyeGlintDraw {
    TextureHandle texture = nullptr;
    const uint8_t* image = nullptr;
    const GlintVertex* vertices = nullptr;
    uint32_t quadCount = 0;
};

// The projected-texture state of one shadow or flashlight pass (stock AddShadow's arguments).
// The flashlight state is copied (stock AddShadow copies its 0x98 bytes and the 0x40 byte matrix: the caller's are transient).
constexpr size_t kFlashlightStateBytes = 0x98;
struct ShadowState {
    bool hasFlashlightState = false;
    uint8_t flashlightState[kFlashlightStateBytes] = {};
    void* depthTexture = nullptr;
    float worldToTexture[16] = {};
};

// The per vertex lighting a static prop carries (stock DrawModelInfo's colour meshes): a second vertex stream, one colour per vertex
// of the mesh being drawn, from a mesh the engine owns, at `vertexOffsetInBytes` into it (several props share one pooled buffer).
// A prop with a baked lightmap texture brings it along for the bumped shaders.
struct ColorStream {
    void* mesh = nullptr;
    void* lightmap = nullptr;
    void* lightmapData = nullptr;
    int32_t vertexOffsetInBytes = 0;
    int32_t vertexCount = 0;
};

// Commands of one draw. A sub-stream runs inside a state scope: whatever it changes is restored when it ends.
class SubStream {
public:
    virtual ~SubStream() = default;
    virtual void setLighting(const Vec4* ambientCube, int lightCount, const LightDesc* lights) = 0;   // six cube colours, then the local lights
    virtual void setEyeParams(const EyeShaderParams& params) = 0;
    // `$glint` of the eye drawn next. A backend without the glint leaves the call out and the eye is drawn without one.
    virtual void setGlint(const EyeGlintDraw& glint) { (void)glint; }
    // The colour stream for the draws that follow until it is set again; null returns to the lighting of the context. A backend
    // without per vertex lighting leaves the call out and the prop is lit by its ambient cube alone.
    virtual void setColorStream(const ColorStream* stream) { (void)stream; }
    // The draws that follow, until it is set off, are a static prop's model pass: opaque draws a backend may draw grouped with other
    // props' (instanced props). A backend that draws each draw as it comes leaves the call out.
    virtual void setGroupable(bool on) { (void)on; }
    virtual void setShadow(const ShadowState* shadow) = 0;                      // null ends the pass
    virtual void drawDynamic(const DynamicVertex* vertices, uint32_t vertexCount, const uint16_t* indices, uint32_t indexCount) = 0;
    virtual void bind(BindToken token) = 0;
    virtual void setColorModulation(const float rgba[4]) = 0;
    virtual void setModelMatrix(const BoneMatrix& matrix) = 0;                 // a model with one bone
    virtual void setBonePalette(const BoneMatrix* bones, int count) = 0;       // all bones of the draw, copied
    virtual void setBoneMap(const uint16_t* slotToBone, int count) = 0;        // palette slot -> bone; count 0: every bone in the slot of its number
    virtual void setNumBoneWeights(int count) = 0;
    virtual void drawGeometry(GeometryHandle geometry, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount) = 0;
    // One active flex of a group of the geometry: the weight stage's result for the GPU to accumulate (docs 3.5, flex.h).
    virtual void morphWeights(GeometryHandle geometry, uint32_t group, const float weights[4], uint32_t record) = 0;
};

// A far static prop that may be drawn as a picture of itself (docs/impostors.md).
struct PropPicture {
    float boxMin[3], boxMax[3];         // in model space
    float modelToWorld[3][4];
    uint64_t identity = 0;              // of the prop: its model, place, skin and body
    uint64_t appearance = 0;            // of what else its look depends on: a picture taken with another one is out of date
};

class RenderFront {
public:
    virtual ~RenderFront() = default;
    // Whether a draw's sub-stream may be recorded later and on another thread. A front that executes a stream where it records it (the stock
    // material system's context) says false, and the drawer records every draw inline, in order, on the game thread.
    virtual bool recordsAsynchronously() const { return true; }
    // Around each draw, from its first allocation until it is recorded. Draws nest: a proxy may be Lua that draws a model.
    virtual void beginDraw() {}
    virtual void endDraw() {}
    // Game thread.
    virtual OrderedSlot reserveOrdered() = 0;
    // `tinted`: the draw's setColorModulation is not plain white, so the draw does not use the $color and $alpha the material has now;
    // one with proxies uses them all the same, as they come after the modulation. Runs no proxies unless bindRunsProxies.
    virtual BindToken prepareBind(void* material, void* proxyData, bool tinted = false) = 0;
    // A material's proxies may be Lua, so the drawer calls them where stock does (docs of StudioDrawer::prepare), drawn or not.
    virtual bool hasProxies(void* material) { (void)material; return false; }
    // False when nobody can tell how often, in which order and for whom they run within one frame.
    virtual bool countsProxies(void* material) { return hasProxies(material); }
    virtual void runProxies(void* material, void* proxyData) { (void)material; (void)proxyData; }
    // The stream's bind calls them itself (the stock material system does).
    virtual bool bindRunsProxies() const { return false; }
    // As the material stands now: a faded one is translucent whatever its file says.
    virtual bool isTranslucent(void* material) { (void)material; return false; }
    // The modulation stock writes into the material of every mesh it goes through, drawn or filtered out: $alpha, then $color
    // (studiorender 0x4B2F, 0x4B57). It stays there until something else writes it, and Lua reads it. A null `color` leaves $color.
    // Returns hasProxies.
    virtual bool modulate(void* material, const float* color, float alpha) { (void)color; (void)alpha; return hasProxies(material); }
    // The variables of an eye's material that it has (game thread, before its bind), and the glint made for it.
    virtual void writeEyeVars(void* material, const EyeVars& vars) { (void)material; (void)vars; }
    virtual void writeEyeGlint(void* material, TextureHandle glint) { (void)material; (void)glint; }
    // Whether the material has $glint: stock makes no glint for one without it.
    virtual bool takesGlint(void* material) { (void)material; return true; }
    // Whether the shader reads the model matrix of a model with bones, the one in slot 0, besides the skinning: to sway, or because it does not
    // skin. Asked after prepareBind; true where the front cannot tell.
    virtual bool readsModelMatrix(void* material) { (void)material; return true; }
    // $lightmap of a material that is about to be bound for a mesh, if it has one: the lightmap of the draw's colour meshes, or null.
    virtual void setLightmap(void* material, void* texture) { (void)material; (void)texture; }
    // $translucent_material of a material that builds shadows, if it has one: `behind`, the material it stands in front of (may be null),
    // when that has holes or is blended, and none otherwise. The shader cuts the shadow with its texture.
    virtual void setShadowedMaterial(void* shadow, void* behind) { (void)shadow; (void)behind; }
    // The calls below come soon for this material: brings what they read first near. Changes nothing.
    virtual void expectDraw(void* material) { (void)material; }
    // modulate, and what follows for a material without proxies: setLightmap and isTranslucent. With proxies they run in between.
    enum class Ready : uint8_t { Proxies, Opaque, Translucent };
    virtual Ready ready(void* material, const float* color, float alpha, void* lightmap) {
        if (modulate(material, color, alpha)) return Ready::Proxies;
        setLightmap(material, lightmap);
        return isTranslucent(material) ? Ready::Translucent : Ready::Opaque;
    }
    // hasProxies and countsProxies of a material whose answer the caller keeps for as long as *proxyChanges() has the same value (never
    // 0). Without proxyChanges it has to ask every time.
    enum class ProxyUse : uint8_t { None, Repeatable, Counted };
    virtual ProxyUse proxyUse(void* material) {
        return !hasProxies(material) ? ProxyUse::None : countsProxies(material) ? ProxyUse::Counted : ProxyUse::Repeatable;
    }
    virtual const std::atomic<uint32_t>* proxyChanges() { return nullptr; }
    // After the draw of a model, seen or not: stock leaves its last material bound, and Lua's next mesh without one of its own is drawn with it.
    virtual void leaveBound(void* material) { (void)material; }
    // The material a depth pass draws `behind` with, holding what it needs of it (DepthMaterials). `type` is an OverrideType: DepthWrite
    // or SsaoDepthWrite. Null when the pass leaves the mesh out: blended without an alpha test, or not drawn at all.
    virtual void* depthMaterial(void* behind, int type) { (void)behind; (void)type; return nullptr; }
    // Whether modulate with these values and setLightmap without a lightmap would change nothing.
    virtual bool holdsDrawState(void* material, const float* color, float alpha) { (void)material; (void)color; (void)alpha; return false; }
    virtual float pixelWidthOfSphere(const float origin[3], float radius) = 0;
    // The light of the draws that follow, on the material system's context as stock keeps it: the game changes it there itself between
    // two calls of the studio renderer (the engine turns the local lights off for static props with baked colours).
    virtual void setAmbientCube(const Vec4* ambientCube) { (void)ambientCube; }
    virtual void setLocalLights(int lightCount, const LightDesc* lights) { (void)lightCount; (void)lights; }
    // Whose box staticPropHidden is asked about. The decal and shadow calls of a prop (PropDetails) are not counted.
    enum class BoxOf { Prop, PropDetails, Entity };
    // Whether what the box holds lies wholly behind the world in the main view (docs/hiz-occlusion.md, docs/software-occlusion.md): the
    // box in model space and the model-to-world matrix. False: draw it.
    virtual bool staticPropHidden(const float boxMin[3], const float boxMax[3], const float modelToWorld[3][4], BoxOf of) {
        (void)boxMin; (void)boxMax; (void)modelToWorld; (void)of;
        return false;
    }
    // Game thread: memory valid until the frame has been executed.
    virtual void* allocFrameData(size_t bytes, size_t alignment) = 0;
    // Game thread: a number that stays for as long as what is recorded goes into the same buffer. A draw recorded under the number
    // allocFrameData gave a block under is executed before the block's memory is used again; after a change that is only sure of the
    // memory a draw allocates itself. 0: the front cannot tell.
    virtual uint64_t frameDataSerial() const { return 0; }
    // Any thread.
    virtual SubStream* openSubStream(OrderedSlot slot) = 0;
    virtual void closeSubStream(SubStream* stream) = 0;
    virtual uint64_t recordingFrame() const = 0;                               // the frame draws are being added to
    virtual uint64_t completedFrame() const = 0;                               // the last frame the render thread has finished
    // Game thread: returns once the render thread has executed everything recorded so far.
    virtual void finish() {}
    // Game thread. The render thread waits for each reserved slot in order, so a slot reserved but not yet handed to the
    // recording jobs must be handed over before anything waits for the render thread. The front calls `flush(context)` on
    // the game thread before every such wait (a synchronous call, a drain, the frame pacing); null stops it.
    virtual void setPendingFlush(void (*flush)(void* context), void* context) { (void)flush; (void)context; }
    // Whether the material can show on the screen although its model's box is hidden: it ignores the depth it is drawn over
    // ($ignorez, $znearer), or its shader moves the vertices ($treesway). Asked for the materials of a model staticPropHidden() hides.
    virtual bool drawsPastDepth(void* material) { (void)material; return false; }
    // Game thread, before a far static prop's model is drawn. True: the front drew its picture instead. False: the caller draws the
    // model, which the front may take a picture of, and calls endPropPicture.
    virtual bool drawPropPicture(const PropPicture& prop) { (void)prop; return false; }
    virtual void endPropPicture() {}
    // Game thread: the binds between the two are those of one pass over static props. What a material without proxies needs before a
    // bind (its load, its shader) is asked once in it.
    virtual void beginPropPass() {}
    virtual void endPropPass() {}
    // Whether staticPropHidden and drawPropPicture can answer true at all now: what they are asked costs the caller something to find.
    virtual bool culls() { return true; }
    // Whether staticPropHidden can now answer true for a box of this view it answered false for: what hides came after the first question.
    virtual bool hidesLate() { return false; }
    virtual bool drawsPictures() { return true; }
    // Game thread: whether the load of a material that FindMaterialEx answered is still running, without waiting for it. `start`: a load it
    // needs and that has not been asked for is started. False where materials are loaded inside the call that finds them.
    virtual bool materialLoading(void* material, bool start) { (void)material; (void)start; return false; }
    // Game thread: starts the load of such a material when it needs one, and waits for it only when it decides what a later FindMaterialEx
    // answers.
    virtual void loadAhead(void* material) { (void)material; }
};

// Fills a procedural texture's pixels on the game thread when the texture is downloaded (ITextureRegenerator). The surface is
// always BGRA8888: the front creates its procedural textures in that format.
class TextureFill {
public:
    virtual ~TextureFill() = default;
    virtual void fill(uint8_t* bits, int width, int height, int pitchBytes) = 0;
};

// The textures the eye glint uses (stock studiorender.dll 0x180024B30): a render target, a procedural texture with a
// regenerator, and a lookup. Game thread only.
class TextureService {
public:
    virtual ~TextureService() = default;
    // A render target of the given size in BGRA8888 (the material system's render target allocation, then CreateNamedRenderTargetTextureEx).
    virtual TextureHandle createRenderTarget(const char* name, int width, int height) = 0;
    // A BGRA8888 procedural texture of the given texture group; `flags` are the texture flags of CreateProceduralTexture.
    virtual TextureHandle createProceduralTexture(const char* name, const char* textureGroup, int width, int height, uint32_t flags) = 0;
    // The texture's regenerator: `fill` runs for every download. The service does not own it.
    virtual void setRegenerator(TextureHandle texture, TextureFill* fill) = 0;
    // Runs the regenerator and uploads the result.
    virtual void download(TextureHandle texture) = 0;
    // FindTexture without a complaint; null when there is no such texture.
    virtual TextureHandle findTexture(const char* name) = 0;
    // Whether the stream draws a glint into a render target (EyeGlintDraw::vertices): stock's test is a DirectX support level of
    // 90 or more. Without it the glint is always the procedural texture.
    virtual bool drawsGlintTarget() const { return false; }
    virtual int width(TextureHandle texture) = 0;
    virtual int height(TextureHandle texture) = 0;
    virtual void retain(TextureHandle texture) = 0;
    virtual void release(TextureHandle texture) = 0;
};

// The decal material substitution of AddDecal (stock 0x180005260): a decal material may carry a string variable
// `$modelmaterial` naming the material the decal is drawn with on models.
class DecalMaterials {
public:
    virtual ~DecalMaterials() = default;
    // FindVar("$modelmaterial"), then FindMaterial(its string, "Decal textures"). Null when the variable is missing or names no
    // material, or when the material found is the error material: the decal keeps its own material then.
    virtual void* modelMaterialOf(void* decalMaterial) = 0;
};

}   // namespace sr
