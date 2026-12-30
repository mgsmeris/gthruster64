// The render context the game draws through, in its immediate form: every call runs at once on the calling thread and
// goes to sa12 (the shader API) or to the pieces of this folder (ImmediateContext, LightmapPages, the texture
// services). The queued form, which records the same calls for another thread, is phase 5.
//
// The vtable is GMod's (gmod/imatrendercontext.h); client.dll, engine.dll and vguimatsurface.dll call it.
#pragma once
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "materialsystem/imaterialsystemhardwareconfig.h"

#include "gmod/imatrendercontext.h"
#include "immediate_context.h"
#include "kept_vertices.h"
#include "lightmaps.h"
#include "material_proxies.h"
#include "morph.h"
#include "occlusion_queries.h"
#include "render_data.h"
#include "render_target_stack.h"
#include "shader_services.h"
#include "shader_util.h"
#include "tone_mapping.h"

class IShaderAPI;
class IShaderDevice;

namespace g64ms {

// GMod's FlashlightState_t: the SDK's 0x88 bytes with orthographic bounds and flags appended. The engine passes objects of
// this size and the shader API keeps and returns all of it, so a copy of the state carries every byte, not sizeof(FlashlightState_t).
struct GModFlashlightState {
    static constexpr size_t kBytes = 0x98;
    alignas(16) unsigned char bytes[kBytes];
};
static_assert(sizeof(FlashlightState_t) <= GModFlashlightState::kBytes, "FlashlightState_t");

struct RenderContextParts {
    IShaderAPI& api;
    IShaderDevice& device;
    ImmediateContext& immediate;
    LightmapPages& lightmaps;
    ShaderUtil& util;
    TextureServices& textures;
    OcclusionQueries& queries;
    Material* hiddenMaterial = nullptr;   // bound for the draws of a material that is still loading (queued contexts)
    // The game's tone mapping state when this context is the one the game calls (immediate mode); null when the queued
    // context is, and this one only executes what it recorded.
    ToneMapping* toneMapping = nullptr;
    // Decides how clip planes reach the shader API (user clip planes or the oblique projection); null takes user clip planes.
    IMaterialSystemHardwareConfig* hardware = nullptr;
};

// The bone weights a dynamic mesh's vertices get while a context draws with `numBones`: the last weight follows from the others
// (stock 0x374B5, 0x37588, queued 0x3147F, 0x31548). A model's decals are drawn this way with materials that name no bones.
inline int dynamicBoneWeights(int numBones) { return numBones > 1 ? numBones - 1 : numBones; }

// One draw of the dynamic mesh as the game thread recorded it: the vertices and indices the caller wrote, to be written
// into the shader API's dynamic mesh and drawn (QueuedRenderContext::Draw).
struct DynamicDraw {
    VertexFormat_t format = 0;           // 0: the bound material's own format (GetDynamicMesh without Ex)
    int boneWeights = 0;                 // of the context when the mesh was asked for
    bool buffered = true;
    MaterialPrimitiveType_t primitive = MATERIAL_TRIANGLES;
    int vertexCount = 0, indexCount = 0;
    int vertexBytes = 0;                 // bytes per vertex of the recorded data
    const uint8_t* vertices = nullptr;
    const KeptSpan* kept = nullptr;      // vertices that lie elsewhere (kept_vertices.h); `vertices` has nothing in their place
    int keptCount = 0;
    const uint16_t* indices = nullptr;   // relative to the first vertex of the data
    IMesh* vertexOverride = nullptr;
    IMesh* indexOverride = nullptr;
    int firstIndex = -1, indexDrawCount = 0;
    bool repeat = false;                 // the data of the last dynamic draw again (same pointers): only a new index range
};

// What a context holds after BindLocalCubemap(`texture`).
ITexture* boundCubemap(TextureServices& textures, ITexture* texture);

class RenderContext final : public IMatRenderContext, public RenderTargetSource {
public:
    explicit RenderContext(const RenderContextParts& parts);
    ~RenderContext();

    // Calls the context could not carry out (a feature that needs a later phase), by name, in the order first seen.
    const std::vector<std::string>& unsupportedCalls() const { return unsupportedNames_; }
    int renderDepth() const { return renderDepth_; }
    // The back buffer has a new size: the render target stack starts again from it. Between frames.
    void backBufferResized(int width, int height) { targets_.reset(width, height); }
    // What the render thread runs for the queued context (queued_context.cpp): the same work as the calls with these
    // names, minus what the game thread already did when it recorded them (proxies, variable snapshots).
    // Binds `material` for drawing with the copies `values` (empty: the material's own variables and state).
    // `bound`: the material the game bound, when it draws with another (a sub-rectangle with its page).
    void bindWithoutProxies(IMaterial* material);   // the studio renderer has run them
    // A material's variables as they are now, and a bind that draws with them, until unbindValues. `glint`: what its $glint gets, or null.
    VarBlock* keepValues(IMaterial* material);
    void bindWithValues(IMaterial* material, VarBlock& values, ITexture* glint);
    void unbindValues(IMaterial* material);
    void bindRecorded(Material& material, const DrawValues& values, Material* bound = nullptr);
    // Binds the material whose draws are skipped: the game bound one that was still loading.
    Material* hiddenMaterial() const { return hidden_; }
    void bindHidden() { if (hidden_) immediate_.bind(*hidden_); }
    void drawDynamic(const DynamicDraw& draw);
    // Draws a mesh made by createStaticMeshRecorded, or the part of it given.
    IMesh* createStaticMeshRecorded(VertexFormat_t format, const char* textureGroup) { return immediate_.createStaticMesh(format, textureGroup); }
    void destroyStaticMeshRecorded(IMesh* mesh) { immediate_.destroyStaticMesh(mesh); }
    ImmediateContext& immediate() { return immediate_; }
    // The hardware morph manager the morph slots call; without one CreateMorph fails and the others do nothing.
    void setMorphs(MorphManager* morphs) { morphs_ = morphs; }
    // MorphHost::prepareMorph for a morph of CreateMorph.
    void prepareMorph(IMorph& morph);
    // Of the accumulation begun last: whether another morph fits into it, and whether this one is in it (one without a weight that draws is not).
    bool hasMorphRoom(const IMorph& morph) const;
    bool accumulatesMorph(const IMorph& morph) const;
    // A parallel draw run (parallel_draws.h): a worker's context starts its slice with the draw state `from` has there; the
    // render thread's context forgets the dynamic upload it did not make (a worker drew it).
    void copyDrawState(const RenderContext& from);
    void forgetDynamicUpload() { lastDynamic_ = {}; }
    // RenderTargetSource: the colour target `id` (0 to 3) of the top of the render target stack.
    ITexture* renderTarget(int id) const override;
    void beginFrame();
    void endFrame();
    void present();
    // The queued context's halves of CreateOcclusionQueryObject and OcclusionQuery_GetNumPixelsRendered: the shader API
    // queries of a handle the game thread made, and the take-in of results that are back (OcclusionQueries).
    void makeOcclusionQueries(OcclusionQueryObjectHandle_t query) { queries_.makeQueries(query); }
    void pollOcclusionQuery(OcclusionQueryObjectHandle_t query) { queries_.poll(query); }
    // The draws of DrawScreenSpaceQuad and DrawScreenSpaceRectangle with the material bound already (the queued context binds
    // with its variable snapshot first).
    void drawBoundScreenSpaceQuad();
    void drawBoundScreenSpaceRectangle(int destX, int destY, int width, int height, float u0, float v0, float u1, float v1, int sourceWidth,
                                       int sourceHeight, int xDice, int yDice);

    void BeginRender() override;
    void EndRender() override;
    void Flush(bool flushHardware) override;
    void BindLocalCubemap(ITexture *pTexture) override;
    void SetRenderTarget(ITexture *pTexture) override;
    ITexture * GetRenderTarget() override;
    void GetRenderTargetDimensions(int &width, int &height) const override;
    void Bind(IMaterial *material, void *proxyData) override;
    void BindLightmapPage(int lightmapPageID) override;
    void DepthRange(float zNear, float zFar) override;
    void ClearBuffers(bool bClearColor, bool bClearDepth, bool bClearStencil) override;
    void ReadPixels(int x, int y, int width, int height, unsigned char *data, ImageFormat dstFormat) override;
    void SetAmbientLight(float r, float g, float b) override;
    void SetLight(int lightNum, const LightDesc_t& desc) override;
    void SetAmbientLightCube(Vector4D cube[6]) override;
    void CopyRenderTargetToTexture(ITexture *pTexture) override;
    void SetFrameBufferCopyTexture(ITexture *pTexture, int textureIndex) override;
    ITexture * GetFrameBufferCopyTexture(int textureIndex) override;
    void MatrixMode(MaterialMatrixMode_t matrixMode) override;
    void PushMatrix() override;
    void PopMatrix() override;
    void LoadMatrix(::VMatrix const& matrix) override;
    void LoadMatrix(matrix3x4_t const& matrix) override;
    void MultMatrix(::VMatrix const& matrix) override;
    void MultMatrix(matrix3x4_t const& matrix) override;
    void MultMatrixLocal(::VMatrix const& matrix) override;
    void MultMatrixLocal(matrix3x4_t const& matrix) override;
    void GetMatrix(MaterialMatrixMode_t matrixMode, ::VMatrix *matrix) override;
    void GetMatrix(MaterialMatrixMode_t matrixMode, matrix3x4_t *matrix) override;
    void LoadIdentity() override;
    void Ortho(double left, double top, double right, double bottom, double zNear, double zFar) override;
    void PerspectiveX(double fovx, double aspect, double zNear, double zFar) override;
    void PickMatrix(int x, int y, int width, int height) override;
    void Rotate(float angle, float x, float y, float z) override;
    void Translate(float x, float y, float z) override;
    void Scale(float x, float y, float z) override;
    void Viewport(int x, int y, int width, int height) override;
    void GetViewport(int& x, int& y, int& width, int& height) const override;
    void CullMode(MaterialCullMode_t cullMode) override;
    void SetHeightClipMode(MaterialHeightClipMode_t nHeightClipMode) override;
    void SetHeightClipZ(float z) override;
    void FogMode(MaterialFogMode_t fogMode) override;
    void FogStart(float fStart) override;
    void FogEnd(float fEnd) override;
    void SetFogZ(float fogZ) override;
    MaterialFogMode_t GetFogMode() override;
    void FogColor3f(float r, float g, float b) override;
    void FogColor3fv(float const* rgb) override;
    void FogColor3ub(unsigned char r, unsigned char g, unsigned char b) override;
    void FogColor3ubv(unsigned char const* rgb) override;
    void GetFogColor(unsigned char *rgb) override;
    void SetNumBoneWeights(int numBones) override;
    IMesh* CreateStaticMesh(VertexFormat_t fmt, const char *pTextureBudgetGroup, IMaterial * pMaterial) override;
    void DestroyStaticMesh(IMesh* mesh) override;
    IMesh* GetDynamicMesh(bool buffered, IMesh* pVertexOverride, IMesh* pIndexOverride, IMaterial *pAutoBind) override;
    IVertexBuffer * CreateStaticVertexBuffer(VertexFormat_t fmt, int nVertexCount, const char *pTextureBudgetGroup) override;
    IIndexBuffer * CreateStaticIndexBuffer(MaterialIndexFormat_t fmt, int nIndexCount, const char *pTextureBudgetGroup) override;
    void DestroyVertexBuffer(IVertexBuffer *) override;
    void DestroyIndexBuffer(IIndexBuffer *) override;
    IVertexBuffer * GetDynamicVertexBuffer(int streamID, VertexFormat_t vertexFormat, bool bBuffered) override;
    IIndexBuffer * GetDynamicIndexBuffer(MaterialIndexFormat_t fmt, bool bBuffered) override;
    void BindVertexBuffer(int streamID, IVertexBuffer *pVertexBuffer, int nOffsetInBytes, int nFirstVertex, int nVertexCount, VertexFormat_t fmt, int nRepetitions) override;
    void BindIndexBuffer(IIndexBuffer *pIndexBuffer, int nOffsetInBytes) override;
    void Draw(MaterialPrimitiveType_t primitiveType, int firstIndex, int numIndices) override;
    int SelectionMode(bool selectionMode) override;
    void SelectionBuffer(unsigned int* pBuffer, int size) override;
    void ClearSelectionNames() override;
    void LoadSelectionName(int name) override;
    void PushSelectionName(int name) override;
    void PopSelectionName() override;
    void ClearColor3ub(unsigned char r, unsigned char g, unsigned char b) override;
    void ClearColor4ub(unsigned char r, unsigned char g, unsigned char b, unsigned char a) override;
    void OverrideDepthEnable(bool bEnable, bool bDepthEnable) override;
    void DrawScreenSpaceQuad(IMaterial* pMaterial) override;
    void SyncToken(const char *pToken) override;
    float ComputePixelWidthOfSphere(const Vector& origin, float flRadius) override;
    OcclusionQueryObjectHandle_t CreateOcclusionQueryObject() override;
    void DestroyOcclusionQueryObject(OcclusionQueryObjectHandle_t) override;
    void BeginOcclusionQueryDrawing(OcclusionQueryObjectHandle_t) override;
    void EndOcclusionQueryDrawing(OcclusionQueryObjectHandle_t) override;
    int OcclusionQuery_GetNumPixelsRendered(OcclusionQueryObjectHandle_t) override;
    void SetFlashlightMode(bool bEnable) override;
    void SetFlashlightState(const FlashlightState_t &state, const ::VMatrix &worldToTexture) override;
    // The queued context's copy of either flashlight state call (GModFlashlightState).
    void setFlashlightState(const GModFlashlightState &state, const ::VMatrix &worldToTexture, ITexture *depthTexture);
    MaterialHeightClipMode_t GetHeightClipMode() override;
    float ComputePixelDiameterOfSphere(const Vector& vecAbsOrigin, float flRadius) override;
    void EnableUserClipTransformOverride(bool bEnable) override;
    void UserClipTransform(const ::VMatrix &worldToView) override;
    bool GetFlashlightMode() const override;
    void ResetOcclusionQueryObject(OcclusionQueryObjectHandle_t) override;
    void Unused3() override;
    IMorph * CreateMorph(MorphFormat_t format, const char *pDebugName) override;
    void DestroyMorph(IMorph *pMorph) override;
    void BindMorph(IMorph *pMorph) override;
    void SetFlexWeights(int nFirstWeight, int nCount, const MorphWeight_t* pWeights) override;
    void Unused4() override;
    void Unused5() override;
    void Unused6() override;
    void Unused7() override;
    void Unused8() override;
    void ReadPixelsAndStretch(Rect_t *pSrcRect, Rect_t *pDstRect, unsigned char *pBuffer, ImageFormat dstFormat, int nDstStride) override;
    void GetWindowSize(int &width, int &height) const override;
    void DrawScreenSpaceRectangle(IMaterial *pMaterial, int destx, int desty, int width, int height, float src_texture_x0, float src_texture_y0, float src_texture_x1, float src_texture_y1, int src_texture_width, int src_texture_height, void *pClientRenderable, int nXDice, int nYDice) override;
    void LoadBoneMatrix(int boneIndex, const matrix3x4_t& matrix) override;
    void PushRenderTargetAndViewport() override;
    void PushRenderTargetAndViewport(ITexture *pTexture) override;
    void PushRenderTargetAndViewport(ITexture *pTexture, int nViewX, int nViewY, int nViewW, int nViewH) override;
    void PushRenderTargetAndViewport(ITexture *pTexture, ITexture *pDepthTexture, int nViewX, int nViewY, int nViewW, int nViewH) override;
    void PopRenderTargetAndViewport() override;
    void BindLightmapTexture(ITexture *pLightmapTexture) override;
    void CopyRenderTargetToTextureEx(ITexture *pTexture, int nRenderTargetID, Rect_t *pSrcRect, Rect_t *pDstRect) override;
    void CopyTextureToRenderTargetEx(int nRenderTargetID, ITexture *pTexture, Rect_t *pSrcRect, Rect_t *pDstRect) override;
    void PerspectiveOffCenterX(double fovx, double aspect, double zNear, double zFar, double bottom, double top, double left, double right) override;
    void SetFloatRenderingParameter(int parm_number, float value) override;
    void SetIntRenderingParameter(int parm_number, int value) override;
    void SetVectorRenderingParameter(int parm_number, Vector const &value) override;
    void SetStencilEnable(bool onoff) override;
    void SetStencilFailOperation(StencilOperation_t op) override;
    void SetStencilZFailOperation(StencilOperation_t op) override;
    void SetStencilPassOperation(StencilOperation_t op) override;
    void SetStencilCompareFunction(StencilComparisonFunction_t cmpfn) override;
    void SetStencilReferenceValue(int ref) override;
    void SetStencilTestMask(uint32 msk) override;
    void SetStencilWriteMask(uint32 msk) override;
    void ClearStencilBufferRectangle(int xmin, int ymin, int xmax, int ymax,int value) override;
    void SetRenderTargetEx(int nRenderTargetID, ITexture *pTexture) override;
    void PushCustomClipPlane(const float *pPlane) override;
    void PopCustomClipPlane() override;
    void GetMaxToRender(IMesh *pMesh, bool bMaxUntilFlush, int *pMaxVerts, int *pMaxIndices) override;
    int GetMaxVerticesToRender(IMaterial *pMaterial) override;
    int GetMaxIndicesToRender() override;
    void DisableAllLocalLights() override;
    int CompareMaterialCombos(IMaterial *pMaterial1, IMaterial *pMaterial2, int lightMapID1, int lightMapID2) override;
    IMesh * GetFlexMesh() override;
    void SetFlashlightStateEx(const FlashlightState_t &state, const ::VMatrix &worldToTexture, ITexture *pFlashlightDepthTexture) override;
    ITexture * GetLocalCubemap() override;
    void ClearBuffersObeyStencil(bool bClearColor, bool bClearDepth) override;
    bool EnableClipping(bool bEnable) override;
    void GetFogDistances(float *fStart, float *fEnd, float *fFogZ) override;
    void BeginPIXEvent(unsigned long color, const char *szName) override;
    void EndPIXEvent() override;
    void SetPIXMarker(unsigned long color, const char *szName) override;
    void BeginBatch(IMesh* pIndices) override;
    void BindBatch(IMesh* pVertices, IMaterial *pAutoBind) override;
    void DrawBatch(int firstIndex, int numIndices) override;
    void EndBatch() override;
    ICallQueue * GetCallQueue() override;
    void GetWorldSpaceCameraPosition(Vector *pCameraPos) override;
    void GetWorldSpaceCameraVectors(Vector *pVecForward, Vector *pVecRight, Vector *pVecUp) override;
    void ResetToneMappingScale(float monoscale) override;
    void SetGoalToneMappingScale(float monoscale) override;
    void TurnOnToneMapping() override;
    void SetToneMappingScaleLinear(const Vector &scale) override;
    Vector GetToneMappingScaleLinear() override;
    void SetShadowDepthBiasFactors(float fSlopeScaleDepthBias, float fDepthBias) override;
    void PerformFullScreenStencilOperation() override;
    void SetLightingOrigin(Vector vLightingOrigin) override;
    void SetScissorRect(const int nLeft, const int nTop, const int nRight, const int nBottom, const bool bEnableScissor) override;
    void BeginMorphAccumulation() override;
    void EndMorphAccumulation() override;
    void AccumulateMorph(IMorph* pMorph, int nMorphCount, const MorphWeight_t* pWeights) override;
    void PushDeformation(DeformationBase_t const *Deformation) override;
    void PopDeformation() override;
    int GetNumActiveDeformations() const override;
    bool GetMorphAccumulatorTexCoord(Vector2D *pTexCoord, IMorph *pMorph, int nVertex) override;
    IMesh* GetDynamicMeshEx(VertexFormat_t vertexFormat, bool bBuffered, IMesh* pVertexOverride, IMesh* pIndexOverride, IMaterial *pAutoBind) override;
    void FogMaxDensity(float flMaxDensity) override;
    IMaterial * GetCurrentMaterial() override;
    int GetCurrentNumBones() const override;
    void * GetCurrentProxy() override;
    void EnableColorCorrection(bool bEnable) override;
    ColorCorrectionHandle_t AddLookup(const char *pName) override;
    bool RemoveLookup(ColorCorrectionHandle_t handle) override;
    void LockLookup(ColorCorrectionHandle_t handle) override;
    void LoadLookup(ColorCorrectionHandle_t handle, const char *pLookupName) override;
    void UnlockLookup(ColorCorrectionHandle_t handle) override;
    void SetLookupWeight(ColorCorrectionHandle_t handle, float flWeight) override;
    void ResetLookupWeights() override;
    void SetResetable(ColorCorrectionHandle_t handle, bool bResetable) override;
    void SetFullScreenDepthTextureValidityFlag(bool bIsValid) override;
    void SetNonInteractivePacifierTexture(ITexture *pTexture, float flNormalizedX, float flNormalizedY, float flNormalizedSize) override;
    void SetNonInteractiveTempFullscreenBuffer(ITexture *pTexture, MaterialNonInteractiveMode_t mode) override;
    void EnableNonInteractiveMode(MaterialNonInteractiveMode_t mode) override;
    void RefreshFrontBufferNonInteractive() override;
    void * LockRenderData(int nSizeInBytes) override;
    void UnlockRenderData(void *pData) override;
    void AddRefRenderData() override;
    void ReleaseRenderData() override;
    bool IsRenderData(const void *pData) const override;
    void PrintfVA(char *fmt, va_list vargs) override;
    void Printf(const char *fmt, ...) override;
    float Knob(char *knobname, float *setvalue) override;
    void OverrideAlphaWriteEnable(bool bEnable, bool bAlphaWriteEnable) override;
    void OverrideColorWriteEnable(bool bOverrideEnable, bool bColorWriteEnable) override;
    void ClearBuffersObeyStencilEx(bool bClearColor, bool bClearAlpha, bool bClearDepth) override;
    void OverrideTextureFilter(bool minFilter, int filter) override;
    void Unidentified195() override;
    void OverrideBlend(bool enable, bool separate, int source, int destination, int operation) override;
    void OverrideBlendAlpha(bool enable, bool separate, int source, int destination, int operation) override;
    float GetFogMaxDensity() override;

private:
    // Reports a call this context cannot honour yet, once per name; the call does nothing.
    void unsupported(const char* name);
    void applyViewport(int x, int y, int width, int height);

    static constexpr int kRenderingParameters = 20;
    // Sends the top of the render target stack to the shader API and applies its viewport.
    void commitRenderTargets();

    // The planes the game pushed plus the height clip plane, in push order, as stock keeps them (CMatRenderContext +0x2B0).
    // Every change applies the whole list again (stock slot 231).
    struct ClipPlane {
        float plane[4];
        bool heightClip;
    };
    void updateHeightClipPlane();
    void applyClipPlanes();
    std::vector<ClipPlane> clipPlanes_;
    bool clippingEnabled_ = true;
    float heightClipZ_ = 0.0f;
    IMaterialSystemHardwareConfig* hardware_;

    // BeginBatch / BindBatch / DrawBatch: the index mesh, and the mesh BindBatch made from it and the vertex mesh.
    IMesh* batchIndices_ = nullptr;
    IMesh* batchMesh_ = nullptr;

    IShaderAPI& api_;
    IShaderDevice& device_;
    ImmediateContext& immediate_;
    // The last dynamic draw's upload: a repeat of the same data draws its new range from it without locking again.
    struct LastDynamic {
        IMesh* mesh = nullptr;
        const uint8_t* vertices = nullptr;
        const uint16_t* indices = nullptr;
        IMesh* vertexOverride = nullptr;
        IMesh* indexOverride = nullptr;
        VertexFormat_t format = 0;
        int boneWeights = 0;
        uint64_t fetch = 0;
    } lastDynamic_;
    LightmapPages& lightmaps_;
    ShaderUtil& util_;
    TextureServices& textures_;
    OcclusionQueries& queries_;
    Material* hidden_;
    ToneMapping* toneMapping_;

    int renderDepth_ = 0;
    void* currentProxy_ = nullptr;   // the proxy data of the last Bind (GetCurrentProxy)
    void holdTexture(ITexture*& held, ITexture* texture);
    ITexture* localCubemap_ = nullptr;   // one reference held
    // The loading screen the device may draw on its own while the game thread is busy (EnableNonInteractiveMode): the picture
    // it shows for each mode, and the animated texture it draws over it with its place on the screen. One reference each.
    ITexture* nonInteractiveBuffers_[MATERIAL_NON_INTERACTIVE_MODE_COUNT] = {};
    ITexture* pacifier_ = nullptr;
    float pacifierX_ = 0.0f, pacifierY_ = 0.0f, pacifierSize_ = 0.0f;
    MaterialNonInteractiveMode_t nonInteractiveMode_ = MATERIAL_NON_INTERACTIVE_MODE_NONE;
    RenderTargetStack targets_;
    static constexpr int kFrameBufferCopies = 4;
    ITexture* frameBufferCopies_[kFrameBufferCopies] = {};
    float depthRange_[2] = {0.0f, 1.0f};
    bool flashlightMode_ = false;
    bool heightClipping_ = false;
    int heightClipMode_ = 0;
    float fogMaxDensity_ = 1.0f;
    float floatParameters_[kRenderingParameters] = {};
    int intParameters_[kRenderingParameters] = {};
    Vector vectorParameters_[kRenderingParameters];
    std::vector<std::string> unsupportedNames_;
    std::set<std::string> unsupportedSeen_;
    RenderData renderData_;

    MorphManager* morphs_ = nullptr;
    MorphList morphList_{};   // the list BeginMorphAccumulation starts and AccumulateMorph fills
    const void* boundMorph_ = nullptr;
};

}   // namespace g64ms
