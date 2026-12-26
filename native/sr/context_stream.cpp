#include "context_stream.h"

#include <algorithm>
#include <cstring>

#include "materialsystem/imaterialsystem.h"
#include "materialsystem/imesh.h"
#include "materialsystem/imorph.h"
#include "mathlib/vmatrix.h"

namespace sr {

namespace {

static_assert(sizeof(LightDesc) == sizeof(LightDesc_t), "the stream hands the stock light description to SetLight as it is");
static_assert(sizeof(BoneMatrix) == sizeof(matrix3x4_t));
static_assert(sizeof(Vec4) * kAmbientCubeSides == sizeof(Vector4D) * 6);
static_assert(sizeof(float) * 16 == sizeof(VMatrix));

// The render target of the eye glint is drawn in clip space with these three matrix stacks cleared (stock 0x1800261C0).
constexpr MaterialMatrixMode_t kGlintMatrixModes[] = {MATERIAL_MODEL, MATERIAL_VIEW, MATERIAL_PROJECTION};
constexpr int kGlintVertexTexCoords = 3;
constexpr int kQuadTriangleCorners[kGlintIndicesPerQuad] = {0, 1, 2, 0, 2, 3};

constexpr float kByteToUnit = 0.003921569f;   // the speed and side bytes, as the weight stage reads them (flex.cpp)

template <class Element>
Element* vertexElement(Element* first, int strideInBytes, int vertex) {
    return reinterpret_cast<Element*>(reinterpret_cast<unsigned char*>(first) + static_cast<size_t>(vertex) * static_cast<size_t>(strideInBytes));
}

// The three texture coordinate sets of a glint corner have two, two and three components.
void writeGlintVertex(const MeshDesc_t& desc, int vertex, const GlintVertex& source) {
    float* position = vertexElement(desc.m_pPosition, desc.m_VertexSize_Position, vertex);
    std::memcpy(position, source.position, sizeof source.position);
    const float* const sets[kGlintVertexTexCoords] = {source.corner, source.center, source.color};
    const int sizes[kGlintVertexTexCoords] = {2, 2, 3};
    for (int set = 0; set < kGlintVertexTexCoords; ++set) {
        if (!desc.m_pTexCoord[set]) continue;
        std::memcpy(vertexElement(desc.m_pTexCoord[set], desc.m_VertexSize_TexCoord[set], vertex), sets[set], sizeof(float) * static_cast<size_t>(sizes[set]));
    }
}

void writeDynamicVertex(const MeshDesc_t& desc, int vertex, const DynamicVertex& source) {
    std::memcpy(vertexElement(desc.m_pPosition, desc.m_VertexSize_Position, vertex), source.position, sizeof source.position);
    if (desc.m_pNormal) std::memcpy(vertexElement(desc.m_pNormal, desc.m_VertexSize_Normal, vertex), source.normal, sizeof source.normal);
    if (desc.m_pTexCoord[0]) std::memcpy(vertexElement(desc.m_pTexCoord[0], desc.m_VertexSize_TexCoord[0], vertex), source.texCoord, sizeof source.texCoord);
    if (desc.m_pBoneWeight) {
        float* weights = vertexElement(desc.m_pBoneWeight, desc.m_VertexSize_BoneWeight, vertex);
        const int count = std::min<int>(desc.m_NumBoneWeights, 3);
        for (int i = 0; i < count; ++i) weights[i] = i < source.numBones ? source.weight[i] : 0.0f;
    }
    if (desc.m_pBoneMatrixIndex) {
        unsigned char* indices = vertexElement(desc.m_pBoneMatrixIndex, desc.m_VertexSize_BoneMatrixIndex, vertex);
        for (int i = 0; i < 3; ++i) indices[i] = i < source.numBones ? source.bone[i] : 0;
        indices[3] = 0;
    }
}

}   // namespace

IMorph* createRangeMorph(g64ms::IMatRenderContext& context, const RangeMorph& data) {
    const MorphFormat_t format = MORPH_POSITION | MORPH_NORMAL | MORPH_SPEED | MORPH_SIDE | (data.wrinkle ? MORPH_WRINKLE : 0);
    IMorph* morph = context.CreateMorph(format, "g64flex");
    if (!morph) return nullptr;
    morph->Lock(data.fixedScale);
    for (const FlexVertex& vertex : data.vertices) {
        MorphVertexInfo_t info{};
        info.m_nVertexId = static_cast<int>(vertex.vertex);
        info.m_nMorphTargetId = static_cast<int>(vertex.target - data.firstTarget);
        info.m_PositionDelta.Init(vertex.position[0], vertex.position[1], vertex.position[2]);
        info.m_NormalDelta.Init(vertex.normal[0], vertex.normal[1], vertex.normal[2]);
        info.m_flWrinkleDelta = vertex.wrinkle;
        info.m_flSpeed = static_cast<float>(vertex.speed) * kByteToUnit;
        info.m_flSide = static_cast<float>(vertex.side) * kByteToUnit;
        morph->AddMorph(info);
    }
    morph->Unlock();
    return morph;
}

void accumulateRangeMorph(g64ms::IMatRenderContext& context, IMorph* morph, const RangeMorph& data, std::span<const FlexWeight> weights) {
    // One weight per target, the targets that no active flex names zero; the pass draws only the targets that have a weight.
    thread_local std::vector<MorphWeight_t> all;
    all.assign(data.endTarget - data.firstTarget, MorphWeight_t{});
    for (const FlexWeight& weight : weights) {
        if (weight.record < data.firstTarget || weight.record >= data.endTarget) continue;
        static_assert(sizeof(MorphWeight_t) == sizeof(weight.values));
        std::memcpy(&all[weight.record - data.firstTarget], weight.values, sizeof weight.values);
    }
    context.AccumulateMorph(morph, static_cast<int>(all.size()), all.data());
}

void bindRangeMorph(g64ms::IMatRenderContext& context, IMorph* morph, const RangeMorph& data, std::span<const FlexWeight> weights) {
    context.BeginMorphAccumulation();
    accumulateRangeMorph(context, morph, data, weights);
    context.EndMorphAccumulation();
    context.BindMorph(morph);
}

void unbindRangeMorph(g64ms::IMatRenderContext& context) { context.BindMorph(nullptr); }

ContextStream::ContextStream(g64ms::IMatRenderContext& context, StreamHost& host) : context_(context), host_(host) {}

ContextStream::~ContextStream() {
    if (groupable_) host_.groupDraws(false);
    if (bound_) host_.unbind(context_);
    if (flashlightOn_) context_.SetFlashlightMode(false);
    if (weightsSet_) context_.SetNumBoneWeights(0);
    if (matrixPushed_) {
        context_.MatrixMode(MATERIAL_MODEL);
        context_.PopMatrix();
    }
}

void ContextStream::setLighting(const Vec4* ambientCube, int lightCount, const LightDesc* lights) {
    setAmbientCube(context_, ambientCube);
    setLocalLights(context_, lightCount, lights);
}

void ContextStream::setAmbientCube(g64ms::IMatRenderContext& context, const Vec4* ambientCube) {
    Vector4D cube[kAmbientCubeSides];
    std::memcpy(cube, ambientCube, sizeof cube);
    context.SetAmbientLightCube(cube);
}

void ContextStream::setLocalLights(g64ms::IMatRenderContext& context, int lightCount, const LightDesc* lights) {
    context.DisableAllLocalLights();
    for (int i = 0; i < lightCount; ++i) {
        LightDesc_t light;
        std::memcpy(&light, &lights[i], sizeof light);
        context.SetLight(i, light);
    }
}

void ContextStream::setEyeParams(const EyeShaderParams& params) {
    constants_.hasEye = true;
    constants_.eye = params;
    bindingDirty_ = true;
}

void ContextStream::setGlint(const EyeGlintDraw& glint) {
    const bool drawn = !glint.image && glint.vertices && token_;
    if (glint.image) host_.uploadGlintImage(glint.texture, glint.image);
    if (drawn) {
        if (host_.bindRunsProxies()) applyBinding();   // stock's bind before the glint; the one after it follows below
        drawGlintTarget(glint);
    }
    constants_.glint = glint.texture;
    bindingDirty_ = true;
    if (drawn) applyBinding();
}

void ContextStream::setColorStream(const ColorStream* stream) {
    hasColorStream_ = stream != nullptr;
    if (stream) colorStream_ = *stream;
}

void ContextStream::setGroupable(bool on) {
    if (on == groupable_) return;
    groupable_ = on;
    host_.groupDraws(on);
}

void ContextStream::setShadow(const ShadowState* shadow) {
    if (!shadow) {
        if (flashlightOn_) context_.SetFlashlightMode(false);
        flashlightOn_ = false;
        return;
    }
    if (!shadow->hasFlashlightState) return;
    setFlashlight(context_, *shadow);
    flashlightOn_ = true;
}

void ContextStream::setFlashlight(g64ms::IMatRenderContext& context, const ShadowState& shadow) {
    // GMod's state is the SDK's with fields appended, and the material system and the shader API take all of it: the whole
    // buffer is passed, not an SDK-sized copy.
    static_assert(sizeof(FlashlightState_t) <= kFlashlightStateBytes);
    alignas(16) unsigned char state[kFlashlightStateBytes];
    std::memcpy(state, shadow.flashlightState, sizeof state);
    VMatrix worldToTexture;
    std::memcpy(&worldToTexture, shadow.worldToTexture, sizeof shadow.worldToTexture);
    context.SetFlashlightStateEx(*reinterpret_cast<const FlashlightState_t*>(state), worldToTexture,
                                  static_cast<g64ms::ITexture*>(shadow.depthTexture));
    context.SetFlashlightMode(true);
}

void ContextStream::drawDynamic(const DynamicVertex* vertices, uint32_t vertexCount, const uint16_t* indices, uint32_t indexCount) {
    if (!token_ || !vertexCount || !indexCount) return;
    applyBinding();
    loadBones();
    IMesh* mesh = context_.GetDynamicMesh(true, nullptr, nullptr, nullptr);
    mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
    MeshDesc_t desc;
    mesh->LockMesh(static_cast<int>(vertexCount), static_cast<int>(indexCount), desc);
    for (uint32_t i = 0; i < vertexCount; ++i) writeDynamicVertex(desc, static_cast<int>(i), vertices[i]);
    for (uint32_t i = 0; i < indexCount; ++i) desc.m_pIndices[i] = static_cast<unsigned short>(desc.m_nFirstVertex + indices[i]);
    mesh->UnlockMesh(static_cast<int>(vertexCount), static_cast<int>(indexCount), desc);
    mesh->Draw();
}

void ContextStream::bind(BindToken token) {
    if (bound_) host_.unbind(context_);
    bound_ = false;
    token_ = token;
    constants_.hasEye = false;
    constants_.glint = nullptr;
    bindingDirty_ = true;
}

void ContextStream::setColorModulation(const float rgba[4]) {
    std::memcpy(constants_.color, rgba, sizeof constants_.color);
    bindingDirty_ = true;
}

void ContextStream::pushModelMatrix() {
    context_.MatrixMode(MATERIAL_MODEL);
    if (matrixPushed_) return;
    context_.PushMatrix();
    matrixPushed_ = true;
}

void ContextStream::setModelMatrix(const BoneMatrix& matrix) {
    pushModelMatrix();
    matrix3x4_t model;
    std::memcpy(&model, &matrix, sizeof model);
    context_.LoadMatrix(model);
    if (!loadedBones_.empty()) loadedBones_[0] = kNotLoaded;   // the model matrix is the first bone too
}

void ContextStream::setBonePalette(const BoneMatrix* bones, int count) {
    palette_.assign(bones, bones + count);
    boneMap_.clear();
    loadedBones_.clear();
    bonesDirty_ = true;
}

void ContextStream::setBoneMap(const uint16_t* slotToBone, int count) {
    boneMap_.assign(slotToBone, slotToBone + count);
    bonesDirty_ = true;
}

void ContextStream::setNumBoneWeights(int count) {
    context_.SetNumBoneWeights(count);
    weightsSet_ = true;
}

void ContextStream::drawGeometry(GeometryHandle geometry, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount) {
    if (!token_) return;
    applyBinding();
    loadBones();
    const FlexDraw flex{flexGroups_, flexWeights_};
    host_.drawGeometry(context_, geometry, baseVertex, firstIndex, indexCount, hasColorStream_ ? &colorStream_ : nullptr, !flexGroups_.empty() ? &flex : nullptr);
}

void ContextStream::morphWeights(GeometryHandle geometry, uint32_t group, const float weights[4], uint32_t record) {
    const auto isGroup = [&](const FlexGroup& known) { return known.geometry == geometry && known.group == group; };
    // A group's records come in ascending order, all after another: one that is there already begins the next pass of the model.
    const bool goesOn = !flexGroups_.empty() && isGroup(flexGroups_.back()) && record > flexWeights_.back().record;
    if (!goesOn) {
        if (std::any_of(flexGroups_.begin(), flexGroups_.end(), isGroup)) {
            flexGroups_.clear();
            flexWeights_.clear();
        }
        flexGroups_.push_back({geometry, group, static_cast<uint32_t>(flexWeights_.size()), 0});
    }
    ++flexGroups_.back().count;
    FlexWeight weight{record, {}};
    std::memcpy(weight.values, weights, sizeof weight.values);
    flexWeights_.push_back(weight);
}

void ContextStream::applyBinding() {
    if (!bindingDirty_) return;
    if (bound_) host_.unbind(context_);
    host_.bind(context_, token_, constants_);
    bound_ = true;
    bindingDirty_ = false;
}

void ContextStream::loadBones() {
    if (!bonesDirty_) return;
    bonesDirty_ = false;
    pushModelMatrix();   // the first bone becomes the model matrix too (shaderapidx9, LoadBoneMatrix)
    const size_t slots = boneMap_.empty() ? std::min<size_t>(palette_.size(), kStockHardwareBones) : boneMap_.size();
    for (size_t slot = 0; slot < slots; ++slot) {
        const size_t bone = boneMap_.empty() ? slot : boneMap_[slot];
        if (bone >= palette_.size()) continue;
        if (loadedBones_.size() <= slot) loadedBones_.resize(slots, kNotLoaded);
        if (loadedBones_[slot] == bone) continue;
        loadedBones_[slot] = static_cast<uint16_t>(bone);
        matrix3x4_t matrix;
        std::memcpy(&matrix, &palette_[bone], sizeof matrix);
        context_.LoadBoneMatrix(static_cast<int>(slot), matrix);
    }
}

// Stock 0x1800261C0: the glint quads are drawn into the 32x32 target with the matrices cleared, then the context is put back. The eye's
// material is bound again by the caller, with the values prepared for it: this may be the render thread, and a bind through the interface
// calls the material's proxies, which may be Lua.
void ContextStream::drawGlintTarget(const EyeGlintDraw& glint) {
    g64ms::IMaterial* material = host_.glintMaterial();
    if (!material || !glint.quadCount) return;
    if (bound_) host_.unbind(context_);
    bound_ = false;
    auto* target = static_cast<g64ms::ITexture*>(glint.texture);
    context_.PushRenderTargetAndViewport(target);
    const MaterialHeightClipMode_t heightClip = context_.GetHeightClipMode();
    const int numBones = context_.GetCurrentNumBones();
    const bool clipping = context_.EnableClipping(false);
    const bool flashlight = context_.GetFlashlightMode();
    context_.ClearColor4ub(0, 0, 0, 0);
    context_.ClearBuffers(true, false, false);
    context_.SetFlashlightMode(false);
    context_.SetHeightClipMode(MATERIAL_HEIGHTCLIPMODE_DISABLE);
    context_.SetNumBoneWeights(0);
    context_.Bind(material, nullptr);
    for (const MaterialMatrixMode_t mode : kGlintMatrixModes) {
        context_.MatrixMode(mode);
        context_.PushMatrix();
        context_.LoadIdentity();
    }

    const int vertexCount = static_cast<int>(glint.quadCount) * kGlintVerticesPerQuad;
    const int indexCount = static_cast<int>(glint.quadCount) * kGlintIndicesPerQuad;
    IMesh* mesh = context_.GetDynamicMesh(true, nullptr, nullptr, nullptr);
    mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
    MeshDesc_t desc;
    mesh->LockMesh(vertexCount, indexCount, desc);
    for (int i = 0; i < vertexCount; ++i) writeGlintVertex(desc, i, glint.vertices[i]);
    for (uint32_t quad = 0; quad < glint.quadCount; ++quad) {
        for (int i = 0; i < kGlintIndicesPerQuad; ++i) {
            desc.m_pIndices[quad * kGlintIndicesPerQuad + static_cast<uint32_t>(i)] =
                static_cast<unsigned short>(desc.m_nFirstVertex + static_cast<int>(quad) * kGlintVerticesPerQuad + kQuadTriangleCorners[i]);
        }
    }
    mesh->UnlockMesh(vertexCount, indexCount, desc);
    mesh->Draw();

    for (const MaterialMatrixMode_t mode : kGlintMatrixModes) {
        context_.MatrixMode(mode);
        context_.PopMatrix();
    }
    context_.PopRenderTargetAndViewport();
    context_.SetNumBoneWeights(numBones);
    context_.SetHeightClipMode(heightClip);
    context_.EnableClipping(clipping);
    context_.SetFlashlightMode(flashlight);
}

}   // namespace sr
