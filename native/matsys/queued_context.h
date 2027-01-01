// QueuedRenderContext: the render context the game thread draws through when the render thread is on. It has the
// same 199 slots as RenderContext, and records every call into the current frame buffer (frame_buffer.h) instead of
// running it; the render thread replays the frame on a RenderContext (render_queue.h). The game thread never waits
// for the render thread except for the calls that return what only the GPU side knows (ReadPixels, occlusion query
// results, buffer creation, precaching a material that is not ready), which wait for the queue to catch up and run
// on the render thread.
//
// The vtable is GMod's, as for RenderContext (client.dll, engine.dll and vguimatsurface.dll call it).
//
// What the game thread keeps itself, so that getters answer at once and equal what the shader API would answer:
// the matrix stacks, the render target and viewport stack, fog, flashlight, tone mapping and rendering parameters.
//
// Lifetimes (section 3.5): a material, a texture, a static mesh or a block of material variables that a recorded frame
// uses is kept alive by a reference the frame buffer holds until the render thread executed the frame; the game
// thread gives the references back when it collects finished frames. Nothing is locked on the way.
//
// What the queued form does not do, beyond what RenderContext reports as unsupported: GetFlexMesh and the dynamic
// vertex and index buffers hand out the shader API's own objects, which the game thread then writes while the render
// thread may read them; Uncache of a material a queued frame uses is not synchronised.
#pragma once
#include <map>
#include <memory>
#include <tuple>
#include <string>
#include <unordered_set>
#include <vector>

#include "batch_memory.h"
#include "gmod/imatrendercontext.h"
#include "queued_dynamic_buffers.h"
#include "render_context.h"
#include "render_queue.h"
#include "render_target_stack.h"
#include "sa12/dynamic.h"

namespace g64ms {

class QueuedMesh;
class QueuedRenderContext;
class VarBlock;

// A draw of world triangles as the game records it: a triangle list over the vertices of a static mesh.
struct WorldTriangles {
    Material& material;
    QueuedMesh& vertices;
    const uint16_t* indices;    // valid during the call
    int indexCount;
};

// Told of the world triangles a scene view draws that leave their depth as it is (docs/software-occlusion.md): identity model
// matrix, the whole screen, no stencil, clip plane or depth override. What the material shows through is the receiver's to judge.
class WorldTriangleSink {
public:
    virtual bool wantsTriangles() const = 0;    // asked before a draw is looked at
    virtual void worldTriangles(const QueuedRenderContext& context, const WorldTriangles& triangles) = 0;

protected:
    ~WorldTriangleSink() = default;
};

struct QueuedContextParts {
    RenderQueue& queue;
    RenderContext& executor;       // what the queue's executor pointer is
    TextureServices& textures;
    OcclusionQueries& queries;
    ToneMapping& toneMapping;
    int backBufferWidth = 0;
    int backBufferHeight = 0;
};

class QueuedRenderContext final : public IMatRenderContext {
public:
    // The hardware morph manager: morph data is made and edited on this thread, the draws run on the render thread.
    void setMorphs(MorphManager* morphs) { morphs_ = morphs; }
    explicit QueuedRenderContext(const QueuedContextParts& parts);
    ~QueuedRenderContext();

    // Closes the frame: the recorded commands go to the render thread, and the game thread waits only when it would be
    // more than the queue's lead ahead. Finished frames give their references back here.
    void endFrame();
    // Sends what is recorded so far (a partial buffer) to the render thread now.
    void flush() { queue_.publishPartial(); }
    // Waits until the render thread executed everything recorded.
    void finish() { queue_.drain(); }
    // The back buffer has a new size: GetWindowSize answers with it and the render target stack starts again from it. Between
    // frames, on the game thread.
    void backBufferResized(int width, int height) {
        backWidth_ = width;
        backHeight_ = height;
        targets_.reset(width, height);
    }

    // The frame bracket of IMaterialSystem (BeginFrame, EndFrame, SwapBuffers) as commands of the frame being recorded.
    void recordBeginFrame();
    void recordEndFrame();
    void recordPresent();

    const std::vector<std::string>& unsupportedCalls() const { return unsupportedNames_; }
    RenderQueue& queue() { return queue_; }
    TextureServices& textures() { return textures_; }

    // What a bind makes ready for a draw the render thread runs later: the material and the copy of its variables the draw reads.
    struct PreparedBind {
        Material* material = nullptr;
        VarBlock* block = nullptr;
    };
    // Game thread. Runs what Bind runs before it records anything (the load, the proxies, the snapshot of the variables) and hands the
    // result to the caller, who takes its own references on both objects. False when the material is not ready: its draws are skipped.
    // `tinted`: the draws bring a $color and $alpha of their own, so those of the snapshot may be old ones.
    bool prepareBind(Material& material, void* proxyData, PreparedBind* prepared, bool tinted = false, bool runsProxies = true);
    // Game thread: a model draw that the studio services record themselves has left `material` bound, its proxies run. The bind is recorded
    // when something is drawn with it; the services' own binds are not this context's.
    void boundByModel(Material& material);
    // Game thread: the material a bind of `material` draws with, loaded and initialised by its shader; null while it cannot be drawn.
    Material* readyMaterial(Material& material);

    // The view being recorded, for the occluder depth (docs/hiz-occlusion.md). Whether it is the scene's: the back buffer and its
    // depth, the whole viewport, a perspective projection whose depth follows the distance alone (no oblique near plane), the full
    // depth range (the view model draws into the front tenth, and a script's cam.IgnoreZ into the front hundredth), no clip plane
    // (reflections and refractions) and no stencil (a hidden pixel can still change it: outlines of players behind walls).
    bool recordsSceneView() const;
    // A destroyed material is no longer the bound one, here and on the render thread: draws are left out until the next bind.
    void forgetMaterial(const Material& material);
    // Clears of the back buffer's depth so far: a scene view starts with one.
    uint64_t sceneDepthClears() const { return sceneDepthClears_; }
    // The same with the clears through a render target of the back buffer's size, which may share its depth buffer.
    uint64_t depthClears() const { return sceneDepthClears_ + targetDepthClears_; }
    // Which of the frame's scene views is being recorded: its clears of the back buffer's depth so far in this frame (the 3D
    // skybox's view is 1 and the main view's 2 on a map with a skybox).
    uint32_t sceneViewInFrame() const { return static_cast<uint32_t>(sceneDepthClears_ - frameStartDepthClears_); }
    // The matrices as the render thread's shader API will have them (Direct3D layout).
    const sa12::Transforms& transforms() const { return transforms_; }
    // Called when the model matrix is set to anything but the identity, before the command that sets it: the world is drawn with
    // the identity, the brush entities (doors, lifts, trains) after it each with their own, so the first such call of a scene view
    // is where its world ends (docs/hiz-occlusion.md). The studio services mark the occluder capture there.
    // `begin` is called before the command of a scene view's first world surface. What scripts draw in the 2D skybox's hooks, with
    // matrices of their own and in two dimensions too, comes before it.
    using WorldHook = void (*)(void* user, QueuedRenderContext& context);
    void setWorldHooks(WorldHook begin, WorldHook end, void* user) {
        worldBeginHook_ = begin;
        worldEndHook_ = end;
        worldHookUser_ = user;
    }
    // Whether a surface of the world was drawn since the back buffer's depth was cleared last.
    bool worldDrawnInView() const { return sceneDepthClears_ != 0 && worldDepthClears_ == sceneDepthClears_; }

    void setWorldTriangleSink(WorldTriangleSink* sink) { worldTriangleSink_ = sink; }
    void backBufferSize(int& width, int& height) const {
        width = backWidth_;
        height = backHeight_;
    }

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
    friend class QueuedMesh;

    void unsupported(const char* name);
    void countDepthClear(bool depth);
    void modelMatrixSet();
    bool modelMatrixIsIdentity() const;
    // Whether the draw has the shape of the engine's brush surfaces: indices of the view over the vertices of a static mesh, at the identity.
    bool drawsWorldSurfaces(const QueuedMesh& mesh) const;
    // Hands the draw to the world triangle sink when it is one of the world's.
    void offerWorldTriangles(QueuedMesh& mesh, int firstIndex, int indexCount);
    // Appends a call of RenderContext, with its arguments, to the frame buffer.
    template <class Result, class... Parameters, class... Arguments>
    void record(Result (RenderContext::*function)(Parameters...), Arguments&&... arguments);
    template <class Result, class... Parameters, class... Arguments>
    void recordState(Result (RenderContext::*function)(Parameters...), Arguments&&... arguments);
    // Runs `work` on the render thread after everything recorded before it, and waits for it.
    template <class Work>
    void sync(Work&& work);
    // Keeps `object` alive until the buffer being recorded was executed; once per buffer.
    void keepTexture(ITexture* texture);
    const char* copyString(const char* text);
    void bindMaterial(Material& material, void* proxyData, bool runsProxies = true);
    // Keeps the material alive until the buffer being recorded was executed.
    void keepMaterial(Material& material);
    // Keeps what the last recorded bind draws with until the buffer being recorded was executed.
    void keepBound();
    // Before a draw without a bind of its own: the render thread must know the bound material, with the state it has now, which is
    // another one after a recompute or a refresh. A bind of an earlier buffer still holds, but what it draws with goes with that buffer.
    void settleBind();
    void bindStandIn(Material& material);
    void drawMesh(QueuedMesh& mesh, int firstIndex, int indexCount);
    void drawDynamic(QueuedMesh& mesh, int firstIndex, int indexCount);
    void recordPrimitive(QueuedMesh& mesh, MaterialPrimitiveType_t type);
    void recordColorMesh(QueuedMesh& mesh, IMesh* colorMesh, int vertexOffset);
    void recordFlexMesh(QueuedMesh& mesh, IMesh* flexMesh, int vertexOffset);
    void recordUpload(QueuedMesh& mesh, int firstVertex, int vertexCount, int firstIndex, int indexCount, bool modify);

    RenderQueue& queue_;
    RenderContext& executor_;
    TextureServices& textures_;
    OcclusionQueries& queries_;
    ToneMapping& toneMapping_;

    sa12::Transforms transforms_;
    RenderTargetStack targets_;
    int backWidth_, backHeight_;
    uint64_t sceneDepthClears_ = 0;
    uint64_t targetDepthClears_ = 0;
    uint64_t frameStartDepthClears_ = 0;
    uint64_t worldDepthClears_ = 0;    // sceneDepthClears_ when a world surface was drawn last
    bool fullDepthRange_ = true;       // DepthRange(0, 1)
    int customClipPlanes_ = 0;         // pushed and not popped
    WorldHook worldBeginHook_ = nullptr;
    WorldHook worldEndHook_ = nullptr;
    void* worldHookUser_ = nullptr;
    WorldTriangleSink* worldTriangleSink_ = nullptr;
    bool stencilEnabled_ = false;
    bool depthOverridden_ = false;
    bool scissorEnabled_ = false;
    MaterialCullMode_t cullMode_ = MATERIAL_CULLMODE_CCW;

    bool dynamicBuffered_ = true;
    // BeginBatch / BindBatch: the index mesh and the vertex mesh and material the batch was bound with (game thread).
    IMesh* batchIndices_ = nullptr;
    IMesh* batchVertices_ = nullptr;
    bool batchBound_ = false;
    int renderDepth_ = 0;
    ITexture* localCubemap_ = nullptr;
    static constexpr int kFrameBufferCopies = 4;
    ITexture* frameBufferCopies_[kFrameBufferCopies] = {};
    Material* currentMaterial_ = nullptr;
    bool currentHidden_ = false;   // the bound material is still loading: its draws are not recorded
    bool bindOwed_ = false;        // boundByModel: the render thread has not been told
    Material* boundDrawn_ = nullptr;         // the material the last recorded bind draws with, and its state's serial then
    uint64_t boundState_ = 0;
    VarBlock* boundBlock_ = nullptr;         // that bind's values; holds one reference
    uint64_t boundBuffer_ = 0;               // the last buffer they are kept for
    void* lastProxyData_ = nullptr;
    // What dynamic draws sent the render thread, noted every 10 s: draws, those that sent a mesh's data again, indices, vertex bytes.
    struct DynamicTally { uint64_t draws = 0, again = 0, indices = 0, vertexBytes = 0; int64_t since = 0; } dynamicTally_;
    void tallyDynamic(bool again, int indices, size_t vertexBytes);
    uint64_t lastKeptSerial_ = ~0ull;
    ITexture* lastKeptTexture_ = nullptr;

    int numBones_ = 0;
    int deformations_ = 0;
    MorphManager* morphs_ = nullptr;
    MorphList morphList_{};   // what the render thread's list will hold, kept to answer GetMorphAccumulatorTexCoord here
    MaterialFogMode_t fogMode_ = MATERIAL_FOG_NONE;
    float fogStart_ = 0.0f, fogEnd_ = 0.0f, fogZ_ = 0.0f, fogMaxDensity_ = 1.0f;
    unsigned char fogColour_[3] = {};
    bool flashlightMode_ = false;
    int heightClipMode_ = 0;
    bool clippingEnabled_ = true;
    static constexpr int kRenderingParameters = 20;

    BatchPagePool batchPages_;   // the memory of the dynamic meshes, which go before it
    std::unique_ptr<QueuedMesh> dynamicMesh_;
    struct DynamicVertexKey {
        int stream;
        VertexFormat_t format;
        bool buffered;
        bool operator<(const DynamicVertexKey& o) const { return std::tie(stream, format, buffered) < std::tie(o.stream, o.format, o.buffered); }
    };
    std::map<DynamicVertexKey, std::unique_ptr<DynamicVertexFront>> dynamicVertexBuffers_;
    std::map<bool, std::unique_ptr<DynamicIndexFront>> dynamicIndexBuffers_;
    std::unique_ptr<QueuedMesh> flexMesh_;   // GetFlexMesh: the game fills it here; SetFlexMesh copies it into the shader API's flex mesh
    VertexFormat_t flexFormat_ = 0;
    std::unordered_set<QueuedMesh*> staticMeshes_;
    // Whether CreateStaticMesh made it. The draws of the world ask several times each for the few meshes its surfaces are in.
    bool isStaticMesh(const IMesh* mesh) const;
    mutable const IMesh* lastStaticMesh_ = nullptr;   // the last one it was true for
    RenderData renderData_;
    std::vector<std::string> unsupportedNames_;
    std::unordered_set<std::string> unsupportedSeen_;
};

}   // namespace g64ms
