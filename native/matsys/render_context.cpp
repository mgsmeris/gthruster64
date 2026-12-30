#include "render_context.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <emmintrin.h>
#include <functional>

#include "materialsystem/imesh.h"
#include "shaderapi/ishaderapi.h"
#include "shaderapi/IShaderDevice.h"
#include "mathlib/vmatrix.h"

#include "render/textures/gmod_interfaces.h"

#include "diag.h"
#include "draw_limits.h"
#include "matrix_layout.h"
#include "pixel_size.h"
#include "material.h"
#include "var_block.h"

namespace g64ms {

namespace {

unsigned char colourByte(float channel) {
    return static_cast<unsigned char>(std::clamp(channel, 0.0f, 1.0f) * 255.0f + 0.5f);
}

Material* materialOf(IMaterial* material) {
    return static_cast<Material*>(static_cast<IMaterialInternal*>(material));
}

// The material a bind draws with: a sub-rectangle's page, as stock's sub-rectangle hands every drawing call to it.
Material* drawnMaterial(IMaterial* material) {
    Material* target = materialOf(material);
    target->Precache();
    Material* page = target->subRectPage();
    return page ? page : target;
}

constexpr int kBaseTextureParam = 6;   // $basetexture in every shader's parameter list (BASETEXTURE)
constexpr int kMaxPacifierFrames = 64;   // the size of ShaderNonInteractiveInfo_t::m_pPacifierTextures

g64tex::gmod::ITexture* libraryTexture(ITexture* texture) { return reinterpret_cast<g64tex::gmod::ITexture*>(texture); }

int compareTextureNames(ITexture* first, ITexture* second) {
    return _stricmp(first ? libraryTexture(first)->GetName() : "", second ? libraryTexture(second)->GetName() : "");
}

template <class Value>
int orderOf(const Value& first, const Value& second) {
    return std::less<Value>()(second, first) ? 1 : (std::less<Value>()(first, second) ? -1 : 0);
}

}   // namespace

RenderContext::~RenderContext() {
    holdTexture(localCubemap_, nullptr);
    holdTexture(pacifier_, nullptr);
    for (ITexture*& buffer : nonInteractiveBuffers_) holdTexture(buffer, nullptr);
}

void RenderContext::holdTexture(ITexture*& held, ITexture* texture) {
    if (held == texture) return;
    if (texture) textures_.retain(texture);
    if (held) textures_.release(held);
    held = texture;
}

RenderContext::RenderContext(const RenderContextParts& parts)
    : api_(parts.api),
      device_(parts.device),
      immediate_(parts.immediate),
      lightmaps_(parts.lightmaps),
      util_(parts.util),
      textures_(parts.textures),
      queries_(parts.queries),
      hidden_(parts.hiddenMaterial),
      toneMapping_(parts.toneMapping),
      hardware_(parts.hardware),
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
    Material* target = drawnMaterial(material);
    currentProxy_ = proxyData;
    // Proxies change the material's variables for this bind, before the shader reads them in its dynamic pass.
    target->Precache();
    target->ensureProxies();
    if (target->HasProxy()) target->CallBindProxy(proxyData);
    immediate_.bind(*target, materialOf(material));
}

void RenderContext::bindWithoutProxies(IMaterial* material) {
    Material* target = drawnMaterial(material);
    target->Precache();
    immediate_.bind(*target, materialOf(material));
}

VarBlock* RenderContext::keepValues(IMaterial* material) {
    Material* target = drawnMaterial(material);
    VarBlock* values = VarBlock::capture(*target, textures_);
    values->changeId = target->GetChangeID();
    return values;
}

void RenderContext::bindWithValues(IMaterial* material, VarBlock& values, ITexture* glint) {
    if (glint) {
        for (size_t i = 0; i < values.size(); ++i)
            if (std::strcmp(values.params()[i]->GetName(), "$glint") == 0) values.params()[i]->SetTextureValue(glint);
    }
    bindRecorded(*drawnMaterial(material), values.drawValues(), materialOf(material));
}

void RenderContext::unbindValues(IMaterial* material) { drawnMaterial(material)->setDrawValues({}); }

// Everything a state or draw command reads of the context itself; the shader API's state is copied by the shader API.
void RenderContext::copyDrawState(const RenderContext& from) {
    immediate_.copyDrawState(from.immediate_);
    clipPlanes_ = from.clipPlanes_;
    clippingEnabled_ = from.clippingEnabled_;
    heightClipZ_ = from.heightClipZ_;
    heightClipping_ = from.heightClipping_;
    heightClipMode_ = from.heightClipMode_;
    renderDepth_ = from.renderDepth_;
    holdTexture(localCubemap_, from.localCubemap_);
    std::copy_n(from.depthRange_, 2, depthRange_);
    flashlightMode_ = from.flashlightMode_;
    fogMaxDensity_ = from.fogMaxDensity_;
    std::copy_n(from.floatParameters_, kRenderingParameters, floatParameters_);
    std::copy_n(from.intParameters_, kRenderingParameters, intParameters_);
    std::copy_n(from.vectorParameters_, kRenderingParameters, vectorParameters_);
    morphs_ = from.morphs_;
    boundMorph_ = from.boundMorph_;
    lastDynamic_ = {};
}

void RenderContext::bindRecorded(Material& material, const DrawValues& values, Material* bound) {
    material.setDrawValues(values);
    immediate_.bind(material, bound);
}

namespace {
// The recorded indices into the mesh's (write-combined upload) memory, rebased on the vertices the lock placed: a copy when they
// start at 0, the usual case with a vertex override, and eight at a time otherwise.
void copyIndices(unsigned short* out, const uint16_t* in, int count, unsigned short firstVertex) {
    if (firstVertex == 0) {
        std::memcpy(out, in, static_cast<size_t>(count) * sizeof(uint16_t));
        return;
    }
    const __m128i add = _mm_set1_epi16(static_cast<short>(firstVertex));
    int i = 0;
    for (; i + 8 <= count; i += 8)
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_add_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(in + i)), add));
    for (; i < count; ++i) out[i] = static_cast<unsigned short>(in[i] + firstVertex);
}
}   // namespace

void RenderContext::drawDynamic(const DynamicDraw& draw) {
    const LastDynamic& last = lastDynamic_;
    if (draw.repeat && last.mesh && last.fetch == immediate_.dynamicFetches() && last.vertices == draw.vertices && last.indices == draw.indices &&
        last.vertexOverride == draw.vertexOverride && last.indexOverride == draw.indexOverride && last.format == draw.format &&
        last.boneWeights == draw.boneWeights) {
        last.mesh->SetPrimitiveType(draw.primitive);
        last.mesh->Draw(draw.firstIndex, draw.indexDrawCount);
        return;
    }
    IMesh* mesh = draw.format ? immediate_.dynamicMeshWithFormat(draw.format, draw.buffered, draw.vertexOverride, draw.indexOverride, draw.boneWeights)
                              : immediate_.dynamicMesh(draw.buffered, draw.vertexOverride, draw.indexOverride, draw.boneWeights);
    if (!mesh) return;
    mesh->SetPrimitiveType(draw.primitive);
    MeshDesc_t desc;
    mesh->LockMesh(draw.vertexOverride ? 0 : draw.vertexCount, draw.indexOverride ? 0 : draw.indexCount, desc);
    if (!draw.vertexOverride && draw.vertexCount > 0 && desc.m_pPosition) {
        if (draw.keptCount)
            CopyWithKeptVertices(reinterpret_cast<uint8_t*>(desc.m_pPosition), draw.vertices, draw.vertexCount, draw.kept, draw.keptCount);
        else
            std::memcpy(desc.m_pPosition, draw.vertices, static_cast<size_t>(draw.vertexCount) * draw.vertexBytes);
    }
    if (!draw.indexOverride && draw.indexCount > 0 && desc.m_pIndices)
        copyIndices(desc.m_pIndices, draw.indices, draw.indexCount, static_cast<unsigned short>(desc.m_nFirstVertex));
    mesh->UnlockMesh(draw.vertexOverride ? 0 : draw.vertexCount, draw.indexOverride ? 0 : draw.indexCount, desc);
    lastDynamic_ = {mesh, draw.vertices, draw.indices, draw.vertexOverride, draw.indexOverride, draw.format, draw.boneWeights, immediate_.dynamicFetches()};
    mesh->Draw(draw.firstIndex, draw.indexDrawCount);
}

// Stock 0x34790: no cubemap, or one whose file failed, is the default one.
ITexture* boundCubemap(TextureServices& textures, ITexture* texture) { return texture && textures.awaitHeader(texture) ? texture : MaterialVar::DefaultCubemap(); }

// The shaders are handed the cubemap's handle, which is given back when nobody holds the texture: the context holds it for as long as
// it is the one bound.
void RenderContext::BindLocalCubemap(ITexture* texture) {
    holdTexture(localCubemap_, boundCubemap(textures_, texture));
    texture = localCubemap_;
    util_.setLocalCubemap(texture ? textures_.apiHandle(texture, 0, 0) : 0);
}
ITexture* RenderContext::GetLocalCubemap() { return localCubemap_ ? localCubemap_ : MaterialVar::StartingCubemap(); }
void RenderContext::BindLightmapPage(int lightmapPageId) { lightmaps_.setCurrentPage(lightmapPageId); }
void RenderContext::BindLightmapTexture(ITexture*) { unsupported("BindLightmapTexture"); }
IMaterial* RenderContext::GetCurrentMaterial() { return immediate_.boundMaterial(); }
int RenderContext::GetCurrentNumBones() const { return api_.GetCurrentNumBones(); }
void* RenderContext::GetCurrentProxy() { return currentProxy_; }
void RenderContext::SetNumBoneWeights(int numBones) { api_.SetNumBoneWeights(numBones); }
void RenderContext::LoadBoneMatrix(int boneIndex, const matrix3x4_t& matrix) { api_.LoadBoneMatrix(boneIndex, matrix.Base()); }

// The order the engine sorts the world's materials by when it builds the map's meshes, so that surfaces drawn with the same
// state follow each other (stock 0x180034F70): pass count, vertex format, snapshots, base texture, lightmap page, and the
// material itself last. Reads only what a precached material keeps, so the queued context answers with it on the game thread.
int RenderContext::CompareMaterialCombos(IMaterial* material1, IMaterial* material2, int lightMapID1, int lightMapID2) {
    Material* first = drawnMaterial(material1);
    Material* second = drawnMaterial(material2);
    const VertexFormat_t format1 = first->GetVertexFormat();   // precaches: the snapshots exist after it
    const VertexFormat_t format2 = second->GetVertexFormat();
    const ShaderRenderState* state1 = first->renderState();
    const ShaderRenderState* state2 = second->renderState();
    const int passes1 = state1 ? state1->groups[0].passCount : 0;
    const int passes2 = state2 ? state2->groups[0].passCount : 0;
    if (passes1 != passes2) return passes2 - passes1;
    if (passes1 > 1 && format1 != format2) return orderOf(format1, format2);
    for (int pass = 0; pass < passes1; ++pass) {
        const SnapshotId snapshot1 = state1->groups[0].snapshots[pass];
        const SnapshotId snapshot2 = state2->groups[0].snapshots[pass];
        if (snapshot1 == snapshot2) continue;
        if (const int order = api_.CompareSnapshots(snapshot1, snapshot2)) return order;
    }
    if (format1 != format2) return orderOf(format1, format2);

    IMaterialVar* base1 = first->ShaderParamCount() > kBaseTextureParam ? first->GetShaderParams()[kBaseTextureParam] : nullptr;
    IMaterialVar* base2 = second->ShaderParamCount() > kBaseTextureParam ? second->GetShaderParams()[kBaseTextureParam] : nullptr;
    const int type1 = base1 ? base1->type() : -1;
    const int type2 = base2 ? base2->type() : -1;
    if (type1 == MATERIAL_VAR_TYPE_TEXTURE || type2 == MATERIAL_VAR_TYPE_TEXTURE) {
        if (type1 != type2) return type2 - type1;
        if (const int order = compareTextureNames(base1->GetTextureValue(), base2->GetTextureValue())) return order;
    }
    if (lightMapID1 != lightMapID2) return lightMapID1 - lightMapID2;
    return orderOf(first, second);
}

// ---- render targets and viewport

ITexture* RenderContext::renderTarget(int id) const {
    return id >= 0 && id < RenderTargetStack::kMaxTargets ? targets_.top().colour[id] : nullptr;
}

void RenderContext::beginFrame() { api_.BeginFrame(); }
void RenderContext::endFrame() { api_.EndFrame(); }
void RenderContext::present() {
    device_.Present();
    renderData_.nextFrame();
}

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
    util_.setFrameBufferCopy(textureIndex, texture);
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
// ---- clip planes (stock CMatRenderContext slots 39, 40, 125, 126, 136, 230, 231)

// Stock 0x36DB0: returns the state before the call.
bool RenderContext::EnableClipping(bool enable) {
    if (enable == clippingEnabled_) return enable;
    clippingEnabled_ = enable;
    applyClipPlanes();
    return !enable;
}
void RenderContext::SetHeightClipMode(MaterialHeightClipMode_t mode) {
    if (heightClipMode_ == mode) return;
    heightClipMode_ = mode;
    updateHeightClipPlane();
}
MaterialHeightClipMode_t RenderContext::GetHeightClipMode() { return static_cast<MaterialHeightClipMode_t>(heightClipMode_); }
void RenderContext::SetHeightClipZ(float z) {
    if (heightClipZ_ == z) return;
    heightClipZ_ = z;
    updateHeightClipPlane();
}
void RenderContext::PushCustomClipPlane(const float* plane) {
    clipPlanes_.push_back(ClipPlane{{plane[0], plane[1], plane[2], plane[3]}, false});
    applyClipPlanes();
}
// Stock 0x39570: takes the endmost plane that is not the height clip plane.
void RenderContext::PopCustomClipPlane() {
    for (size_t index = clipPlanes_.size(); index-- > 0;) {
        if (clipPlanes_[index].heightClip) continue;
        clipPlanes_.erase(clipPlanes_.begin() + static_cast<std::ptrdiff_t>(index));
        applyClipPlanes();
        return;
    }
}

// Stock 0x3B140: the height clip mode is one more plane in the list, replaced in place while the mode is on.
void RenderContext::updateHeightClipPlane() {
    size_t existing = clipPlanes_.size();
    for (size_t index = clipPlanes_.size(); index-- > 0;) {
        if (!clipPlanes_[index].heightClip) continue;
        existing = index;
        break;
    }
    const bool found = existing != clipPlanes_.size();
    if (heightClipMode_ == MATERIAL_HEIGHTCLIPMODE_DISABLE) {
        if (found) clipPlanes_.erase(clipPlanes_.begin() + static_cast<std::ptrdiff_t>(existing));
    } else {
        const bool above = heightClipMode_ == MATERIAL_HEIGHTCLIPMODE_RENDER_ABOVE_HEIGHT;
        const ClipPlane plane{{0.0f, 0.0f, above ? 1.0f : -1.0f, above ? heightClipZ_ : -heightClipZ_}, true};
        if (found) clipPlanes_[existing] = plane;
        else clipPlanes_.push_back(plane);
    }
    applyClipPlanes();
}

// Stock 0x33CD0. With user clip planes the last planes that fit are set and the rest switched off; only hardware that asks
// for fast clipping gets the oblique projection, and only while there is a plane.
void RenderContext::applyClipPlanes() {
    constexpr int kUserClipPlanes = 6;
    const int maxPlanes = hardware_ ? hardware_->MaxUserClipPlanes() : kUserClipPlanes;
    const int count = clippingEnabled_ ? static_cast<int>(clipPlanes_.size()) : 0;
    if (maxPlanes >= 1 && !(hardware_ && hardware_->UseFastClipping())) {
        const int used = count < maxPlanes ? count : maxPlanes;
        const int first = count - used;
        for (int index = 0; index < used; ++index) {
            api_.SetClipPlane(index, clipPlanes_[static_cast<size_t>(first + index)].plane);
            api_.EnableClipPlane(index, true);
        }
        float unused[4];
        std::memset(unused, 0xFF, sizeof(unused));   // stock's value for a plane that is off
        for (int index = used; index < maxPlanes; ++index) {
            api_.EnableClipPlane(index, false);
            api_.SetClipPlane(index, unused);
        }
        return;
    }
    if (count > 0) {
        api_.EnableFastClip(true);
        api_.SetFastClipPlane(clipPlanes_[static_cast<size_t>(count - 1)].plane);
    } else {
        api_.EnableFastClip(false);
    }
}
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
// Every matrix is transposed on its way to and from the shader API (matrix_layout.h). The products then match too:
// VMatrix's m * top is Direct3D's top' * m' (MultMatrix) and top * m is m' * top' (MultMatrixLocal).
void RenderContext::LoadMatrix(const ::VMatrix& matrix) {
    float api[16];
    transposeMatrix(matrix.Base(), api);
    api_.LoadMatrix(api);
}
void RenderContext::LoadMatrix(const matrix3x4_t& matrix) { LoadMatrix(::VMatrix(matrix)); }
void RenderContext::MultMatrix(const ::VMatrix& matrix) {
    float api[16];
    transposeMatrix(matrix.Base(), api);
    api_.MultMatrix(api);
}
void RenderContext::MultMatrix(const matrix3x4_t& matrix) { MultMatrix(::VMatrix(matrix)); }
void RenderContext::MultMatrixLocal(const ::VMatrix& matrix) {
    float api[16];
    transposeMatrix(matrix.Base(), api);
    api_.MultMatrixLocal(api);
}
void RenderContext::MultMatrixLocal(const matrix3x4_t& matrix) { MultMatrixLocal(::VMatrix(matrix)); }
void RenderContext::GetMatrix(MaterialMatrixMode_t mode, ::VMatrix* matrix) {
    float api[16];
    api_.GetMatrix(mode, api);
    transposeMatrix(api, matrix->Base());
}
void RenderContext::GetMatrix(MaterialMatrixMode_t mode, matrix3x4_t* matrix) {
    ::VMatrix full;
    GetMatrix(mode, &full);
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
// The shader API keeps the depth texture with the state; the flashlight pass reads it back through GetFlashlightStateEx
// and binds it with the material system's BindTexture, which resolves it to the shader API's depth target. The texture is
// the shader DLLs' ITexture seen through GMod's header, as the state's spotlight texture is.
void RenderContext::SetFlashlightStateEx(const FlashlightState_t& state, const ::VMatrix& worldToTexture, ITexture* depthTexture) {
    api_.SetFlashlightStateEx(state, worldToTexture, reinterpret_cast<::ITexture*>(depthTexture));
}
void RenderContext::setFlashlightState(const GModFlashlightState& state, const ::VMatrix& worldToTexture, ITexture* depthTexture) {
    const auto& whole = *reinterpret_cast<const FlashlightState_t*>(state.bytes);
    if (depthTexture) SetFlashlightStateEx(whole, worldToTexture, depthTexture);
    else SetFlashlightState(whole, worldToTexture);
}
void RenderContext::SetShadowDepthBiasFactors(float slopeScaleDepthBias, float depthBias) {
    api_.SetShadowDepthBiasFactors(slopeScaleDepthBias, depthBias);
}
void RenderContext::SetToneMappingScaleLinear(const Vector& scale) {
    immediate_.setToneMappingScale(scale);
    api_.SetToneMappingScaleLinear(scale);
    if (toneMapping_) toneMapping_->noteSent(scale);
}
// The rest of the tone mapping is the game thread's (ToneMapping); this context has it only in immediate mode, and the
// queued context answers these calls otherwise.
Vector RenderContext::GetToneMappingScaleLinear() {
    return toneMapping_ ? toneMapping_->lastSent() : immediate_.toneMappingScale();
}
void RenderContext::ResetToneMappingScale(float monoScale) {
    SetToneMappingScaleLinear(toneMapping_ ? toneMapping_->reset(monoScale) : Vector(monoScale, monoScale, monoScale));
}
void RenderContext::SetGoalToneMappingScale(float monoScale) {
    if (toneMapping_) toneMapping_->setGoal(monoScale);
}
void RenderContext::TurnOnToneMapping() {
    Vector scale;
    if (toneMapping_ && toneMapping_->advance(scale)) SetToneMappingScaleLinear(scale);
}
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
    return immediate_.dynamicMesh(buffered, vertexOverride, indexOverride, dynamicBoneWeights(GetCurrentNumBones()));
}
IMesh* RenderContext::GetDynamicMeshEx(VertexFormat_t format, bool buffered, IMesh* vertexOverride, IMesh* indexOverride, IMaterial* autoBind) {
    if (autoBind) Bind(autoBind, nullptr);
    return immediate_.dynamicMeshWithFormat(format, buffered, vertexOverride, indexOverride, dynamicBoneWeights(GetCurrentNumBones()));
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
int RenderContext::GetMaxVerticesToRender(IMaterial* material) { return MaxVerticesToRender(material); }
int RenderContext::GetMaxIndicesToRender() { return kMaxDrawIndices; }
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
                                             float srcY1, int srcWidth, int srcHeight, void* clientRenderable, int xDice, int yDice) {
    if (!material) return;
    Bind(material, clientRenderable);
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
// The game's handles are OcclusionQueries objects, each a ring of shader API queries (stock's COcclusionQueryMgr).
OcclusionQueryObjectHandle_t RenderContext::CreateOcclusionQueryObject() {
    const OcclusionQueryObjectHandle_t query = queries_.create();
    queries_.makeQueries(query);
    return query;
}
void RenderContext::DestroyOcclusionQueryObject(OcclusionQueryObjectHandle_t query) { queries_.destroy(query); }
void RenderContext::ResetOcclusionQueryObject(OcclusionQueryObjectHandle_t query) { queries_.reset(query); }
void RenderContext::BeginOcclusionQueryDrawing(OcclusionQueryObjectHandle_t query) { queries_.begin(query); }
void RenderContext::EndOcclusionQueryDrawing(OcclusionQueryObjectHandle_t query) { queries_.end(query); }
// Stock's immediate context takes in what is back and answers the last result (0x47DE0 with its poll); it never waits.
int RenderContext::OcclusionQuery_GetNumPixelsRendered(OcclusionQueryObjectHandle_t query) {
    queries_.poll(query);
    return queries_.lastResult(query);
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

void RenderContext::prepareMorph(IMorph& morph) {
    if (morphs_) morphs_->host().prepareMorph(static_cast<Morph&>(reinterpret_cast<GmodMorph&>(morph)));
}

bool RenderContext::hasMorphRoom(const IMorph& morph) const {
    return morphs_ && MorphManager::hasRoom(morphList_, static_cast<const Morph&>(reinterpret_cast<const GmodMorph&>(morph)));
}

bool RenderContext::accumulatesMorph(const IMorph& morph) const {
    const Morph* const wanted = static_cast<const Morph*>(reinterpret_cast<const GmodMorph*>(&morph));
    return std::find(morphList_.morphs, morphList_.morphs + morphList_.count, wanted) != morphList_.morphs + morphList_.count;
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

// ---- colour correction
//
// Stock slots 169 to 177 jump straight into the colour-correction system (COLORCORRECTION_VERSION_1) with the caller's arguments:
// the client's color_correction entities add their lookups and set the weights through the context, and the game draws
// dev/engine_post only while a weight is not zero.

namespace {

// The context's handle is 32 bits in the interface header and the system's 64; "no correction" is all ones in both.
ColorCorrectionHandle lookupHandle(ColorCorrectionHandle_t handle) {
    return handle == static_cast<ColorCorrectionHandle_t>(kIdentityLookup) ? kIdentityLookup : static_cast<ColorCorrectionHandle>(handle);
}

}   // namespace

void RenderContext::EnableColorCorrection(bool enable) {
    if (IColorCorrectionSystem* system = util_.colorCorrection()) system->EnableColorCorrection(enable);
}
ColorCorrectionHandle_t RenderContext::AddLookup(const char* name) {
    IColorCorrectionSystem* system = util_.colorCorrection();
    return system ? static_cast<ColorCorrectionHandle_t>(system->AddLookup(name)) : 0;   // 0: no lookup was made
}
bool RenderContext::RemoveLookup(ColorCorrectionHandle_t handle) {
    IColorCorrectionSystem* system = util_.colorCorrection();
    return system && system->RemoveLookup(lookupHandle(handle));
}
void RenderContext::LockLookup(ColorCorrectionHandle_t handle) {
    if (IColorCorrectionSystem* system = util_.colorCorrection()) system->LockLookup(lookupHandle(handle));
}
void RenderContext::LoadLookup(ColorCorrectionHandle_t handle, const char* name) {
    if (IColorCorrectionSystem* system = util_.colorCorrection()) system->LoadLookup(lookupHandle(handle), name);
}
void RenderContext::UnlockLookup(ColorCorrectionHandle_t handle) {
    if (IColorCorrectionSystem* system = util_.colorCorrection()) system->UnlockLookup(lookupHandle(handle));
}
void RenderContext::SetLookupWeight(ColorCorrectionHandle_t handle, float weight) {
    if (IColorCorrectionSystem* system = util_.colorCorrection()) system->SetLookupWeight(lookupHandle(handle), weight);
}
void RenderContext::ResetLookupWeights() {
    if (IColorCorrectionSystem* system = util_.colorCorrection()) system->ResetLookupWeights();
}
void RenderContext::SetResetable(ColorCorrectionHandle_t handle, bool resetable) {
    if (IColorCorrectionSystem* system = util_.colorCorrection()) system->SetResetable(lookupHandle(handle), resetable);
}

// ---- calls the stock hardware context ignores, and render data

void RenderContext::Unused3() {}
void RenderContext::Unused4() {}
void RenderContext::Unused5() {}
void RenderContext::Unused6() {}
void RenderContext::Unused7() {}
void RenderContext::Unused8() {}
void RenderContext::SetFullScreenDepthTextureValidityFlag(bool) {}

// Stock 0x18003A710, 0x18003A770, 0x180036E20 and 0x180039F20: the context keeps the textures, and hands their shader API
// handles to the device when the mode is switched on. What is drawn with them is the device's business.
void RenderContext::SetNonInteractivePacifierTexture(ITexture* texture, float normalizedX, float normalizedY, float normalizedSize) {
    holdTexture(pacifier_, texture);
    pacifierX_ = normalizedX;
    pacifierY_ = normalizedY;
    pacifierSize_ = normalizedSize;
}

void RenderContext::SetNonInteractiveTempFullscreenBuffer(ITexture* texture, MaterialNonInteractiveMode_t mode) {
    if (mode < 0 || mode >= MATERIAL_NON_INTERACTIVE_MODE_COUNT) return;
    holdTexture(nonInteractiveBuffers_[mode], texture);
}

void RenderContext::EnableNonInteractiveMode(MaterialNonInteractiveMode_t mode) {
    if (mode < MATERIAL_NON_INTERACTIVE_MODE_NONE || mode >= MATERIAL_NON_INTERACTIVE_MODE_COUNT) return;
    nonInteractiveMode_ = mode;
    if (mode == MATERIAL_NON_INTERACTIVE_MODE_NONE) {
        device_.EnableNonInteractiveMode(mode, nullptr);
        return;
    }
    ShaderNonInteractiveInfo_t info{};
    if (ITexture* buffer = nonInteractiveBuffers_[mode]) info.m_hTempFullscreenTexture = textures_.apiHandle(buffer, 0, 0);
    if (pacifier_) info.m_nPacifierCount = (std::min)(libraryTexture(pacifier_)->GetNumAnimationFrames(), kMaxPacifierFrames);
    for (int frame = 0; frame < info.m_nPacifierCount; ++frame) info.m_pPacifierTextures[frame] = textures_.apiHandle(pacifier_, frame, 0);
    info.m_flNormalizedX = pacifierX_;
    info.m_flNormalizedY = pacifierY_;
    info.m_flNormalizedSize = pacifierSize_;
    device_.EnableNonInteractiveMode(mode, &info);
}

void RenderContext::RefreshFrontBufferNonInteractive() { device_.RefreshFrontBufferNonInteractive(); }
void* RenderContext::LockRenderData(int sizeInBytes) {
    return renderData_.lock(sizeInBytes);
}
void RenderContext::UnlockRenderData(void*) {}
void RenderContext::AddRefRenderData() {}
void RenderContext::ReleaseRenderData() {}
bool RenderContext::IsRenderData(const void* data) const {
    return renderData_.contains(data);
}
void RenderContext::PrintfVA(char*, va_list) {}
void RenderContext::Printf(const char*, ...) {}
float RenderContext::Knob(char*, float*) { return 0.0f; }

}   // namespace g64ms
