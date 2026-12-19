#include "render_context.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "materialsystem/imesh.h"
#include "shaderapi/ishaderapi.h"
#include "shaderapi/IShaderDevice.h"
#include "mathlib/vmatrix.h"

#include "diag.h"
#include "pixel_size.h"
#include "material.h"

namespace g64ms {

namespace {

unsigned char colourByte(float channel) {
    return static_cast<unsigned char>(std::clamp(channel, 0.0f, 1.0f) * 255.0f + 0.5f);
}

Material* materialOf(IMaterial* material) {
    return static_cast<Material*>(static_cast<IMaterialInternal*>(material));
}

}   // namespace

RenderContext::RenderContext(const RenderContextParts& parts)
    : api_(parts.api),
      device_(parts.device),
      immediate_(parts.immediate),
      lightmaps_(parts.lightmaps),
      util_(parts.util),
      textures_(parts.textures),
      hidden_(parts.hiddenMaterial),
      targets_(textures_, 0, 0) {
    int width = 0, height = 0;
    device_.GetBackBufferDimensions(width, height);
    targets_.reset(width, height);
    util_.setRenderTargetSource(this);
}

void RenderContext::unsupported(const char* name) {
    if (!unsupportedSeen_.insert(name).second) return;
    unsupportedNames_.push_back(name);
    Warn("RenderContext: %s is not available in the immediate context yet\n", name);
}

void RenderContext::applyViewport(int x, int y, int width, int height) {
    ShaderViewport_t viewport;
    viewport.Init(x, y, width, height);
    viewport.m_flMinZ = depthRange_[0];
    viewport.m_flMaxZ = depthRange_[1];
    api_.SetViewports(1, &viewport);
}

// ---- frame and flush

void RenderContext::BeginRender() { ++renderDepth_; }
void RenderContext::EndRender() { --renderDepth_; }
void RenderContext::Flush(bool flushHardware) {
    api_.FlushBufferedPrimitives();
    if (flushHardware) api_.FlushHardware();
}
void RenderContext::SyncToken(const char* token) { api_.SyncToken(token); }
void RenderContext::BeginPIXEvent(unsigned long color, const char* name) { api_.BeginPIXEvent(color, name); }
void RenderContext::EndPIXEvent() { api_.EndPIXEvent(); }
void RenderContext::SetPIXMarker(unsigned long color, const char* name) { api_.SetPIXMarker(color, name); }

// ---- binding

void RenderContext::Bind(IMaterial* material, void* proxyData) {
    Material* target = materialOf(material);
    // Proxies change the material's variables for this bind, before the shader reads them in its dynamic pass.
    target->Precache();
    target->ensureProxies();
    if (target->HasProxy()) target->CallBindProxy(proxyData);
    immediate_.bind(*target);
}

void RenderContext::bindRecorded(Material& material, IMaterialVar** params) {
    material.setRenderParams(params);
    immediate_.bind(material);
}

void RenderContext::drawDynamic(const DynamicDraw& draw) {
    IMesh* mesh = draw.format ? immediate_.dynamicMeshWithFormat(draw.format, draw.buffered, draw.vertexOverride, draw.indexOverride)
                              : immediate_.dynamicMesh(draw.buffered, draw.vertexOverride, draw.indexOverride);
    if (!mesh) return;
    mesh->SetPrimitiveType(draw.primitive);
    MeshDesc_t desc;
    mesh->LockMesh(draw.vertexOverride ? 0 : draw.vertexCount, draw.indexOverride ? 0 : draw.indexCount, desc);
    if (!draw.vertexOverride && draw.vertexCount > 0 && desc.m_pPosition)
        std::memcpy(desc.m_pPosition, draw.vertices, static_cast<size_t>(draw.vertexCount) * draw.vertexBytes);
    if (!draw.indexOverride && draw.indexCount > 0 && desc.m_pIndices) {
        const unsigned short firstVertex = static_cast<unsigned short>(desc.m_nFirstVertex);
        for (int i = 0; i < draw.indexCount; ++i) desc.m_pIndices[i] = static_cast<unsigned short>(draw.indices[i] + firstVertex);
    }
    mesh->UnlockMesh(draw.vertexOverride ? 0 : draw.vertexCount, draw.indexOverride ? 0 : draw.indexCount, desc);
    mesh->Draw(draw.firstIndex, draw.indexDrawCount);
}

void RenderContext::BindLocalCubemap(ITexture* texture) {
    localCubemap_ = texture;
    util_.setLocalCubemap(texture ? textures_.apiHandle(texture, 0, 0) : 0);
}
ITexture* RenderContext::GetLocalCubemap() { return localCubemap_; }
void RenderContext::BindLightmapPage(int lightmapPageId) { lightmaps_.setCurrentPage(lightmapPageId); }
void RenderContext::BindLightmapTexture(ITexture*) { unsupported("BindLightmapTexture"); }
IMaterial* RenderContext::GetCurrentMaterial() { return immediate_.currentMaterial(); }
int RenderContext::GetCurrentNumBones() const { return api_.GetCurrentNumBones(); }
void* RenderContext::GetCurrentProxy() { return nullptr; }
void RenderContext::SetNumBoneWeights(int numBones) { api_.SetNumBoneWeights(numBones); }
void RenderContext::LoadBoneMatrix(int boneIndex, const matrix3x4_t& matrix) { api_.LoadBoneMatrix(boneIndex, matrix.Base()); }
int RenderContext::CompareMaterialCombos(IMaterial*, IMaterial*, int, int) { return 0; }

// ---- render targets and viewport

ITexture* RenderContext::renderTarget(int id) const {
    return id >= 0 && id < RenderTargetStack::kMaxTargets ? targets_.top().colour[id] : nullptr;
}

void RenderContext::beginFrame() { api_.BeginFrame(); }
void RenderContext::endFrame() { api_.EndFrame(); }
void RenderContext::present() { device_.Present(); }

void RenderContext::commitRenderTargets() {
    const RenderTargetStack::Level& top = targets_.top();
    ShaderApiTextureHandle depthHandle = SHADER_RENDERTARGET_DEPTHBUFFER;
    if (top.depth) depthHandle = textures_.apiHandle(top.depth, 0, 0);
    else if (top.colour[0])
        if (const ShaderApiTextureHandle own = textures_.apiDepthHandle(top.colour[0])) depthHandle = own;
    const ShaderApiTextureHandle colourHandle = top.colour[0] ? textures_.apiHandle(top.colour[0], 0, 0) : SHADER_RENDERTARGET_BACKBUFFER;
    api_.SetRenderTargetEx(0, colourHandle, depthHandle);
    for (int id = 1; id < RenderTargetStack::kMaxTargets; ++id)
        api_.SetRenderTargetEx(id, top.colour[id] ? textures_.apiHandle(top.colour[id], 0, 0) : 0, 0);
    applyViewport(top.viewport[0], top.viewport[1], top.viewport[2], top.viewport[3]);
}

void RenderContext::SetRenderTarget(ITexture* texture) { SetRenderTargetEx(0, texture); }
void RenderContext::SetRenderTargetEx(int renderTargetId, ITexture* texture) {
    targets_.setTarget(renderTargetId, texture);
    commitRenderTargets();
}
ITexture* RenderContext::GetRenderTarget() { return targets_.top().colour[0]; }
void RenderContext::GetRenderTargetDimensions(int& width, int& height) const { targets_.sizeOf(targets_.top().colour[0], width, height); }
void RenderContext::GetWindowSize(int& width, int& height) const { device_.GetBackBufferDimensions(width, height); }
void RenderContext::Viewport(int x, int y, int width, int height) {
    targets_.setViewport(x, y, width, height);
    applyViewport(x, y, width, height);
}
void RenderContext::GetViewport(int& x, int& y, int& width, int& height) const {
    const int* viewport = targets_.top().viewport;
    x = viewport[0];
    y = viewport[1];
    width = viewport[2];
    height = viewport[3];
}
void RenderContext::PushRenderTargetAndViewport() {
    targets_.push();
    commitRenderTargets();
}
void RenderContext::PushRenderTargetAndViewport(ITexture* texture) {
    targets_.push(texture);
    commitRenderTargets();
}
void RenderContext::PushRenderTargetAndViewport(ITexture* texture, int viewX, int viewY, int viewWidth, int viewHeight) {
    targets_.push(texture, nullptr, viewX, viewY, viewWidth, viewHeight);
    commitRenderTargets();
}
void RenderContext::PushRenderTargetAndViewport(ITexture* texture, ITexture* depthTexture, int viewX, int viewY, int viewWidth, int viewHeight) {
    targets_.push(texture, depthTexture, viewX, viewY, viewWidth, viewHeight);
    commitRenderTargets();
}
void RenderContext::PopRenderTargetAndViewport() {
    if (targets_.pop()) commitRenderTargets();
}
void RenderContext::CopyRenderTargetToTexture(ITexture* texture) {
    if (const ShaderApiTextureHandle handle = textures_.apiHandle(texture, 0, 0)) api_.CopyRenderTargetToTextureEx(handle, 0, nullptr, nullptr);
}
void RenderContext::CopyRenderTargetToTextureEx(ITexture* texture, int renderTargetId, Rect_t* sourceRect, Rect_t* destinationRect) {
    if (const ShaderApiTextureHandle handle = textures_.apiHandle(texture, 0, 0))
        api_.CopyRenderTargetToTextureEx(handle, renderTargetId, sourceRect, destinationRect);
}
void RenderContext::CopyTextureToRenderTargetEx(int renderTargetId, ITexture* texture, Rect_t* sourceRect, Rect_t* destinationRect) {
    if (const ShaderApiTextureHandle handle = textures_.apiHandle(texture, 0, 0))
        api_.CopyTextureToRenderTargetEx(renderTargetId, handle, sourceRect, destinationRect);
}
void RenderContext::SetFrameBufferCopyTexture(ITexture* texture, int textureIndex) {
    if (textureIndex >= 0 && textureIndex < kFrameBufferCopies) frameBufferCopies_[textureIndex] = texture;
}
ITexture* RenderContext::GetFrameBufferCopyTexture(int textureIndex) {
    return textureIndex >= 0 && textureIndex < kFrameBufferCopies ? frameBufferCopies_[textureIndex] : nullptr;
}
void RenderContext::ReadPixels(int x, int y, int width, int height, unsigned char* data, ImageFormat dstFormat) {
    api_.ReadPixels(x, y, width, height, data, dstFormat);
}
void RenderContext::ReadPixelsAndStretch(Rect_t* srcRect, Rect_t* dstRect, unsigned char* buffer, ImageFormat dstFormat, int dstStride) {
    api_.ReadPixels(srcRect, dstRect, buffer, dstFormat, dstStride);
}

// ---- clears and depth

void RenderContext::ClearBuffers(bool clearColor, bool clearDepth, bool clearStencil) {
    int width = 0, height = 0;
    device_.GetBackBufferDimensions(width, height);
    api_.ClearBuffers(clearColor, clearDepth, clearStencil, width, height);
}
void RenderContext::ClearColor3ub(unsigned char r, unsigned char g, unsigned char b) { api_.ClearColor3ub(r, g, b); }
void RenderContext::ClearColor4ub(unsigned char r, unsigned char g, unsigned char b, unsigned char a) { api_.ClearColor4ub(r, g, b, a); }
void RenderContext::ClearBuffersObeyStencil(bool clearColor, bool clearDepth) { api_.ClearBuffersObeyStencil(clearColor, clearDepth); }
void RenderContext::ClearBuffersObeyStencilEx(bool clearColor, bool clearAlpha, bool clearDepth) {
    api_.ClearBuffersObeyStencilEx(clearColor, clearAlpha, clearDepth);
}
void RenderContext::DepthRange(float zNear, float zFar) {
    depthRange_[0] = zNear;
    depthRange_[1] = zFar;
    const int* viewport = targets_.top().viewport;
    applyViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
}
void RenderContext::CullMode(MaterialCullMode_t cullMode) { api_.CullMode(cullMode); }
void RenderContext::OverrideDepthEnable(bool enable, bool depthEnable) { api_.OverrideDepthEnable(enable, depthEnable); }
void RenderContext::OverrideAlphaWriteEnable(bool enable, bool alphaWriteEnable) { api_.OverrideAlphaWriteEnable(enable, alphaWriteEnable); }
void RenderContext::OverrideColorWriteEnable(bool enable, bool colorWriteEnable) { api_.OverrideColorWriteEnable(enable, colorWriteEnable); }
void RenderContext::OverrideTextureFilter(bool minFilter, int filter) { api_.OverrideTextureFilter(minFilter, filter); }
void RenderContext::Unidentified195() { unsupported("IMatRenderContext slot 195"); }
void RenderContext::OverrideBlend(bool enable, bool separate, int source, int destination, int operation) {
    api_.OverrideBlend(enable, separate, source, destination, operation);
}
void RenderContext::OverrideBlendAlpha(bool enable, bool separate, int source, int destination, int operation) {
    api_.OverrideBlendAlpha(enable, separate, source, destination, operation);
}
void RenderContext::SetScissorRect(int left, int top, int right, int bottom, bool enableScissor) {
    api_.SetScissorRect(left, top, right, bottom, enableScissor);
}
bool RenderContext::EnableClipping(bool enable) {
    api_.EnableFastClip(enable);
    return true;
}
void RenderContext::SetHeightClipMode(MaterialHeightClipMode_t mode) {
    heightClipMode_ = mode;
    api_.SetHeightClipMode(mode);
}
MaterialHeightClipMode_t RenderContext::GetHeightClipMode() { return static_cast<MaterialHeightClipMode_t>(heightClipMode_); }
void RenderContext::SetHeightClipZ(float z) { api_.SetHeightClipZ(z); }
void RenderContext::PushCustomClipPlane(const float* plane) { api_.SetFastClipPlane(plane); }
void RenderContext::PopCustomClipPlane() { api_.EnableFastClip(false); }
void RenderContext::EnableUserClipTransformOverride(bool enable) { api_.EnableUserClipTransformOverride(enable); }
void RenderContext::UserClipTransform(const ::VMatrix& worldToView) { api_.UserClipTransform(worldToView); }

// ---- stencil

void RenderContext::SetStencilEnable(bool on) { api_.SetStencilEnable(on); }
void RenderContext::SetStencilFailOperation(StencilOperation_t op) { api_.SetStencilFailOperation(op); }
void RenderContext::SetStencilZFailOperation(StencilOperation_t op) { api_.SetStencilZFailOperation(op); }
void RenderContext::SetStencilPassOperation(StencilOperation_t op) { api_.SetStencilPassOperation(op); }
void RenderContext::SetStencilCompareFunction(StencilComparisonFunction_t function) { api_.SetStencilCompareFunction(function); }
void RenderContext::SetStencilReferenceValue(int reference) { api_.SetStencilReferenceValue(reference); }
void RenderContext::SetStencilTestMask(uint32 mask) { api_.SetStencilTestMask(mask); }
void RenderContext::SetStencilWriteMask(uint32 mask) { api_.SetStencilWriteMask(mask); }
void RenderContext::ClearStencilBufferRectangle(int xmin, int ymin, int xmax, int ymax, int value) {
    api_.ClearStencilBufferRectangle(xmin, ymin, xmax, ymax, value);
}
void RenderContext::PerformFullScreenStencilOperation() { api_.PerformFullScreenStencilOperation(); }

// ---- matrices

void RenderContext::MatrixMode(MaterialMatrixMode_t mode) { api_.MatrixMode(mode); }
void RenderContext::PushMatrix() { api_.PushMatrix(); }
void RenderContext::PopMatrix() { api_.PopMatrix(); }
void RenderContext::LoadMatrix(const ::VMatrix& matrix) { api_.LoadMatrix(const_cast<float*>(matrix.Base())); }
void RenderContext::LoadMatrix(const matrix3x4_t& matrix) { LoadMatrix(::VMatrix(matrix)); }
void RenderContext::MultMatrix(const ::VMatrix& matrix) { api_.MultMatrix(const_cast<float*>(matrix.Base())); }
void RenderContext::MultMatrix(const matrix3x4_t& matrix) { MultMatrix(::VMatrix(matrix)); }
void RenderContext::MultMatrixLocal(const ::VMatrix& matrix) { api_.MultMatrixLocal(const_cast<float*>(matrix.Base())); }
void RenderContext::MultMatrixLocal(const matrix3x4_t& matrix) { MultMatrixLocal(::VMatrix(matrix)); }
void RenderContext::GetMatrix(MaterialMatrixMode_t mode, ::VMatrix* matrix) { api_.GetMatrix(mode, matrix->Base()); }
void RenderContext::GetMatrix(MaterialMatrixMode_t mode, matrix3x4_t* matrix) {
    ::VMatrix full;
    api_.GetMatrix(mode, full.Base());
    std::copy_n(full.Base(), 12, matrix->Base());
}
void RenderContext::LoadIdentity() { api_.LoadIdentity(); }
void RenderContext::Ortho(double left, double top, double right, double bottom, double zNear, double zFar) {
    api_.Ortho(left, top, right, bottom, zNear, zFar);
}
void RenderContext::PerspectiveX(double fovx, double aspect, double zNear, double zFar) { api_.PerspectiveX(fovx, aspect, zNear, zFar); }
void RenderContext::PerspectiveOffCenterX(double fovx, double aspect, double zNear, double zFar, double bottom, double top, double left, double right) {
    api_.PerspectiveOffCenterX(fovx, aspect, zNear, zFar, bottom, top, left, right);
}
void RenderContext::PickMatrix(int x, int y, int width, int height) { api_.PickMatrix(x, y, width, height); }
void RenderContext::Rotate(float angle, float x, float y, float z) { api_.Rotate(angle, x, y, z); }
void RenderContext::Translate(float x, float y, float z) { api_.Translate(x, y, z); }
void RenderContext::Scale(float x, float y, float z) { api_.Scale(x, y, z); }
void RenderContext::GetWorldSpaceCameraPosition(Vector* position) { api_.GetWorldSpaceCameraPosition(&position->x); }
void RenderContext::GetWorldSpaceCameraVectors(Vector*, Vector*, Vector*) { unsupported("GetWorldSpaceCameraVectors"); }
float RenderContext::ComputePixelWidthOfSphere(const Vector& origin, float radius) { return ComputePixelDiameterOfSphere(origin, radius) * 2.0f; }
float RenderContext::ComputePixelDiameterOfSphere(const Vector& origin, float radius) {
    ::VMatrix view, projection;
    GetMatrix(MATERIAL_VIEW, &view);
    GetMatrix(MATERIAL_PROJECTION, &projection);
    int x, y, width, height;
    GetViewport(x, y, width, height);
    return pixelDiameterOfSphere(view, projection, height, origin, radius);
}

// ---- fog

void RenderContext::FogMode(MaterialFogMode_t mode) { api_.SceneFogMode(mode); }
MaterialFogMode_t RenderContext::GetFogMode() { return api_.GetSceneFogMode(); }
void RenderContext::FogStart(float start) { api_.FogStart(start); }
void RenderContext::FogEnd(float end) { api_.FogEnd(end); }
void RenderContext::SetFogZ(float fogZ) { api_.SetFogZ(fogZ); }
void RenderContext::FogColor3f(float r, float g, float b) { api_.SceneFogColor3ub(colourByte(r), colourByte(g), colourByte(b)); }
void RenderContext::FogColor3fv(const float* rgb) { FogColor3f(rgb[0], rgb[1], rgb[2]); }
void RenderContext::FogColor3ub(unsigned char r, unsigned char g, unsigned char b) { api_.SceneFogColor3ub(r, g, b); }
void RenderContext::FogColor3ubv(const unsigned char* rgb) { api_.SceneFogColor3ub(rgb[0], rgb[1], rgb[2]); }
void RenderContext::GetFogColor(unsigned char* rgb) { api_.GetSceneFogColor(rgb); }
void RenderContext::GetFogDistances(float* start, float* end, float* fogZ) { api_.GetFogDistances(start, end, fogZ); }
void RenderContext::FogMaxDensity(float maxDensity) {
    fogMaxDensity_ = maxDensity;
    api_.FogMaxDensity(maxDensity);
}
float RenderContext::GetFogMaxDensity() { return fogMaxDensity_; }

// ---- lights, flashlight, tone mapping, rendering parameters

void RenderContext::SetAmbientLight(float r, float g, float b) { api_.SetAmbientLight(r, g, b); }
void RenderContext::SetLight(int lightNum, const LightDesc_t& desc) { api_.SetLight(lightNum, desc); }
void RenderContext::SetAmbientLightCube(Vector4D cube[6]) { api_.SetAmbientLightCube(cube); }
void RenderContext::SetLightingOrigin(Vector origin) { api_.SetLightingOrigin(origin); }
void RenderContext::DisableAllLocalLights() { api_.DisableAllLocalLights(); }
void RenderContext::SetFlashlightMode(bool enable) {
    flashlightMode_ = enable;
    util_.setFlashlightMode(enable);
}
bool RenderContext::GetFlashlightMode() const { return flashlightMode_; }
void RenderContext::SetFlashlightState(const FlashlightState_t& state, const ::VMatrix& worldToTexture) {
    api_.SetFlashlightState(state, worldToTexture);
}
void RenderContext::SetFlashlightStateEx(const FlashlightState_t& state, const ::VMatrix& worldToTexture, ITexture*) {
    // The flashlight's depth texture is a render target of the texture library, which the shader API cannot sample yet.
    api_.SetFlashlightState(state, worldToTexture);
    unsupported("SetFlashlightStateEx depth texture");
}
void RenderContext::SetShadowDepthBiasFactors(float slopeScaleDepthBias, float depthBias) {
    api_.SetShadowDepthBiasFactors(slopeScaleDepthBias, depthBias);
}
void RenderContext::SetToneMappingScaleLinear(const Vector& scale) {
    immediate_.setToneMappingScale(scale);
    api_.SetToneMappingScaleLinear(scale);
}
Vector RenderContext::GetToneMappingScaleLinear() { return immediate_.toneMappingScale(); }
void RenderContext::ResetToneMappingScale(float monoScale) { SetToneMappingScaleLinear(Vector(monoScale, monoScale, monoScale)); }
void RenderContext::SetGoalToneMappingScale(float monoScale) { SetToneMappingScaleLinear(Vector(monoScale, monoScale, monoScale)); }
void RenderContext::TurnOnToneMapping() {}
void RenderContext::SetFloatRenderingParameter(int index, float value) {
    if (index >= 0 && index < kRenderingParameters) floatParameters_[index] = value;
    api_.SetFloatRenderingParameter(index, value);
}
void RenderContext::SetIntRenderingParameter(int index, int value) {
    if (index >= 0 && index < kRenderingParameters) intParameters_[index] = value;
    api_.SetIntRenderingParameter(index, value);
}
void RenderContext::SetVectorRenderingParameter(int index, const Vector& value) {
    if (index >= 0 && index < kRenderingParameters) vectorParameters_[index] = value;
    api_.SetVectorRenderingParameter(index, value);
}

// ---- meshes, buffers and drawing

IMesh* RenderContext::CreateStaticMesh(VertexFormat_t format, const char* textureBudgetGroup, IMaterial*) {
    return immediate_.createStaticMesh(format, textureBudgetGroup);
}
void RenderContext::DestroyStaticMesh(IMesh* mesh) { immediate_.destroyStaticMesh(mesh); }
IMesh* RenderContext::GetDynamicMesh(bool buffered, IMesh* vertexOverride, IMesh* indexOverride, IMaterial* autoBind) {
    if (autoBind) Bind(autoBind, nullptr);
    return immediate_.dynamicMesh(buffered, vertexOverride, indexOverride);
}
IMesh* RenderContext::GetDynamicMeshEx(VertexFormat_t format, bool buffered, IMesh* vertexOverride, IMesh* indexOverride, IMaterial* autoBind) {
    if (autoBind) Bind(autoBind, nullptr);
    return immediate_.dynamicMeshWithFormat(format, buffered, vertexOverride, indexOverride);
}
IMesh* RenderContext::GetFlexMesh() { return api_.GetFlexMesh(); }
IVertexBuffer* RenderContext::CreateStaticVertexBuffer(VertexFormat_t format, int vertexCount, const char* budgetGroup) {
    return device_.CreateVertexBuffer(SHADER_BUFFER_TYPE_STATIC, format, vertexCount, budgetGroup);
}
IIndexBuffer* RenderContext::CreateStaticIndexBuffer(MaterialIndexFormat_t format, int indexCount, const char* budgetGroup) {
    return device_.CreateIndexBuffer(SHADER_BUFFER_TYPE_STATIC, format, indexCount, budgetGroup);
}
void RenderContext::DestroyVertexBuffer(IVertexBuffer* buffer) { device_.DestroyVertexBuffer(buffer); }
void RenderContext::DestroyIndexBuffer(IIndexBuffer* buffer) { device_.DestroyIndexBuffer(buffer); }
IVertexBuffer* RenderContext::GetDynamicVertexBuffer(int streamId, VertexFormat_t format, bool buffered) {
    return device_.GetDynamicVertexBuffer(streamId, format, buffered);
}
IIndexBuffer* RenderContext::GetDynamicIndexBuffer(MaterialIndexFormat_t format, bool buffered) {
    return device_.GetDynamicIndexBuffer(format, buffered);
}
void RenderContext::BindVertexBuffer(int streamId, IVertexBuffer* buffer, int offsetInBytes, int firstVertex, int vertexCount, VertexFormat_t format, int repetitions) {
    api_.BindVertexBuffer(streamId, buffer, offsetInBytes, firstVertex, vertexCount, format, repetitions);
}
void RenderContext::BindIndexBuffer(IIndexBuffer* buffer, int offsetInBytes) { api_.BindIndexBuffer(buffer, offsetInBytes); }
void RenderContext::Draw(MaterialPrimitiveType_t primitiveType, int firstIndex, int numIndices) { api_.Draw(primitiveType, firstIndex, numIndices); }
void RenderContext::GetMaxToRender(IMesh* mesh, bool maxUntilFlush, int* maxVertices, int* maxIndices) {
    api_.GetMaxToRender(mesh, maxUntilFlush, maxVertices, maxIndices);
}
int RenderContext::GetMaxVerticesToRender(IMaterial*) { return 32768; }
int RenderContext::GetMaxIndicesToRender() { return 32768; }
namespace {
// Screen space draws run with the view and projection matrices at identity and put the caller's matrices back.
template <class Draw>
void withIdentityMatrices(IShaderAPI& api, Draw&& draw) {
    for (const MaterialMatrixMode_t mode : {MATERIAL_VIEW, MATERIAL_PROJECTION}) {
        api.MatrixMode(mode);
        api.PushMatrix();
        api.LoadIdentity();
    }
    draw();
    for (const MaterialMatrixMode_t mode : {MATERIAL_PROJECTION, MATERIAL_VIEW}) {
        api.MatrixMode(mode);
        api.PopMatrix();
    }
}
}   // namespace

void RenderContext::DrawScreenSpaceQuad(IMaterial* material) {
    if (!material) return;
    Bind(material, nullptr);
    drawBoundScreenSpaceQuad();
}

void RenderContext::DrawScreenSpaceRectangle(IMaterial* material, int destx, int desty, int width, int height, float srcX0, float srcY0, float srcX1,
                                             float srcY1, int srcWidth, int srcHeight, void*, int xDice, int yDice) {
    if (!material) return;
    Bind(material, nullptr);
    drawBoundScreenSpaceRectangle(destx, desty, width, height, srcX0, srcY0, srcX1, srcY1, srcWidth, srcHeight, xDice, yDice);
}

void RenderContext::drawBoundScreenSpaceQuad() {
    int width = 0, height = 0;
    GetRenderTargetDimensions(width, height);
    withIdentityMatrices(api_, [&] { immediate_.drawScreenSpaceQuad(width, height); });
}

void RenderContext::drawBoundScreenSpaceRectangle(int destX, int destY, int width, int height, float u0, float v0, float u1, float v1, int sourceWidth,
                                                  int sourceHeight, int xDice, int yDice) {
    int x = 0, y = 0, viewportWidth = 0, viewportHeight = 0;
    GetViewport(x, y, viewportWidth, viewportHeight);
    const ImmediateContext::ScreenRect rect{destX, destY, width, height, u0, v0, u1, v1, sourceWidth, sourceHeight, xDice, yDice};
    withIdentityMatrices(api_, [&] { immediate_.drawScreenSpaceRectangle(rect, viewportWidth, viewportHeight); });
}
// Stock (hardware context slots 141-144): the batch is a dynamic mesh over a vertex mesh and an index mesh, drawn in ranges.
void RenderContext::BeginBatch(IMesh* indices) { batchIndices_ = indices; }

void RenderContext::BindBatch(IMesh* vertices, IMaterial* autoBind) {
    batchMesh_ = GetDynamicMesh(false, vertices, batchIndices_, autoBind);
}

void RenderContext::DrawBatch(int firstIndex, int numIndices) {
    if (!batchMesh_) {
        Warn("DrawBatch missing m_pBatchMesh\n");
        return;
    }
    batchMesh_->Draw(firstIndex, numIndices);
}

void RenderContext::EndBatch() {
    batchIndices_ = nullptr;
    batchMesh_ = nullptr;
}
ICallQueue* RenderContext::GetCallQueue() { return nullptr; }   // the stock hardware context has none either

// ---- selection mode (picking), occlusion queries, deformations

int RenderContext::SelectionMode(bool selectionMode) { return api_.SelectionMode(selectionMode); }
void RenderContext::SelectionBuffer(unsigned int* buffer, int size) { api_.SelectionBuffer(buffer, size); }
void RenderContext::ClearSelectionNames() { api_.ClearSelectionNames(); }
void RenderContext::LoadSelectionName(int name) { api_.LoadSelectionName(name); }
void RenderContext::PushSelectionName(int name) { api_.PushSelectionName(name); }
void RenderContext::PopSelectionName() { api_.PopSelectionName(); }
// The game's handle and the shader API's are both opaque pointers to the same query object.
static ShaderAPIOcclusionQuery_t queryOf(OcclusionQueryObjectHandle_t handle) { return reinterpret_cast<ShaderAPIOcclusionQuery_t>(handle); }

OcclusionQueryObjectHandle_t RenderContext::CreateOcclusionQueryObject() {
    return reinterpret_cast<OcclusionQueryObjectHandle_t>(api_.CreateOcclusionQueryObject());
}
void RenderContext::DestroyOcclusionQueryObject(OcclusionQueryObjectHandle_t query) { api_.DestroyOcclusionQueryObject(queryOf(query)); }
void RenderContext::ResetOcclusionQueryObject(OcclusionQueryObjectHandle_t) {}
void RenderContext::BeginOcclusionQueryDrawing(OcclusionQueryObjectHandle_t query) { api_.BeginOcclusionQueryDrawing(queryOf(query)); }
void RenderContext::EndOcclusionQueryDrawing(OcclusionQueryObjectHandle_t query) { api_.EndOcclusionQueryDrawing(queryOf(query)); }
int RenderContext::OcclusionQuery_GetNumPixelsRendered(OcclusionQueryObjectHandle_t query) {
    return api_.OcclusionQuery_GetNumPixelsRendered(queryOf(query));
}
void RenderContext::PushDeformation(const DeformationBase_t* deformation) { api_.PushDeformation(deformation); }
void RenderContext::PopDeformation() { api_.PopDeformation(); }
int RenderContext::GetNumActiveDeformations() const { return api_.GetNumActiveDeformations(); }

// ---- morphs and flex weights, colour correction: later phases

// The context's morphs are the material system's own objects (morph.h) behind the SDK's interface, whose first three slots
// they share.
IMorph* RenderContext::CreateMorph(MorphFormat_t format, const char*) {
    if (!morphs_ || format == 0) {
        Warn("CreateMorph invalid input\n");
        return nullptr;
    }
    GmodMorph* morph = morphs_->CreateMorph();
    morph->SetMorphFormat(static_cast<int>(format));
    return reinterpret_cast<IMorph*>(morph);
}

void RenderContext::DestroyMorph(IMorph* morph) {
    if (!morphs_ || !morph) return;
    if (boundMorph_ == morph) BindMorph(nullptr);
    morphs_->DestroyMorph(reinterpret_cast<GmodMorph*>(morph));
}

void RenderContext::BindMorph(IMorph* morph) {
    if (boundMorph_ != morph) api_.FlushBufferedPrimitives();
    api_.EnableHWMorphing(morph != nullptr);
    boundMorph_ = morph;
    GmodMorph* bound = reinterpret_cast<GmodMorph*>(morph);
    util_.setBoundMorphFormat(bound ? bound->GetMorphFormat() : 0);
    if (bound) bound->SelectInList(morphList_);
}

void RenderContext::SetFlexWeights(int firstWeight, int count, const MorphWeight_t* weights) { api_.SetFlexWeights(firstWeight, count, weights); }

void RenderContext::BeginMorphAccumulation() {
    if (morphs_) morphs_->BeginAccumulation(&morphList_);
}

void RenderContext::EndMorphAccumulation() {
    if (morphs_) morphs_->EndAccumulation(&morphList_);
}

void RenderContext::AccumulateMorph(IMorph* morph, int count, const MorphWeight_t* weights) {
    if (!morphs_ || !morph) return;
    morphs_->AccumulateMorph(&morphList_, reinterpret_cast<GmodMorph*>(morph), count, reinterpret_cast<const MorphWeight*>(weights));
}

bool RenderContext::GetMorphAccumulatorTexCoord(Vector2D* texCoord, IMorph* morph, int vertex) {
    float uv[2] = {};
    if (!morphs_ || !morphs_->GetTexCoord(&morphList_, uv, reinterpret_cast<GmodMorph*>(morph), vertex)) {
        texCoord->Init(0.0f, 0.0f);
        return false;
    }
    texCoord->Init(uv[0], uv[1]);
    return true;
}
void RenderContext::EnableColorCorrection(bool) { unsupported("EnableColorCorrection"); }
ColorCorrectionHandle_t RenderContext::AddLookup(const char*) {
    unsupported("AddLookup");
    return 0;   // INVALID_COLOR_CORRECTION_HANDLE
}
bool RenderContext::RemoveLookup(ColorCorrectionHandle_t) { return false; }
void RenderContext::LockLookup(ColorCorrectionHandle_t) {}
void RenderContext::LoadLookup(ColorCorrectionHandle_t, const char*) {}
void RenderContext::UnlockLookup(ColorCorrectionHandle_t) {}
void RenderContext::SetLookupWeight(ColorCorrectionHandle_t, float) {}
void RenderContext::ResetLookupWeights() {}
void RenderContext::SetResetable(ColorCorrectionHandle_t, bool) {}

// ---- calls the stock hardware context ignores, and render data

void RenderContext::Unused3() {}
void RenderContext::Unused4() {}
void RenderContext::Unused5() {}
void RenderContext::Unused6() {}
void RenderContext::Unused7() {}
void RenderContext::Unused8() {}
void RenderContext::SetFullScreenDepthTextureValidityFlag(bool) {}
void RenderContext::SetNonInteractivePacifierTexture(ITexture*, float, float, float) {}
void RenderContext::SetNonInteractiveTempFullscreenBuffer(ITexture*, MaterialNonInteractiveMode_t) {}
void RenderContext::EnableNonInteractiveMode(MaterialNonInteractiveMode_t) {}
void RenderContext::RefreshFrontBufferNonInteractive() {}
void* RenderContext::LockRenderData(int sizeInBytes) {
    renderData_.push_back(std::make_unique<uint8_t[]>(static_cast<size_t>(sizeInBytes)));
    return renderData_.back().get();
}
void RenderContext::UnlockRenderData(void* data) {
    std::erase_if(renderData_, [data](const std::unique_ptr<uint8_t[]>& block) { return block.get() == data; });
}
void RenderContext::AddRefRenderData() {}
void RenderContext::ReleaseRenderData() {}
bool RenderContext::IsRenderData(const void* data) const {
    return std::any_of(renderData_.begin(), renderData_.end(), [data](const std::unique_ptr<uint8_t[]>& block) { return block.get() == data; });
}
void RenderContext::PrintfVA(char*, va_list) {}
void RenderContext::Printf(const char*, ...) {}
float RenderContext::Knob(char*, float*) { return 0.0f; }

}   // namespace g64ms
